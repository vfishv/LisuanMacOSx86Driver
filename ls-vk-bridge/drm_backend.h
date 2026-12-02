/*
 * drm_backend.h - Dual-mode DRM backend for libvulkan_lisuan.dylib:
 *   - Real macOS /dev/dri/renderD* passthrough (LsDRM.kext / NMDRM compatible)
 *   - Opt-in offline mock mode (LS_VK_MOCK=1) for zero-reboot testing
 */
#pragma once

void *drm_backend_resolve(void *ctx, const char *name);
int   drm_backend_is_mock(void);
void  drm_backend_stats(void);
