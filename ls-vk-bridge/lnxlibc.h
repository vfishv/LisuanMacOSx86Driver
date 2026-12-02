/*
 * lnxlibc.h - glibc ABI translations used by elfhost.
 *
 * Adapted from NullMoth nvidia-macos-driver (plugin/dlss/lnxlibc.h)
 * Author: NullMoth Systems (Copyright (c) 2026 NullMoth Systems)
 * License: PolyForm Noncommercial 1.0.0 (personal / research use only)
 */
#pragma once
#include <stddef.h>
#include <time.h>

void *lnx_bind(const char *name);
void *lnx_obj(const void *key, size_t size, void (*init)(void *));
long lnx_clock_gettime(long linux_clock_id, struct timespec *ts);
