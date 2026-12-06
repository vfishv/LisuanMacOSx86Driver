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
#include "disp_dhi.h"
#include "disp_mode.h"
#include "disp_reg.h"
#include "SR_register.h"
#include "DP_register.h"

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

static disp_void_t cb_print(disp_u32_t level, pdisp_s8_t msg) {
    if (!msg) return;
    if (level < DDM_KEY) {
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

    IOLog("LsGopFB/DDM: DP_%c CONNECTED edid=%u blk (%u B) mfg=0x%04x prod=0x%04x (%ux%u cm) modes=%u native=%ux%u@%uHz (pclk=%u kHz) vrr=%u(dpcd=%u %u..%uHz)\n",
          'A' + (int)idx, pi->edid_blocks, (unsigned)pi->edid_blocks * 128u,
          pi->edid_mfg, pi->edid_prod, pi->width_cm, pi->height_cm,
          pi->mode_count, pi->native_w, pi->native_h, pi->native_hz, pi->native_clock_khz,
          (unsigned)pi->vrr_supported, (unsigned)pi->vrr_dpcd_support,
          (unsigned)pi->vrr_min_hz, (unsigned)pi->vrr_max_hz);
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
        IOLog("LsGopFB/DDM: disp_set_callback failed (%d)\n", (int)st);
        return NULL;
    }

    LsDdmCtx *ctx = (LsDdmCtx *)cb_malloc((disp_u32_t)sizeof(LsDdmCtx));
    if (!ctx) return NULL;
    memset(ctx, 0, sizeof(*ctx));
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
    dd->disp_adapter = (pdisp_void_t)&ctx->adapter;
    dd->device_id    = DISP_DEVICE_G100;

    /* SW-only init: populates reg_off & DP AUX structs, ZERO hardware writes */
    st = disp_device_sw_init(dd);
    if (st != DISP_OK) {
        IOLog("LsGopFB/DDM: disp_device_sw_init failed (%d)\n", (int)st);
        cb_free(dd);
        IOLockFree(ctx->lock);
        cb_free(ctx);
        return NULL;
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

    IOLog("LsGopFB/DDM: detect(mask=0x%x) done (st=%d detected=0x%x connected=%u)\n",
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

int ls_ddm_set_mode(LsDdmCtx *ctx, uint32_t port, const LsDdmMode *mode,
                    uint64_t fb_vram_off, uint32_t fb_pitch, uint8_t bpc) {
    if (!ctx || !ctx->dd || !mode || port >= LS_DDM_MAX_PORTS) return -1;
    const uint8_t want_bpc = (bpc == 10u) ? 10u : 8u;

    IOLockLock(ctx->lock);
    pdisp_device_t dd = ctx->dd;
    pdisp_connector_t conn = &dd->disp_connector[port];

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
        dm.output_444_bpc_mask  = (1u << DISP_COLOR_DEPTH_8);
    }

    ensure_port_hw_inited_locked(ctx, port);

    /* 1. Blank ONLY this port before reprogramming PLL/PIPE/DP */
    disp_encoder_dpms_t enc_dpms = { (disp_u8_t)port, DISP_POWER_OFF };
    disp_crtc_dpms_t crtc_dpms   = { (disp_u8_t)port, 0, 0 };
    display_encoder_dpms(dd, enc_dpms);
    display_crtc_dpms(dd, crtc_dpms);

    /* 2. Program CRTC timing generator, LUT/CSC/dither & encoder policy */
    disp_crtc_set_mode_t cm;
    memset(&cm, 0, sizeof(cm));
    cm.index         = (disp_u8_t)port;
    cm.mode          = dm;
    cm.hw_mode       = dm;
    cm.output_signal = DISP_COLOR_FORMAT_RGB444;
    cm.colorimetry   = DISP_COLORIMETRY_SRGB;
    cm.bpc           = want_bpc;
    DISP_STATUS st = display_crtc_set_mode(dd, cm);
    if (st != DISP_OK) {
        IOLog("LsGopFB/DDM: port %u display_crtc_set_mode(%ux%u@%uHz) failed (%d)\n",
              port, mode->hdisplay, mode->vdisplay, mode->vrefresh, (int)st);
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
        IOLog("LsGopFB/DDM: port %u display_plane_update failed (%d)\n", port, (int)st);
    }

    /* 4. Program DP encoder MSA / stream attributes */
    disp_encoder_set_mode_t em = { (disp_u8_t)port };
    st = display_encoder_set_mode(dd, em);
    if (st != DISP_OK) {
        IOLog("LsGopFB/DDM: port %u display_encoder_set_mode failed (%d)\n", port, (int)st);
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

    IOLog("LsGopFB/DDM: DP_%c modeset %ux%u@%uHz %ubpc (pclk=%u kHz, fb=0x%llx pitch=%u) -> st=%d\n",
          'A' + (int)port, mode->hdisplay, mode->vdisplay, mode->vrefresh,
          (unsigned)want_bpc, mode->clock_khz, (unsigned long long)fb_vram_off, fb_pitch, (int)st);

    IOLockUnlock(ctx->lock);
    return (st == DISP_OK) ? 0 : -(int)st;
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
    IOLog("LsGopFB/DDM: DP_%c dpms(%s) -> st=%d\n",
          'A' + (int)port, enable ? "ON" : "OFF", (int)st);

    IOLockUnlock(ctx->lock);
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
        IOLog("LsGopFB/DDM: DP_%c FreeSync ON (range=%u..%uHz mode=%uHz vtotal=%u Max_Linsert=%u)\n",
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
        IOLog("LsGopFB/DDM: DP_%c FreeSync OFF\n", 'A' + (int)port);
    }

    IOLockUnlock(ctx->lock);
    return 0;
}
