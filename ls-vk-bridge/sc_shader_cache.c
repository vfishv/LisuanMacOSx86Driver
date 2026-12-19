/*
 * sc_shader_cache.c - Persistent on-disk shader cache for libSC.so.
 *
 * Keys each DXIL compilation by SHA-256 of:
 *   - version tag + libSC.so (size, mtime) + effective ICD compiler flags
 *   - SCCompileArg scalar fields, SCCompileOption (8B), SCCompiler config (24B)
 *   - full DXIL bitcode payload
 *   - previous-stage shader key (for linked graphics stages)
 *   - deep SCPipeLineLayoutMapping descriptor table & shader state block
 *
 * Atomic write-via-rename + SHA-256 integrity verification ensure multi-process
 * safety and automatic self-healing on partial/corrupt files. Sandboxed macOS
 * processes without writable cache dirs fall back gracefully to no-op.
 */
#include "sc_shader_cache.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LS_SCCACHE_MAGIC      0x4343534Cu /* "LSCC" */
#define LS_SCCACHE_VERSION    1u
#define LS_SCCACHE_MAX_BLOB   (16u * 1024u * 1024u)
#define LS_SCCACHE_MIN_BLOB   0x308u
#define LS_SCCACHE_SYS_DIR    "/Library/GPUBundles/nvmtl/sccache"

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t blob_size;
    uint32_t shader_type;
    uint32_t arg60_word0_after;
    uint32_t flags;             /* bit0 = arg+0x60 word0 mutated during compile */
    uint8_t  blob_sha256_16[16];
} LsScCacheDiskHdr;

_Static_assert(sizeof(LsScCacheDiskHdr) == 40u, "header must be 40 bytes");

typedef struct {
    void    *ptr;               /* NULL = empty, (void*)1 = tombstone */
    uint8_t  key_sha256[32];
    uint8_t  is_cached_alloc;
} PtrSlot;

static pfn_sc_compile_t         g_orig_compile         = NULL;
static pfn_sc_free_info_t       g_orig_free_info       = NULL;
static pfn_sc_gen_cache_t       g_fn_gen_cache         = NULL;
static pfn_sc_load_cache_t      g_fn_load_cache        = NULL;
static pfn_sc_free_cache_t      g_fn_free_cache        = NULL;
static pfn_sc_free_cache_info_t g_fn_free_cache_info   = NULL;

static int      g_cache_enabled = 0;
static int      g_cache_trace   = 0;
static char     g_cache_dir[PATH_MAX];
static char     g_ro_cache_dir[PATH_MAX];
static uint8_t  g_salt_sha256[32];

static pthread_mutex_t g_tbl_mtx = PTHREAD_MUTEX_INITIALIZER;
static PtrSlot *g_tbl      = NULL;
static size_t   g_tbl_cap  = 0;
static size_t   g_tbl_cnt  = 0;
static size_t   g_tbl_used = 0; /* live + tombstones: prevents tombstone saturation */

static uint64_t g_hits = 0, g_misses = 0, g_bypass = 0;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

static size_t ptr_hash(const void *p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (size_t)x;
}

static void tbl_rehash_locked(void) {
    /* Only grow when live count >= cap/2; otherwise rehash at same cap to purge tombstones! */
    size_t ncap = (g_tbl_cap == 0u) ? 256u : ((g_tbl_cnt * 2u >= g_tbl_cap) ? g_tbl_cap * 2u : g_tbl_cap);
    PtrSlot *nt = (PtrSlot *)calloc(ncap, sizeof(PtrSlot));
    if (!nt) return;
    size_t mask = ncap - 1u;
    size_t live = 0u;
    for (size_t i = 0; i < g_tbl_cap; i++) {
        void *p = g_tbl[i].ptr;
        if (!p || p == (void *)1) continue;
        size_t idx = ptr_hash(p) & mask;
        while (nt[idx].ptr != NULL) idx = (idx + 1u) & mask;
        nt[idx] = g_tbl[i];
        live++;
    }
    free(g_tbl);
    g_tbl      = nt;
    g_tbl_cap  = ncap;
    g_tbl_cnt  = live;
    g_tbl_used = live;
}

static int tbl_insert(void *ptr, const uint8_t sha[32], uint8_t is_cached) {
    if (!ptr) return 0;
    int ok = 0;
    pthread_mutex_lock(&g_tbl_mtx);
    if (g_tbl_cap == 0u || (g_tbl_used + 1u) * 2u >= g_tbl_cap) {
        tbl_rehash_locked();
    }
    if (g_tbl_cap > 0u) {
        size_t mask = g_tbl_cap - 1u;
        size_t idx = ptr_hash(ptr) & mask;
        size_t first_tomb = SIZE_MAX;
        for (size_t step = 0; step < g_tbl_cap; step++) {
            void *cur = g_tbl[idx].ptr;
            if (cur == NULL) {
                if (first_tomb != SIZE_MAX) {
                    g_tbl[first_tomb].ptr = ptr;
                    memcpy(g_tbl[first_tomb].key_sha256, sha, 32u);
                    g_tbl[first_tomb].is_cached_alloc = is_cached;
                } else {
                    g_tbl[idx].ptr = ptr;
                    memcpy(g_tbl[idx].key_sha256, sha, 32u);
                    g_tbl[idx].is_cached_alloc = is_cached;
                    g_tbl_used++;
                }
                g_tbl_cnt++;
                ok = 1;
                break;
            }
            if (cur == ptr) {
                memcpy(g_tbl[idx].key_sha256, sha, 32u);
                g_tbl[idx].is_cached_alloc = is_cached;
                ok = 1;
                break;
            }
            if (cur == (void *)1 && first_tomb == SIZE_MAX) first_tomb = idx;
            idx = (idx + 1u) & mask;
        }
    }
    pthread_mutex_unlock(&g_tbl_mtx);
    return ok;
}

static int tbl_lookup(const void *ptr, uint8_t out_sha[32]) {
    if (!ptr) return 0;
    int found = 0;
    pthread_mutex_lock(&g_tbl_mtx);
    if (g_tbl_cap > 0u) {
        size_t mask = g_tbl_cap - 1u;
        size_t idx = ptr_hash(ptr) & mask;
        for (size_t step = 0; step < g_tbl_cap; step++) {
            void *cur = g_tbl[idx].ptr;
            if (cur == NULL) break;
            if (cur == ptr) {
                if (out_sha) memcpy(out_sha, g_tbl[idx].key_sha256, 32u);
                found = 1;
                break;
            }
            idx = (idx + 1u) & mask;
        }
    }
    pthread_mutex_unlock(&g_tbl_mtx);
    return found;
}

/* Returns: -1 if SCShaderInfo still referenced (+0x2c8 or +0x2c9 != 0),
 *           1 if removed from g_tbl (with *out_is_cached filled),
 *           0 if unreferenced and not tracked in g_tbl. */
static int tbl_remove_if_unreferenced(const void *info, uint8_t *out_is_cached) {
    if (!info) return 0;
    const uint8_t *b = (const uint8_t *)info;
    pthread_mutex_lock(&g_tbl_mtx);
    if (__atomic_load_n(&b[0x2c8], __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&b[0x2c9], __ATOMIC_ACQUIRE) != 0u) {
        pthread_mutex_unlock(&g_tbl_mtx);
        return -1;
    }
    int found = 0;
    if (g_tbl_cap > 0u) {
        size_t mask = g_tbl_cap - 1u;
        size_t idx = ptr_hash(info) & mask;
        for (size_t step = 0; step < g_tbl_cap; step++) {
            void *cur = g_tbl[idx].ptr;
            if (cur == NULL) break;
            if (cur == info) {
                if (out_is_cached) *out_is_cached = g_tbl[idx].is_cached_alloc;
                g_tbl[idx].ptr = (void *)1;
                g_tbl_cnt--;
                found = 1;
                break;
            }
            idx = (idx + 1u) & mask;
        }
    }
    pthread_mutex_unlock(&g_tbl_mtx);
    return found;
}

static void mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0u || len >= sizeof tmp) return;
    memcpy(tmp, path, len + 1u);
    for (size_t i = 1u; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            (void)mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

/* Real probe-write (mirrors NVMTLLibraryLoad.m): macOS Seatbelt sandboxes such as
 * WindowServer report access(W_OK) == 0 on /Library/GPUBundles/nvmtl/sccache while
 * denying open(O_CREAT) inside it. A real create+unlink probe reliably detects writability. */
static int dir_probe_writable(const char *path) {
    if (!path || !path[0]) return 0;
    char probe[PATH_MAX];
    int n = snprintf(probe, sizeof probe, "%s/.ls_sccache_probe.%d.%lx",
                     path, (int)getpid(), (unsigned long)pthread_self());
    if (n <= 0 || (size_t)n >= sizeof probe) return 0;
    int fd = open(probe, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0644);
    if (fd < 0) return 0;
    close(fd);
    (void)unlink(probe);
    return 1;
}

static int try_prepare_dir(const char *cand, char out[PATH_MAX]) {
    if (!cand || !cand[0]) return 0;
    snprintf(out, PATH_MAX, "%s", cand);
    mkdir_p(out);
    if (dir_probe_writable(out)) return 1;
    out[0] = '\0';
    return 0;
}

/* Try the process's per-user Darwin cache folder (confstr(_CS_DARWIN_USER_CACHE_DIR)),
 * preferring the named <progname>/lisuan-vk-sc subdir that WindowServer's Seatbelt profile allows. */
static int try_prepare_darwin_user_cache(char out[PATH_MAX]) {
    char ucd[PATH_MAX];
    size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, ucd, sizeof ucd);
    if (n == 0u || n > sizeof ucd || !ucd[0]) return 0;
    size_t ulen = strlen(ucd);
    while (ulen > 1u && ucd[ulen - 1u] == '/') ucd[--ulen] = '\0';
    const char *prog = getprogname();
    char cand[PATH_MAX];
    if (prog && prog[0]) {
        snprintf(cand, sizeof cand, "%s/%s/lisuan-vk-sc", ucd, prog);
        if (try_prepare_dir(cand, out)) return 1;
    }
    snprintf(cand, sizeof cand, "%s/lisuan-vk-sc", ucd);
    return try_prepare_dir(cand, out);
}

static int dir_is_trusted_sys_cache(const char *path, int want_write) {
    if (!path || !path[0]) return 0;
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    /* Anti-poisoning: must be owned by _windowserver (88) or root (0) with no g+w / o+w. */
    if (st.st_uid != 88u && st.st_uid != 0u) return 0;
    if ((st.st_mode & 0022u) != 0u) return 0;
    if (want_write) {
        return (st.st_uid == geteuid() && dir_probe_writable(path));
    }
    return (access(path, R_OK | X_OK) == 0);
}

static void hash_str(CC_SHA256_CTX *ctx, const char *tag, const char *val) {
    uint32_t tl = (uint32_t)strlen(tag);
    CC_SHA256_Update(ctx, &tl, 4u);
    CC_SHA256_Update(ctx, tag, tl);
    uint32_t vl = val ? (uint32_t)strlen(val) : 0u;
    CC_SHA256_Update(ctx, &vl, 4u);
    if (vl) CC_SHA256_Update(ctx, val, vl);
}

void ls_sccache_init(const char *libsc_path,
                     pfn_sc_compile_t         orig_compile,
                     pfn_sc_free_info_t       orig_free_info,
                     pfn_sc_gen_cache_t       fn_gen_cache,
                     pfn_sc_load_cache_t      fn_load_cache,
                     pfn_sc_free_cache_t      fn_free_cache,
                     pfn_sc_free_cache_info_t fn_free_cache_info) {
    g_orig_compile       = orig_compile;
    g_orig_free_info     = orig_free_info;
    g_fn_gen_cache       = fn_gen_cache;
    g_fn_load_cache      = fn_load_cache;
    g_fn_free_cache      = fn_free_cache;
    g_fn_free_cache_info = fn_free_cache_info;

    const char *dis = getenv("LS_VK_DISABLE_SC_CACHE");
    if (dis && strcmp(dis, "1") == 0) {
        g_cache_enabled = 0;
        return;
    }
    if (!orig_compile || !orig_free_info || !fn_gen_cache ||
        !fn_load_cache || !fn_free_cache || !fn_free_cache_info) {
        g_cache_enabled = 0;
        return;
    }

    const char *tr = getenv("LS_VK_CACHE_TRACE");
    g_cache_trace = (tr && tr[0] && strcmp(tr, "0") != 0) ? 1 : 0;

    /* Two-tier cache directory selection (real probe-write verified against Seatbelt sandboxes):
     *   - Explicit LS_VK_CACHE_DIR: writable if probe-write succeeds, else read-only lookup if readable.
     *   - _windowserver (UID 88): try trusted /Library/GPUBundles/nvmtl/sccache for write; if Seatbelt
     *     denies writes there (macOS 26), fall back to _CS_DARWIN_USER_CACHE_DIR/<progname>/lisuan-vk-sc
     *     while still keeping /Library/GPUBundles/nvmtl/sccache as the read-only prewarmed tier.
     *   - Other system daemons (UID < 500): try per-process Darwin cache dir for write (if allowed by
     *     sandbox) plus read-only lookup in trusted /Library/GPUBundles/nvmtl/sccache.
     *   - Normal users (UID >= 500): writable ~/Library/Caches/lisuan-vk-sc (or Darwin cache / $TMPDIR),
     *     plus read-only fallback lookup in trusted /Library/GPUBundles/nvmtl/sccache when present. */
    g_cache_dir[0]    = '\0';
    g_ro_cache_dir[0] = '\0';
    const char *env_dir = getenv("LS_VK_CACHE_DIR");
    if (env_dir && env_dir[0]) {
        if (!try_prepare_dir(env_dir, g_cache_dir)) {
            g_cache_dir[0] = '\0';
            struct stat est;
            if (lstat(env_dir, &est) == 0 && S_ISDIR(est.st_mode) && access(env_dir, R_OK | X_OK) == 0) {
                snprintf(g_ro_cache_dir, sizeof g_ro_cache_dir, "%s", env_dir);
            }
        }
    } else if (geteuid() == 88u) {
        if (dir_is_trusted_sys_cache(LS_SCCACHE_SYS_DIR, 1)) {
            snprintf(g_cache_dir, sizeof g_cache_dir, "%s", LS_SCCACHE_SYS_DIR);
        } else {
            (void)try_prepare_darwin_user_cache(g_cache_dir);
            if (dir_is_trusted_sys_cache(LS_SCCACHE_SYS_DIR, 0)) {
                snprintf(g_ro_cache_dir, sizeof g_ro_cache_dir, "%s", LS_SCCACHE_SYS_DIR);
            }
        }
    } else if (geteuid() < 500u) {
        (void)try_prepare_darwin_user_cache(g_cache_dir);
        if (dir_is_trusted_sys_cache(LS_SCCACHE_SYS_DIR, 0)) {
            snprintf(g_ro_cache_dir, sizeof g_ro_cache_dir, "%s", LS_SCCACHE_SYS_DIR);
        }
    } else {
        int dir_ok = 0;
        const char *home = getenv("HOME");
        if (home && home[0]) {
            char cand[PATH_MAX];
            snprintf(cand, sizeof cand, "%s/Library/Caches/lisuan-vk-sc", home);
            dir_ok = try_prepare_dir(cand, g_cache_dir);
        }
        if (!dir_ok) {
            dir_ok = try_prepare_darwin_user_cache(g_cache_dir);
        }
        if (!dir_ok) {
            const char *tmpd = getenv("TMPDIR");
            if (tmpd && tmpd[0]) {
                char tclean[PATH_MAX], cand[PATH_MAX];
                snprintf(tclean, sizeof tclean, "%s", tmpd);
                size_t tlen = strlen(tclean);
                while (tlen > 1u && tclean[tlen - 1u] == '/') tclean[--tlen] = '\0';
                /* Chromium's GPU sandbox allows writes to $TMPDIR/TemporaryItems, not to $TMPDIR itself. */
                snprintf(cand, sizeof cand, "%s/TemporaryItems/lisuan-vk-sc", tclean);
                dir_ok = try_prepare_dir(cand, g_cache_dir);
                if (!dir_ok) {
                    snprintf(cand, sizeof cand, "%s/lisuan-vk-sc", tclean);
                    dir_ok = try_prepare_dir(cand, g_cache_dir);
                }
            }
        }
        if (!dir_ok) g_cache_dir[0] = '\0';
        if (dir_is_trusted_sys_cache(LS_SCCACHE_SYS_DIR, 0)) {
            snprintf(g_ro_cache_dir, sizeof g_ro_cache_dir, "%s", LS_SCCACHE_SYS_DIR);
        }
    }
    if (!g_cache_dir[0] && !g_ro_cache_dir[0]) {
        g_cache_enabled = 0;
        return;
    }

    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    const char *ver_tag = "LS_SCCACHE_V1_ABI20261215";
    CC_SHA256_Update(&ctx, ver_tag, (CC_LONG)strlen(ver_tag));

    struct stat st;
    if (libsc_path && stat(libsc_path, &st) == 0) {
        uint64_t meta[3] = {
            (uint64_t)st.st_size,
            (uint64_t)st.st_mtimespec.tv_sec,
            (uint64_t)st.st_mtimespec.tv_nsec
        };
        CC_SHA256_Update(&ctx, meta, sizeof meta);
    }
    hash_str(&ctx, "MAX_CRF",    getenv("LS_VK_SC_MAX_CRF"));
    hash_str(&ctx, "OPT_ALLOCA", getenv("LS_VK_SC_OPT_ALLOCA_SM"));
    hash_str(&ctx, "DIS_DP4A",   getenv("LS_VK_DISABLE_HW_DP4A"));
    CC_SHA256_Final(g_salt_sha256, &ctx);

    g_cache_enabled = 1;
    if (g_cache_trace) {
        fprintf(stderr, "[ls-sccache] enabled rw=%s ro=%s\n",
                g_cache_dir[0] ? g_cache_dir : "(none)",
                g_ro_cache_dir[0] ? g_ro_cache_dir : "(none)");
    }
}

static int compute_compile_key(const void *arg_ptr, uint8_t out_key[32]) {
    const uint8_t *arg = (const uint8_t *)arg_ptr;
    if (!arg) return 0;

    uint32_t src_type = *(const uint32_t *)(arg + 0x34u);
    const uint8_t *src = *(const uint8_t *const *)(arg + 0x38u);
    uint32_t src_size = *(const uint32_t *)(arg + 0x40u);
    if (src_type != 2u || !src || src_size == 0u || src_size > (64u * 1024u * 1024u)) {
        return 0; /* Only cache DXIL bitcode compilations */
    }

    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, g_salt_sha256, 32u);

    /* 1. arg+0x00: SCCompileOption* (8 bytes) */
    const uint8_t *opt = *(const uint8_t *const *)(arg + 0x00u);
    uint8_t tag = opt ? 1u : 0u;
    CC_SHA256_Update(&ctx, &tag, 1u);
    if (opt) CC_SHA256_Update(&ctx, opt, 8u);

    /* 2. arg+0x08..+0x23: hardware register settings & flag bytes (28 bytes) */
    CC_SHA256_Update(&ctx, arg + 0x08u, 0x1cu);

    /* 3. arg+0x28: SCCompiler* (+0x08..+0x1f = 24 bytes of API/stage flags) */
    const uint8_t *comp = *(const uint8_t *const *)(arg + 0x28u);
    tag = comp ? 1u : 0u;
    CC_SHA256_Update(&ctx, &tag, 1u);
    if (comp) CC_SHA256_Update(&ctx, comp + 0x08u, 0x18u);

    /* 4. arg+0x30..+0x37: chipId + srcType */
    CC_SHA256_Update(&ctx, arg + 0x30u, 8u);

    /* 5. arg+0x38/+0x40: full DXIL bitcode */
    CC_SHA256_Update(&ctx, &src_size, 4u);
    CC_SHA256_Update(&ctx, src, (CC_LONG)src_size);

    /* 6. arg+0x48: previous-stage SCShaderInfo* (graphics pipeline linkage) */
    const void *prev = *(const void *const *)(arg + 0x48u);
    if (prev) {
        uint8_t prev_sha[32];
        if (!tbl_lookup(prev, prev_sha)) {
            return 0; /* Unknown previous-stage provenance -> safely bypass */
        }
        tag = 1u;
        CC_SHA256_Update(&ctx, &tag, 1u);
        CC_SHA256_Update(&ctx, prev_sha, 32u);
    } else {
        tag = 0u;
        CC_SHA256_Update(&ctx, &tag, 1u);
    }

    /* 7. arg+0x50: SCPipeLineLayoutMapping* deep hash */
    const uint8_t *plm = *(const uint8_t *const *)(arg + 0x50u);
    tag = plm ? 1u : 0u;
    CC_SHA256_Update(&ctx, &tag, 1u);
    if (plm) {
        uint32_t nsets = *(const uint32_t *)(plm + 0x00u);
        const uint8_t *sets = *(const uint8_t *const *)(plm + 0x08u);
        if (nsets > 64u || (nsets > 0u && !sets)) return 0;
        CC_SHA256_Update(&ctx, &nsets, 4u);
        CC_SHA256_Update(&ctx, plm + 0x10u, 0x18u);
        for (uint32_t s = 0; s < nsets; s++) {
            const uint8_t *set = sets + (size_t)s * 0x10u;
            uint32_t nbinds = *(const uint32_t *)(set + 0x00u);
            const uint8_t *binds = *(const uint8_t *const *)(set + 0x08u);
            if (nbinds > 4096u || (nbinds > 0u && !binds)) return 0;
            CC_SHA256_Update(&ctx, &nbinds, 4u);
            for (uint32_t j = 0; j < nbinds; j++) {
                const uint8_t *b = binds + (size_t)j * 0x48u;
                CC_SHA256_Update(&ctx, b, 0x19u);
                uint32_t ca = *(const uint32_t *)(b + 0x1cu);
                const uint8_t *aa = *(const uint8_t *const *)(b + 0x20u);
                if (aa && ca) {
                    if (ca > 65536u) return 0;
                    uint8_t t = 0xa1u;
                    CC_SHA256_Update(&ctx, &t, 1u);
                    CC_SHA256_Update(&ctx, &ca, 4u);
                    CC_SHA256_Update(&ctx, aa, (CC_LONG)((size_t)ca * 0x10u));
                }
                uint32_t cb = *(const uint32_t *)(b + 0x28u);
                const uint8_t *ab = *(const uint8_t *const *)(b + 0x30u);
                if (ab && cb) {
                    if (cb > 65536u) return 0;
                    uint8_t t = 0xb2u;
                    CC_SHA256_Update(&ctx, &t, 1u);
                    CC_SHA256_Update(&ctx, &cb, 4u);
                    CC_SHA256_Update(&ctx, ab, (CC_LONG)((size_t)cb * 0x18u));
                }
                uint32_t cc = *(const uint32_t *)(b + 0x40u);
                const uint8_t *ac = *(const uint8_t *const *)(b + 0x38u);
                if (ac && cc) {
                    if (cc > 65536u) return 0;
                    uint8_t t = 0xc3u;
                    CC_SHA256_Update(&ctx, &t, 1u);
                    CC_SHA256_Update(&ctx, &cc, 4u);
                    CC_SHA256_Update(&ctx, ac, (CC_LONG)((size_t)cc * 0x18u));
                }
            }
        }
    }

    /* 8. arg+0x60: shader state key block (0x10c = 268 bytes) */
    const uint8_t *st60 = *(const uint8_t *const *)(arg + 0x60u);
    tag = st60 ? 1u : 0u;
    CC_SHA256_Update(&ctx, &tag, 1u);
    if (st60) CC_SHA256_Update(&ctx, st60, 0x10cu);

    /* 9. arg+0x68..+0xaf (72 bytes), excluding monotonic ShaderID at +0x84 */
    uint8_t tail[0x48];
    memcpy(tail, arg + 0x68u, sizeof tail);
    memset(tail + (0x84u - 0x68u), 0, 4u);
    CC_SHA256_Update(&ctx, tail, sizeof tail);

    CC_SHA256_Final(out_key, &ctx);
    return 1;
}

static void key_to_paths(const char *base_dir, const uint8_t key[32],
                         char shard[PATH_MAX], char path[PATH_MAX]) {
    static const char hex[] = "0123456789abcdef";
    char h[65];
    for (int i = 0; i < 32; i++) {
        h[i * 2]     = hex[key[i] >> 4];
        h[i * 2 + 1] = hex[key[i] & 0xf];
    }
    h[64] = '\0';
    snprintf(shard, PATH_MAX, "%s/%c%c", base_dir, h[0], h[1]);
    snprintf(path, PATH_MAX, "%s/%c%c/%s.scbin", base_dir, h[0], h[1], h);
}

static int read_all_fd(int fd, uint8_t *buf, size_t n) {
    size_t done = 0;
    while (done < n) {
        ssize_t r = read(fd, buf + done, n - done);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return -1;
        done += (size_t)r;
    }
    return 0;
}

static int write_all_fd(int fd, const uint8_t *buf, size_t n) {
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, buf + done, n - done);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        done += (size_t)w;
    }
    return 0;
}

static int try_load_from_disk(const char *path, void *arg_ptr, const uint8_t key[32], int allow_unlink) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)(sizeof(LsScCacheDiskHdr) + LS_SCCACHE_MIN_BLOB) ||
        st.st_size > (off_t)(sizeof(LsScCacheDiskHdr) + LS_SCCACHE_MAX_BLOB)) {
        close(fd);
        if (allow_unlink) (void)unlink(path);
        return 0;
    }

    LsScCacheDiskHdr hdr;
    if (read_all_fd(fd, (uint8_t *)&hdr, sizeof hdr) != 0 ||
        hdr.magic != LS_SCCACHE_MAGIC ||
        hdr.version != LS_SCCACHE_VERSION ||
        hdr.blob_size < LS_SCCACHE_MIN_BLOB ||
        hdr.blob_size > LS_SCCACHE_MAX_BLOB ||
        (off_t)(sizeof hdr + hdr.blob_size) != st.st_size) {
        close(fd);
        if (allow_unlink) (void)unlink(path);
        return 0;
    }

    uint8_t *blob = (uint8_t *)malloc(hdr.blob_size);
    if (!blob) { close(fd); return 0; }
    if (read_all_fd(fd, blob, hdr.blob_size) != 0) {
        free(blob); close(fd); if (allow_unlink) (void)unlink(path); return 0;
    }
    close(fd);

    uint32_t inner_sz = *(const uint32_t *)(blob + 4u);
    uint8_t digest[32];
    CC_SHA256(blob, (CC_LONG)hdr.blob_size, digest);
    if (inner_sz != hdr.blob_size || memcmp(digest, hdr.blob_sha256_16, 16u) != 0) {
        free(blob);
        if (allow_unlink) (void)unlink(path);
        return 0;
    }

    void *info = g_fn_load_cache(blob);
    free(blob);
    if (!info) {
        if (allow_unlink) (void)unlink(path);
        return 0;
    }

    /* Defensively clear libvulkan_gf.so ownership flags on freshly deserialized
     * SCShaderInfo (+0x2c8 = device cache, +0x2c9 = gf_shader). */
    ((uint8_t *)info)[0x2c8] = 0u;
    ((uint8_t *)info)[0x2c9] = 0u;

    if (!tbl_insert(info, key, 1u)) {
        g_fn_free_cache_info(info);
        return 0;
    }
    uint8_t *arg = (uint8_t *)arg_ptr;
    if (hdr.flags & 1u) {
        uint32_t *st60 = *(uint32_t **)(arg + 0x60u);
        if (st60) *st60 = hdr.arg60_word0_after;
    }
    *(void **)(arg + 0x58u) = info;
    return 1;
}

static void save_to_disk(const char *shard, const char *path, const void *info,
                         int arg60_mutated, uint32_t arg60_after) {
    void *blob = g_fn_gen_cache(info);
    if (!blob) return;
    uint32_t bsz = *(const uint32_t *)((const uint8_t *)blob + 4u);
    if (bsz < LS_SCCACHE_MIN_BLOB || bsz > LS_SCCACHE_MAX_BLOB) {
        g_fn_free_cache(blob);
        return;
    }

    LsScCacheDiskHdr hdr;
    memset(&hdr, 0, sizeof hdr);
    hdr.magic             = LS_SCCACHE_MAGIC;
    hdr.version           = LS_SCCACHE_VERSION;
    hdr.blob_size         = bsz;
    hdr.shader_type       = *(const uint32_t *)((const uint8_t *)info + 0x04u);
    hdr.arg60_word0_after = arg60_after;
    hdr.flags             = arg60_mutated ? 1u : 0u;
    uint8_t digest[32];
    CC_SHA256(blob, (CC_LONG)bsz, digest);
    memcpy(hdr.blob_sha256_16, digest, 16u);

    (void)mkdir(shard, 0755);
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s.tmp.%d.%lx", path, (int)getpid(), (unsigned long)pthread_self());
    int fd = open(tmp, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd >= 0) {
        int ok = (write_all_fd(fd, (const uint8_t *)&hdr, sizeof hdr) == 0 &&
                  write_all_fd(fd, (const uint8_t *)blob, bsz) == 0);
        close(fd);
        if (ok) {
            if (rename(tmp, path) != 0) (void)unlink(tmp);
        } else {
            (void)unlink(tmp);
        }
    }
    g_fn_free_cache(blob);
}

int ls_sccache_compile_hook(void *arg) {
    if (!g_cache_enabled) return g_orig_compile(arg);

    uint8_t key[32];
    if (!compute_compile_key(arg, key)) {
        __atomic_fetch_add(&g_bypass, 1u, __ATOMIC_RELAXED);
        return g_orig_compile(arg);
    }

    char shard[PATH_MAX], path[PATH_MAX];
    int hit_ok = 0;
    double t0 = g_cache_trace ? mono_ms() : 0.0;
    if (g_cache_dir[0]) {
        key_to_paths(g_cache_dir, key, shard, path);
        hit_ok = try_load_from_disk(path, arg, key, 1);
    }
    if (!hit_ok && g_ro_cache_dir[0] && strcmp(g_ro_cache_dir, g_cache_dir) != 0) {
        char ro_shard[PATH_MAX], ro_path[PATH_MAX];
        key_to_paths(g_ro_cache_dir, key, ro_shard, ro_path);
        hit_ok = try_load_from_disk(ro_path, arg, key, 0);
    }
    if (hit_ok) {
        uint64_t h = __atomic_add_fetch(&g_hits, 1u, __ATOMIC_RELAXED);
        if (g_cache_trace) {
            void *info = *(void **)((uint8_t *)arg + 0x58u);
            uint32_t stype = info ? *(uint32_t *)((uint8_t *)info + 0x04u) : 99u;
            uint32_t csz   = info ? *(uint32_t *)((uint8_t *)info + 0x1d0u) : 0u;
            fprintf(stderr, "[ls-sccache] HIT  #%llu stage=%u code=%uB %.3f ms\n",
                    (unsigned long long)h, stype, csz, mono_ms() - t0);
        }
        return 0;
    }

    uint32_t *st60 = *(uint32_t **)((uint8_t *)arg + 0x60u);
    uint32_t st60_before = st60 ? *st60 : 0u;
    int rc = g_orig_compile(arg);
    if (rc == 0) {
        void *info = *(void **)((uint8_t *)arg + 0x58u);
        if (info) {
            uint32_t st60_after = st60 ? *st60 : 0u;
            int mut = (st60 != NULL && st60_after != st60_before) ? 1 : 0;
            tbl_insert(info, key, 0u);
            if (g_cache_dir[0]) {
                save_to_disk(shard, path, info, mut, st60_after);
            }
            uint64_t m = __atomic_add_fetch(&g_misses, 1u, __ATOMIC_RELAXED);
            if (g_cache_trace) {
                uint32_t stype = *(uint32_t *)((uint8_t *)info + 0x04u);
                uint32_t csz   = *(uint32_t *)((uint8_t *)info + 0x1d0u);
                fprintf(stderr, "[ls-sccache] MISS #%llu stage=%u code=%uB %.3f ms\n",
                        (unsigned long long)m, stype, csz, mono_ms() - t0);
            }
        }
    }
    return rc;
}

int ls_sccache_free_info_hook(void *info) {
    if (!info) return 0;
    if (!g_cache_enabled) return g_orig_free_info(info);

    /*
     * Mirror libSC.so SCFreeShaderInfo() ownership guard (SCShaderInfo+0x2c8 / +0x2c9):
     *   +0x2c8: held by libvulkan_gf.so device in-memory shader cache (gf_DestroyDevice clears)
     *   +0x2c9: held by a live gf_shader (gf_shader_unref clears)
     * While either byte is non-zero, real SCFreeShaderInfo() returns 0 without freeing.
     * Removing from g_tbl or calling SCFreeCacheShaderInfo() while +0x2c8/+0x2c9 is set
     * causes immediate use-after-free on device cache reuse and double-free / wrong-free
     * inside SCFreeShaderInfo() on gf_DestroyDevice.
     */
    uint8_t is_cached = 0u;
    int rc = tbl_remove_if_unreferenced(info, &is_cached);
    if (rc < 0) {
        return 0;
    }
    if (rc > 0 && is_cached) {
        g_fn_free_cache_info(info);
        return 0;
    }
    return g_orig_free_info(info);
}
