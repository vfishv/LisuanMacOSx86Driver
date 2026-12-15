/*
 * sc_shader_cache.h - Persistent disk shader cache for libSC.so
 *
 * Bridges libSC.so's native serialization exports (SCGenShaderCache /
 * SCLoadShaderCache / SCFreeShaderCache / SCFreeCacheShaderInfo) into
 * ls-vk-bridge so Vulkan & Metal-over-Vulkan apps avoid re-running the
 * LLVM backend across cold restarts.
 *
 * Environment controls:
 *   LS_VK_DISABLE_SC_CACHE=1  Disable persistent shader cache completely.
 *   LS_VK_CACHE_DIR=<path>    Override cache directory (default:
 *                             ~/Library/Caches/lisuan-vk-sc, falling back to
 *                             $TMPDIR/lisuan-vk-sc for sandboxed processes).
 *   LS_VK_CACHE_TRACE=1       Log per-shader HIT/MISS timings to stderr.
 */
#ifndef LS_SC_SHADER_CACHE_H
#define LS_SC_SHADER_CACHE_H

#include <stddef.h>
#include <stdint.h>

typedef int   (*pfn_sc_compile_t)(void *arg);
typedef int   (*pfn_sc_free_info_t)(void *info);
typedef void *(*pfn_sc_gen_cache_t)(const void *info);
typedef void *(*pfn_sc_load_cache_t)(const void *blob);
typedef void  (*pfn_sc_free_cache_t)(void *blob);
typedef void  (*pfn_sc_free_cache_info_t)(void *info);

void ls_sccache_init(const char *libsc_path,
                     pfn_sc_compile_t         orig_compile,
                     pfn_sc_free_info_t       orig_free_info,
                     pfn_sc_gen_cache_t       fn_gen_cache,
                     pfn_sc_load_cache_t      fn_load_cache,
                     pfn_sc_free_cache_t      fn_free_cache,
                     pfn_sc_free_cache_info_t fn_free_cache_info);

int ls_sccache_compile_hook(void *arg);
int ls_sccache_free_info_hook(void *info);

#endif /* LS_SC_SHADER_CACHE_H */
