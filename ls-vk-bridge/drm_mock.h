#pragma once
#include <stddef.h>
#include <stdint.h>

/* Resolve DRM / WSI / mock-fd syscalls for elfhost */
void *drm_mock_resolve(void *ctx, const char *name);
void  drm_mock_stats(void);
