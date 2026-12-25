/*
 * LsAudio v1.0.7 - Native macOS 15/26 Intel HDA Audio Driver for Lisuan 7G100 (PCI 4c54:5010).
 *
 * Architecture:
 *   - Pure standalone IOAudioDevice + IOAudioEngine kext linking ONLY Apple public KPIs
 *     (IOAudioFamily + IOPCIFamily + Kernel KPIs). ZERO Lilu, ZERO AppleALC, ZERO AppleHDA patching.
 *   - Matches strictly PCI 4c54:5010 (Lisuan 7G100 Function 1 HDA controller, AZX_DRIVER_GENERIC,
 *     codec 0x4c545020), leaving onboard Intel/Realtek AppleHDAController untouched.
 *   - Discovers AFG, digital output converters, digital DP/HDMI pins, connection lists & ELD
 *     dynamically via CORB/RIRB (with ICW/IRR/ICS immediate-command fallback).
 *   - Dynamically activates/terminates per-port IOAudioEngine instances matching live DP/HDMI
 *     monitor presence (PD && ELDV) so macOS Sound Settings lists ONLY connected displays
 *     (named cleanly from monitor ELD, e.g. "DELL U2725QE", with live hotplug support).
 *   - Implements 7G100 silicon audio requirements:
 *       * 8-slot 2ch ASP channel map (0x01010101 via SET_ASP_CHAN_MAP verbs; disp_codec.c:242-249)
 *       * DisplayPort / HDMI CEA-861 Audio InfoFrame DIP programming (verbs 0x730/0x731/0x732)
 *       * Pure-integer IEEE-754 float32 -> S16LE / S24_in_32_MSB clipper with cubic Q16 software
 *         volume & mute controls (zero SSE/AVX/x87 instructions, verified 0 LSB error offline).
 *   - Uses MSI (with legacy INTx fallback) via IOFilterInterruptEventSource for ring-wrap
 *     timestamps, plus a self-disarming backup poll watchdog if IRQ count stays 0.
 *
 * Safety boot-args:
 *   -lsaudiooff     : decline probe() completely (also disables GPU HAU programming in LsGopFB)
 *   lsaudio=0       : decline probe() completely
 *   -lsaudioallpins : statically publish all 4 DP output pins regardless of monitor presence
 *   -lsverbose      : enable verbose IOLog diagnostics
 *
 * SPDX-License-Identifier: Dual MIT/GPLv2
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Woverloaded-virtual"
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioToggleControl.h>
#include <IOKit/audio/IOAudioDefines.h>
#include <IOKit/audio/IOAudioTypes.h>
#pragma clang diagnostic pop
#include <libkern/OSAtomic.h>
#include <libkern/version.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/kmod.h>
#include <sys/sysctl.h>

#include "lsaudio_hda.h"
#include "../ls-drm/ls_drm_blit_abi.h"

extern "C" kern_return_t _start(kmod_info_t *ki, void *d);
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(com.lisuan.LsAudio, "1.0.7", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }

static int    gLsAudioVerbose  = 0;
static int    gLsAudioGcap     = 0;
static int    gLsAudioStatests = 0;
static int    gLsAudioCodecId  = 0;
static int    gLsAudioPins      = 0;
static int    gLsAudioEldMask   = 0;
static int    gLsAudioPublished = 0;
static int    gLsAudioActive    = 0;
static int    gLsAudioMsi      = -1;
static int    gLsAudioLpib     = 0;
static SInt64 gLsAudioIrqCnt   = 0;
static SInt64 gLsAudioTimerCnt   = 0;
static SInt64 gLsAudioStarts        = 0;
static SInt64 gLsAudioRecoveries    = 0;
static int    gLsAudioDrmBound      = 0;
static SInt64 gLsAudioResetQuiesces = 0;
static SInt64 gLsAudioMmioAborts    = 0;

SYSCTL_INT(_debug, OID_AUTO, lsaudio_gcap, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioGcap, 0, "Lisuan 7G100 HDA GCAP register (0x00)");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_statests, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioStatests, 0, "Lisuan 7G100 HDA STATESTS register after reset (0x0E)");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_codec_id, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioCodecId, 0, "Lisuan 7G100 HDA Codec Vendor/Device ID (expected 0x4c545020)");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_pins, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioPins, 0, "Number of discovered Lisuan 7G100 DP/HDMI audio output pins");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_eld_mask, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioEldMask, 0, "Bitmask of DP/HDMI pins with Presence Detect + Valid ELD");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_published, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioPublished, 0, "Bitmask of DP/HDMI pins currently published as macOS audio outputs");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_active, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioActive, 0, "Bitmask of actively streaming LsAudioEngine instances");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_msi, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioMsi, 0, "HDA interrupt mode (1=MSI, 0=INTx, -1=none/timer)");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_lpib, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioLpib, 0, "Most recent hardware OSD LPIB byte position");
SYSCTL_QUAD(_debug, OID_AUTO, lsaudio_irq_cnt, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gLsAudioIrqCnt, "Hardware HDA stream wrap (BCIS) interrupt count");
SYSCTL_QUAD(_debug, OID_AUTO, lsaudio_timer_cnt, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gLsAudioTimerCnt, "Backup poll timer wrap timestamp fallback count");
SYSCTL_QUAD(_debug, OID_AUTO, lsaudio_starts, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gLsAudioStarts, "Total LsAudioEngine playback start count");
SYSCTL_QUAD(_debug, OID_AUTO, lsaudio_recoveries, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gLsAudioRecoveries, "Total LsAudio runtime MSI/DMA stall self-recoveries");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_drm_bound, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioDrmBound, 0, "1 when LsAudioDevice is bound to LsDRMDevice GPU soft-reset quiesce sink");
SYSCTL_QUAD(_debug, OID_AUTO, lsaudio_reset_quiesces, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gLsAudioResetQuiesces, "Number of GPU soft-reset HDA MMIO quiesce cycles coordinated with LsDRM");
SYSCTL_QUAD(_debug, OID_AUTO, lsaudio_mmio_aborts, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gLsAudioMmioAborts, "Number of HDA MMIO reads aborted safely on PCIe 0xFFFF/0xFFFFFFFF timeout values");
SYSCTL_INT(_debug, OID_AUTO, lsaudio_verbose, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAudioVerbose, 0, "LsAudio verbose kernel logging (0=errors/warnings only default, 1=full; -lsverbose sets 1 at boot)");

#define LSAUD_LOG(fmt, ...) IOLog("LsAudio: " fmt "\n", ##__VA_ARGS__)
#define LSAUD_DBG(fmt, ...) do { if (gLsAudioVerbose) IOLog("LsAudio: " fmt "\n", ##__VA_ARGS__); } while (0)

static constexpr uint32_t kMaxPins       = 4u;
static constexpr uint32_t kMaxConns      = 16u;
static constexpr uint32_t kNumFrames     = 4096u;
static constexpr uint32_t kBdlCount      = 4u;
static constexpr uint32_t kMaxFrameBytes = 8u; /* 2ch x 32-bit container */
static constexpr uint32_t kMaxPcmBytes   = kNumFrames * kMaxFrameBytes; /* 32 KiB */
static constexpr uint32_t kBackupPollMs   = 8u;
static constexpr uint32_t kWatchdogPollMs = 250u;

struct LsPinRoute {
    uint8_t  pinIdx;
    uint8_t  cad;
    uint8_t  afgNid;
    uint8_t  pinNid;
    uint8_t  cvtNid;
    uint8_t  connSelIdx;
    uint8_t  connLen;
    uint8_t  pinHasAmp;
    uint8_t  cvtHasAmp;
    uint8_t  pinHasPower;
    uint8_t  cvtHasPower;
    uint8_t  sdIdx;      /* HDA stream descriptor index (iss + pinIdx) */
    uint8_t  streamTag;  /* 1..15 */
    uint8_t  isDp;       /* 1 = DP, 0 = HDMI */
    uint8_t  eldPresent; /* 1 if PD & ELDV */
    char     eldName[24];
    char     label[48];
};

class LsAudioDevice;

/* ============================================================================
 * LsAudioEngine - One per discovered Lisuan 7G100 Digital Output Pin (DP A..D)
 * ============================================================================ */
class LsAudioEngine : public IOAudioEngine {
    OSDeclareDefaultStructors(LsAudioEngine)

    friend class LsAudioDevice;

    LsAudioDevice            *fDev         = nullptr;
    LsPinRoute                fRoute       = {};
    IOAudioStream            *fStream      = nullptr;
    IOBufferMemoryDescriptor *fPcmDesc     = nullptr;
    IOBufferMemoryDescriptor *fBdlDesc     = nullptr;
    void                     *fPcmVirt     = nullptr;
    uint64_t                  fPcmPhys     = 0;
    LsHdaBdlEntry            *fBdlVirt     = nullptr;
    uint64_t                  fBdlPhys     = 0;
    IOTimerEventSource       *fBackupTimer = nullptr;

    uint32_t                  fSampleRate  = 48000u;
    uint32_t                  fBitDepth    = 24u;
    uint32_t                  fBitWidth    = 32u;
    uint32_t                  fFrameBytes  = 8u; /* 2ch * (fBitWidth/8) */
    volatile SInt32           fVolumeLevel = LSAUDIO_LEVEL_MAX;
    volatile SInt32           fMuted       = 0;
    volatile bool             fRunning     = false;
    uint32_t                  fLastPollFrame = 0u;
    volatile uint32_t         fLastSampleFrame = 0u; /* 1.0.6: cached frame returned during GPU soft-reset (zero MMIO) */
    uint64_t                  fIrqCountAtStart = 0u;
    bool                      fIrqSeenWhileRunning = false;
    bool                      fWdArmed = false;
    uint64_t                  fWdLastIrqCnt = 0u;
    uint32_t                  fWdLastLpib = 0u;
    uint32_t                  fWdStallTicks = 0u;
    uint32_t                  fWdStreamResets = 0u;
    uint32_t                  fWdCtrlResets = 0u;

public:
    bool initWithRoute(LsAudioDevice *dev, const LsPinRoute &route) {
        if (!dev) return false;
        if (!IOAudioEngine::init(nullptr)) return false;
        fDev   = dev;
        fRoute = route;
        return true;
    }

    bool initHardware(IOService *provider) override;
    void free() override;
    void stop(IOService *provider) override;

    IOReturn performAudioEngineStart() override;
    IOReturn performAudioEngineStop() override;
    UInt32   getCurrentSampleFrame() override;
    OSString *getGlobalUniqueID() override {
        char uid[48];
        snprintf(uid, sizeof(uid), "LsAudio:4c54:5010:DP_%c", 'A' + (int)fRoute.pinIdx);
        return OSString::withCString(uid);
    }

    IOReturn performFormatChange(IOAudioStream *audioStream,
                                 const IOAudioStreamFormat *newFormat,
                                 const IOAudioSampleRate *newSampleRate) override;
    IOReturn performFormatChange(IOAudioStream *audioStream,
                                 const IOAudioStreamFormat *newFormat,
                                 const IOAudioStreamFormatExtension *formatExtension,
                                 const IOAudioSampleRate *newSampleRate) override;

    IOReturn clipOutputSamples(const void *mixBuf, void *sampleBuf,
                               UInt32 firstSampleFrame, UInt32 numSampleFrames,
                               const IOAudioStreamFormat *streamFormat,
                               IOAudioStream *audioStream) override;

    void onHardwareWrapIrq(AbsoluteTime ts) {
        if (!fRunning) return;
        fIrqSeenWhileRunning = true;
        takeTimeStamp(true, &ts);
    }

    void updateLabelFromEld(const char *name) {
        if (!name || !name[0]) return;
        strlcpy(fRoute.label, name, sizeof(fRoute.label));
        setDescription(fRoute.label);
    }

private:
    static IOReturn volumeChangeHandler(OSObject *target, IOAudioControl *ctrl, SInt32 oldVal, SInt32 newVal) {
        (void)ctrl; (void)oldVal;
        LsAudioEngine *me = OSDynamicCast(LsAudioEngine, target);
        if (!me) return kIOReturnBadArgument;
        SInt32 v = (newVal < LSAUDIO_LEVEL_MIN) ? LSAUDIO_LEVEL_MIN :
                   (newVal > LSAUDIO_LEVEL_MAX) ? LSAUDIO_LEVEL_MAX : newVal;
        __atomic_store_n(&me->fVolumeLevel, v, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    static IOReturn muteChangeHandler(OSObject *target, IOAudioControl *ctrl, SInt32 oldVal, SInt32 newVal) {
        (void)ctrl; (void)oldVal;
        LsAudioEngine *me = OSDynamicCast(LsAudioEngine, target);
        if (!me) return kIOReturnBadArgument;
        __atomic_store_n(&me->fMuted, newVal ? 1 : 0, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    static void backupTimerFired(OSObject *owner, IOTimerEventSource *sender);
    bool programAndStartHw(bool zeroBuffer);

    void rebuildBdl() {
        const uint32_t totalBytes = kNumFrames * fFrameBytes;
        const uint32_t chunkBytes = totalBytes / kBdlCount;
        for (uint32_t i = 0u; i < kBdlCount; i++) {
            fBdlVirt[i].addr = fPcmPhys + (uint64_t)i * (uint64_t)chunkBytes;
            fBdlVirt[i].len  = chunkBytes;
            fBdlVirt[i].ioc  = (i == (kBdlCount - 1u)) ? 1u : 0u; /* IOC strictly on ring wrap */
        }
        __asm__ __volatile__("sfence" ::: "memory");
    }
};

OSDefineMetaClassAndStructors(LsAudioEngine, IOAudioEngine)

/* ============================================================================
 * LsAudioDevice - Intel HDA Controller Driver for Lisuan 7G100 (4c54:5010)
 * ============================================================================ */
class LsAudioDevice : public IOAudioDevice {
    OSDeclareDefaultStructors(LsAudioDevice)

    friend class LsAudioEngine;

    IOPCIDevice                  *fPci            = nullptr;
    IOMemoryMap                  *fMmioMap        = nullptr;
    volatile uint8_t             *fMmio           = nullptr;
    uint32_t                      fMmioLen        = 0;

    IOBufferMemoryDescriptor     *fRingDesc       = nullptr;
    void                         *fRingVirt       = nullptr;
    uint64_t                      fRingPhys       = 0;
    volatile uint32_t            *fCorb           = nullptr;
    volatile LsHdaRirbEntry      *fRirb           = nullptr;
    uint32_t                      fCorbEntries    = 0;
    uint32_t                      fRirbEntries    = 0;
    uint16_t                      fCorbWp         = 0;
    uint16_t                      fRirbRp         = 0;
    bool                          fUseCorbRirb    = false;

    IOLock                       *fVerbLock       = nullptr;
    IOFilterInterruptEventSource *fIntSrc         = nullptr;
    IOTimerEventSource           *fEldTimer       = nullptr;

    uint16_t                      fGcap           = 0;
    uint16_t                      fStatests       = 0;
    uint8_t                       fIss            = 0;
    uint8_t                       fOss            = 0;
    uint8_t                       fBss            = 0;
    uint8_t                       fCodecAddr      = 0xFFu;
    uint32_t                      fCodecVendorId  = 0;

    LsPinRoute                    fRoutes[kMaxPins]     = {};
    LsAudioEngine                *fEngines[kMaxPins]    = {};
    uint32_t                      fRouteCount           = 0;
    uint32_t                      fBootPollTicks        = 0;
    uint32_t                      fHotplugVerbFails     = 0; /* 1.0.7 consecutive GET_PIN_SENSE verb timeouts */
    bool                          fExposeAllPins        = false;
    volatile uint32_t             fPendingIrqMask       = 0;
    AbsoluteTime                  fPendingIrqTs[kMaxPins] = {};

    bool                          fSysctlInstalled = false;
    volatile bool                 fStopping        = false;
    volatile bool                 fInS3            = false;
    volatile bool                 fNeedsWakeReinit = false;
    /* 1.0.6 GPU soft-reset / fault-offline HDA MMIO quiesce & Dekker in-flight drain barrier */
    volatile bool                 fInReset         = false;
    volatile bool                 fFaultOffline    = false;
    volatile SInt32               fActiveMmioOps   = 0;
    volatile SInt32               fResetRestartPending = 0;
    IOLock                       *fDrmBindLock     = nullptr;
    IOService                    *fDrmService      = nullptr;
    thread_call_t                 fResetRecoverCall = nullptr;
    bool                          fIntDisabledForS3 = false;
    uint32_t                      fWakeRetryTicks  = 0;
    IOReturn                      fLastWakeDrmRc   = kIOReturnSuccess;
    uint16_t                      fLastWakeVid     = 0;
    uint16_t                      fLastWakeGcap    = 0;
    bool                          fS3PciSaved      = false;
    uint32_t                      fS3PmOff         = 0;
    uint32_t                      fS3Bar0Lo        = 0;
    uint32_t                      fS3Bar0Hi        = 0;

    bool mmioBlocked() const {
        return !fMmio || fStopping || fInS3 || fInReset || fFaultOffline;
    }

    /* 1.0.6 Dekker-fenced in-flight MMIO gate: safe from primary HW IRQ (interruptFilter),
     * CoreAudio RT (getCurrentSampleFrame), IOWorkLoop timers, and sendVerb. */
    struct MmioGuard {
        LsAudioDevice *dev;
        bool           active;
        explicit MmioGuard(LsAudioDevice *d) : dev(d), active(false) {
            if (!d || d->mmioBlocked()) return;
            OSIncrementAtomic(&d->fActiveMmioOps);
            __sync_synchronize();
            if (d->mmioBlocked()) {
                OSDecrementAtomic(&d->fActiveMmioOps);
                return;
            }
            active = true;
        }
        ~MmioGuard() {
            if (active && dev) {
                __sync_synchronize();
                OSDecrementAtomic(&dev->fActiveMmioOps);
            }
        }
        explicit operator bool() const { return active; }
    };

    uint8_t mmioR8(uint32_t off) const {
        return *(volatile const uint8_t *)(fMmio + off);
    }
    uint16_t mmioR16(uint32_t off) const {
        return *(volatile const uint16_t *)(fMmio + off);
    }
    uint32_t mmioR32(uint32_t off) const {
        return *(volatile const uint32_t *)(fMmio + off);
    }
    void mmioW8(uint32_t off, uint8_t v) const {
        *(volatile uint8_t *)(fMmio + off) = v;
    }
    void mmioW16(uint32_t off, uint16_t v) const {
        *(volatile uint16_t *)(fMmio + off) = v;
    }
    void mmioW32(uint32_t off, uint32_t v) const {
        *(volatile uint32_t *)(fMmio + off) = v;
    }

    bool sendVerbImmediateLocked(uint32_t cmd, uint32_t *respOut) {
        /* Clear any stale IRV and wait for ICB == 0 */
        for (int i = 0; i < 1000; i++) {
            if (mmioBlocked()) return false;
            uint16_t ics = mmioR16(HDA_REG_ICS);
            if (ics == 0xFFFFu) { OSAddAtomic64(1, &gLsAudioMmioAborts); return false; }
            if (!(ics & HDA_ICS_ICB)) break;
            IODelay(10);
        }
        if (mmioBlocked()) return false;
        mmioW16(HDA_REG_ICS, HDA_ICS_IRV);
        mmioW32(HDA_REG_ICW, cmd);
        mmioW16(HDA_REG_ICS, HDA_ICS_ICB);

        for (int i = 0; i < 2000; i++) {
            if (mmioBlocked()) return false;
            uint16_t ics = mmioR16(HDA_REG_ICS);
            if (ics == 0xFFFFu) { OSAddAtomic64(1, &gLsAudioMmioAborts); return false; }
            if (!(ics & HDA_ICS_ICB) && (ics & HDA_ICS_IRV)) {
                uint32_t r = mmioR32(HDA_REG_IRR);
                mmioW16(HDA_REG_ICS, HDA_ICS_IRV);
                if (respOut) *respOut = r;
                return true;
            }
            IODelay(10);
        }
        return false;
    }

    bool sendVerbCorbLocked(uint32_t cmd, uint32_t *respOut) {
        if (mmioBlocked() || !fUseCorbRirb || !fCorb || !fRirb || fCorbEntries == 0u || fRirbEntries == 0u) {
            return false;
        }
        /* Sync RIRB RP before issuing verb to drain any unsolicited events */
        uint16_t wpRaw0 = mmioR16(HDA_REG_RIRBWP);
        if (wpRaw0 == 0xFFFFu) { OSAddAtomic64(1, &gLsAudioMmioAborts); return false; }
        uint16_t wp0 = wpRaw0 & 0xFFu;
        fRirbRp = (uint16_t)(wp0 % fRirbEntries);

        fCorbWp = (uint16_t)((fCorbWp + 1u) % fCorbEntries);
        fCorb[fCorbWp] = cmd;
        __asm__ __volatile__("sfence" ::: "memory");
        mmioW16(HDA_REG_CORBWP, fCorbWp);

        for (int i = 0; i < 500; i++) {
            if (mmioBlocked()) return false;
            uint16_t wpRaw = mmioR16(HDA_REG_RIRBWP);
            if (wpRaw == 0xFFFFu) { OSAddAtomic64(1, &gLsAudioMmioAborts); return false; }
            uint16_t wp = (uint16_t)((wpRaw & 0xFFu) % fRirbEntries);
            while (fRirbRp != wp) {
                fRirbRp = (uint16_t)((fRirbRp + 1u) % fRirbEntries);
                __asm__ __volatile__("lfence" ::: "memory");
                uint32_t eResp   = fRirb[fRirbRp].resp;
                uint32_t eRespEx = fRirb[fRirbRp].resp_ex;
                if (eRespEx & HDA_RIRB_EX_UNSOL) {
                    continue; /* skip unsolicited response */
                }
                if (respOut) *respOut = eResp;
                return true;
            }
            IODelay(20);
        }
        return false;
    }

public:
    bool sendVerb(uint32_t cmd, uint32_t *respOut = nullptr) {
        if (!fMmio || !fVerbLock || mmioBlocked()) return false;
        IOLockLock(fVerbLock);
        bool ok = false;
        {
            MmioGuard mg(this);
            if (mg) {
                if (fUseCorbRirb) {
                    ok = sendVerbCorbLocked(cmd, respOut);
                }
                if (!ok && !mmioBlocked()) {
                    ok = sendVerbImmediateLocked(cmd, respOut);
                }
            }
        }
        IOLockUnlock(fVerbLock);
        return ok;
    }

    bool sendVerb12(uint8_t cad, uint8_t nid, uint16_t verb12, uint8_t param8, uint32_t *respOut = nullptr) {
        return sendVerb(HDA_CMD12(cad, nid, verb12, param8), respOut);
    }

    bool sendVerb4(uint8_t cad, uint8_t nid, uint8_t verb4, uint16_t param16, uint32_t *respOut = nullptr) {
        return sendVerb(HDA_CMD4(cad, nid, verb4, param16), respOut);
    }

    bool readPinEld(uint8_t cad, uint8_t pinNid, LsEldInfo *eldOut, uint32_t *senseOut = nullptr) {
        if (eldOut) memset(eldOut, 0, sizeof(*eldOut));
        uint32_t sense = 0u;
        if (!sendVerb12(cad, pinNid, HDA_VERB_GET_PIN_SENSE, 0u, &sense)) return false;
        if (senseOut) *senseOut = sense;

        const bool present = ((sense & (1u << 31)) != 0u);
        const bool eldValid = ((sense & (1u << 30)) != 0u);
        if (!present || !eldValid) return false;

        uint32_t eldSz = 0u;
        if (!sendVerb12(cad, pinNid, HDA_VERB_GET_DIP_SIZE, 0x08u, &eldSz)) return false;
        eldSz &= 0xFFu;
        if (eldSz < 20u) return false;
        if (eldSz > 128u) eldSz = 128u;

        uint8_t buf[128];
        memset(buf, 0, sizeof(buf));
        for (uint32_t off = 0u; off < eldSz; off++) {
            uint32_t v = 0u;
            if (!sendVerb12(cad, pinNid, HDA_VERB_GET_ELDD, (uint8_t)off, &v)) return false;
            if ((v & (1u << 31)) == 0u) return false;
            buf[off] = (uint8_t)(v & 0xFFu);
        }
        return (eldOut && lsaudio_parse_eld(buf, eldSz, eldOut) == 0);
    }

    void formatRouteLabel(uint32_t idx) {
        LsPinRoute &r = fRoutes[idx];
        if (!r.eldName[0]) {
            snprintf(r.label, sizeof(r.label), "Lisuan 7G100 DP %c", 'A' + (int)r.pinIdx);
            return;
        }
        bool dup = false;
        for (uint32_t j = 0u; j < fRouteCount; j++) {
            if (j != idx && fRoutes[j].eldPresent && fRoutes[j].eldName[0] &&
                strcmp(fRoutes[j].eldName, r.eldName) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            snprintf(r.label, sizeof(r.label), "%s (DP %c)", r.eldName, 'A' + (int)r.pinIdx);
        } else {
            strlcpy(r.label, r.eldName, sizeof(r.label));
        }
    }

private:
    bool initCorbRirb() {
        if (!fRingVirt || !fRingPhys) return false;

        /* Stop CORB & RIRB first */
        mmioW8(HDA_REG_CORBCTL, 0u);
        mmioW8(HDA_REG_RIRBCTL, 0u);
        for (int i = 0; i < 100; i++) {
            if (!(mmioR8(HDA_REG_CORBCTL) & HDA_CORBCTL_RUN) &&
                !(mmioR8(HDA_REG_RIRBCTL) & HDA_RIRBCTL_DMAEN)) break;
            IODelay(50);
        }

        /* Select largest supported CORB size (256 -> 16 -> 2) */
        uint8_t csizeCap = mmioR8(HDA_REG_CORBSIZE);
        uint8_t csizeSel = 0u;
        if (csizeCap & 0x40u)      { csizeSel = 2u; fCorbEntries = 256u; }
        else if (csizeCap & 0x20u) { csizeSel = 1u; fCorbEntries = 16u; }
        else                       { csizeSel = 0u; fCorbEntries = 2u; }
        mmioW8(HDA_REG_CORBSIZE, (uint8_t)((csizeCap & 0xFCu) | csizeSel));

        /* Select largest supported RIRB size (256 -> 16 -> 2) */
        uint8_t rsizeCap = mmioR8(HDA_REG_RIRBSIZE);
        uint8_t rsizeSel = 0u;
        if (rsizeCap & 0x40u)      { rsizeSel = 2u; fRirbEntries = 256u; }
        else if (rsizeCap & 0x20u) { rsizeSel = 1u; fRirbEntries = 16u; }
        else                       { rsizeSel = 0u; fRirbEntries = 2u; }
        mmioW8(HDA_REG_RIRBSIZE, (uint8_t)((rsizeCap & 0xFCu) | rsizeSel));

        /* Single 4 KiB page layout: CORB @ +0x000 (1024 B), RIRB @ +0x400 (2048 B) */
        bzero(fRingVirt, 4096u);
        __asm__ __volatile__("sfence" ::: "memory");
        fCorb = (volatile uint32_t *)fRingVirt;
        fRirb = (volatile LsHdaRirbEntry *)((uint8_t *)fRingVirt + 0x400u);

        const uint64_t corbPhys = fRingPhys;
        const uint64_t rirbPhys = fRingPhys + 0x400ULL;

        mmioW32(HDA_REG_CORBLBASE, (uint32_t)(corbPhys & 0xFFFFFFFFULL));
        mmioW32(HDA_REG_CORBUBASE, (uint32_t)(corbPhys >> 32));
        mmioW32(HDA_REG_RIRBLBASE, (uint32_t)(rirbPhys & 0xFFFFFFFFULL));
        mmioW32(HDA_REG_RIRBUBASE, (uint32_t)(rirbPhys >> 32));

        /* Reset CORBRP (tolerate HAU_REG0.Corbrst_Read_Mod auto-clear) */
        mmioW16(HDA_REG_CORBRP, HDA_CORBRP_RST);
        for (int i = 0; i < 40; i++) {
            if (mmioR16(HDA_REG_CORBRP) & HDA_CORBRP_RST) break;
            IODelay(50);
        }
        mmioW16(HDA_REG_CORBRP, 0u);
        for (int i = 0; i < 100; i++) {
            if (!(mmioR16(HDA_REG_CORBRP) & HDA_CORBRP_RST)) break;
            IODelay(50);
        }
        mmioW16(HDA_REG_CORBWP, 0u);
        fCorbWp = 0u;

        /* Reset RIRBWP; poll-mode RIRB (RIRBCTL = DMAEN only, no RIRB IRQ storm) */
        mmioW16(HDA_REG_RIRBWP, HDA_RIRBWP_RST);
        mmioW16(HDA_REG_RINTCNT, 1u);
        mmioW8(HDA_REG_RIRBSTS, HDA_RIRBSTS_INTFL | HDA_RIRBSTS_OIS);
        fRirbRp = 0u;

        /* Disable DMA position buffer (we read LPIB directly; Link_Pos_Readmod=1 in disp_codec.c) */
        mmioW32(HDA_REG_DPLBASE, 0u);
        mmioW32(HDA_REG_DPUBASE, 0u);

        mmioW8(HDA_REG_CORBCTL, HDA_CORBCTL_RUN);
        mmioW8(HDA_REG_RIRBCTL, HDA_RIRBCTL_DMAEN);
        IODelay(200);

        fUseCorbRirb = ((mmioR8(HDA_REG_CORBCTL) & HDA_CORBCTL_RUN) != 0u) &&
                       ((mmioR8(HDA_REG_RIRBCTL) & HDA_RIRBCTL_DMAEN) != 0u);
        LSAUD_DBG("CORB/RIRB %s (corb=%u rirb=%u ringPhys=0x%llx)",
                  fUseCorbRirb ? "READY" : "FALLBACK-ICW",
                  fCorbEntries, fRirbEntries, (unsigned long long)fRingPhys);
        return fUseCorbRirb;
    }

    bool resetController() {
        if (!fMmio) return false;
        fGcap = mmioR16(HDA_REG_GCAP);
        fOss  = (uint8_t)((fGcap >> 12) & 0x0Fu);
        fIss  = (uint8_t)((fGcap >> 8)  & 0x0Fu);
        fBss  = (uint8_t)((fGcap >> 3)  & 0x1Fu);
        gLsAudioGcap = (int)fGcap;

        /* Mask interrupts and enter controller reset (HDA Spec §4.3) */
        mmioW32(HDA_REG_INTCTL, 0u);
        mmioW8(HDA_REG_CORBCTL, 0u);
        mmioW8(HDA_REG_RIRBCTL, 0u);
        mmioW16(HDA_REG_STATESTS, 0x7FFFu);

        uint32_t gctl = mmioR32(HDA_REG_GCTL);
        mmioW32(HDA_REG_GCTL, gctl & ~HDA_GCTL_CRST);
        for (int i = 0; i < 500; i++) {
            if ((mmioR32(HDA_REG_GCTL) & HDA_GCTL_CRST) == 0u) break;
            IODelay(100);
        }
        IOSleep(2);

        /* Release controller reset */
        mmioW32(HDA_REG_GCTL, HDA_GCTL_CRST);
        bool resetDone = false;
        for (int i = 0; i < 500; i++) {
            if ((mmioR32(HDA_REG_GCTL) & HDA_GCTL_CRST) != 0u) {
                resetDone = true;
                break;
            }
            IODelay(100);
        }
        if (!resetDone) {
            LSAUD_LOG("ERROR: HDA controller CRST failed to come out of reset (GCTL=0x%08x)", mmioR32(HDA_REG_GCTL));
            return false;
        }

        /* Wait >= 5 ms for codecs to complete link enumeration & assert STATESTS, then W1C clear STATESTS
         * so a stale SDI wake bit never holds INTSTS.CIS / GIS high under edge-triggered PCIe MSI. */
        IOSleep(10);
        fStatests = mmioR16(HDA_REG_STATESTS) & 0x7FFFu;
        gLsAudioStatests = (int)fStatests;
        if (fStatests) {
            mmioW16(HDA_REG_STATESTS, fStatests);
        }

        /* Accept unsolicited responses at controller level (no RIRB IRQ enabled) */
        mmioW32(HDA_REG_GCTL, mmioR32(HDA_REG_GCTL) | HDA_GCTL_UNSOL);

        initCorbRirb();

        LSAUD_DBG("HDA controller v%u.%u reset OK: GCAP=0x%04x (OSS=%u ISS=%u BSS=%u 64OK=%u) STATESTS=0x%04x corb=%d",
                  (unsigned)mmioR8(HDA_REG_VMAJ), (unsigned)mmioR8(HDA_REG_VMIN),
                  (unsigned)fGcap, (unsigned)fOss, (unsigned)fIss, (unsigned)fBss,
                  (unsigned)(fGcap & 1u), (unsigned)fStatests, fUseCorbRirb ? 1 : 0);
        return true;
    }

    uint32_t readConnList(uint8_t cad, uint8_t nid, uint8_t out[kMaxConns]) {
        uint32_t lenReg = 0u;
        if (!sendVerb12(cad, nid, HDA_VERB_GET_PARAM, HDA_PARAM_CONN_LIST_LEN, &lenReg)) return 0u;
        bool isLong = ((lenReg & 0x80u) != 0u);
        uint32_t n  = lenReg & 0x7Fu;
        if (n > kMaxConns) n = kMaxConns;

        uint32_t step = isLong ? 2u : 4u;
        uint32_t got  = 0u;
        for (uint32_t off = 0u; off < n; off += step) {
            uint32_t w = 0u;
            if (!sendVerb12(cad, nid, HDA_VERB_GET_CONNECT_LIST, (uint8_t)off, &w)) break;
            for (uint32_t k = 0u; k < step && got < n; k++) {
                uint32_t entry = isLong ? ((w >> (k * 16u)) & 0xFFFFu) : ((w >> (k * 8u)) & 0xFFu);
                out[got++] = (uint8_t)(entry & 0x7Fu);
            }
        }
        return got;
    }

    bool discoverCodecAndRoutes() {
        uint16_t mask = fStatests ? fStatests : 0x0001u; /* try cad 0 if STATESTS cleared */
        uint8_t foundCad = 0xFFu;
        uint32_t vid = 0u;
        for (uint8_t cad = 0u; cad < 15u; cad++) {
            if (!(mask & (1u << cad))) continue;
            uint32_t v = 0u;
            if (sendVerb12(cad, 0u, HDA_VERB_GET_PARAM, HDA_PARAM_VENDOR_ID, &v) && v != 0u && v != 0xFFFFFFFFu) {
                foundCad = cad;
                vid = v;
                break;
            }
        }
        if (foundCad == 0xFFu) {
            LSAUD_LOG("ERROR: no responding HDA codec (STATESTS=0x%04x)", (unsigned)fStatests);
            return false;
        }
        fCodecAddr     = foundCad;
        fCodecVendorId = vid;
        gLsAudioCodecId = (int)vid;

        uint32_t rootNodes = 0u;
        if (!sendVerb12(foundCad, 0u, HDA_VERB_GET_PARAM, HDA_PARAM_SUB_NODE_CNT, &rootNodes)) return false;
        uint8_t fgStart = (uint8_t)((rootNodes >> 16) & 0xFFu);
        uint8_t fgCount = (uint8_t)(rootNodes & 0xFFu);

        uint8_t afgNid = 0u;
        for (uint8_t i = 0u; i < fgCount; i++) {
            uint8_t nid = (uint8_t)(fgStart + i);
            uint32_t ftype = 0u;
            if (sendVerb12(foundCad, nid, HDA_VERB_GET_PARAM, HDA_PARAM_FN_GROUP_TYPE, &ftype) &&
                (ftype & 0xFFu) == 0x01u) {
                afgNid = nid;
                break;
            }
        }
        if (afgNid == 0u) {
            LSAUD_LOG("ERROR: codec 0x%08x (cad=%u) has no AFG", vid, (unsigned)foundCad);
            return false;
        }

        /* Power up AFG to D0 */
        sendVerb12(foundCad, afgNid, HDA_VERB_SET_POWER_STATE, 0x00u);
        IODelay(500);

        uint32_t afgNodes = 0u;
        if (!sendVerb12(foundCad, afgNid, HDA_VERB_GET_PARAM, HDA_PARAM_SUB_NODE_CNT, &afgNodes)) return false;
        uint8_t wStart = (uint8_t)((afgNodes >> 16) & 0xFFu);
        uint8_t wCount = (uint8_t)(afgNodes & 0xFFu);

        struct CvtInfo { uint8_t nid; uint8_t hasAmp; uint8_t hasPow; bool used; };
        struct PinInfo {
            uint8_t nid; uint8_t hasAmp; uint8_t hasPow; uint8_t isDp;
            uint8_t connLen; uint8_t conns[kMaxConns];
        };
        CvtInfo cvts[8] = {};
        PinInfo pins[8] = {};
        uint32_t nCvts = 0u, nPins = 0u;

        for (uint8_t i = 0u; i < wCount; i++) {
            uint8_t nid = (uint8_t)(wStart + i);
            uint32_t wcap = 0u;
            if (!sendVerb12(foundCad, nid, HDA_VERB_GET_PARAM, HDA_PARAM_WIDGET_CAP, &wcap)) continue;
            uint8_t wtype = (uint8_t)((wcap >> 20) & 0x0Fu);
            if (wtype == HDA_WTYPE_AUDIO_OUT && (wcap & HDA_WCAP_DIGITAL) && nCvts < 8u) {
                cvts[nCvts].nid    = nid;
                cvts[nCvts].hasAmp = (wcap & HDA_WCAP_OUT_AMP) ? 1u : 0u;
                cvts[nCvts].hasPow = (wcap & HDA_WCAP_POWER)   ? 1u : 0u;
                nCvts++;
            } else if (wtype == HDA_WTYPE_PIN && nPins < 8u) {
                uint32_t pcap = 0u;
                if (!sendVerb12(foundCad, nid, HDA_VERB_GET_PARAM, HDA_PARAM_PIN_CAP, &pcap)) continue;
                if ((pcap & HDA_PINCAP_OUT) && (pcap & (HDA_PINCAP_HDMI | HDA_PINCAP_DP))) {
                    pins[nPins].nid    = nid;
                    pins[nPins].hasAmp = (wcap & HDA_WCAP_OUT_AMP) ? 1u : 0u;
                    pins[nPins].hasPow = (wcap & HDA_WCAP_POWER)   ? 1u : 0u;
                    pins[nPins].isDp   = (pcap & HDA_PINCAP_DP)    ? 1u : 0u;
                    if (wcap & HDA_WCAP_CONN_LIST) {
                        pins[nPins].connLen = (uint8_t)readConnList(foundCad, nid, pins[nPins].conns);
                    }
                    nPins++;
                }
            }
        }

        uint32_t maxRoutes = nPins;
        if (nCvts < maxRoutes) maxRoutes = nCvts;
        if (fOss > 0u && fOss < maxRoutes) maxRoutes = fOss;
        if (maxRoutes > kMaxPins) maxRoutes = kMaxPins;

        LSAUD_DBG("codec 0x%08x (cad=%u afg=0x%02x widgets=0x%02x..0x%02x): found %u digital cvt, %u digital pin -> %u routes (dynamic=%d)",
                  vid, (unsigned)foundCad, (unsigned)afgNid, (unsigned)wStart, (unsigned)(wStart + wCount - 1u),
                  nCvts, nPins, maxRoutes, fExposeAllPins ? 0 : 1);

        fRouteCount = 0u;
        for (uint32_t i = 0u; i < maxRoutes; i++) {
            /* Pick an unused converter from this pin's connection list, else fallback to cvts[i] */
            int chosenCvt = -1;
            uint8_t chosenSel = 0u;
            for (uint8_t ci = 0u; ci < pins[i].connLen && chosenCvt < 0; ci++) {
                for (uint32_t k = 0u; k < nCvts; k++) {
                    if (!cvts[k].used && cvts[k].nid == pins[i].conns[ci]) {
                        chosenCvt = (int)k;
                        chosenSel = ci;
                        break;
                    }
                }
            }
            if (chosenCvt < 0) {
                for (uint32_t k = 0u; k < nCvts; k++) {
                    if (!cvts[k].used) { chosenCvt = (int)k; break; }
                }
            }
            if (chosenCvt < 0) break;
            cvts[chosenCvt].used = true;

            LsPinRoute &r = fRoutes[fRouteCount];
            memset(&r, 0, sizeof(r));
            r.pinIdx      = (uint8_t)fRouteCount;
            r.cad         = foundCad;
            r.afgNid      = afgNid;
            r.pinNid      = pins[i].nid;
            r.cvtNid      = cvts[chosenCvt].nid;
            r.connSelIdx  = chosenSel;
            r.connLen     = pins[i].connLen;
            r.pinHasAmp   = pins[i].hasAmp;
            r.cvtHasAmp   = cvts[chosenCvt].hasAmp;
            r.pinHasPower = pins[i].hasPow;
            r.cvtHasPower = cvts[chosenCvt].hasPow;
            r.sdIdx       = (uint8_t)(fIss + fRouteCount);
            r.streamTag   = (uint8_t)(fRouteCount + 1u);
            r.isDp        = pins[i].isDp;
            snprintf(r.label, sizeof(r.label), "Lisuan 7G100 DP %c", 'A' + (int)r.pinIdx);

            LSAUD_DBG("  route[%u]: pin=0x%02x <- cvt=0x%02x (sel=%u/%u) OSD=%u tag=%u",
                      fRouteCount, (unsigned)r.pinNid, (unsigned)r.cvtNid,
                      (unsigned)r.connSelIdx, (unsigned)r.connLen,
                      (unsigned)r.sdIdx, (unsigned)r.streamTag);
            fRouteCount++;
        }
        gLsAudioPins = (int)fRouteCount;
        return (fRouteCount > 0u);
    }

    bool activateEngineAt(uint32_t i) {
        if (i >= fRouteCount || fEngines[i] != nullptr) return false;
        LsAudioEngine *eng = OSTypeAlloc(LsAudioEngine);
        if (!eng || !eng->initWithRoute(this, fRoutes[i])) {
            OSSafeReleaseNULL(eng);
            return false;
        }
        /* IOAudioDevice::activateAudioEngine(eng, true) attaches, starts, adds to audioEngines,
         * calls setIndex() (which invokes getGlobalUniqueID()), and calls registerService(0). */
        IOReturn rc = activateAudioEngine(eng);
        if (rc == kIOReturnSuccess) {
            fEngines[i] = eng;
            eng->retain();
            gLsAudioPublished |= (1 << i);
            LSAUD_DBG("PUBLISH route[%u] pin=0x%02x -> \"%s\" (published=0x%x)",
                      i, (unsigned)fRoutes[i].pinNid, fRoutes[i].label, (unsigned)gLsAudioPublished);
        }
        eng->release();
        return (rc == kIOReturnSuccess);
    }

    void removeEngineAt(uint32_t i) {
        if (i >= kMaxPins || fEngines[i] == nullptr) return;
        LsAudioEngine *eng = fEngines[i];
        fEngines[i] = nullptr;
        gLsAudioPublished &= ~(1 << i);
        __atomic_fetch_and(&fPendingIrqMask, ~(1u << i), __ATOMIC_ACQ_REL);

        LSAUD_DBG("UNPUBLISH route[%u] pin=0x%02x \"%s\" (published=0x%x)",
                  i, (unsigned)fRoutes[i].pinNid, fRoutes[i].label, (unsigned)gLsAudioPublished);

        /* Mirror IOAudioDevice::deactivateAllAudioEngines (0x148cd268-0x148cd283):
         * stopAudioEngine() first, then ASYNC terminate(0) (never kIOServiceSynchronous while on workLoop). */
        eng->stopAudioEngine();
        if (!isInactive()) {
            eng->terminate(0);
        }
        if (audioEngines) {
            unsigned int idx = audioEngines->getNextIndexOfObject(eng, 0u);
            if (idx != (unsigned int)-1) {
                audioEngines->removeObject(idx);
            }
        }
        eng->release();
    }

    /* Poll GET_PIN_SENSE + ELD across all pins and publish ONLY connected DP/HDMI monitors
     * (matching AppleGFXHDA behavior; -lsaudioallpins forces all 4 pins permanently published).
     * Returns true if a monitor name changed and needs a fast 500ms re-publish after async terminate. */
    bool syncHotplugEngines() {
        if (fStopping || mmioBlocked()) return false;

        bool newPresent[kMaxPins] = {};
        uint8_t newIsDp[kMaxPins] = {};
        char newEldName[kMaxPins][24] = {};
        int eldMask = 0;

        for (uint32_t i = 0u; i < fRouteCount; i++) {
            if (mmioBlocked()) return false;
            LsPinRoute &r = fRoutes[i];
            uint32_t sense = 0u;
            if (!sendVerb12(r.cad, r.pinNid, HDA_VERB_GET_PIN_SENSE, 0u, &sense)) {
                if (mmioBlocked()) return false;
                /* 1.0.7 Transient CORB/codec timeout (e.g. immediately after GPU soft-reset):
                 * keep prior monitor presence untouched so DP/HDMI audio devices are never
                 * spuriously unpublished; escalate to recoverControllerRuntime() after 3 misses. */
                if (lsaudio_hotplug_on_verb_timeout(&fHotplugVerbFails, 3u)) {
                    LSAUD_LOG("hotplug GET_PIN_SENSE timed out 3x on pin[%u] -> recovering HDA controller",
                              (unsigned)i);
                    recoverControllerRuntime();
                } else {
                    LSAUD_DBG("hotplug GET_PIN_SENSE timeout on pin[%u] (miss=%u) -> preserving published state",
                              (unsigned)i, (unsigned)fHotplugVerbFails);
                }
                return true; /* fast 500ms retry */
            }
            const bool pd   = ((sense & (1u << 31)) != 0u);
            const bool eldv = ((sense & (1u << 30)) != 0u);
            if (!pd || !eldv) continue;

            newPresent[i] = true;
            newIsDp[i]    = r.isDp;
            eldMask |= (1 << i);

            LsEldInfo eld {};
            if (readPinEld(r.cad, r.pinNid, &eld) && eld.valid) {
                newIsDp[i] = (eld.conn_type == 1u) ? 1u : 0u;
                strlcpy(newEldName[i], eld.monitor_name, sizeof(newEldName[i]));
            } else if (mmioBlocked()) {
                return false;
            } else if (r.eldPresent && r.eldName[0]) {
                strlcpy(newEldName[i], r.eldName, sizeof(newEldName[i]));
            }
        }
        if (mmioBlocked()) return false;
        fHotplugVerbFails = 0u;
        gLsAudioEldMask = eldMask;

        /* Update route metadata first so duplicate-name disambiguation sees all connected monitors */
        for (uint32_t i = 0u; i < fRouteCount; i++) {
            fRoutes[i].eldPresent = newPresent[i] ? 1u : 0u;
            if (newPresent[i]) {
                fRoutes[i].isDp = newIsDp[i];
                strlcpy(fRoutes[i].eldName, newEldName[i], sizeof(fRoutes[i].eldName));
            } else {
                fRoutes[i].eldName[0] = '\0';
            }
        }

        bool needFastRepublish = false;
        for (uint32_t i = 0u; i < fRouteCount; i++) {
            char prevLabel[48];
            strlcpy(prevLabel, fRoutes[i].label, sizeof(prevLabel));
            formatRouteLabel(i);

            const bool wantPublished = fExposeAllPins || newPresent[i];
            if (wantPublished) {
                if (fEngines[i] == nullptr) {
                    activateEngineAt(i);
                } else if (strcmp(prevLabel, fRoutes[i].label) != 0) {
                    /* Monitor swapped or ELD monitor name arrived after initial publish:
                     * unpublish asynchronously now and re-publish on next 500ms tick once terminate completes. */
                    if (!fEngines[i]->fRunning) {
                        removeEngineAt(i);
                        needFastRepublish = true;
                    } else {
                        fEngines[i]->fRoute.isDp       = fRoutes[i].isDp;
                        fEngines[i]->fRoute.eldPresent = fRoutes[i].eldPresent;
                        fEngines[i]->updateLabelFromEld(fRoutes[i].label);
                    }
                } else {
                    fEngines[i]->fRoute.isDp       = fRoutes[i].isDp;
                    fEngines[i]->fRoute.eldPresent = fRoutes[i].eldPresent;
                }
            } else if (fEngines[i] != nullptr) {
                removeEngineAt(i);
            }
        }
        return needFastRepublish;
    }

    static bool interruptFilter(OSObject *owner, IOFilterInterruptEventSource *src) {
        (void)src;
        LsAudioDevice *me = (LsAudioDevice *)owner;
        if (!me || me->fNeedsWakeReinit) return false;
        MmioGuard mg(me);
        if (!mg) return false;

        /* 1.0.5/1.0.6 Edge-triggered MSI drain loop (HDA Spec §4.5.2): loop up to 4 passes until INTSTS.GIS
         * reads 0 (which also flushes posted MMIO W1C writes) so a concurrent status bit can never
         * leave GIS latched at 1 and silence future PCIe MSI rising edges. Bail on 0xFFFFFFFF or fInReset. */
        bool wakeWorkLoop = false;
        for (int pass = 0; pass < 4; pass++) {
            if (me->mmioBlocked()) break;
            uint32_t intsts = me->mmioR32(HDA_REG_INTSTS);
            if (intsts == 0xFFFFFFFFu) {
                OSAddAtomic64(1, &gLsAudioMmioAborts);
                break;
            }
            if ((intsts & HDA_INTSTS_GIS) == 0u) break;

            bool clearedAny = false;
            if (intsts & HDA_INTSTS_CIS) {
                uint8_t rsts = me->mmioR8(HDA_REG_RIRBSTS);
                if (rsts != 0xFFu && (rsts & (HDA_RIRBSTS_INTFL | HDA_RIRBSTS_OIS))) {
                    me->mmioW8(HDA_REG_RIRBSTS, rsts & (HDA_RIRBSTS_INTFL | HDA_RIRBSTS_OIS));
                    clearedAny = true;
                }
                uint16_t ssts = me->mmioR16(HDA_REG_STATESTS);
                if (ssts != 0xFFFFu && ssts) {
                    me->mmioW16(HDA_REG_STATESTS, ssts);
                    clearedAny = true;
                }
            }

            for (uint32_t i = 0u; i < me->fRouteCount; i++) {
                const uint8_t sdIdx = me->fRoutes[i].sdIdx;
                if ((intsts & (1u << sdIdx)) == 0u) continue;
                const uint32_t base = HDA_SD_BASE(sdIdx);
                uint8_t sdsts = me->mmioR8(base + HDA_SD_STS);
                if (sdsts == 0xFFu) {
                    OSAddAtomic64(1, &gLsAudioMmioAborts);
                    break;
                }
                if (sdsts & HDA_SD_STS_W1C_MASK) {
                    me->mmioW8(base + HDA_SD_STS, sdsts & HDA_SD_STS_W1C_MASK);
                    clearedAny = true;
                    if (sdsts & HDA_SD_STS_BCIS) {
                        AbsoluteTime now;
                        clock_get_uptime(&now);
                        me->fPendingIrqTs[i] = now;
                        __atomic_fetch_or(&me->fPendingIrqMask, (1u << i), __ATOMIC_RELEASE);
                        OSAddAtomic64(1, &gLsAudioIrqCnt);
                        wakeWorkLoop = true;
                    }
                }
            }
            if (!clearedAny) break;
        }
        return wakeWorkLoop;
    }

    static void interruptAction(OSObject *owner, IOInterruptEventSource *src, int count) {
        (void)src; (void)count;
        LsAudioDevice *me = OSDynamicCast(LsAudioDevice, owner);
        if (!me || me->fStopping) return;

        uint32_t mask = __atomic_exchange_n(&me->fPendingIrqMask, 0u, __ATOMIC_ACQ_REL);
        for (uint32_t i = 0u; i < me->fRouteCount; i++) {
            if ((mask & (1u << i)) && me->fEngines[i]) {
                me->fEngines[i]->onHardwareWrapIrq(me->fPendingIrqTs[i]);
            }
        }
    }

    /* 1.0.3 Deferred S3 wake recovery running asynchronously on LsAudio's own IOWorkLoop (never on the
     * shared PM thread where HDAU@0,1 wakes before GFX0@0,0 restores ReBAR 0x940->0x840 and un-swallows
     * HDAU BAR0 0x84A00000). Waits for LsDRM barrier, restores PCI D0/BAR0, resets HDA + CORB/RIRB,
     * powers up codec AFG to D0, and re-enables PCIe MSI via fIntSrc->enable(). */
    bool performDeferredWakeReinit() {
        if (fStopping || fInS3) return false;

        /* 1. Synchronize with LsDRM S3 resume barrier (safe off PM thread) */
        bool drmReady = true;
        uint32_t wakeGen = 0u;
        fLastWakeDrmRc = kIOReturnSuccess;
        OSDictionary *match = IOService::serviceMatching("LsDRMDevice");
        if (match) {
            IOService *drm = IOService::copyMatchingService(match);
            match->release();
            if (drm) {
                IOReturn wr = drm->callPlatformFunction(LS_DRM_S3_WAIT_READY_FN, false,
                                                        (void *)(uintptr_t)2000u,
                                                        &wakeGen, nullptr, nullptr);
                fLastWakeDrmRc = wr;
                /* Accept kIOReturnUnsupported fallback for older LsDRM builds without S3 barrier */
                drmReady = (wr == kIOReturnSuccess || wr == kIOReturnUnsupported);
                drm->release();
            }
        }
        if (!drmReady) {
            fWakeRetryTicks++;
            return false;
        }

        /* 2. Verify HDAU@0,1 PCI VID, ensure D0 + saved BAR0 + Mem/BusMaster */
        fLastWakeVid = fPci ? fPci->configRead16(kIOPCIConfigVendorID) : 0u;
        if (!fPci || fLastWakeVid != LSAUDIO_PCI_VENDOR_ID) {
            fWakeRetryTicks++;
            return false;
        }
        if (fS3PmOff != 0u) {
            uint16_t pmcsr = fPci->configRead16(fS3PmOff + 4u);
            if ((pmcsr & 0x3u) != 0u) {
                fPci->configWrite16(fS3PmOff + 4u, (uint16_t)(pmcsr & ~0x3u));
                IOSleep(10);
            }
        }
        if (fS3PciSaved) {
            uint32_t curLo = fPci->configRead32(0x10u);
            uint32_t curHi = fPci->configRead32(0x14u);
            if (curLo != fS3Bar0Lo || curHi != fS3Bar0Hi) {
                uint16_t cmd = fPci->configRead16(kIOPCIConfigCommand);
                fPci->configWrite16(kIOPCIConfigCommand, (uint16_t)(cmd & ~0x2u));
                fPci->configWrite32(0x10u, fS3Bar0Lo);
                fPci->configWrite32(0x14u, fS3Bar0Hi);
            }
        }
        fPci->setMemoryEnable(true);
        fPci->setBusMasterEnable(true);

        /* 3. Verify HDA MMIO is live (not 0xFFFF swallowed/offline) & reset controller + CORB/RIRB */
        fLastWakeGcap = fMmio ? mmioR16(HDA_REG_GCAP) : 0xFFFFu;
        if (!fMmio || fLastWakeGcap == 0xFFFFu || !resetController() || fGcap == 0xFFFFu) {
            fWakeRetryTicks++;
            return false;
        }

        /* 4. Power up codec AFG to D0 (mirrors discoverCodecAndRoutes line 658) */
        if (fRouteCount > 0u && fCodecAddr != 0xFFu) {
            sendVerb12(fCodecAddr, fRoutes[0].afgNid, HDA_VERB_SET_POWER_STATE, 0x00u);
            IODelay(500);
        }

        __atomic_store_n(&fPendingIrqMask, 0u, __ATOMIC_RELEASE);
        fNeedsWakeReinit  = false;
        fBootPollTicks    = 0u;
        fHotplugVerbFails = 0u;

        /* 5. Re-enable OS MSI interrupt source so IOPCIFamily reprograms HDAU PCIe MSI cap */
        if (fIntSrc && fIntDisabledForS3) {
            fIntSrc->enable();
            fIntDisabledForS3 = false;
        }

        LSAUD_LOG("S3 wake HW restore OK (drmGen=%u gcap=0x%04x statests=0x%04x corb=%d retries=%u)",
                  wakeGen, (unsigned)fGcap, (unsigned)fStatests, fUseCorbRirb ? 1 : 0, fWakeRetryTicks);
        return true;
    }

    /* 1.0.5/1.0.6 Runtime controller recovery (invoked on IOWorkLoop by LsAudioEngine watchdog or
     * post-GPU-soft-reset worker when HDA DMA LPIB freezes after a GPU soft-reset). */
    bool recoverControllerRuntime() {
        if (mmioBlocked() || fNeedsWakeReinit || !fPci) return false;
        fPci->setMemoryEnable(true);
        fPci->setBusMasterEnable(true);
        if (fIntSrc) fIntSrc->disable();
        bool ok = false;
        {
            MmioGuard mg(this);
            if (mg) {
                ok = resetController();
            }
        }
        if (ok && !mmioBlocked() && fRouteCount > 0u && fCodecAddr != 0xFFu) {
            sendVerb12(fCodecAddr, fRoutes[0].afgNid, HDA_VERB_SET_POWER_STATE, 0x00u);
            IODelay(500);
        }
        __atomic_store_n(&fPendingIrqMask, 0u, __ATOMIC_RELEASE);
        if (fIntSrc && !fStopping && !fInS3 && !fFaultOffline) fIntSrc->enable();
        if (!ok) {
            LSAUD_LOG("WARNING: runtime HDA controller recovery failed (gcap=0x%04x)", (unsigned)fGcap);
            return false;
        }
        for (uint32_t i = 0u; i < fRouteCount; i++) {
            if (mmioBlocked()) break;
            if (fEngines[i] && fEngines[i]->fRunning) {
                fEngines[i]->programAndStartHw(false);
                fEngines[i]->takeTimeStamp(false);
            }
        }
        LSAUD_LOG("runtime HDA controller recovery OK (gcap=0x%04x statests=0x%04x corb=%d)",
                  (unsigned)fGcap, (unsigned)fStatests, fUseCorbRirb ? 1 : 0);
        return true;
    }

    /* 1.0.6 Bind to LsDRMDevice to receive GPU soft-reset quiesce & fault-offline notifications. */
    void tryBindDrmAudioSink() {
        if (fStopping || fDrmService || !fDrmBindLock) return;
        OSDictionary *match = IOService::serviceMatching("LsDRMDevice");
        if (!match) return;
        IOService *drm = IOService::copyMatchingService(match);
        match->release();
        if (!drm) return;
        IOReturn r = drm->callPlatformFunction(LS_DRM_REG_AUDIO_SINK_FN, false, (void *)this, nullptr, nullptr, nullptr);
        if (r == kIOReturnSuccess) {
            IOLockLock(fDrmBindLock);
            if (!fStopping && !fDrmService) {
                fDrmService      = drm;
                gLsAudioDrmBound = 1;
                drm              = nullptr;
            }
            IOLockUnlock(fDrmBindLock);
            if (!drm) {
                LSAUD_DBG("bound GPU soft-reset quiesce sink to LsDRMDevice");
                return;
            }
            /* Lost race with stop() or concurrent bind: unregister before releasing */
            drm->callPlatformFunction(LS_DRM_REG_AUDIO_SINK_FN, false, nullptr, nullptr, nullptr, nullptr);
        }
        drm->release();
    }

    void unbindDrmAudioSink() {
        IOService *drm = nullptr;
        if (fDrmBindLock) {
            IOLockLock(fDrmBindLock);
            drm         = fDrmService;
            fDrmService = nullptr;
            IOLockUnlock(fDrmBindLock);
        } else {
            drm         = fDrmService;
            fDrmService = nullptr;
        }
        gLsAudioDrmBound = 0;
        if (!drm) return;
        drm->callPlatformFunction(LS_DRM_REG_AUDIO_SINK_FN, false, nullptr, nullptr, nullptr, nullptr);
        drm->release();
    }

    static IOReturn resetRecoverWorkLoopAction(OSObject *owner, void *, void *, void *, void *) {
        LsAudioDevice *me = OSDynamicCast(LsAudioDevice, owner);
        if (!me || me->mmioBlocked() || me->fNeedsWakeReinit) return kIOReturnSuccess;
        if (!OSCompareAndSwap(1, 0, &me->fResetRestartPending)) return kIOReturnSuccess;

        /* Re-arm active HDA streams immediately after GPU soft-reset so playback resumes in <5ms
         * instead of waiting ~600ms for the L2A watchdog to detect frozen LPIB. */
        bool anyRunning = false;
        for (uint32_t i = 0u; i < me->fRouteCount; i++) {
            if (me->fEngines[i] && me->fEngines[i]->fRunning) {
                anyRunning = true;
                me->fEngines[i]->programAndStartHw(false);
                me->fEngines[i]->takeTimeStamp(false);
                me->fEngines[i]->fWdStallTicks = 0u;
                me->fEngines[i]->fWdLastIrqCnt = (uint64_t)gLsAudioIrqCnt;
            }
        }
        if (anyRunning) {
            OSAddAtomic64(1, &gLsAudioRecoveries);
            LSAUD_DBG("post-GPU-reset fast audio stream restart complete");
        }
        return kIOReturnSuccess;
    }

    static void resetRecoverFire(thread_call_param_t p0, thread_call_param_t) {
        LsAudioDevice *me = (LsAudioDevice *)p0;
        if (!me || me->fStopping || me->fInS3 || me->fInReset || me->fFaultOffline) return;
        if (IOWorkLoop *wl = me->getWorkLoop()) {
            wl->runAction(&LsAudioDevice::resetRecoverWorkLoopAction, me);
        }
    }

    void handleResetQuiesce(bool enter) {
        if (enter) {
            OSAddAtomic64(1, &gLsAudioResetQuiesces);
            fInReset = true;
            __sync_synchronize();
            /* Drain every in-flight 01:00.1 HDA MMIO read (backupTimer, getCurrentSampleFrame,
             * interruptFilter, sendVerb, eldRefresh) before LsDRM pulses ls_gf_reset_hw(). */
            for (int w = 0; w < 2000 && OSAddAtomic(0, &fActiveMmioOps) > 0; w++) {
                IODelay(50);
            }
        } else {
            fInReset = false;
            __sync_synchronize();
            if (fStopping || fInS3 || fFaultOffline || fNeedsWakeReinit) return;
            bool anyRunning = false;
            for (uint32_t i = 0u; i < fRouteCount; i++) {
                if (fEngines[i] && fEngines[i]->fRunning) {
                    anyRunning = true;
                    break;
                }
            }
            if (anyRunning && fResetRecoverCall) {
                OSCompareAndSwap(0, 1, &fResetRestartPending);
                thread_call_enter(fResetRecoverCall);
            }
        }
    }

    void handleFaultOffline() {
        LSAUD_LOG("received LsAudioFaultOffline from LsDRM -> halting all HDA MMIO");
        fFaultOffline = true;
        __sync_synchronize();
        for (int w = 0; w < 2000 && OSAddAtomic(0, &fActiveMmioOps) > 0; w++) {
            IODelay(50);
        }
    }

    /* Periodic hotplug poller: 1 Hz during first 20s after boot/wake (catches LsGopFB ELD writes),
     * then 2s steady-state to publish newly plugged monitors and unpublish unplugged ones. */
    static void eldRefreshFired(OSObject *owner, IOTimerEventSource *sender) {
        LsAudioDevice *me = OSDynamicCast(LsAudioDevice, owner);
        if (!me || me->fStopping || me->fInS3 || me->fFaultOffline) return;

        if (!me->fDrmService) {
            me->tryBindDrmAudioSink();
        }
        if (me->fInReset) {
            if (!me->fStopping && !me->fInS3 && !me->fFaultOffline && sender) {
                sender->setTimeoutMS(200u);
            }
            return;
        }

        if (me->fNeedsWakeReinit) {
            if (!me->performDeferredWakeReinit()) {
                if (!me->fStopping && !me->fInS3 && sender) {
                    if (me->fWakeRetryTicks < 20u) {
                        sender->setTimeoutMS(500u);
                    } else {
                        LSAUD_LOG("WARNING: S3 wake HW restore timed out after %u retries (drmRc=0x%x vid=0x%04x gcap=0x%04x)",
                                  me->fWakeRetryTicks, (unsigned)me->fLastWakeDrmRc,
                                  (unsigned)me->fLastWakeVid, (unsigned)me->fLastWakeGcap);
                        me->fNeedsWakeReinit = false;
                    }
                }
                return;
            }
        }

        const bool fast = me->syncHotplugEngines();

        if (!me->fStopping && !me->fInS3 && sender) {
            me->fBootPollTicks++;
            const uint32_t nextMs = fast ? 500u : ((me->fBootPollTicks < 30u) ? 1000u : 2000u);
            sender->setTimeoutMS(nextMs);
        }
    }

    void setupInterrupt() {
        IOWorkLoop *wl = getWorkLoop();
        if (!wl || !fPci) return;

        int msiIdx = -1;
        for (int idx = 0; idx < 16; idx++) {
            int intType = 0;
            if (fPci->getInterruptType(idx, &intType) != kIOReturnSuccess) break;
            if (intType & kIOInterruptTypePCIMessaged) {
                msiIdx = idx;
                break;
            }
        }

        int chosenIdx = (msiIdx >= 0) ? msiIdx : 0;
        fIntSrc = IOFilterInterruptEventSource::filterInterruptEventSource(
            this,
            &LsAudioDevice::interruptAction,
            &LsAudioDevice::interruptFilter,
            fPci, chosenIdx);
        if (fIntSrc && wl->addEventSource(fIntSrc) == kIOReturnSuccess) {
            fIntSrc->enable();
            gLsAudioMsi = (msiIdx >= 0) ? 1 : 0;
            LSAUD_DBG("interrupt registered (idx=%d mode=%s)", chosenIdx, (msiIdx >= 0) ? "MSI" : "INTx");
        } else {
            OSSafeReleaseNULL(fIntSrc);
            gLsAudioMsi = -1;
            LSAUD_LOG("WARNING: interrupt registration failed (idx=%d) - using timer fallback", chosenIdx);
        }
    }

    void registerSysctls() {
        if (fSysctlInstalled) return;
        sysctl_register_oid(&sysctl__debug_lsaudio_gcap);
        sysctl_register_oid(&sysctl__debug_lsaudio_statests);
        sysctl_register_oid(&sysctl__debug_lsaudio_codec_id);
        sysctl_register_oid(&sysctl__debug_lsaudio_pins);
        sysctl_register_oid(&sysctl__debug_lsaudio_eld_mask);
        sysctl_register_oid(&sysctl__debug_lsaudio_published);
        sysctl_register_oid(&sysctl__debug_lsaudio_active);
        sysctl_register_oid(&sysctl__debug_lsaudio_msi);
        sysctl_register_oid(&sysctl__debug_lsaudio_lpib);
        sysctl_register_oid(&sysctl__debug_lsaudio_irq_cnt);
        sysctl_register_oid(&sysctl__debug_lsaudio_timer_cnt);
        sysctl_register_oid(&sysctl__debug_lsaudio_starts);
        sysctl_register_oid(&sysctl__debug_lsaudio_recoveries);
        sysctl_register_oid(&sysctl__debug_lsaudio_drm_bound);
        sysctl_register_oid(&sysctl__debug_lsaudio_reset_quiesces);
        sysctl_register_oid(&sysctl__debug_lsaudio_mmio_aborts);
        sysctl_register_oid(&sysctl__debug_lsaudio_verbose);
        fSysctlInstalled = true;
    }

    void unregisterSysctls() {
        if (!fSysctlInstalled) return;
        sysctl_unregister_oid(&sysctl__debug_lsaudio_gcap);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_statests);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_codec_id);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_pins);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_eld_mask);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_published);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_active);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_msi);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_lpib);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_irq_cnt);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_timer_cnt);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_starts);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_recoveries);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_drm_bound);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_reset_quiesces);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_mmio_aborts);
        sysctl_unregister_oid(&sysctl__debug_lsaudio_verbose);
        fSysctlInstalled = false;
    }

public:
    IOService *probe(IOService *provider, SInt32 *score) override {
        if (version_major != 24 && version_major != 25) return nullptr;
        if (PE_parse_boot_argn("-lsaudiooff", nullptr, 0)) return nullptr;
        int on = 1;
        if (PE_parse_boot_argn("lsaudio", &on, sizeof(on)) && !on) return nullptr;

        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
        if (!pci) return nullptr;
        uint16_t vid = pci->configRead16(kIOPCIConfigVendorID);
        uint16_t did = pci->configRead16(kIOPCIConfigDeviceID);
        if (vid != LSAUDIO_PCI_VENDOR_ID || did != LSAUDIO_PCI_DEVICE_ID) return nullptr;
        return IOAudioDevice::probe(provider, score);
    }

    bool initHardware(IOService *provider) override {
        if (PE_parse_boot_argn("-lsverbose", nullptr, 0)) gLsAudioVerbose = 1;
        fExposeAllPins = PE_parse_boot_argn("-lsaudioallpins", nullptr, 0);
        if (!IOAudioDevice::initHardware(provider)) return false;

        fPci = OSDynamicCast(IOPCIDevice, provider);
        if (!fPci) return false;

        fVerbLock    = IOLockAlloc();
        fDrmBindLock = IOLockAlloc();
        fResetRecoverCall = thread_call_allocate(resetRecoverFire, this);
        if (!fVerbLock || !fDrmBindLock) return false;

        fPci->setMemoryEnable(true);
        fPci->setBusMasterEnable(true);

        IODeviceMemory *bar0 = fPci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
        if (!bar0) {
            LSAUD_LOG("ERROR: BAR0 missing on 4c54:5010");
            return false;
        }
        fMmioMap = bar0->map(kIOMapInhibitCache);
        if (!fMmioMap) {
            LSAUD_LOG("ERROR: BAR0 map failed");
            return false;
        }
        fMmio    = (volatile uint8_t *)fMmioMap->getVirtualAddress();
        fMmioLen = (uint32_t)bar0->getLength();

        /* Allocate 4 KiB physically contiguous < 4 GiB page for CORB + RIRB */
        fRingDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous,
            4096u,
            0xFFFFF000ULL);
        if (!fRingDesc || fRingDesc->prepare() != kIOReturnSuccess) {
            LSAUD_LOG("ERROR: CORB/RIRB DMA page alloc failed");
            return false;
        }
        fRingVirt = fRingDesc->getBytesNoCopy();
        fRingPhys = (uint64_t)fRingDesc->getPhysicalAddress();

        setDeviceName("Lisuan 7G100 DisplayPort Audio");
        setDeviceShortName("Lisuan DP Audio");
        setManufacturerName("Lisuan Tech");
        setDeviceModelName("7G100 HDA");
        setDeviceTransportType(kIOAudioDeviceTransportTypeDisplayPort);
        setDeviceCanBeDefault(kIOAudioDeviceCanBeDefaultOutput | kIOAudioDeviceCanBeSystemOutput);

        if (!resetController()) return false;
        if (!discoverCodecAndRoutes()) return false;

        setupInterrupt();

        /* Publish only currently connected DP/HDMI monitors (or all 4 if -lsaudioallpins) */
        syncHotplugEngines();

        /* Arm continuous hotplug poller (1s for first 10s to catch LsGopFB boot ELD writes, then 2s) */
        fBootPollTicks = 0u;
        if (IOWorkLoop *wl = getWorkLoop()) {
            fEldTimer = IOTimerEventSource::timerEventSource(this, &LsAudioDevice::eldRefreshFired);
            if (fEldTimer && wl->addEventSource(fEldTimer) == kIOReturnSuccess) {
                fEldTimer->setTimeoutMS(1000u);
            } else {
                OSSafeReleaseNULL(fEldTimer);
            }
        }

        registerSysctls();
        tryBindDrmAudioSink();
        LSAUD_DBG("v1.0.7 ready: %u hardware DP pin(s), published=0x%x eld=0x%x (codec=0x%08x msi=%d allpins=%d drm_bound=%d)",
                  fRouteCount, (unsigned)gLsAudioPublished, (unsigned)gLsAudioEldMask,
                  fCodecVendorId, gLsAudioMsi, fExposeAllPins ? 1 : 0, gLsAudioDrmBound);
        return true;
    }

    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override {
        if (fn && fn->isEqualTo(LS_AUDIO_RESET_QUIESCE_FN)) {
            handleResetQuiesce(p1 != nullptr);
            return kIOReturnSuccess;
        }
        if (fn && fn->isEqualTo(LS_AUDIO_FAULT_OFFLINE_FN)) {
            handleFaultOffline();
            return kIOReturnSuccess;
        }
        return IOAudioDevice::callPlatformFunction(fn, wait, p1, p2, p3, p4);
    }

    IOReturn performPowerStateChange(IOAudioDevicePowerState oldPowerState,
                                     IOAudioDevicePowerState newPowerState,
                                     UInt32 *microsecondsUntilComplete) override {
        (void)microsecondsUntilComplete;
        if (newPowerState == kIOAudioDeviceSleep && oldPowerState != kIOAudioDeviceSleep) {
            fInS3            = true;
            fNeedsWakeReinit = true;
            fWakeRetryTicks  = 0u;
            if (fEldTimer) fEldTimer->cancelTimeout();
            if (fIntSrc && !fIntDisabledForS3) {
                fIntSrc->disable();
                fIntDisabledForS3 = true;
            }
            if (fPci) {
                IOByteCount pmOff = 0;
                fS3PmOff    = (fPci->extendedFindPCICapability(kIOPCIPowerManagementCapability, &pmOff) != 0)
                            ? (uint32_t)pmOff : 0u;
                fS3Bar0Lo   = fPci->configRead32(0x10u);
                fS3Bar0Hi   = fPci->configRead32(0x14u);
                fS3PciSaved = true;
            }
            if (fMmio) {
                mmioW32(HDA_REG_INTCTL, 0u);
                mmioW8(HDA_REG_CORBCTL, 0u);
                mmioW8(HDA_REG_RIRBCTL, 0u);
            }
            LSAUD_LOG("S3 suspend: HDA quiesced (old=%u bar0=%08x/%08x)",
                      (unsigned)oldPowerState, fS3Bar0Hi, fS3Bar0Lo);
        } else if (oldPowerState == kIOAudioDeviceSleep && newPowerState != kIOAudioDeviceSleep) {
            /* 1.0.3: Handle BOTH Sleep(0)->Idle(1) AND Sleep(0)->Active(2), and defer all MMIO/reset
             * off the shared PM thread onto our own IOWorkLoop timer so LsDRM restores GFX0 ReBAR
             * (0x940->0x840) and un-swallows HDAU BAR0 (0x84A00000) first with zero deadlock. */
            fInS3            = false;
            fNeedsWakeReinit = true;
            fBootPollTicks   = 0u;
            fWakeRetryTicks  = 0u;
            if (fEldTimer) fEldTimer->setTimeoutMS(500u);
            LSAUD_LOG("S3 wake (%u->%u): scheduled deferred HDA restore on workloop",
                      (unsigned)oldPowerState, (unsigned)newPowerState);
        }
        return kIOReturnSuccess;
    }

    void stop(IOService *provider) override {
        fStopping = true;
        __sync_synchronize();
        unbindDrmAudioSink();
        if (fResetRecoverCall) {
            thread_call_cancel(fResetRecoverCall);
            while (!thread_call_free(fResetRecoverCall)) { thread_call_cancel(fResetRecoverCall); IOSleep(5); }
            fResetRecoverCall = nullptr;
        }
        unregisterSysctls();

        IOWorkLoop *wl = getWorkLoop();
        if (fEldTimer) {
            fEldTimer->cancelTimeout();
            if (wl) wl->removeEventSource(fEldTimer);
            OSSafeReleaseNULL(fEldTimer);
        }
        if (fIntSrc) {
            fIntSrc->disable();
            if (wl) wl->removeEventSource(fIntSrc);
            OSSafeReleaseNULL(fIntSrc);
        }
        if (fMmio && !fInReset && !fFaultOffline) {
            mmioW32(HDA_REG_INTCTL, 0u);
            mmioW8(HDA_REG_CORBCTL, 0u);
            mmioW8(HDA_REG_RIRBCTL, 0u);
        }
        for (uint32_t i = 0u; i < kMaxPins; i++) {
            OSSafeReleaseNULL(fEngines[i]);
        }
        IOAudioDevice::stop(provider);
    }

    void free() override {
        if (fResetRecoverCall) {
            thread_call_cancel(fResetRecoverCall);
            while (!thread_call_free(fResetRecoverCall)) { thread_call_cancel(fResetRecoverCall); IOSleep(5); }
            fResetRecoverCall = nullptr;
        }
        if (fRingDesc) {
            fRingDesc->complete();
            OSSafeReleaseNULL(fRingDesc);
        }
        fRingVirt = nullptr;
        fRingPhys = 0;
        fCorb     = nullptr;
        fRirb     = nullptr;
        fMmio     = nullptr;
        OSSafeReleaseNULL(fMmioMap);
        if (fDrmBindLock) {
            IOLockFree(fDrmBindLock);
            fDrmBindLock = nullptr;
        }
        if (fVerbLock) {
            IOLockFree(fVerbLock);
            fVerbLock = nullptr;
        }
        IOAudioDevice::free();
    }
};

OSDefineMetaClassAndStructors(LsAudioDevice, IOAudioDevice)

/* ============================================================================
 * LsAudioEngine Method Implementations
 * ============================================================================ */

bool LsAudioEngine::initHardware(IOService *provider) {
    if (!IOAudioEngine::initHardware(provider)) return false;
    if (!fDev) return false;

    fPcmDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        kMaxPcmBytes,
        0xFFFFF000ULL);
    if (!fPcmDesc || fPcmDesc->prepare() != kIOReturnSuccess) {
        LSAUD_LOG("route[%u]: PCM DMA buffer alloc failed", (unsigned)fRoute.pinIdx);
        return false;
    }
    fPcmVirt = fPcmDesc->getBytesNoCopy();
    fPcmPhys = (uint64_t)fPcmDesc->getPhysicalAddress();
    bzero(fPcmVirt, kMaxPcmBytes);

    fBdlDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        4096u,
        0xFFFFF000ULL);
    if (!fBdlDesc || fBdlDesc->prepare() != kIOReturnSuccess) {
        LSAUD_LOG("route[%u]: BDL DMA page alloc failed", (unsigned)fRoute.pinIdx);
        return false;
    }
    fBdlVirt = (LsHdaBdlEntry *)fBdlDesc->getBytesNoCopy();
    fBdlPhys = (uint64_t)fBdlDesc->getPhysicalAddress();
    bzero(fBdlVirt, 4096u);

    fSampleRate = 48000u;
    fBitDepth   = 24u;
    fBitWidth   = 32u;
    fFrameBytes = 8u;
    rebuildBdl();

    IOAudioSampleRate initRate = { 48000, 0 };
    setDescription(fRoute.label);
    setNumSampleFramesPerBuffer(kNumFrames);
    setSampleRate(&initRate);
    setSampleOffset(256u);
    setOutputSampleLatency(256u);

    fStream = OSTypeAlloc(IOAudioStream);
    if (!fStream || !fStream->initWithAudioEngine(this, kIOAudioStreamDirectionOutput, 1u, fRoute.label)) {
        OSSafeReleaseNULL(fStream);
        return false;
    }
    fStream->setTerminalType(EXTERNAL_DIGITAL_AUDIO_INTERFACE);
    fStream->setSampleBuffer(fPcmVirt, kNumFrames * fFrameBytes);

    /* 24-bit PCM in 32-bit MSB-aligned container (Intel HDA Spec §3.7.1) */
    IOAudioStreamFormat fmt24 {};
    fmt24.fNumChannels           = 2u;
    fmt24.fSampleFormat          = kIOAudioStreamSampleFormatLinearPCM;
    fmt24.fNumericRepresentation = kIOAudioStreamNumericRepresentationSignedInt;
    fmt24.fBitDepth              = 24u;
    fmt24.fBitWidth              = 32u;
    fmt24.fAlignment             = kIOAudioStreamAlignmentHighByte;
    fmt24.fByteOrder             = kIOAudioStreamByteOrderLittleEndian;
    fmt24.fIsMixable             = true;
    fmt24.fDriverTag             = 24u;

    /* 16-bit PCM in 16-bit container */
    IOAudioStreamFormat fmt16 {};
    fmt16.fNumChannels           = 2u;
    fmt16.fSampleFormat          = kIOAudioStreamSampleFormatLinearPCM;
    fmt16.fNumericRepresentation = kIOAudioStreamNumericRepresentationSignedInt;
    fmt16.fBitDepth              = 16u;
    fmt16.fBitWidth              = 16u;
    fmt16.fAlignment             = kIOAudioStreamAlignmentLowByte;
    fmt16.fByteOrder             = kIOAudioStreamByteOrderLittleEndian;
    fmt16.fIsMixable             = true;
    fmt16.fDriverTag             = 16u;

    static const UInt32 kRates[] = { 44100u, 48000u, 96000u, 192000u };
    for (UInt32 rateVal : kRates) {
        IOAudioSampleRate sr = { rateVal, 0 };
        fStream->addAvailableFormat(&fmt24, nullptr, &sr, &sr);
        fStream->addAvailableFormat(&fmt16, nullptr, &sr, &sr);
    }
    fStream->setFormat(&fmt24, false);

    if (addAudioStream(fStream) != kIOReturnSuccess) {
        OSSafeReleaseNULL(fStream);
        return false;
    }

    /* Native macOS Sound Settings Volume Slider (-60..0 dB) & Mute Control */
    IOAudioLevelControl *vol = IOAudioLevelControl::createVolumeControl(
        LSAUDIO_LEVEL_MAX, LSAUDIO_LEVEL_MIN, LSAUDIO_LEVEL_MAX,
        (IOFixed)(-60 * 65536), (IOFixed)0,
        kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll,
        0u, kIOAudioControlUsageOutput);
    if (vol) {
        vol->setValueChangeHandler(&LsAudioEngine::volumeChangeHandler, this);
        addDefaultAudioControl(vol);
        vol->release();
    }

    IOAudioToggleControl *mute = IOAudioToggleControl::createMuteControl(
        false,
        kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll,
        0u, kIOAudioControlUsageOutput);
    if (mute) {
        mute->setValueChangeHandler(&LsAudioEngine::muteChangeHandler, this);
        addDefaultAudioControl(mute);
        mute->release();
    }

    if (IOWorkLoop *wl = getWorkLoop()) {
        fBackupTimer = IOTimerEventSource::timerEventSource(this, &LsAudioEngine::backupTimerFired);
        if (fBackupTimer && wl->addEventSource(fBackupTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fBackupTimer);
        }
    }

    return true;
}

void LsAudioEngine::stop(IOService *provider) {
    if (fRunning) {
        performAudioEngineStop();
    }
    if (fBackupTimer) {
        fBackupTimer->cancelTimeout();
        if (IOWorkLoop *wl = getWorkLoop()) {
            wl->removeEventSource(fBackupTimer);
        }
        OSSafeReleaseNULL(fBackupTimer);
    }
    IOAudioEngine::stop(provider);
}

void LsAudioEngine::free() {
    OSSafeReleaseNULL(fStream);
    if (fBdlDesc) {
        fBdlDesc->complete();
        OSSafeReleaseNULL(fBdlDesc);
    }
    if (fPcmDesc) {
        fPcmDesc->complete();
        OSSafeReleaseNULL(fPcmDesc);
    }
    fPcmVirt = nullptr;
    fBdlVirt = nullptr;
    fDev     = nullptr;
    IOAudioEngine::free();
}

IOReturn LsAudioEngine::performFormatChange(IOAudioStream *audioStream,
                                            const IOAudioStreamFormat *newFormat,
                                            const IOAudioSampleRate *newSampleRate) {
    if (newFormat) {
        fBitDepth   = (newFormat->fBitDepth == 16u) ? 16u : 24u;
        fBitWidth   = (newFormat->fBitWidth == 16u) ? 16u : 32u;
        fFrameBytes = (fBitWidth / 8u) * 2u;
        if (audioStream && fPcmVirt) {
            audioStream->setSampleBuffer(fPcmVirt, kNumFrames * fFrameBytes);
        }
    }
    if (newSampleRate && newSampleRate->whole > 0u) {
        fSampleRate = (uint32_t)newSampleRate->whole;
    }
    LSAUD_DBG("route[%u]: format -> %u Hz, %u-bit (%u-bit container, %u B/frame)",
              (unsigned)fRoute.pinIdx, fSampleRate, fBitDepth, fBitWidth, fFrameBytes);
    return kIOReturnSuccess;
}

IOReturn LsAudioEngine::performFormatChange(IOAudioStream *audioStream,
                                            const IOAudioStreamFormat *newFormat,
                                            const IOAudioStreamFormatExtension *formatExtension,
                                            const IOAudioSampleRate *newSampleRate) {
    (void)formatExtension;
    return performFormatChange(audioStream, newFormat, newSampleRate);
}

bool LsAudioEngine::programAndStartHw(bool zeroBuffer) {
    if (!fDev || fDev->mmioBlocked() || fDev->fNeedsWakeReinit || !fPcmVirt || !fBdlVirt) return false;

    const uint16_t sdFmt = lsaudio_encode_fmt(fSampleRate, fBitDepth, 2u);
    if (sdFmt == 0u) {
        LSAUD_LOG("route[%u]: unsupported format %u Hz / %u-bit", (unsigned)fRoute.pinIdx, fSampleRate, fBitDepth);
        return false;
    }

    const uint32_t cbl = kNumFrames * fFrameBytes;
    if (zeroBuffer) bzero(fPcmVirt, cbl);
    rebuildBdl();

    /* 1. Reset Output Stream Descriptor OSD[k] */
    const uint32_t sdBase = HDA_SD_BASE(fRoute.sdIdx);
    {
        LsAudioDevice::MmioGuard mg(fDev);
        if (!mg) return false;
        fDev->mmioW32(sdBase + HDA_SD_CTL, 0u);
        for (int i = 0; i < 200; i++) {
            if (fDev->mmioBlocked()) return false;
            uint32_t v = fDev->mmioR32(sdBase + HDA_SD_CTL);
            if (v == 0xFFFFFFFFu) { OSAddAtomic64(1, &gLsAudioMmioAborts); return false; }
            if (!(v & HDA_SD_CTL_RUN)) break;
            IODelay(20);
        }
        fDev->mmioW32(sdBase + HDA_SD_CTL, HDA_SD_CTL_SRST);
        for (int i = 0; i < 200; i++) {
            if (fDev->mmioBlocked()) return false;
            uint32_t v = fDev->mmioR32(sdBase + HDA_SD_CTL);
            if (v == 0xFFFFFFFFu) { OSAddAtomic64(1, &gLsAudioMmioAborts); return false; }
            if (v & HDA_SD_CTL_SRST) break;
            IODelay(20);
        }
        fDev->mmioW32(sdBase + HDA_SD_CTL, 0u);
        for (int i = 0; i < 200; i++) {
            if (fDev->mmioBlocked()) return false;
            uint32_t v = fDev->mmioR32(sdBase + HDA_SD_CTL);
            if (v == 0xFFFFFFFFu) { OSAddAtomic64(1, &gLsAudioMmioAborts); return false; }
            if (!(v & HDA_SD_CTL_SRST)) break;
            IODelay(20);
        }
        fDev->mmioW8(sdBase + HDA_SD_STS, HDA_SD_STS_W1C_MASK);
    }

    /* 2. Program HDA Codec widgets: AFG/Converter/Pin power, routing, amp, format, ASP 8-slot map, Audio InfoFrame DIP */
    if (fDev->mmioBlocked()) return false;
    const uint8_t cad = fRoute.cad;
    const uint8_t cvt = fRoute.cvtNid;
    const uint8_t pin = fRoute.pinNid;

    fDev->sendVerb12(cad, fRoute.afgNid, HDA_VERB_SET_POWER_STATE, 0x00u);
    if (fRoute.cvtHasPower) fDev->sendVerb12(cad, cvt, HDA_VERB_SET_POWER_STATE, 0x00u);
    if (fRoute.pinHasPower) fDev->sendVerb12(cad, pin, HDA_VERB_SET_POWER_STATE, 0x00u);
    if (fRoute.connLen > 1u) {
        fDev->sendVerb12(cad, pin, HDA_VERB_SET_CONNECT_SEL, fRoute.connSelIdx);
    }
    if (fRoute.cvtHasAmp) fDev->sendVerb4(cad, cvt, HDA_VERB4_SET_AMP_GAIN_MUTE, HDA_AMP_SET_OUT_LR_UNMUTE);
    if (fRoute.pinHasAmp) fDev->sendVerb4(cad, pin, HDA_VERB4_SET_AMP_GAIN_MUTE, HDA_AMP_SET_OUT_LR_UNMUTE);

    fDev->sendVerb12(cad, cvt, HDA_VERB_SET_CVT_CHAN_CNT, 1u); /* 2 channels = count - 1 */
    fDev->sendVerb12(cad, cvt, HDA_VERB_SET_CHAN_STREAMID, (uint8_t)(((uint32_t)fRoute.streamTag << 4) | 0u));
    fDev->sendVerb4(cad, cvt, HDA_VERB4_SET_STREAM_FMT, sdFmt);
    fDev->sendVerb12(cad, cvt, HDA_VERB_SET_DIGI_CONV_1, HDA_DIG1_ENABLE);
    fDev->sendVerb12(cad, pin, HDA_VERB_SET_PIN_CTL, HDA_PINCTL_OUT_EN);

    /* Program all 8 ASP slots -> {ch0, ch1, ch0, ch1, ch0, ch1, ch0, ch1} = 0x01010101 in HAU_REG65
     * (satisfies standard HDA stereo + Lisuan 7G100 hau_asp_8ch quirk in disp_codec.c:242-249). */
    for (uint8_t slot = 0u; slot < 8u; slot++) {
        if (fDev->mmioBlocked()) return false;
        uint8_t ch = slot & 1u;
        fDev->sendVerb12(cad, pin, HDA_VERB_SET_ASP_CHAN_MAP, (uint8_t)((ch << 4) | slot));
    }

    /* Refresh ELD conn_type & program CEA-861 Audio InfoFrame DIP (verbs 0x730/0x731/0x732) */
    LsEldInfo eld {};
    if (fDev->readPinEld(cad, pin, &eld) && eld.valid) {
        fRoute.isDp       = (eld.conn_type == 1u) ? 1u : 0u;
        fRoute.eldPresent = 1u;
    }
    uint8_t dip[16];
    uint32_t dipLen = lsaudio_build_audio_infoframe(fRoute.isDp ? 1 : 0, 2u, dip);
    fDev->sendVerb12(cad, pin, HDA_VERB_SET_DIP_XMIT, HDA_DIP_XMIT_DISABLE);
    fDev->sendVerb12(cad, pin, HDA_VERB_SET_DIP_INDEX, 0x00u);
    for (uint32_t i = 0u; i < dipLen; i++) {
        if (fDev->mmioBlocked()) return false;
        fDev->sendVerb12(cad, pin, HDA_VERB_SET_DIP_DATA, dip[i]);
    }
    fDev->sendVerb12(cad, pin, HDA_VERB_SET_DIP_XMIT, HDA_DIP_XMIT_BEST);

    /* 3. Program OSD registers, clear stray status bits, re-arm GIE 0->1 (NO CIE — RIRB is polled!), and start DMA */
    {
        LsAudioDevice::MmioGuard mg(fDev);
        if (!mg) return false;
        fDev->mmioW32(sdBase + HDA_SD_CBL, cbl);
        fDev->mmioW16(sdBase + HDA_SD_LVI, (uint16_t)(kBdlCount - 1u));
        fDev->mmioW16(sdBase + HDA_SD_FMT, sdFmt);
        fDev->mmioW32(sdBase + HDA_SD_BDPL, (uint32_t)(fBdlPhys & 0xFFFFFFFFULL));
        fDev->mmioW32(sdBase + HDA_SD_BDPU, (uint32_t)(fBdlPhys >> 32));
        fDev->mmioW8(sdBase + HDA_SD_STS, HDA_SD_STS_W1C_MASK);
        fDev->mmioW8(HDA_REG_RIRBSTS, HDA_RIRBSTS_INTFL | HDA_RIRBSTS_OIS);
        uint16_t ssts = fDev->mmioR16(HDA_REG_STATESTS);
        if (ssts != 0xFFFFu && ssts) fDev->mmioW16(HDA_REG_STATESTS, ssts);

        uint32_t rawIntctl = fDev->mmioR32(HDA_REG_INTCTL);
        if (rawIntctl == 0xFFFFFFFFu) { OSAddAtomic64(1, &gLsAudioMmioAborts); return false; }
        uint32_t intctl = (rawIntctl & ~HDA_INTCTL_CIE) | (1u << fRoute.sdIdx);
        fDev->mmioW32(HDA_REG_INTCTL, intctl & ~HDA_INTCTL_GIE);
        (void)fDev->mmioR32(HDA_REG_INTCTL);
        fDev->mmioW32(HDA_REG_INTCTL, intctl | HDA_INTCTL_GIE);

        const uint32_t ctl = ((uint32_t)fRoute.streamTag << HDA_SD_CTL_STRM_SHIFT) |
                             HDA_SD_CTL_IOCE | HDA_SD_CTL_RUN;
        fDev->mmioW32(sdBase + HDA_SD_CTL, ctl);
    }

    LSAUD_DBG("START route[%u] \"%s\": %uHz/%ubit/2ch fmt=0x%04x OSD=%u tag=%u cbl=%u dip=%s(%uB)",
              (unsigned)fRoute.pinIdx, fRoute.label, fSampleRate, fBitDepth,
              (unsigned)sdFmt, (unsigned)fRoute.sdIdx, (unsigned)fRoute.streamTag,
              cbl, fRoute.isDp ? "DP" : "HDMI", dipLen);
    return true;
}

void LsAudioEngine::backupTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    LsAudioEngine *me = OSDynamicCast(LsAudioEngine, owner);
    if (!me || !me->fRunning || !me->fDev || !me->fDev->fMmio ||
        me->fDev->fStopping || me->fDev->fInS3 || me->fDev->fNeedsWakeReinit || me->fDev->fFaultOffline) {
        return;
    }

    if (me->fDev->fInReset) {
        if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
        return;
    }

    const uint64_t curIrq = (uint64_t)gLsAudioIrqCnt;

    /* Phase 1: fast 8 ms poll right after start until hardware MSI/INTx is verified firing */
    if (!me->fIrqSeenWhileRunning || curIrq < me->fIrqCountAtStart + 2ULL) {
        uint32_t curFrame = me->getCurrentSampleFrame();
        if (curFrame < me->fLastPollFrame && !me->fIrqSeenWhileRunning) {
            OSAddAtomic64(1, &gLsAudioTimerCnt);
            me->takeTimeStamp(true, nullptr);
        }
        me->fLastPollFrame = curFrame;
        if (me->fRunning && sender) sender->setTimeoutMS(kBackupPollMs);
        return;
    }

    /* Phase 2 (1.0.5/1.0.6): low-overhead 250 ms runtime watchdog while streaming (0 wakeups when idle).
     * Wrapped in MmioGuard so LsDRM GPU soft-reset quiesces this timer before touching ls_gf_reset_hw(). */
    const uint32_t sdBase = HDA_SD_BASE(me->fRoute.sdIdx);
    uint32_t lpib = 0xFFFFFFFFu;
    {
        LsAudioDevice::MmioGuard mg(me->fDev);
        if (!mg) {
            if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
            return;
        }
        lpib = me->fDev->mmioR32(sdBase + HDA_SD_LPIB);
    }
    if (lpib == 0xFFFFFFFFu) {
        OSAddAtomic64(1, &gLsAudioMmioAborts);
        if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
        return;
    }
    gLsAudioLpib = (int)lpib;
    if (me->fFrameBytes > 0u) {
        me->fLastSampleFrame = (uint32_t)((lpib / me->fFrameBytes) % kNumFrames);
    }

    if (!me->fWdArmed) {
        me->fWdArmed        = true;
        me->fWdLastIrqCnt   = curIrq;
        me->fWdLastLpib     = lpib;
        me->fWdStallTicks   = 0u;
        me->fWdStreamResets = 0u;
        me->fWdCtrlResets   = 0u;
        if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
        return;
    }

    if (curIrq != me->fWdLastIrqCnt) {
        /* Healthy: hardware wrap IRQs are advancing normally */
        me->fWdLastIrqCnt   = curIrq;
        me->fWdLastLpib     = lpib;
        me->fWdStallTicks   = 0u;
        me->fWdStreamResets = 0u;
        me->fWdCtrlResets   = 0u;
        if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
        return;
    }

    /* Zero wrap IRQs in 250 ms (expected ~3 wraps/250 ms @ 48 kHz) */
    if (lpib != me->fWdLastLpib) {
        /* Level 1 recovery: DMA is running, only edge-triggered MSI stopped firing -> re-arm GIE 0->1 */
        uint8_t sdsts = 0u;
        uint32_t intsts = 0u;
        {
            LsAudioDevice::MmioGuard mg(me->fDev);
            if (!mg) {
                if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
                return;
            }
            sdsts  = me->fDev->mmioR8(sdBase + HDA_SD_STS);
            intsts = me->fDev->mmioR32(HDA_REG_INTSTS);
            if (intsts == 0xFFFFFFFFu) {
                OSAddAtomic64(1, &gLsAudioMmioAborts);
                if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
                return;
            }
            me->fDev->mmioW8(sdBase + HDA_SD_STS, HDA_SD_STS_W1C_MASK);
            me->fDev->mmioW8(HDA_REG_RIRBSTS, HDA_RIRBSTS_INTFL | HDA_RIRBSTS_OIS);
            uint16_t ssts = me->fDev->mmioR16(HDA_REG_STATESTS);
            if (ssts != 0xFFFFu && ssts) me->fDev->mmioW16(HDA_REG_STATESTS, ssts);

            uint32_t rawIntctl = me->fDev->mmioR32(HDA_REG_INTCTL);
            if (rawIntctl != 0xFFFFFFFFu) {
                uint32_t intctl = (rawIntctl & ~HDA_INTCTL_CIE) | (1u << me->fRoute.sdIdx);
                me->fDev->mmioW32(HDA_REG_INTCTL, intctl & ~HDA_INTCTL_GIE);
                (void)me->fDev->mmioR32(HDA_REG_INTCTL);
                me->fDev->mmioW32(HDA_REG_INTCTL, intctl | HDA_INTCTL_GIE);
            }
        }

        me->takeTimeStamp(true, nullptr);
        me->fWdLastLpib   = lpib;
        me->fWdStallTicks = 0u;
        OSAddAtomic64(1, &gLsAudioRecoveries);
        LSAUD_LOG("watchdog L1: MSI edge stalled on route[%u] (lpib=%u sdsts=0x%02x intsts=0x%08x) -> re-armed GIE (rec=%lld)",
                  (unsigned)me->fRoute.pinIdx, lpib, (unsigned)sdsts, intsts, (long long)gLsAudioRecoveries);
        if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
        return;
    }

    /* Level 2 recovery: LPIB itself is completely frozen */
    me->fWdStallTicks++;
    if (me->fWdStallTicks >= 2u) {
        me->fWdStallTicks = 0u;
        uint32_t sdctl = 0u, intsts = 0u;
        uint8_t sdsts = 0u;
        {
            LsAudioDevice::MmioGuard mg(me->fDev);
            if (!mg) {
                if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
                return;
            }
            sdctl  = me->fDev->mmioR32(sdBase + HDA_SD_CTL);
            sdsts  = me->fDev->mmioR8(sdBase + HDA_SD_STS);
            intsts = me->fDev->mmioR32(HDA_REG_INTSTS);
        }
        if (sdctl == 0xFFFFFFFFu || intsts == 0xFFFFFFFFu) {
            OSAddAtomic64(1, &gLsAudioMmioAborts);
            if (me->fRunning && sender) sender->setTimeoutMS(kWatchdogPollMs);
            return;
        }
        if (me->fWdStreamResets == 0u) {
            me->fWdStreamResets = 1u;
            OSAddAtomic64(1, &gLsAudioRecoveries);
            LSAUD_LOG("watchdog L2A: DMA LPIB frozen at %u on route[%u] (ctl=0x%08x sts=0x%02x intsts=0x%08x) -> restarting stream (rec=%lld)",
                      lpib, (unsigned)me->fRoute.pinIdx, sdctl, (unsigned)sdsts, intsts, (long long)gLsAudioRecoveries);
            me->programAndStartHw(false);
            me->takeTimeStamp(false);
        } else if (me->fWdCtrlResets < 5u) {
            me->fWdStreamResets = 0u;
            me->fWdCtrlResets++;
            OSAddAtomic64(1, &gLsAudioRecoveries);
            LSAUD_LOG("watchdog L2B: DMA LPIB still frozen at %u on route[%u] (ctl=0x%08x sts=0x%02x intsts=0x%08x) -> full controller reset #%u (rec=%lld)",
                      lpib, (unsigned)me->fRoute.pinIdx, sdctl, (unsigned)sdsts, intsts,
                      me->fWdCtrlResets, (long long)gLsAudioRecoveries);
            me->fDev->recoverControllerRuntime();
        } else {
            /* Back off if hardware remains wedged after 5 consecutive controller resets */
            if (me->fRunning && sender) sender->setTimeoutMS(2000u);
            return;
        }
        me->fWdLastIrqCnt = (uint64_t)gLsAudioIrqCnt;
        {
            LsAudioDevice::MmioGuard mg(me->fDev);
            if (mg) {
                uint32_t afterLpib = me->fDev->mmioR32(sdBase + HDA_SD_LPIB);
                if (afterLpib != 0xFFFFFFFFu) me->fWdLastLpib = afterLpib;
            }
        }
    }

    if (me->fRunning && sender) {
        sender->setTimeoutMS(kWatchdogPollMs);
    }
}

IOReturn LsAudioEngine::performAudioEngineStart() {
    if (!fDev || fDev->mmioBlocked() || fDev->fNeedsWakeReinit || !fPcmVirt || !fBdlVirt) return kIOReturnNotReady;

    fRunning             = true;
    fLastPollFrame       = 0u;
    fLastSampleFrame     = 0u;
    fIrqCountAtStart     = (uint64_t)gLsAudioIrqCnt;
    fIrqSeenWhileRunning = false;
    fWdArmed             = false;
    fWdLastIrqCnt        = fIrqCountAtStart;
    fWdLastLpib          = 0u;
    fWdStallTicks        = 0u;
    fWdStreamResets      = 0u;
    fWdCtrlResets        = 0u;

    if (!programAndStartHw(true)) {
        fRunning = false;
        return kIOReturnUnsupported;
    }

    takeTimeStamp(false);

    if (fBackupTimer) {
        fBackupTimer->setTimeoutMS(kBackupPollMs);
    }

    gLsAudioActive |= (1 << fRoute.pinIdx);
    OSAddAtomic64(1, &gLsAudioStarts);
    return kIOReturnSuccess;
}

IOReturn LsAudioEngine::performAudioEngineStop() {
    fRunning = false;
    if (fBackupTimer) {
        fBackupTimer->cancelTimeout();
    }
    gLsAudioActive &= ~(1 << fRoute.pinIdx);

    if (fDev && !fDev->mmioBlocked()) {
        const uint32_t sdBase = HDA_SD_BASE(fRoute.sdIdx);
        {
            LsAudioDevice::MmioGuard mg(fDev);
            if (mg) {
                uint32_t ctl = fDev->mmioR32(sdBase + HDA_SD_CTL);
                if (ctl != 0xFFFFFFFFu) {
                    fDev->mmioW32(sdBase + HDA_SD_CTL, ctl & ~(HDA_SD_CTL_RUN | HDA_SD_CTL_IOCE));
                    for (int i = 0; i < 200; i++) {
                        if (fDev->mmioBlocked()) break;
                        uint32_t v = fDev->mmioR32(sdBase + HDA_SD_CTL);
                        if (v == 0xFFFFFFFFu || !(v & HDA_SD_CTL_RUN)) break;
                        IODelay(20);
                    }
                    fDev->mmioW8(sdBase + HDA_SD_STS, HDA_SD_STS_W1C_MASK);
                }
                uint32_t intctl = fDev->mmioR32(HDA_REG_INTCTL);
                if (intctl != 0xFFFFFFFFu) {
                    fDev->mmioW32(HDA_REG_INTCTL, intctl & ~(1u << fRoute.sdIdx));
                }
            }
        }
        fDev->sendVerb12(fRoute.cad, fRoute.cvtNid, HDA_VERB_SET_CHAN_STREAMID, 0x00u);
        fDev->sendVerb12(fRoute.cad, fRoute.pinNid, HDA_VERB_SET_DIP_XMIT, HDA_DIP_XMIT_DISABLE);
    }
    LSAUD_DBG("STOP route[%u] \"%s\"", (unsigned)fRoute.pinIdx, fRoute.label);
    return kIOReturnSuccess;
}

UInt32 LsAudioEngine::getCurrentSampleFrame() {
    if (!fDev || fFrameBytes == 0u) return fLastSampleFrame;
    uint32_t lpib = 0xFFFFFFFFu;
    {
        LsAudioDevice::MmioGuard mg(fDev);
        if (!mg) return fLastSampleFrame;
        lpib = fDev->mmioR32(HDA_SD_BASE(fRoute.sdIdx) + HDA_SD_LPIB);
    }
    if (lpib == 0xFFFFFFFFu) {
        OSAddAtomic64(1, &gLsAudioMmioAborts);
        return fLastSampleFrame;
    }
    gLsAudioLpib = (int)lpib;
    const uint32_t frame = (uint32_t)((lpib / fFrameBytes) % kNumFrames);
    fLastSampleFrame = frame;
    return (UInt32)frame;
}

IOReturn LsAudioEngine::clipOutputSamples(const void *mixBuf, void *sampleBuf,
                                          UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                          const IOAudioStreamFormat *streamFormat,
                                          IOAudioStream *audioStream) {
    (void)audioStream;
    if (!mixBuf || !sampleBuf || !streamFormat || numSampleFrames == 0u) return kIOReturnSuccess;
    if (firstSampleFrame >= kNumFrames) return kIOReturnBadArgument;
    if (numSampleFrames > kNumFrames - firstSampleFrame) {
        numSampleFrames = kNumFrames - firstSampleFrame;
    }

    const uint32_t gain = lsaudio_gain_q16(
        (int)__atomic_load_n(&fVolumeLevel, __ATOMIC_RELAXED),
        (int)__atomic_load_n(&fMuted, __ATOMIC_RELAXED));
    const uint32_t *srcBits = (const uint32_t *)mixBuf;
    const uint32_t channels = streamFormat->fNumChannels ? streamFormat->fNumChannels : 2u;

    if (streamFormat->fBitWidth == 16u) {
        lsaudio_clip_f32_to_s16(srcBits, (int16_t *)sampleBuf,
                                firstSampleFrame, numSampleFrames, channels, gain);
    } else {
        lsaudio_clip_f32_to_s24_32msb(srcBits, (int32_t *)sampleBuf,
                                      firstSampleFrame, numSampleFrames, channels, gain);
    }
    return kIOReturnSuccess;
}
