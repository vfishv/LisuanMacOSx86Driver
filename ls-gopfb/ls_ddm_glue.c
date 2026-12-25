/*
 * ls_ddm_glue.c - Persistent XNU kernel bridge for Lisuan G100 OS-agnostic DDM display engine.
 *
 * Grounded in Lisuan Linux KMD (Dual MIT/GPLv2):
 *   - disp_device.c:80-141    (disp_device_sw_init, zero MMIO writes)
 *   - display.c:199-360       (display_detect_connector, HPD + DP AUX only)
 *   - disp_dhi.c:26-50        (disp_register_unlock)
 *   - disp_crtc.c:79-105,169-224,383-427 (per-port crtc hw_init, dpms, set_mode)
 *   - disp_dp_encoder.c:883,1696-1812    (per-port encoder hw_init, mode_set, dpms + LT)
 *   - gf_kms.c:735-800,1411-1459         (primary plane update + modeset sequence)
 *
 * SPDX-License-Identifier: Dual MIT/GPLv2
 */
#include "ls_ddm_glue.h"

#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>

#include "display.h"
#include "disp_callback.h"
#include "disp_device.h"
#include "disp_crtc.h"
#include "disp_encoder.h"
#include "disp_dp_aux.h"
#include "disp_dp_connector.h"
#include "disp_dp_encoder.h"
#include "disp_dsc.h"
#include "disp_hdmi_encoder.h"
#include "disp_dhi.h"
#include "disp_codec.h"
#include "disp_mode.h"
#include "disp_reg.h"
#include "SR_register.h"
#include "DP_register.h"
#include "HAU_register.h"

/* Official DDM symbol in disp_dp_connector.c:990 (compiled into liblsdisp.a) */
extern disp_void_t dp_free_sync_set_sink(pdisp_connector_t pdisp_connector, disp_u8_t enable);

typedef struct LsDdmAdapter {
    volatile uint8_t *mmio;
    uint32_t          mmio_len;
} LsDdmAdapter;

struct LsDdmCtx {
    LsDdmAdapter   adapter;
    pdisp_device_t dd;
    IOLock        *lock;
    uint8_t        port_hw_inited[LS_DDM_MAX_PORTS];
    uint8_t        port_drm_slot[LS_DDM_MAX_PORTS];
    uint8_t        codec_hw_inited;
    uint8_t        unlocked;
};

typedef struct LsDdmAllocHdr {
    uint64_t size;
    uint64_t magic;
} LsDdmAllocHdr;

#define LS_DDM_ALLOC_MAGIC 0x4C5344444D4D454DULL /* "LSDDMMEM" */

/* ---- XNU callbacks for disp_callback_t ---- */

static disp_s32_t cb_vsnprintf(pdisp_s8_t buf, disp_u32_t size, const pdisp_s8_t fmt, VA_LIST ap) {
    if (!buf || size == 0) return 0;
    /* Guard against disp_callback.c:114 passing DISP_PRINT_BUF_SIZE*2-1 for a 256 B stack buffer */
    if (size > DISP_PRINT_BUF_SIZE) size = DISP_PRINT_BUF_SIZE;
    return vsnprintf(buf, (size_t)size, fmt, ap);
}

static int gLsDdmVerbose = 0;

void ls_ddm_set_verbose(int verbose) {
    gLsDdmVerbose = verbose ? 1 : 0;
}

#define LSDDM_ERR(fmt, ...) IOLog("LsGopFB/DDM: " fmt "\n", ##__VA_ARGS__)
#define LSDDM_LOG(fmt, ...) do { if (gLsDdmVerbose) IOLog("LsGopFB/DDM: " fmt "\n", ##__VA_ARGS__); } while (0)

static disp_void_t cb_print(disp_u32_t level, pdisp_s8_t msg) {
    if (!msg) return;
    if (level == DDM_ERROR || (gLsDdmVerbose && level < DDM_KEY)) {
        IOLog("LsGopFB/DDM: %s", msg);
    }
}

static disp_void_t cb_print_to_file(pdisp_void_t adapter, disp_u32_t level, pdisp_s8_t msg) {
    (void)adapter;
    (void)level;
    (void)msg;
}

static pdisp_void_t cb_malloc(disp_u32_t size) {
    if (size == 0) size = 1;
    uint64_t total = (uint64_t)size + sizeof(LsDdmAllocHdr);
    LsDdmAllocHdr *hdr = (LsDdmAllocHdr *)IOMalloc((vm_size_t)total);
    if (!hdr) return DISP_NULL;
    hdr->size  = total;
    hdr->magic = LS_DDM_ALLOC_MAGIC;
    return (pdisp_void_t)(hdr + 1);
}

static disp_void_t cb_free(pdisp_void_t ptr) {
    if (!ptr) return;
    LsDdmAllocHdr *hdr = ((LsDdmAllocHdr *)ptr) - 1;
    if (hdr->magic != LS_DDM_ALLOC_MAGIC) return;
    hdr->magic = 0;
    IOFree(hdr, (vm_size_t)hdr->size);
}

static pdisp_void_t cb_memset(pdisp_void_t dst, disp_u8_t val, disp_u32_t len) {
    return memset(dst, (int)val, (size_t)len);
}

static pdisp_void_t cb_memcpy(pdisp_void_t dst, pdisp_void_t src, disp_u32_t len) {
    return memcpy(dst, src, (size_t)len);
}

static disp_u32_t cb_memcmp(pdisp_void_t a, pdisp_void_t b, disp_u32_t len) {
    return (disp_u32_t)memcmp(a, b, (size_t)len);
}

static disp_u8_t cb_read_u8(pdisp_void_t padapter, disp_u32_t off) {
    LsDdmAdapter *ad = (LsDdmAdapter *)padapter;
    if (!ad || !ad->mmio || off >= ad->mmio_len) return 0;
    return *(volatile const uint8_t *)(ad->mmio + off);
}

static disp_void_t cb_write_u8(pdisp_void_t padapter, disp_u32_t off, disp_u8_t data) {
    LsDdmAdapter *ad = (LsDdmAdapter *)padapter;
    if (!ad || !ad->mmio || off >= ad->mmio_len) return;
    *(volatile uint8_t *)(ad->mmio + off) = data;
}

static disp_u16_t cb_read_u16(pdisp_void_t padapter, disp_u32_t off) {
    LsDdmAdapter *ad = (LsDdmAdapter *)padapter;
    if (!ad || !ad->mmio || off + 2u > ad->mmio_len) return 0;
    return *(volatile const uint16_t *)(ad->mmio + off);
}

static disp_void_t cb_write_u16(pdisp_void_t padapter, disp_u32_t off, disp_u16_t data) {
    LsDdmAdapter *ad = (LsDdmAdapter *)padapter;
    if (!ad || !ad->mmio || off + 2u > ad->mmio_len) return;
    *(volatile uint16_t *)(ad->mmio + off) = data;
}

static disp_u32_t cb_read_u32(pdisp_void_t padapter, disp_u32_t off) {
    LsDdmAdapter *ad = (LsDdmAdapter *)padapter;
    if (!ad || !ad->mmio || off + 4u > ad->mmio_len) return 0;
    return *(volatile const uint32_t *)(ad->mmio + off);
}

static disp_void_t cb_write_u32(pdisp_void_t padapter, disp_u32_t off, disp_u32_t data) {
    LsDdmAdapter *ad = (LsDdmAdapter *)padapter;
    if (!ad || !ad->mmio || off + 4u > ad->mmio_len) return;
    *(volatile uint32_t *)(ad->mmio + off) = data;
}

static disp_u8_t cb_read_rom_byte(pdisp_void_t padapter, disp_u64_t off) {
    (void)padapter;
    (void)off;
    return 0;
}

static disp_s32_t cb_strcmp(pdisp_u8_t s1, pdisp_u8_t s2) {
    return (disp_s32_t)strcmp((const char *)s1, (const char *)s2);
}

static pdisp_u8_t cb_strcpy(pdisp_u8_t dst, pdisp_u8_t src) {
    const char *s = (const char *)src;
    char *d = (char *)dst;
    while ((*d++ = *s++) != '\0') {}
    return dst;
}

static disp_s32_t cb_strncmp(pdisp_u8_t s1, pdisp_u8_t s2, disp_u32_t n) {
    return (disp_s32_t)strncmp((const char *)s1, (const char *)s2, (size_t)n);
}

static disp_void_t cb_delay_us(disp_u64_t us) {
    if (us >= 2000ULL) {
        IOSleep((unsigned int)(us / 1000ULL));
        us %= 1000ULL;
    }
    while (us > 1000ULL) {
        IODelay(1000);
        us -= 1000ULL;
    }
    if (us > 0) IODelay((unsigned int)us);
}

static disp_u64_t cb_do_div(disp_u64_t a, disp_u64_t b) {
    return b ? (a / b) : 0;
}

/* CTA-861-G Table 93: Max Luminance = 50 * 2^(code / 32) cd/m^2, 0 = unspecified */
static uint16_t ls_hdr_nits_from_code(uint8_t code) {
    if (code == 0u) return 0u;
    static const uint16_t frac[32] = {
        1000, 1022, 1044, 1067, 1091, 1114, 1139, 1164,
        1189, 1215, 1242, 1269, 1297, 1325, 1354, 1384,
        1414, 1445, 1477, 1509, 1542, 1576, 1610, 1646,
        1682, 1719, 1756, 1795, 1834, 1874, 1915, 1957
    };
    uint64_t v = (50ULL << (code / 32u)) * (uint64_t)frac[code % 32u] / 1000ULL;
    return (v > 65535ULL) ? 65535u : (uint16_t)v;
}

static void fill_port_info(pdisp_connector_t conn, uint32_t idx, LsDdmPortInfo *pi) {
    memset(pi, 0, sizeof(*pi));
    if (conn->state.connected != DISP_CONNECTTED) return;

    pi->connected   = 1;
    pi->edid_blocks = conn->edid_block_cnt;
    if (pi->edid_blocks > 4) pi->edid_blocks = 4;
    if (pi->edid_blocks > 0) {
        memcpy(pi->edid, conn->pedid, (size_t)pi->edid_blocks * 128u);
        pi->edid_mfg  = (uint16_t)((pi->edid[8] << 8) | pi->edid[9]);
        pi->edid_prod = (uint16_t)(pi->edid[10] | (pi->edid[11] << 8));
        pi->width_cm  = pi->edid[21];
        pi->height_cm = pi->edid[22];
    }
    pi->mode_count = (uint16_t)conn->mode_list.num;
    pdisp_display_mode_t nm = conn->native_mode;
    if (!nm && conn->mode_list.modes && conn->mode_list.num > 0) {
        nm = &conn->mode_list.modes[0];
    }
    if (nm) {
        pi->native_w         = nm->hdisplay;
        pi->native_h         = nm->vdisplay;
        pi->native_clock_khz = (uint32_t)nm->clock;
        pi->native_hz        = (uint16_t)disp_mode_vrefresh(nm);
    }

    /* 1.2.10 Adaptive-Sync / FreeSync read-only capability (display.c:748-753, disp_dp_connector.c:1037) */
    if (conn->disp_device && idx < DISP_ENCODER_NUM) {
        pdisp_device_t cdd = (pdisp_device_t)conn->disp_device;
        pdisp_encoder_t enc = &cdd->disp_encoder[idx];
        pi->vrr_dpcd_support = enc->policy.flag.bits.free_sync_sink_support ? 1u : 0u;
    }
    pi->vrr_min_hz    = (uint16_t)conn->disp_info.monitor_range.min_vfreq;
    pi->vrr_max_hz    = (uint16_t)conn->disp_info.monitor_range.max_vfreq;
    pi->vrr_supported = (pi->vrr_dpcd_support && pi->vrr_min_hz > 0u && pi->vrr_max_hz > pi->vrr_min_hz) ? 1u : 0u;

    /* 1.2.14 EDID CTA-861 Ext 0x06 HDR static metadata capability (disp_edid.c:3997-4014, display.c:339-341) */
    pi->hdr_eotf_mask     = (uint8_t)conn->disp_info.hdr_sink_metadata.data.hdmi_type1.eotf;
    pi->hdr_st2084_cap    = (pi->hdr_eotf_mask & (1u << DISP_EOTF_SMPTE_ST2084)) ? 1u : 0u;
    pi->hdr_max_lum_code  = (uint8_t)conn->disp_info.hdr_sink_metadata.data.hdmi_type1.max_cll;
    pi->hdr_max_fall_code = (uint8_t)conn->disp_info.hdr_sink_metadata.data.hdmi_type1.max_fall;
    pi->hdr_edid_max_nits = ls_hdr_nits_from_code(pi->hdr_max_lum_code);

    LSDDM_LOG("DP_%c CONNECTED edid=%u blk (%u B) mfg=0x%04x prod=0x%04x (%ux%u cm) modes=%u native=%ux%u@%uHz (pclk=%u kHz) vrr=%u(dpcd=%u %u..%uHz) hdr=%u(eotf=0x%02x max=%u)",
          'A' + (int)idx, pi->edid_blocks, (unsigned)pi->edid_blocks * 128u,
          pi->edid_mfg, pi->edid_prod, pi->width_cm, pi->height_cm,
          pi->mode_count, pi->native_w, pi->native_h, pi->native_hz, pi->native_clock_khz,
          (unsigned)pi->vrr_supported, (unsigned)pi->vrr_dpcd_support,
          (unsigned)pi->vrr_min_hz, (unsigned)pi->vrr_max_hz,
          (unsigned)pi->hdr_st2084_cap, (unsigned)pi->hdr_eotf_mask, (unsigned)pi->hdr_edid_max_nits);
}

LsDdmCtx *ls_ddm_create(volatile uint8_t *mmio, uint32_t mmio_len) {
    if (!mmio || mmio_len < 0x10000u) return NULL;

    disp_callback_t cb;
    memset(&cb, 0, sizeof(cb));
    cb.pdisp_fn_vsnprintf     = (pdisp_void_t)cb_vsnprintf;
    cb.pdisp_fn_print         = (pdisp_void_t)cb_print;
    cb.pdisp_fn_print_to_file = (pdisp_void_t)cb_print_to_file;
    cb.pdisp_fn_malloc        = (pdisp_void_t)cb_malloc;
    cb.pdisp_fn_free          = (pdisp_void_t)cb_free;
    cb.pdisp_fn_memset        = (pdisp_void_t)cb_memset;
    cb.pdisp_fn_memcpy        = (pdisp_void_t)cb_memcpy;
    cb.pdisp_fn_memcmp        = (pdisp_void_t)cb_memcmp;
    cb.pdisp_fn_read_u8       = (pdisp_void_t)cb_read_u8;
    cb.pdisp_fn_write_u8      = (pdisp_void_t)cb_write_u8;
    cb.pdisp_fn_read_u16      = (pdisp_void_t)cb_read_u16;
    cb.pdisp_fn_write_u16     = (pdisp_void_t)cb_write_u16;
    cb.pdisp_fn_read_u32      = (pdisp_void_t)cb_read_u32;
    cb.pdisp_fn_write_u32     = (pdisp_void_t)cb_write_u32;
    cb.pdisp_fn_read_rom_byte = (pdisp_void_t)cb_read_rom_byte;
    cb.pdisp_fn_strcmp        = (pdisp_void_t)cb_strcmp;
    cb.pdisp_fn_strcpy        = (pdisp_void_t)cb_strcpy;
    cb.pdisp_fn_strncmp       = (pdisp_void_t)cb_strncmp;
    cb.pdisp_fn_delay_us      = (pdisp_void_t)cb_delay_us;
    cb.pdisp_fn_do_div        = (pdisp_void_t)cb_do_div;

    DISP_STATUS st = disp_set_callback(&cb);
    if (st != DISP_OK) {
        LSDDM_ERR("disp_set_callback failed (%d)", (int)st);
        return NULL;
    }

    LsDdmCtx *ctx = (LsDdmCtx *)cb_malloc((disp_u32_t)sizeof(LsDdmCtx));
    if (!ctx) return NULL;
    memset(ctx, 0, sizeof(*ctx));
    for (uint32_t i = 0; i < LS_DDM_MAX_PORTS; i++) ctx->port_drm_slot[i] = 0xFFu;
    ctx->adapter.mmio     = mmio;
    ctx->adapter.mmio_len = mmio_len;
    ctx->lock             = IOLockAlloc();
    if (!ctx->lock) {
        cb_free(ctx);
        return NULL;
    }

    pdisp_device_t dd = (pdisp_device_t)cb_malloc((disp_u32_t)sizeof(disp_device_t));
    if (!dd) {
        IOLockFree(ctx->lock);
        cb_free(ctx);
        return NULL;
    }
    memset(dd, 0, sizeof(disp_device_t));
    dd->disp_adapter          = (pdisp_void_t)&ctx->adapter;
    dd->device_id             = DISP_DEVICE_G100;
    dd->flag.info.hau_asp_8ch = 1; /* gf_kms_dm.c:87: 7G100 2ch ASP 8-slot quirk */

    /* SW-only init: populates reg_off & DP AUX structs, ZERO hardware writes */
    st = disp_device_sw_init(dd);
    if (st != DISP_OK) {
        LSDDM_ERR("disp_device_sw_init failed (%d)", (int)st);
        cb_free(dd);
        IOLockFree(ctx->lock);
        cb_free(ctx);
        return NULL;
    }
    /* 1.2.16: Override disp_dp_encoder.c:2090 DISP_RANGE_TYPE_CEA default to VESA Full Range (0..255/0..1023)
     * to match disp_pipe.c:751-795 RGB_FULL pixel output and prevent washed-out blacks on DP monitors. */
    for (uint32_t i = 0; i < DISP_ENCODER_NUM; i++) {
        dd->disp_encoder[i].policy.custom.dp.range_type = DISP_RANGE_TYPE_VESA;
    }
    ctx->dd = dd;
    return ctx;
}

void ls_ddm_destroy(LsDdmCtx *ctx) {
    if (!ctx) return;
    if (ctx->lock) IOLockLock(ctx->lock);
    if (ctx->dd) {
        disp_device_sw_deinit(ctx->dd);
        cb_free(ctx->dd);
        ctx->dd = NULL;
    }
    IOLock *lk = ctx->lock;
    ctx->lock = NULL;
    if (lk) {
        IOLockUnlock(lk);
        IOLockFree(lk);
    }
    cb_free(ctx);
}

int ls_ddm_detect_ports(LsDdmCtx *ctx, uint8_t port_mask, LsDdmProbeResult *out) {
    if (!ctx || !ctx->dd || !out) return -1;
    memset(out, 0, sizeof(*out));

    IOLockLock(ctx->lock);
    disp_detect_connector_t det;
    memset(&det, 0, sizeof(det));
    det.connector_to_detect = port_mask & 0x0Fu;
    det.connector_to_fake   = 0x00u;

    DISP_STATUS st = display_detect_connector(ctx->dd, &det);
    out->detected_mask = det.connector_detected;

    for (uint32_t i = 0; i < LS_DDM_MAX_PORTS && i < DISP_CONNECTOR_NUM; i++) {
        if (!(port_mask & (1u << i))) continue;
        pdisp_connector_t conn = &ctx->dd->disp_connector[i];
        fill_port_info(conn, i, &out->ports[i]);
        if (out->ports[i].connected) out->connected_count++;
    }
    IOLockUnlock(ctx->lock);

    LSDDM_LOG("detect(mask=0x%x) done (st=%d detected=0x%x connected=%u)",
          port_mask, (int)st, out->detected_mask, out->connected_count);
    return (st == DISP_OK) ? 0 : -(int)st;
}

uint32_t ls_ddm_get_port_modes(LsDdmCtx *ctx, uint32_t port,
                               LsDdmMode *modes_out, uint32_t max_modes,
                               uint32_t max_w, uint32_t max_h, uint64_t max_fb_bytes) {
    if (!ctx || !ctx->dd || !modes_out || max_modes == 0 || port >= DISP_CONNECTOR_NUM) return 0;

    IOLockLock(ctx->lock);
    pdisp_connector_t conn = &ctx->dd->disp_connector[port];
    uint32_t count = 0;
    if (conn->state.connected == DISP_CONNECTTED && conn->mode_list.modes && conn->mode_list.num > 0) {
        for (disp_u32_t i = 0; i < conn->mode_list.num && count < max_modes; i++) {
            const disp_display_mode_t *m = &conn->mode_list.modes[i];
            if (m->flags & (DISP_MODE_FLAG_INTERLACE | DISP_MODE_FLAG_DBLSCAN)) continue;
            if (m->hdisplay < 640 || m->vdisplay < 480) continue;
            if (m->hdisplay > max_w || m->vdisplay > max_h) continue;
            /* disp_encoder.c:34: max_encoder_clock = 600 MHz, 1c4p supports up to 2400 MHz pixel clock (4K@120Hz+ with HBR3/DSC) */
            if (m->clock <= 0 || m->clock > 2400000) continue;
            if (m->htotal <= m->hdisplay || m->vtotal <= m->vdisplay) continue;
            uint32_t pitch = ((uint32_t)m->hdisplay * 4u + 255u) & ~255u;
            if ((uint64_t)pitch * (uint64_t)m->vdisplay > max_fb_bytes) continue;

            uint16_t hz = (uint16_t)disp_mode_vrefresh((pdisp_display_mode_t)m);
            if (hz < 24 || hz > 240) continue;

            /* Deduplicate by (width, height, refresh Hz), preferring PREFERRED / higher clock */
            int dup = -1;
            for (uint32_t j = 0; j < count; j++) {
                if (modes_out[j].hdisplay == m->hdisplay &&
                    modes_out[j].vdisplay == m->vdisplay &&
                    modes_out[j].vrefresh == hz) {
                    dup = (int)j;
                    break;
                }
            }
            uint8_t isPref = (m->type & DISP_MODE_TYPE_PREFERRED) ? 1u : 0u;
            if (dup >= 0) {
                if (isPref && !modes_out[dup].preferred) {
                    modes_out[dup].clock_khz   = (uint32_t)m->clock;
                    modes_out[dup].hsync_start = m->hsync_start;
                    modes_out[dup].hsync_end   = m->hsync_end;
                    modes_out[dup].htotal      = m->htotal;
                    modes_out[dup].vsync_start = m->vsync_start;
                    modes_out[dup].vsync_end   = m->vsync_end;
                    modes_out[dup].vtotal      = m->vtotal;
                    modes_out[dup].flags       = m->flags;
                    modes_out[dup].preferred   = 1u;
                    modes_out[dup].hsync_pos   = (m->flags & DISP_MODE_FLAG_PHSYNC) ? 1u : 0u;
                    modes_out[dup].vsync_pos   = (m->flags & DISP_MODE_FLAG_PVSYNC) ? 1u : 0u;
                    modes_out[dup].bpc10       = (m->output_444_bpc_mask & (1u << DISP_COLOR_DEPTH_10)) ? 1u : 0u;
                    modes_out[dup].ddm_idx     = (uint16_t)i;
                }
                continue;
            }

            LsDdmMode *dst = &modes_out[count++];
            dst->clock_khz   = (uint32_t)m->clock;
            dst->hdisplay    = m->hdisplay;
            dst->hsync_start = m->hsync_start;
            dst->hsync_end   = m->hsync_end;
            dst->htotal      = m->htotal;
            dst->vdisplay    = m->vdisplay;
            dst->vsync_start = m->vsync_start;
            dst->vsync_end   = m->vsync_end;
            dst->vtotal      = m->vtotal;
            dst->flags       = m->flags;
            dst->vrefresh    = hz;
            dst->preferred   = isPref;
            dst->hsync_pos   = (m->flags & DISP_MODE_FLAG_PHSYNC) ? 1u : 0u;
            dst->vsync_pos   = (m->flags & DISP_MODE_FLAG_PVSYNC) ? 1u : 0u;
            dst->bpc10       = (m->output_444_bpc_mask & (1u << DISP_COLOR_DEPTH_10)) ? 1u : 0u;
            dst->ddm_idx     = (uint16_t)i;
        }
    }
    IOLockUnlock(ctx->lock);
    return count;
}

static void ensure_port_hw_inited_locked(LsDdmCtx *ctx, uint32_t port) {
    if (!ctx->unlocked) {
        disp_register_unlock(ctx->dd, 1);
        ctx->unlocked = 1;
    }
    if (!ctx->port_hw_inited[port]) {
        /* Per-port CRTC & DP PHY init ONLY — never touches other ports!
         * Preserve any pre-set free_sync_prefer across disp_encoder_hw_init (disp_encoder.c:41). */
        uint8_t saved_fs_prefer = ctx->dd->disp_encoder[port].policy.flag.bits.free_sync_prefer ? 1u : 0u;
        disp_crtc_hw_init(&ctx->dd->disp_crtc[port]);
        disp_encoder_hw_init(&ctx->dd->disp_encoder[port]);
        ctx->dd->disp_encoder[port].policy.flag.bits.free_sync_prefer = saved_fs_prefer;
        ctx->port_hw_inited[port] = 1;
    }
}

static void fill_ddm_hdr_static_meta(pdisp_connector_t conn, int hdr_enable,
                                     const LsDdmHdrStaticMeta *in, disp_hdr_metadata_t *out) {
    memset(out, 0, sizeof(*out));
    out->type = DISP_HDR_METADATA_TYPE_HDR10;
    if (!hdr_enable) {
        out->data.static_data.eotf = DISP_EOTF_TRADITIONAL_GAMMA_SDR;
        return;
    }

    pdisp_hdr_static_metadata_t sd = &out->data.static_data;
    sd->eotf = (in && in->eotf != 0u) ? (DISP_EOTF_TYPE)in->eotf : DISP_EOTF_SMPTE_ST2084;
    if (in && in->valid) {
        for (int i = 0; i < 3; i++) {
            sd->primary_point[i].x = in->primary_x[i];
            sd->primary_point[i].y = in->primary_y[i];
        }
        sd->white_point.x              = in->white_x;
        sd->white_point.y              = in->white_y;
        sd->max_luminance              = in->max_lum;
        sd->min_luminance              = in->min_lum;
        sd->max_content_light_level    = in->max_cll;
        sd->max_frame_average_luminance = in->max_fall;
    } else {
        /* BT.2020 / D65 defaults (0.00002 units) + EDID max luminance when OS metadata hasn't arrived yet */
        sd->primary_point[0].x = 35400u; sd->primary_point[0].y = 14600u; /* R (0.708, 0.292) */
        sd->primary_point[1].x =  8500u; sd->primary_point[1].y = 39850u; /* G (0.170, 0.797) */
        sd->primary_point[2].x =  6550u; sd->primary_point[2].y =  2300u; /* B (0.131, 0.046) */
        sd->white_point.x      = 15635u; sd->white_point.y      = 16450u; /* D65 (0.3127, 0.3290) */
        uint16_t edidMax = conn ? ls_hdr_nits_from_code((uint8_t)conn->disp_info.hdr_sink_metadata.data.hdmi_type1.max_cll) : 0u;
        uint16_t edidFall = conn ? ls_hdr_nits_from_code((uint8_t)conn->disp_info.hdr_sink_metadata.data.hdmi_type1.max_fall) : 0u;
        uint16_t peak = edidMax ? edidMax : 1000u;
        sd->max_luminance              = peak;
        sd->min_luminance              = 50u; /* 0.005 cd/m^2 */
        sd->max_content_light_level    = peak;
        sd->max_frame_average_luminance = edidFall ? edidFall : (uint16_t)(peak / 2u);
    }
}

int ls_ddm_set_mode_hdr(LsDdmCtx *ctx, uint32_t port, const LsDdmMode *mode,
                        uint64_t fb_vram_off, uint32_t fb_pitch, uint8_t bpc,
                        int hdr_enable, const LsDdmHdrStaticMeta *hdr_meta) {
    if (!ctx || !ctx->dd || !mode || port >= LS_DDM_MAX_PORTS) return -1;
    const uint8_t want_bpc = (hdr_enable || bpc == 10u) ? 10u : 8u;

    IOLockLock(ctx->lock);
    pdisp_device_t dd = ctx->dd;
    pdisp_connector_t conn = &dd->disp_connector[port];
    pdisp_encoder_t enc    = &dd->disp_encoder[port];

    /* Build disp_display_mode_t: prefer original DDM mode struct if available */
    disp_display_mode_t dm;
    memset(&dm, 0, sizeof(dm));
    if (mode->ddm_idx != 0xFFFFu && conn->mode_list.modes && mode->ddm_idx < conn->mode_list.num) {
        dm = conn->mode_list.modes[mode->ddm_idx];
    } else {
        dm.clock       = (disp_s32_t)mode->clock_khz;
        dm.hdisplay    = mode->hdisplay;
        dm.hsync_start = mode->hsync_start;
        dm.hsync_end   = mode->hsync_end;
        dm.htotal      = mode->htotal;
        dm.vdisplay    = mode->vdisplay;
        dm.vsync_start = mode->vsync_start;
        dm.vsync_end   = mode->vsync_end;
        dm.vtotal      = mode->vtotal;
        dm.flags       = mode->flags;
        dm.output_format_mask   = DISP_COLOR_FORMAT_RGB444;
        dm.output_444_bpc_mask  = (1u << DISP_COLOR_DEPTH_8) |
                                  ((want_bpc == 10u) ? (1u << DISP_COLOR_DEPTH_10) : 0u);
    }

    ensure_port_hw_inited_locked(ctx, port);

    /* 1.2.14: Ensure encoder policy hdr_metadata is armed when enabling HDR or exiting a prior HDR session
     * (disp_crtc.c:404, disp_dp_encoder.c:89-93,781), and set VESA Full Range (0..1023) for macOS HDR10 RGB444
     * instead of DDM's default DISP_RANGE_TYPE_CEA (disp_dp_encoder.c:310,2090). */
    const uint8_t edid_hdr = (conn->disp_info.hdr_sink_metadata.data.hdmi_type1.eotf &
                              (1u << DISP_EOTF_SMPTE_ST2084)) ? 1u : 0u;
    const uint8_t was_hdr  = enc->policy.flag.bits.hdr_on ? 1u : 0u;
    enc->policy.flag.bits.hdr_metadata = (hdr_enable || edid_hdr || was_hdr) ? 1u : 0u;
    if (hdr_enable) {
        enc->policy.custom.dp.range_type = DISP_RANGE_TYPE_VESA;
    }

    /* 1. Blank ONLY this port before reprogramming PLL/PIPE/DP */
    disp_encoder_dpms_t enc_dpms = { (disp_u8_t)port, DISP_POWER_OFF };
    disp_crtc_dpms_t crtc_dpms   = { (disp_u8_t)port, 0, 0 };
    display_encoder_dpms(dd, enc_dpms);
    display_crtc_dpms(dd, crtc_dpms);

    /* 2. Program CRTC timing generator, LUT/CSC/dither & encoder policy (incl. HDR10 metadata) */
    disp_crtc_set_mode_t cm;
    memset(&cm, 0, sizeof(cm));
    cm.index         = (disp_u8_t)port;
    cm.mode          = dm;
    cm.hw_mode       = dm;
    cm.output_signal = DISP_COLOR_FORMAT_RGB444;
    cm.colorimetry   = hdr_enable ? DISP_COLORIMETRY_RGB_BT2020 : DISP_COLORIMETRY_SRGB;
    cm.bpc           = want_bpc;
    cm.hdr_mode      = hdr_enable ? 1u : 0u;
    fill_ddm_hdr_static_meta(conn, hdr_enable, hdr_meta, &cm.hdr_metadata);
    DISP_STATUS st = display_crtc_set_mode(dd, cm);
    if (st != DISP_OK) {
        LSDDM_ERR("port %u display_crtc_set_mode(%ux%u@%uHz hdr=%d) failed (%d)",
              port, mode->hdisplay, mode->vdisplay, mode->vrefresh, hdr_enable ? 1 : 0, (int)st);
        IOLockUnlock(ctx->lock);
        return -(int)st;
    }

    /* 3. Program Primary Plane (PLNS) with new dimensions, stride & BAR0 VRAM base */
    disp_plane_update_para_t pp;
    memset(&pp, 0, sizeof(pp));
    pp.crtc_index  = port;
    pp.plane_index = DISP_PRIMARY_PLANE;
    pp.flip_mode   = DISP_FLIP_ENABLE;
    pp.src.x = 0; pp.src.y = 0; pp.src.w = mode->hdisplay; pp.src.h = mode->vdisplay;
    pp.dst.x = 0; pp.dst.y = 0; pp.dst.w = mode->hdisplay; pp.dst.h = mode->vdisplay;
    pp.fb.address     = fb_vram_off;
    /* disp_plane.c:163-166: DISP_FB_FMT_X2R10G10B10 -> PLNS ARGB2101010 NORMAL = macOS kIO30BitDirectPixels */
    pp.fb.format      = (want_bpc == 10u) ? DISP_FB_FMT_X2R10G10B10 : DISP_FB_FMT_X8R8G8B8;
    pp.fb.bit_cnt     = 32;
    pp.fb.pitch       = fb_pitch;
    pp.fb.width       = mode->hdisplay;
    pp.fb.height      = mode->vdisplay;
    pp.fb.align_width = mode->hdisplay;
    pp.blend.blend_mode     = DISP_BLEND_B_WINDOW_KEY;
    pp.blend.factor.kp_kmix = 0;
    pp.blend.factor.ks_kt   = 8;
    pp.blend.key_sel        = DISP_KEY_SEL_B_KEY;
    pp.blend.alpha_sel      = DISP_ALP_SEL_B_ALPHA;
    pp.blend.plane_alpha    = 0xFF;
    st = display_plane_update(dd, &pp);
    if (st != DISP_OK) {
        LSDDM_ERR("port %u display_plane_update failed (%d)", port, (int)st);
    }

    /* 4. Program DP encoder MSA / VSC SDP / DRM InfoFrame SDP / stream attributes */
    disp_encoder_set_mode_t em = { (disp_u8_t)port };
    st = display_encoder_set_mode(dd, em);
    if (st != DISP_OK) {
        LSDDM_ERR("port %u display_encoder_set_mode failed (%d)", port, (int)st);
    }

    /* Track the SDP FIFO slot that encoder_dp_set_sdp (disp_dp_encoder.c:809-834) programmed for DRM InfoFrame */
    if (enc->policy.flag.bits.hdr_metadata && enc->state.priv.dp.flag.bits.fifo_in_use) {
        uint8_t base = enc->state.priv.dp.flag.bits.fifo_idle_group ? 0u : (uint8_t)DP_SDP_FIFO_STATE_COUNT;
        ctx->port_drm_slot[port] = enc->state.priv.dp.flag.bits.fifo_have_vsc ? (uint8_t)(base + 1u) : base;
    } else {
        ctx->port_drm_slot[port] = 0xFFu;
    }

    /* 5. Unblank CRTC & bring up PLL + DP Link Training + Video Enable */
    crtc_dpms.enable = 1;
    display_crtc_dpms(dd, crtc_dpms);
    enc_dpms.enable = DISP_POWER_ON;
    st = display_encoder_dpms(dd, enc_dpms);

    /* Ensure Epl0_Sw_Flip_En (bit 16 of Reg_Plns_Mmio_1) stays armed for fast double-buffer flips */
    disp_u32_t plns_off = dd->reg_off.plns[port];
    disp_u32_t r1 = cb_read_u32(&ctx->adapter, plns_off + 0x04u);
    cb_write_u32(&ctx->adapter, plns_off + 0x04u, r1 | (1u << 16) | 1u);

    LSDDM_LOG("DP_%c modeset %ux%u@%uHz %ubpc hdr=%d(eotf=%u vsc=%u drm_slot=%u max=%u cll=%u fall=%u) -> st=%d",
          'A' + (int)port, mode->hdisplay, mode->vdisplay, mode->vrefresh,
          (unsigned)want_bpc, hdr_enable ? 1 : 0,
          (unsigned)cm.hdr_metadata.data.static_data.eotf,
          (unsigned)enc->policy.flag.bits.msa_ref_vsc,
          (unsigned)ctx->port_drm_slot[port],
          (unsigned)cm.hdr_metadata.data.static_data.max_luminance,
          (unsigned)cm.hdr_metadata.data.static_data.max_content_light_level,
          (unsigned)cm.hdr_metadata.data.static_data.max_frame_average_luminance,
          (int)st);

    IOLockUnlock(ctx->lock);
    return (st == DISP_OK) ? 0 : -(int)st;
}

int ls_ddm_set_mode(LsDdmCtx *ctx, uint32_t port, const LsDdmMode *mode,
                    uint64_t fb_vram_off, uint32_t fb_pitch, uint8_t bpc) {
    return ls_ddm_set_mode_hdr(ctx, port, mode, fb_vram_off, fb_pitch, bpc, 0, NULL);
}

/* 1.2.14 Zero-flicker live DP DRM InfoFrame SDP update (disp_dp_encoder.c:185-213,608-625,685-710) */
int ls_ddm_update_hdr_sdp(LsDdmCtx *ctx, uint32_t port, const LsDdmHdrStaticMeta *hdr_meta) {
    if (!ctx || !ctx->dd || !hdr_meta || port >= LS_DDM_MAX_PORTS) return -1;

    IOLockLock(ctx->lock);
    pdisp_device_t pdd     = ctx->dd;
    pdisp_connector_t conn = &pdd->disp_connector[port];
    pdisp_encoder_t enc    = &pdd->disp_encoder[port];

    if (!ctx->unlocked) {
        disp_register_unlock(pdd, 1);
        ctx->unlocked = 1;
    }

    fill_ddm_hdr_static_meta(conn, 1, hdr_meta, &enc->policy.hdr_metadata);

    hdmi_drm_infoframe_t drm_if;
    disp_u8_t if_buf[32];
    memset(&drm_if, 0, sizeof(drm_if));
    memset(if_buf, 0, sizeof(if_buf));
    hdmi_drm_infoframe_construct(enc, &drm_if);
    hdmi_drm_infoframe_pack(&drm_if, if_buf, sizeof(if_buf));

    /* Build DP SDP v1.3 DRM InfoFrame packet (exact byte match to disp_dp_encoder.c:608-625,700-709) */
    struct dp_sdp sdp;
    memset(&sdp, 0, sizeof(sdp));
    const uint32_t byte_count_1 = 0x1eu - 1u; /* 29 -> 30 payload bytes (ver + len + 26 data + 2 pad) */
    sdp.header.byte.b0 = 0u;
    sdp.header.byte.b1 = (disp_u8_t)drm_if.type; /* 0x87 = HDMI_INFOFRAME_TYPE_DRM */
    sdp.header.byte.b2 = (disp_u8_t)(byte_count_1 & 0xffu);
    sdp.header.byte.b3 = (disp_u8_t)(((byte_count_1 & 0x300u) >> 8) | (0x13u << 2)); /* SDP v1.3 */
    sdp.payload.u8[0]  = 0x01u; /* infoframe_ver = 1 */
    sdp.payload.u8[1]  = 0x1au; /* infoframe_len = 26 */
    memcpy(&sdp.payload.u8[2], &if_buf[HDMI_INFOFRAME_HEADER_SIZE], DP_SDP_INFOFRAME_MAX_DATA_BYTES);

    /* Alternate between base+1 and base+2 in the active SDP FIFO group (base+0 holds VSC SDP) so we
     * never overwrite a live TX_EVERY_FRAME slot (disp_dp_aux.h:1278) and never drop a frame. */
    uint8_t base = 0u;
    if (enc->state.priv.dp.flag.bits.fifo_in_use) {
        base = enc->state.priv.dp.flag.bits.fifo_idle_group ? 0u : (uint8_t)DP_SDP_FIFO_STATE_COUNT;
    } else {
        enc->state.priv.dp.flag.bits.fifo_in_use     = 1;
        enc->state.priv.dp.flag.bits.fifo_idle_group = 1;
        enc->state.priv.dp.fifo_index_idle           = 3;
    }
    const uint8_t old_slot = ctx->port_drm_slot[port];
    const uint8_t slot_a   = (uint8_t)(base + 1u);
    const uint8_t slot_b   = (uint8_t)(base + 2u);
    const uint8_t new_slot = (old_slot == slot_a) ? slot_b : slot_a;

    /* Ensure target slot is clear before programming (disp_dp_encoder.c:174-213) */
    dp_write_field(port, Reg_Dpt_Reg0d, Register_Dpt_Reg0d_Start, 2,
        Sdp_Req, DPT_REG0D_SDP_REQ_TX_CLEAR,
        Sdp_Req_Addr, new_slot);

    dp_write_field(port, Reg_Dpt_Reg10, Register_Dpt_Reg10_Start, 1, Sdp_Header,    sdp.header.uint);
    dp_write_field(port, Reg_Dpt_Reg11, Register_Dpt_Reg11_Start, 1, Sdp_Payload_0, sdp.payload.u32[0]);
    dp_write_field(port, Reg_Dpt_Reg12, Register_Dpt_Reg12_Start, 1, Sdp_Payload_1, sdp.payload.u32[1]);
    dp_write_field(port, Reg_Dpt_Reg13, Register_Dpt_Reg13_Start, 1, Sdp_Payload_2, sdp.payload.u32[2]);
    dp_write_field(port, Reg_Dpt_Reg14, Register_Dpt_Reg14_Start, 1, Sdp_Payload_3, sdp.payload.u32[3]);
    dp_write_field(port, Reg_Dpt_Reg15, Register_Dpt_Reg15_Start, 1, Sdp_Payload_4, sdp.payload.u32[4]);
    dp_write_field(port, Reg_Dpt_Reg16, Register_Dpt_Reg16_Start, 1, Sdp_Payload_5, sdp.payload.u32[5]);
    dp_write_field(port, Reg_Dpt_Reg17, Register_Dpt_Reg17_Start, 1, Sdp_Payload_6, sdp.payload.u32[6]);
    dp_write_field(port, Reg_Dpt_Reg18, Register_Dpt_Reg18_Start, 1, Sdp_Payload_7, sdp.payload.u32[7]);
    dp_write_field(port, Reg_Dpt_Reg0d, Register_Dpt_Reg0d_Start, 3,
        Sdp_Len, DPT_REG0D_SDP_LEN_LEN_256,
        Sdp_Req, DPT_REG0D_SDP_REQ_TX_EVERY_FRAME,
        Sdp_Req_Addr, new_slot);

    if (old_slot != 0xFFu && old_slot != new_slot) {
        dp_write_field(port, Reg_Dpt_Reg0d, Register_Dpt_Reg0d_Start, 2,
            Sdp_Req, DPT_REG0D_SDP_REQ_TX_CLEAR,
            Sdp_Req_Addr, old_slot);
    }
    ctx->port_drm_slot[port] = new_slot;

    LSDDM_LOG("DP_%c live HDR DRM SDP updated (slot %u->%u eotf=%u max=%u min=%u cll=%u fall=%u)",
          'A' + (int)port, (unsigned)old_slot, (unsigned)new_slot,
          (unsigned)enc->policy.hdr_metadata.data.static_data.eotf,
          (unsigned)enc->policy.hdr_metadata.data.static_data.max_luminance,
          (unsigned)enc->policy.hdr_metadata.data.static_data.min_luminance,
          (unsigned)enc->policy.hdr_metadata.data.static_data.max_content_light_level,
          (unsigned)enc->policy.hdr_metadata.data.static_data.max_frame_average_luminance);

    IOLockUnlock(ctx->lock);
    return 0;
}

int ls_ddm_dpms(LsDdmCtx *ctx, uint32_t port, int enable) {
    if (!ctx || !ctx->dd || port >= LS_DDM_MAX_PORTS) return -1;

    IOLockLock(ctx->lock);
    pdisp_device_t dd = ctx->dd;
    if (!ctx->unlocked) {
        disp_register_unlock(dd, 1);
        ctx->unlocked = 1;
    }

    disp_encoder_dpms_t enc_dpms = { (disp_u8_t)port, enable ? DISP_POWER_ON : DISP_POWER_OFF };
    disp_crtc_dpms_t crtc_dpms   = { (disp_u8_t)port, (disp_u8_t)(enable ? 1 : 0), 0 };
    DISP_STATUS st;

    if (enable) {
        st = display_crtc_dpms(dd, crtc_dpms);
        st |= display_encoder_dpms(dd, enc_dpms);
    } else {
        st = display_encoder_dpms(dd, enc_dpms);
        st |= display_crtc_dpms(dd, crtc_dpms);
    }
    LSDDM_LOG("DP_%c dpms(%s) -> st=%d",
          'A' + (int)port, enable ? "ON" : "OFF", (int)st);

    IOLockUnlock(ctx->lock);
    return (st == DISP_OK) ? 0 : -(int)st;
}

/* 1.2.20 Phase 1 S3 cold hardware resume (gf_kms.c:2744-2753 -> disp_device.c:173-221) */
int ls_ddm_resume_hw(LsDdmCtx *ctx) {
    if (!ctx || !ctx->dd) return -1;

    IOLockLock(ctx->lock);
    pdisp_device_t dd = ctx->dd;
    uint8_t saved_fs_prefer[DISP_ENCODER_NUM];
    uint8_t saved_range_type[DISP_ENCODER_NUM];
    for (uint32_t i = 0; i < DISP_ENCODER_NUM; i++) {
        saved_fs_prefer[i]  = dd->disp_encoder[i].policy.flag.bits.free_sync_prefer ? 1u : 0u;
        saved_range_type[i] = (uint8_t)dd->disp_encoder[i].policy.custom.dp.range_type;
    }

    DISP_STATUS st = display_device_hw_init(dd);

    for (uint32_t i = 0; i < DISP_ENCODER_NUM; i++) {
        dd->disp_encoder[i].policy.flag.bits.free_sync_prefer = saved_fs_prefer[i];
        dd->disp_encoder[i].policy.custom.dp.range_type       = saved_range_type[i];
    }
    ctx->unlocked        = (st == DISP_OK) ? 1u : 0u;
    ctx->codec_hw_inited = (st == DISP_OK) ? 1u : 0u;
    for (uint32_t i = 0; i < LS_DDM_MAX_PORTS; i++) {
        ctx->port_hw_inited[i] = (st == DISP_OK) ? 1u : 0u;
        ctx->port_drm_slot[i]  = 0xFFu;
    }
    IOLockUnlock(ctx->lock);

    IOLog("LsGopFB/DDM: S3 display_device_hw_init -> st=%d\n", (int)st);
    return (st == DISP_OK) ? 0 : -(int)st;
}

uint8_t ls_ddm_poll_hpd(LsDdmCtx *ctx, uint8_t hpd_states[LS_DDM_MAX_PORTS]) {
    if (!ctx || !ctx->dd) return 0;
    uint8_t mask = 0;

    IOLockLock(ctx->lock);
    for (uint32_t i = 0; i < LS_DDM_MAX_PORTS && i < DISP_CONNECTOR_NUM; i++) {
        disp_get_hpd_state_t hs;
        memset(&hs, 0, sizeof(hs));
        hs.connector_index = (disp_u8_t)i;
        uint8_t val = 0;
        if (display_get_hpd_state(ctx->dd, &hs) == DISP_OK) {
            val = (uint8_t)hs.hpd_state;
        }
        if (hpd_states) hpd_states[i] = val;
        if (val == 1u || val == 2u) mask |= (uint8_t)(1u << i);
    }
    IOLockUnlock(ctx->lock);
    return mask;
}

int ls_ddm_irq_hpd(LsDdmCtx *ctx, uint32_t port) {
    if (!ctx || !ctx->dd || port >= LS_DDM_MAX_PORTS) return -1;
    IOLockLock(ctx->lock);
    DISP_STATUS st = display_notify_irq_hpd(ctx->dd, (disp_u8_t)port);
    IOLockUnlock(ctx->lock);
    return (st == DISP_OK) ? 0 : -(int)st;
}

int ls_ddm_set_gamma(LsDdmCtx *ctx, uint32_t port,
                     const uint16_t *r10, const uint16_t *g10, const uint16_t *b10,
                     int enable) {
    if (!ctx || !ctx->dd || port >= LS_DDM_MAX_PORTS) return -1;
    if (enable && (!r10 || !g10 || !b10)) return -1;

    IOLockLock(ctx->lock);
    pdisp_device_t dd = ctx->dd;
    if (!ctx->unlocked) {
        disp_register_unlock(dd, 1);
        ctx->unlocked = 1;
    }

    disp_gamma_ramp_rgb_t ramp;
    disp_gamma_info_t gi;
    memset(&gi, 0, sizeof(gi));
    gi.crtc_index = port;
    if (enable) {
        for (uint32_t i = 0; i < DISP_GAMMA_RAMP_RGB_LUT_LENGTH; i++) {
            ramp.Red[i]   = (disp_u16_t)(r10[i] & 0x3FFu);
            ramp.Green[i] = (disp_u16_t)(g10[i] & 0x3FFu);
            ramp.Blue[i]  = (disp_u16_t)(b10[i] & 0x3FFu);
        }
        gi.gamma_enable         = 1;
        gi.gamma_bit            = 10;
        gi.lut_length           = DISP_GAMMA_RAMP_RGB_LUT_LENGTH;
        gi.data.pgamma_ramp_rgb = &ramp;
    } else {
        gi.gamma_enable = 0;
    }

    DISP_STATUS st = display_set_gamma(dd, &gi);
    if (!enable && st == DISP_OK) {
        /* disp_pipe.c:702-708 clears Gam_En without pulsing Gam_Sw_Flip_Trig;
         * since SR_30.Gam_Vsync_On_Flip=1 (disp_pipe.c:91), pulse bit23|bit7
         * (Gam_Sw_Flip_En | Gam_Sw_Flip_Trig, PLNS_register.h:743,755) so
         * bypass latches cleanly on the next VSync. */
        disp_u32_t plns_off = dd->reg_off.plns[port];
        disp_u32_t r1 = cb_read_u32(&ctx->adapter, plns_off + 0x04u);
        cb_write_u32(&ctx->adapter, plns_off + 0x04u, r1 | (1u << 23) | (1u << 7));
    }
    IOLockUnlock(ctx->lock);
    return (st == DISP_OK) ? 0 : -(int)st;
}

int ls_ddm_set_freesync(LsDdmCtx *ctx, uint32_t port, const LsDdmMode *mode,
                        int enable, uint32_t *linsert_out) {
    if (linsert_out) *linsert_out = 0u;
    if (!ctx || !ctx->dd || port >= LS_DDM_MAX_PORTS) return -1;

    IOLockLock(ctx->lock);
    pdisp_device_t pdd = ctx->dd;
    if (!ctx->unlocked) {
        disp_register_unlock(pdd, 1);
        ctx->unlocked = 1;
    }

    pdisp_encoder_t enc    = &pdd->disp_encoder[port];
    pdisp_connector_t conn = &pdd->disp_connector[port];

    if (enable) {
        uint32_t min_vf = conn->disp_info.monitor_range.min_vfreq;
        uint32_t max_vf = conn->disp_info.monitor_range.max_vfreq;
        if (!enc->policy.flag.bits.free_sync_sink_support ||
            min_vf == 0u || max_vf <= min_vf ||
            !mode || mode->clock_khz == 0u ||
            mode->htotal <= mode->hdisplay || mode->vtotal <= mode->vdisplay) {
            IOLockUnlock(ctx->lock);
            return -2;
        }
        uint64_t frame_px = (uint64_t)mode->htotal * (uint64_t)mode->vtotal;
        uint32_t cur_vf   = (uint32_t)(((uint64_t)mode->clock_khz * 1000ULL + frame_px / 2ULL) / frame_px);
        if (cur_vf < min_vf + 1u || cur_vf > max_vf) {
            IOLockUnlock(ctx->lock);
            return -3;
        }
        /* Exact formula from disp_encoder.c:194-195, clamped to 13-bit SR_2A/2B Max_Linsert (SR_register.h:572,588) */
        uint64_t stretched = ((uint64_t)mode->clock_khz * 1000ULL) /
                             ((uint64_t)mode->htotal * (uint64_t)min_vf);
        uint32_t linsert = (stretched > (uint64_t)mode->vtotal)
                         ? (uint32_t)(stretched - (uint64_t)mode->vtotal) : 0u;
        if (linsert > 0x1fffu) linsert = 0x1fffu;

        enc->policy.flag.bits.free_sync_prefer       = 1;
        enc->policy.flag.bits.free_sync_enable       = 1;
        enc->policy.flag.bits.free_sync_sdp_version  = 0; /* HB2 = 01h */
        enc->policy.flag.bits.free_sync_sdp_position = 0; /* VSync rising edge */
        enc->policy.free_sync_insert_line            = linsert;
        enc->state.flag.bits.free_sync_on            = 1;

        /* Exact hardware programming order from disp_dp_encoder.c:858-869 */
        dp_free_sync_set_sink(conn, DISP_TRUE);
        sr_write_field(port, Reg_Sr_2a, Register_Sr_2a_Start, 1,
            Max_Linsert_0, (disp_u8_t)(linsert & 0xffu));
        sr_write_field(port, Reg_Sr_2b, Register_Sr_2b_Start, 3,
            Max_Linsert_1, (disp_u8_t)((linsert >> 8) & 0x1fu),
            Sldfr_En, 0,
            Dynfr_En, 1);
        dp_write_field(port, Reg_Dpt_Reg0, Register_Dpt_Reg0_Start, 3,
            Adaptive_Sync_Spec_Version, 0,
            Adaptive_Sync_Pos, 0,
            Adaptive_En, 1);

        if (linsert_out) *linsert_out = linsert;
        LSDDM_LOG("DP_%c FreeSync ON (range=%u..%uHz mode=%uHz vtotal=%u Max_Linsert=%u)",
              'A' + (int)port, min_vf, max_vf, cur_vf, (unsigned)mode->vtotal, linsert);
    } else {
        enc->policy.flag.bits.free_sync_prefer = 0;
        enc->policy.flag.bits.free_sync_enable = 0;
        enc->policy.free_sync_insert_line      = 0;

        /* Exact teardown order from disp_dp_encoder.c:873-879 */
        sr_write_field(port, Reg_Sr_2b, Register_Sr_2b_Start, 1,
            Dynfr_En, 0);
        dp_write_field(port, Reg_Dpt_Reg0, Register_Dpt_Reg0_Start, 1,
            Adaptive_En, 0);
        if (enc->state.flag.bits.free_sync_on) {
            dp_free_sync_set_sink(conn, DISP_FALSE);
        }
        enc->state.flag.bits.free_sync_on = 0;
        LSDDM_LOG("DP_%c FreeSync OFF", 'A' + (int)port);
    }

    IOLockUnlock(ctx->lock);
    return 0;
}

/* 1.2.15 GPU-side HDAudio (HAU) ELD FIFO + PinSense + DP encoder audio + 2ch ASP 8-slot map.
 * Grounded in disp_codec.c:242-292, disp_dp_encoder.c:1016-1058,1771, gf_kms_dm.c:87,218-245. */
int ls_ddm_set_audio(LsDdmCtx *ctx, uint32_t port, int enable) {
    if (!ctx || !ctx->dd || port >= LS_DDM_MAX_PORTS) return -1;

    IOLockLock(ctx->lock);
    pdisp_device_t pdd     = ctx->dd;
    pdisp_connector_t conn = &pdd->disp_connector[port];

    if (!ctx->unlocked) {
        disp_register_unlock(pdd, 1);
        ctx->unlocked = 1;
    }
    if (!ctx->codec_hw_inited) {
        /* disp_codec.c:251-269: Duration_48k=562 (27MHz refclk), Clk_Sel=0, clear ELD FIFOs 7..10 */
        disp_codec_hw_init(pdd);
        ctx->codec_hw_inited = 1;
    }

    const uint8_t connected = (conn->state.connected == DISP_CONNECTTED) ? 1u : 0u;
    const uint8_t on        = (enable && connected) ? 1u : 0u;

    /* Program DP encoder audio enable registers (disp_dp_encoder.c:1016-1036,1056) so UEFI-lit
     * ports that never ran display_encoder_dpms() still transmit audio packets & timestamps. */
    dp_write_field(port, Reg_Dpt_Reg0, Register_Dpt_Reg0_Start, 2,
        Audio_En, on,
        En_Audio_Timestamp, 1);
    dp_write_field(port, Reg_Dpt_Reg0b, Register_Dpt_Reg0b_Start, 5,
        Hau_Info_Tx_En, on,
        Audio_N_Sel, 2,
        Block_Audio_Before_Maud, 0,
        Mute_Audio_Before_Maud, 0,
        Maud_Mod, 1);
    dp_write_field(port, Reg_Dpt_Reg0c, Register_Dpt_Reg0c_Start, 2,
        Hau_Info_Tx_Num, 0,
        Naud, 0x8000);
    if (on) {
        disp_u32_t sdp_ver = 0;
        dp_read_field(port, Reg_Dpt_Reg0d, Register_Dpt_Reg0d_Start, 1,
            Sdp_Version, &sdp_ver);
        if (sdp_ver != 0x12u) {
            dp_write_field(port, Reg_Dpt_Reg0d, Register_Dpt_Reg0d_Start, 2,
                Sdp_Version, 0x12,
                Sdp_Req, DPT_REG0D_SDP_REQ_IDLE);
        }
    }

    /* Program HAU ELD FIFO (7+port), PinSense, Enable_Dip_Pin, Hdaudio_En_Pin, Ratio_Auto_En,
     * Link_Pos_Readmod=1, Enable_Converter_Channel=1, and Sw_Unsolid_Req (disp_codec.c:89-292). */
    disp_codec_para_t cp;
    memset(&cp, 0, sizeof(cp));
    cp.encoder_index = (disp_u8_t)port;
    cp.present       = connected;
    cp.eld_valid     = on;
    cp.power         = on ? DISP_POWER_ON : DISP_POWER_OFF;
    display_codec_dpms(pdd, &cp);

    /* 7G100 silicon quirk (gf_kms_dm.c:87, disp_codec.c:242-249): pre-arm 8-slot 2ch ASP map
     * (0x01010101 -> slots 0..7 = ch0,ch1,ch0,ch1,ch0,ch1,ch0,ch1) in HAU_REG65 + port*10. */
    if (on) {
        const disp_u32_t reg_idx = (disp_u32_t)(Register_Hau_Reg65_Start + port * 10u);
        cb_write_u32(&ctx->adapter, pdd->reg_off.hau + reg_idx * 4u, 0x01010101u);
    }

    const uint32_t eld_len = (uint32_t)conn->audio_info.eld[2] * 4u;
    LSDDM_LOG("DP_%c HAU audio %s (conn=%u eld_len=%uB sad=%u)",
          'A' + (int)port, on ? "ON" : "OFF",
          (unsigned)connected, eld_len,
          (unsigned)((conn->audio_info.eld[5] >> 4) & 0x0Fu));

    IOLockUnlock(ctx->lock);
    return 0;
}

/* 1.2.16 Live DP MSA MISC0[3] dynamic range update (disp_dp_encoder.c:95,310,2090; DP_register.h:1143-1148).
 * cea_limited=0 -> DISP_RANGE_TYPE_VESA (MISC0[3]=0, Full Range 0..255/0..1023)
 * cea_limited=1 -> DISP_RANGE_TYPE_CEA  (MISC0[3]=1, Limited Range 16..235/64..940) */
int ls_ddm_set_dp_range(LsDdmCtx *ctx, uint32_t port, int cea_limited) {
    if (!ctx || !ctx->dd || port >= LS_DDM_MAX_PORTS) return -1;

    IOLockLock(ctx->lock);
    pdisp_device_t pdd  = ctx->dd;
    pdisp_encoder_t enc = &pdd->disp_encoder[port];

    if (!ctx->unlocked) {
        disp_register_unlock(pdd, 1);
        ctx->unlocked = 1;
    }

    enc->policy.custom.dp.range_type = cea_limited ? DISP_RANGE_TYPE_CEA : DISP_RANGE_TYPE_VESA;

    disp_u32_t old_misc0 = 0;
    dp_read_field(port, Reg_Dpt_Reg21, Register_Dpt_Reg21_Start, 1, Misc0, &old_misc0);
    disp_u32_t new_misc0 = cea_limited ? (old_misc0 | (1u << 3)) : (old_misc0 & ~(1u << 3));
    if (new_misc0 != old_misc0) {
        dp_write_field(port, Reg_Dpt_Reg21, Register_Dpt_Reg21_Start, 1, Misc0, new_misc0);
    }

    LSDDM_LOG("DP_%c MSA dynamic range -> %s (MISC0 0x%02x -> 0x%02x)",
          'A' + (int)port, cea_limited ? "CEA-Limited(16-235)" : "VESA-Full(0-255)",
          (unsigned)(old_misc0 & 0xFFu), (unsigned)(new_misc0 & 0xFFu));

    IOLockUnlock(ctx->lock);
    return 0;
}

/* 1.2.33 Pure in-memory read-only DP link + DSC/FEC DPCD telemetry snapshot.
 * Copies only DDM state already cached in kernel RAM during detect/modeset
 * (ZERO MMIO reads/writes, ZERO DP AUX transactions, safe during any display state).
 * Grounded in disp_dp_connector.c:678-691,732,792-867,1021-1035,
 *             disp_dp_encoder.c:897,1307-1334,1636-1715, disp_dsc.c:13,757-826. */
int ls_ddm_get_link_telemetry(LsDdmCtx *ctx, LsDdmLinkTelemetry out_ports[LS_DDM_MAX_PORTS]) {
    if (!ctx || !ctx->dd || !out_ports) return -1;
    memset(out_ports, 0, sizeof(LsDdmLinkTelemetry) * LS_DDM_MAX_PORTS);

    IOLockLock(ctx->lock);
    pdisp_device_t pdd = ctx->dd;
    for (uint32_t i = 0; i < LS_DDM_MAX_PORTS && i < DISP_CONNECTOR_NUM; i++) {
        LsDdmLinkTelemetry *t  = &out_ports[i];
        pdisp_connector_t conn = &pdd->disp_connector[i];
        pdisp_encoder_t   enc  = (i < DISP_ENCODER_NUM) ? &pdd->disp_encoder[i] : DISP_NULL;
        pdisp_crtc_t      crtc = (i < DISP_CRTC_NUM)    ? &pdd->disp_crtc[i]    : DISP_NULL;

        t->port                = (uint8_t)i;
        t->connected           = (conn->state.connected == DISP_CONNECTTED) ? 1u : 0u;
        t->dpcd_get_failed     = conn->flag.info.dpcd_get_failed ? 1u : 0u;
        t->dpcd_get_dsc_failed = conn->flag.info.dpcd_get_dsc_failed ? 1u : 0u;
        t->dsc_engine          = -1;

        if (conn->disp_info.dp_sink_caps) {
            const disp_dp_sink_caps_t *sc = (const disp_dp_sink_caps_t *)conn->disp_info.dp_sink_caps;
            size_t dpcd_n = sizeof(sc->dpcd) < sizeof(t->dpcd) ? sizeof(sc->dpcd) : sizeof(t->dpcd);
            size_t dsc_n  = sizeof(sc->dsc_dpcd) < sizeof(t->dsc_dpcd) ? sizeof(sc->dsc_dpcd) : sizeof(t->dsc_dpcd);
            memcpy(t->dpcd, sc->dpcd, dpcd_n);
            t->fec_capable_raw = sc->fec_capable;
            memcpy(t->dsc_dpcd, sc->dsc_dpcd, dsc_n);
        }

        const disp_dsc_caps_t *dc = &conn->disp_info.dsc_sink_caps;
        t->sink_fec_cap       = dc->flag.bits.fec_caps ? 1u : 0u;
        t->sink_dsc_cap       = dc->flag.bits.dsc_caps ? 1u : 0u;
        t->sink_dsc_ver_minor = dc->flag.bits.dsc_ver_1_2 ? 2u : (dc->flag.bits.dsc_ver_1_1 ? 1u : 0u);
        t->sink_linebuf_depth = dc->max_linebuf_depth;
        t->sink_bpp_inc_code  = dc->min_increment_of_bpp;
        t->sink_block_pred    = dc->flag.bits.block_prediction ? 1u : 0u;
        t->sink_fmt_mask      = (uint8_t)((dc->flag.bits.rgb           ? (1u << 0) : 0u) |
                                          (dc->flag.bits.yuv_444       ? (1u << 1) : 0u) |
                                          (dc->flag.bits.yuv_simple422 ? (1u << 2) : 0u) |
                                          (dc->flag.bits.yuv_native422 ? (1u << 3) : 0u) |
                                          (dc->flag.bits.yuv_native420 ? (1u << 4) : 0u));
        t->sink_bpc_mask      = (uint8_t)((dc->flag.bits.bpc8  ? (1u << 0) : 0u) |
                                          (dc->flag.bits.bpc10 ? (1u << 1) : 0u) |
                                          (dc->flag.bits.bpc12 ? (1u << 2) : 0u) |
                                          (dc->flag.bits.bpc16 ? (1u << 3) : 0u));
        t->sink_slice_mask    = (uint16_t)((dc->flag.bits.slice_num_1  ? (1u << 0) : 0u) |
                                           (dc->flag.bits.slice_num_2  ? (1u << 1) : 0u) |
                                           (dc->flag.bits.slice_num_4  ? (1u << 2) : 0u) |
                                           (dc->flag.bits.slice_num_6  ? (1u << 3) : 0u) |
                                           (dc->flag.bits.slice_num_8  ? (1u << 4) : 0u) |
                                           (dc->flag.bits.slice_num_10 ? (1u << 5) : 0u) |
                                           (dc->flag.bits.slice_num_12 ? (1u << 6) : 0u) |
                                           (dc->flag.bits.slice_num_16 ? (1u << 7) : 0u) |
                                           (dc->flag.bits.slice_num_20 ? (1u << 8) : 0u) |
                                           (dc->flag.bits.slice_num_24 ? (1u << 9) : 0u));
        t->sink_rc_buf_kb     = dc->min_rc_buf_size_kb;
        t->sink_max_slice_w   = dc->max_slice_width;
        t->sink_mps_mode0     = dc->max_throughput_mode0_mps;
        t->sink_mps_mode1     = dc->max_throughput_mode1_mps;

        if (enc) {
            t->dfp_branch        = enc->state.priv.dp.flag.bits.dfp_branch_device ? 1u : 0u;
            t->max_link_rate     = enc->policy.custom.dp.max_possible_link_rate;
            t->max_lane_count    = enc->policy.custom.dp.max_possible_lane_count;
            t->max_bw_kbyte      = enc->policy.custom.dp.max_possible_bandwidth_kbyte;
            t->policy_link_rate  = enc->policy.custom.dp.link_rate;
            t->policy_lane_count = enc->policy.custom.dp.lane_count;
            t->active_link_rate  = enc->state.priv.dp.link_rate;
            t->active_lane_count = enc->state.priv.dp.lane_count;
            t->tu_size           = (uint8_t)enc->policy.custom.dp.TU_size;
            t->enhanced_frame    = (uint8_t)enc->policy.custom.dp.enhanced_frame_mode;
            t->color_format      = (uint8_t)enc->policy.color_format;
            t->bpc               = (uint8_t)enc->policy.bpc;
            t->colorimetry       = (uint8_t)enc->policy.colorimetry;
            t->range_type        = (uint8_t)enc->policy.custom.dp.range_type;
            t->hdr_on            = enc->policy.flag.bits.hdr_on ? 1u : 0u;
            t->vrr_on            = enc->state.flag.bits.free_sync_on ? 1u : 0u;
            t->fec_policy        = enc->policy.flag.bits.fec_enable ? 1u : 0u;
            t->fec_on            = enc->state.flag.bits.fec_on ? 1u : 0u;

            if (enc->pdsc) {
                const disp_dsc_t *pdsc = (const disp_dsc_t *)enc->pdsc;
                if (pdsc->state.flag.bits.already_bound && pdsc->index >= 0 && pdsc->index < 8) {
                    t->dsc_engine = (int8_t)pdsc->index;
                }
                t->dsc_policy     = pdsc->policy.flag.bits.dsc_en ? 1u : 0u;
                t->dsc_on         = pdsc->state.flag.bits.dsc_on ? 1u : 0u;
                t->dsc_bpp        = pdsc->policy.bpp;
                t->dsc_bpp_frac16 = pdsc->policy.bpp_fraction;
                t->dsc_slice_h    = pdsc->policy.slice_num_hor;
                t->dsc_slice_v    = pdsc->policy.slice_num_ver;
            }
        }

        if (crtc && crtc->property.hw_mode.hdisplay > 0 && crtc->property.hw_mode.vdisplay > 0) {
            disp_display_mode_t hm = crtc->property.hw_mode;
            t->mode_active   = 1u;
            t->mode_w        = hm.hdisplay;
            t->mode_h        = hm.vdisplay;
            t->mode_hz       = (uint16_t)disp_mode_vrefresh(&hm);
            t->mode_hblank   = (hm.htotal > hm.hdisplay) ? (uint16_t)(hm.htotal - hm.hdisplay) : 0u;
            t->mode_pclk_khz = (hm.clock > 0) ? (uint32_t)hm.clock : 0u;
        } else if (conn->native_mode && conn->native_mode->hdisplay > 0 && conn->native_mode->vdisplay > 0) {
            disp_display_mode_t nm = *conn->native_mode;
            t->mode_active   = 0u;
            t->mode_w        = nm.hdisplay;
            t->mode_h        = nm.vdisplay;
            t->mode_hz       = (uint16_t)disp_mode_vrefresh(&nm);
            t->mode_hblank   = (nm.htotal > nm.hdisplay) ? (uint16_t)(nm.htotal - nm.hdisplay) : 0u;
            t->mode_pclk_khz = (nm.clock > 0) ? (uint32_t)nm.clock : 0u;
        }
    }
    IOLockUnlock(ctx->lock);
    return 0;
}
