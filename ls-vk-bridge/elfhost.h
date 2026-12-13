/*
 * elfhost.h - run an x86-64 Linux shared object inside a macOS x86-64 process.
 *
 * Adapted from NullMoth nvidia-macos-driver (plugin/dlss/elfhost.h)
 * Author: NullMoth Systems (Copyright (c) 2026 NullMoth Systems)
 * License: PolyForm Noncommercial 1.0.0 (personal / research use only)
 * Extended for Lisuan Stage 0: STB_WEAK NULL resolution, R_X86_64_TLSDESC,
 * %fs:0x28 stack-canary -> %gs:0x00 rewrite, and %fs:0x0 TLSDESC rewrite.
 */
#pragma once
#include <stddef.h>

typedef struct elfhost_module elfhost_module;

typedef struct {
    void *(*resolve)(void *ctx, const char *name);
    void *(*dlopen_hook)(void *ctx, const char *file, int flags);
    void *(*dlsym_hook)(void *ctx, void *handle, const char *name);
} elfhost_resolver;

void elfhost_set_rt_handles(void *h_cxx, void *h_gcc, void *h_sys, void *h_expat);
elfhost_module *elfhost_load(const char *path, const elfhost_resolver *extra, void *ctx, char *err, size_t errn);
void *elfhost_sym(elfhost_module *m, const char *name);
void *elfhost_sym_any(elfhost_module *m, const char *name);
void *elfhost_symtab_sym(const elfhost_module *m, const char *name, size_t *size_out);
void elfhost_symtab_syms(const elfhost_module *m, const char *const *names,
                         void **addrs_out, size_t *sizes_out, size_t count);
int elfhost_unresolved(const elfhost_module *m);
const char *elfhost_find_addr(const void *addr, size_t *off_out);
