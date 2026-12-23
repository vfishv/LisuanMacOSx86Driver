/*
 * ls_drm_sensors_abi.h - Shared ABI between LsDRM.kext (debug.lsdrm_sensors sysctl)
 * and userspace monitoring tools (LisuanMonitor.app).
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LS_DRM_SENSORS_ABI_VERSION 1u

#define LS_SENSOR_VALID_THERM      (1u << 0)
#define LS_SENSOR_VALID_FAN        (1u << 1)
#define LS_SENSOR_VALID_POWER      (1u << 2)
#define LS_SENSOR_VALID_CLK        (1u << 3)
#define LS_SENSOR_VALID_FM         (1u << 4)
#define LS_SENSOR_VALID_POOL       (1u << 5)
#define LS_SENSOR_VALID_VOLTAGE    (1u << 6) /* valid engine/soc voltage (mV), even if power==0W */
#define LS_SENSOR_FLAG_MCU_TIMEOUT (1u << 7) /* MCU 0x*2 sensor mailbox timed out (in backoff) */

typedef struct ls_drm_sensors_v1 {
    uint32_t version;              /* LS_DRM_SENSORS_ABI_VERSION (1) */
    uint32_t valid_mask;           /* LS_SENSOR_VALID_* bitmask */

    /* Temperatures (Celsius, 6 on-die sensors) */
    uint32_t therm[6];
    uint32_t therm_max[6];
    uint32_t hit_high_temp;

    /* Fan speed (RPM) */
    uint32_t fan_rpm;

    /* Voltage (mV) & Power (W) */
    uint32_t engine_voltage_mv;
    uint32_t soc_voltage_mv;
    uint32_t total_power_w;
    uint32_t engine_power_w;
    uint32_t mem_power_w;

    /* Module Clocks (MHz) */
    uint32_t cgm_clk_mhz;
    uint32_t gl2_clk_mhz;
    uint32_t gpc_clk_mhz;
    uint32_t vdd0_clk_mhz;
    uint32_t vdd1_clk_mhz;
    uint32_t vem_clk_mhz;
    uint32_t mhb_clk_mhz;

    /* VRAM & DRM pool counters */
    uint64_t vram_total_bytes;
    uint64_t vram_visual_bytes;
    uint64_t vram_used_vis_bytes;
    uint64_t vram_used_invis_bytes;
    uint64_t submits;
    uint32_t bo_count;
    uint32_t active_vms;
    uint32_t pt_l2_count;
    uint32_t pt_free_pages;
    uint32_t umap_count;
    uint32_t ring_busy;

    /* Hardware identity */
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t gpc_slc_mask;
    uint32_t mhb_num;
    char     fm_version[32];
    char     pci_unique[32];
} ls_drm_sensors_v1;

#ifdef __cplusplus
}
#endif
