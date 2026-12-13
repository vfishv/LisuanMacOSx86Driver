/*
 * lnxlibc.c - glibc (x86-64) entry points whose ABI differs from macOS libc, translated.
 *
 * Adapted from NullMoth nvidia-macos-driver (plugin/dlss/lnxlibc.c)
 * Author: NullMoth Systems (Copyright (c) 2026 NullMoth Systems)
 * License: PolyForm Noncommercial 1.0.0 (personal / research use only)
 * Extended for Lisuan libvulkan_gf.so + libSC.so (fortify _chk, libtinfo stubs,
 * pthread_condattr_setclock, ppoll, malloc_usable_size, glibc C++ seekg alias).
 */
#include "lnxlibc.h"
#include "elfhost.h"

#include <crt_externs.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fenv.h>
#include <fnmatch.h>
#include <iconv.h>
#include <malloc/malloc.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <sched.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

static int g_trace_l = -1;
#define LLOG(...) do { if (g_trace_l < 0) g_trace_l = getenv("ELFHOST_TRACE") != NULL; \
                       if (g_trace_l) fprintf(stderr, "[lnxlibc] " __VA_ARGS__); } while (0)

typedef struct ent { const void *key; void *obj; struct ent *next; } ent;
static ent *g_map[8192];
static pthread_mutex_t g_map_lock = PTHREAD_MUTEX_INITIALIZER;
static void *obj_get(const void *k, size_t size, void (*init)(void *), void (*initk)(void *, const void *)) {
    size_t h = ((uintptr_t)k >> 3) & 8191;
    pthread_mutex_lock(&g_map_lock);
    ent *e = g_map[h];
    while (e && e->key != k) e = e->next;
    if (!e) {
        e = malloc(sizeof *e); e->key = k; e->obj = calloc(1, size);
        if (initk) initk(e->obj, k); else if (init) init(e->obj);
        e->next = g_map[h]; g_map[h] = e;
    }
    pthread_mutex_unlock(&g_map_lock);
    return e->obj;
}
void *lnx_obj(const void *k, size_t size, void (*init)(void *)) { return obj_get(k, size, init, NULL); }
static void lnx_obj_drop(const void *k) {
    size_t h = ((uintptr_t)k >> 3) & 8191;
    pthread_mutex_lock(&g_map_lock);
    for (ent **pp = &g_map[h]; *pp; pp = &(*pp)->next)
        if ((*pp)->key == k) { ent *e = *pp; *pp = e->next; free(e->obj); free(e); break; }
    pthread_mutex_unlock(&g_map_lock);
}

static void mtx_from_linux(void *p, const void *k) {
    int kind = ((const int *)k)[4] & 3;
    pthread_mutexattr_t a; pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, kind == 1 ? PTHREAD_MUTEX_RECURSIVE : kind == 2 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL);
    pthread_mutex_init(p, &a); pthread_mutexattr_destroy(&a);
}
static void cond_default(void *p) { pthread_cond_init(p, NULL); }
static void rw_default(void *p) { pthread_rwlock_init(p, NULL); }
static void mattr_default(void *p) { pthread_mutexattr_init(p); }
static void tattr_default(void *p) { pthread_attr_init(p); pthread_attr_setstacksize(p, 8u << 20); }

#define MTX(m) ((pthread_mutex_t *)obj_get((m), sizeof(pthread_mutex_t), NULL, mtx_from_linux))
#define CND(c) ((pthread_cond_t *)lnx_obj((c), sizeof(pthread_cond_t), cond_default))
#define RWL(l) ((pthread_rwlock_t *)lnx_obj((l), sizeof(pthread_rwlock_t), rw_default))
#define MAT(a) ((pthread_mutexattr_t *)lnx_obj((a), sizeof(pthread_mutexattr_t), mattr_default))
#define TAT(a) ((pthread_attr_t *)lnx_obj((a), sizeof(pthread_attr_t), tattr_default))

static int s_mutexattr_init(void *a) { (void)MAT(a); return 0; }
static int s_mutexattr_destroy(void *a) { lnx_obj_drop(a); return 0; }
static int s_mutexattr_settype(void *a, int t) {
    int mt = t == 1 ? PTHREAD_MUTEX_RECURSIVE : t == 2 ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL;
    return pthread_mutexattr_settype(MAT(a), mt);
}
static int s_mutex_init(void *m, void *a) {
    pthread_mutex_t *o = MTX(m); pthread_mutex_destroy(o);
    return pthread_mutex_init(o, a ? MAT(a) : NULL);
}
static int s_mutex_destroy(void *m) { pthread_mutex_destroy(MTX(m)); lnx_obj_drop(m); return 0; }
static int s_mutex_lock(void *m) { return pthread_mutex_lock(MTX(m)); }
static int s_mutex_unlock(void *m) { return pthread_mutex_unlock(MTX(m)); }
static int s_mutex_trylock(void *m) { return pthread_mutex_trylock(MTX(m)) == EBUSY ? 16 : 0; }
static int s_mutex_timedlock(void *m, const struct timespec *abs_to) {
    (void)abs_to;
    return pthread_mutex_lock(MTX(m));
}
static int s_condattr_init(void *a) { (void)a; return 0; }
static int s_condattr_destroy(void *a) { (void)a; return 0; }
static int s_condattr_setclock(void *a, int clk) { (void)a; (void)clk; return 0; }
static int s_cond_init(void *c, void *a) { (void)a; pthread_cond_t *o = CND(c); pthread_cond_destroy(o); return pthread_cond_init(o, NULL); }
static int s_cond_destroy(void *c) { pthread_cond_destroy(CND(c)); lnx_obj_drop(c); return 0; }
static int s_cond_signal(void *c) { return pthread_cond_signal(CND(c)); }
static int s_cond_broadcast(void *c) { return pthread_cond_broadcast(CND(c)); }
static int s_cond_wait(void *c, void *m) { return pthread_cond_wait(CND(c), MTX(m)); }
static int s_cond_timedwait(void *c, void *m, const struct timespec *t) {
    int r = pthread_cond_timedwait(CND(c), MTX(m), t);
    return r == ETIMEDOUT ? 110 : r;
}
static int s_rw_init(void *l, void *a) { (void)a; (void)RWL(l); return 0; }
static int s_rw_destroy(void *l) { pthread_rwlock_destroy(RWL(l)); lnx_obj_drop(l); return 0; }
static int s_rw_rd(void *l) { return pthread_rwlock_rdlock(RWL(l)); }
static int s_rw_wr(void *l) { return pthread_rwlock_wrlock(RWL(l)); }
static int s_rw_un(void *l) { return pthread_rwlock_unlock(RWL(l)); }

static int s_attr_init(void *a) { (void)TAT(a); return 0; }
static int s_attr_destroy(void *a) { lnx_obj_drop(a); return 0; }
static int s_attr_setstacksize(void *a, size_t s) { return pthread_attr_setstacksize(TAT(a), s < (8u << 20) ? (8u << 20) : s); }
static int s_attr_setdetachstate(void *a, int d) {
    return pthread_attr_setdetachstate(TAT(a), d ? PTHREAD_CREATE_DETACHED : PTHREAD_CREATE_JOINABLE);
}
static int s_attr_sched_noop(void *a, long v) { (void)a; (void)v; return 0; }
static int s_pthread_create(pthread_t *t, void *a, void *(*fn)(void *), void *arg) {
    if (a) return pthread_create(t, TAT(a), fn, arg);
    pthread_attr_t d; tattr_default(&d); int r = pthread_create(t, &d, fn, arg); pthread_attr_destroy(&d); return r;
}
static int s_key_create(unsigned *k, void (*d)(void *)) { pthread_key_t mk; int r = pthread_key_create(&mk, d); if (!r) *k = (unsigned)mk; return r; }
static int s_key_delete(unsigned k) { return pthread_key_delete((pthread_key_t)k); }
static void *s_getspecific(unsigned k) { return pthread_getspecific((pthread_key_t)k); }
static int s_setspecific(unsigned k, const void *v) { return pthread_setspecific((pthread_key_t)k, v); }
static int s_pthread_setname_np(pthread_t t, const char *name) { (void)t; return pthread_setname_np(name); }
static int s_pthread_getaffinity_np(pthread_t t, size_t sz, uint8_t *mask) {
    (void)t; memset(mask, 0, sz);
    int n = 1; size_t l = sizeof n; sysctlbyname("hw.logicalcpu", &n, &l, NULL, 0);
    for (int i = 0; i < n && (size_t)(i / 8) < sz; i++) mask[i / 8] |= (uint8_t)(1u << (i % 8));
    return 0;
}
static int s_pthread_setaffinity_np(pthread_t t, size_t sz, const uint8_t *mask) { (void)t; (void)sz; (void)mask; return 0; }

static int s_sigset_fill(void *s) { memset(s, 0xff, 128); return 0; }
static int s_sigset_empty(void *s) { memset(s, 0, 128); return 0; }
static int s_sigmask(int how, const void *set, void *old) { (void)how; (void)set; if (old) memset(old, 0, 128); return 0; }
static int s_sigaction(int sig, const void *act, void *old) { (void)act; LLOG("sigaction(%d) not applied\n", sig); if (old) memset(old, 0, 152); return 0; }
static int s_pthread_kill(pthread_t t, int sig) { if (sig == 0) return pthread_kill(t, 0); return 0; }

typedef struct { pthread_mutex_t m; pthread_cond_t c; unsigned v; } lsem;
static void sem_default(void *p) { lsem *s = p; pthread_mutex_init(&s->m, NULL); pthread_cond_init(&s->c, NULL); }
#define SEM(s) ((lsem *)lnx_obj((s), sizeof(lsem), sem_default))
static int s_sem_init(void *s, int ps, unsigned v) { (void)ps; SEM(s)->v = v; return 0; }
static int s_sem_destroy(void *s) { lnx_obj_drop(s); return 0; }
static int s_sem_post(void *s) { lsem *x = SEM(s); pthread_mutex_lock(&x->m); x->v++; pthread_cond_signal(&x->c); pthread_mutex_unlock(&x->m); return 0; }
static int s_sem_wait(void *s) { lsem *x = SEM(s); pthread_mutex_lock(&x->m); while (!x->v) pthread_cond_wait(&x->c, &x->m); x->v--; pthread_mutex_unlock(&x->m); return 0; }
static int s_sem_trywait(void *s) {
    lsem *x = SEM(s); int r = 0; pthread_mutex_lock(&x->m);
    if (x->v) x->v--; else { errno = EAGAIN; r = -1; }
    pthread_mutex_unlock(&x->m); return r;
}

static int ncpu(void) { int n = 1; size_t l = sizeof n; sysctlbyname("hw.logicalcpu", &n, &l, NULL, 0); return n > 0 ? n : 1; }
static int s_get_nprocs(void) { return ncpu(); }
static int s_sched_getaffinity(int pid, size_t sz, uint8_t *mask) {
    (void)pid; memset(mask, 0, sz); int n = ncpu();
    for (int i = 0; i < n && (size_t)(i / 8) < sz; i++) mask[i / 8] |= (uint8_t)(1u << (i % 8));
    return 0;
}
static int s_sched_cpucount(size_t sz, const uint8_t *set) { int c = 0; for (size_t i = 0; i < sz; i++) c += __builtin_popcount(set[i]); return c; }

static long s_sysconf(int n) {
    switch (n) {
    case 0: return sysconf(_SC_ARG_MAX);       case 2: return sysconf(_SC_CLK_TCK);
    case 4: return sysconf(_SC_OPEN_MAX);      case 30: return sysconf(_SC_PAGESIZE);
    case 83: return sysconf(_SC_NPROCESSORS_CONF); case 84: return sysconf(_SC_NPROCESSORS_ONLN);
    case 85: return sysconf(_SC_PHYS_PAGES);
    default: LLOG("sysconf(%d) unknown -> EINVAL\n", n); errno = EINVAL; return -1;
    }
}

static void *s_mmap(void *a, size_t l, int prot, int fl, int fd, off_t off) {
    int m = fl & (MAP_SHARED | MAP_PRIVATE | MAP_FIXED);
    if (fl & 0x20) m |= MAP_ANON;
    if (fl & 0x4000) m |= MAP_NORESERVE;
    return mmap(a, l, prot, m, fd, off);
}

typedef struct { uint64_t dev, ino, nlink; uint32_t mode, uid, gid, pad0; uint64_t rdev; int64_t size, blksize, blocks;
                 struct timespec atim, mtim, ctim; int64_t reserved[3]; } lstat_t;
static int to_lstat(int r, const struct stat *s, lstat_t *o) {
    if (r) return r;
    memset(o, 0, sizeof *o);
    o->dev = (uint64_t)s->st_dev; o->ino = s->st_ino; o->nlink = s->st_nlink; o->mode = s->st_mode;
    o->uid = s->st_uid; o->gid = s->st_gid; o->rdev = (uint64_t)s->st_rdev; o->size = s->st_size;
    o->blksize = s->st_blksize; o->blocks = s->st_blocks;
    o->atim = s->st_atimespec; o->mtim = s->st_mtimespec; o->ctim = s->st_ctimespec;
    return 0;
}
static int s_xstat(int v, const char *p, lstat_t *o) { (void)v; struct stat s; return to_lstat(stat(p, &s), &s, o); }
static int s_lxstat(int v, const char *p, lstat_t *o) { (void)v; struct stat s; return to_lstat(lstat(p, &s), &s, o); }
static int s_fxstat(int v, int fd, lstat_t *o) { (void)v; struct stat s; return to_lstat(fstat(fd, &s), &s, o); }
static int s_stat(const char *p, lstat_t *o) { struct stat s; return to_lstat(stat(p, &s), &s, o); }
static int s_lstat(const char *p, lstat_t *o) { struct stat s; return to_lstat(lstat(p, &s), &s, o); }
static int s_fstat(int fd, lstat_t *o) { struct stat s; return to_lstat(fstat(fd, &s), &s, o); }

typedef struct { int64_t type, bsize; uint64_t blocks, bfree, bavail, files, ffree; int32_t fsid[2];
                 int64_t namelen, frsize, flags, spare[4]; } lstatfs_t;
static int s_statfs(const char *p, lstatfs_t *o) {
    struct statfs s; if (statfs(p, &s)) return -1;
    memset(o, 0, sizeof *o);
    o->bsize = s.f_bsize; o->frsize = s.f_bsize; o->blocks = s.f_blocks; o->bfree = s.f_bfree; o->bavail = s.f_bavail;
    o->files = s.f_files; o->ffree = s.f_ffree; o->namelen = 255;
    o->type = 0x01021994;
    return 0;
}

typedef struct { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[256]; } ldirent;
static void *s_readdir(DIR *d) {
    static _Thread_local ldirent out;
    struct dirent *e = readdir(d);
    if (!e) return NULL;
    out.ino = e->d_ino; out.off = 0; out.reclen = sizeof out; out.type = e->d_type;
    snprintf(out.name, sizeof out.name, "%s", e->d_name);
    return &out;
}

typedef struct { char *name, *passwd; uint32_t uid, gid; char *gecos, *dir, *shell; } lpasswd;
static int pw_copy(struct passwd *m, lpasswd *o, char *buf, size_t n, lpasswd **res) {
    char *p = buf, *e = buf + n;
    const char *src[5] = { m->pw_name, m->pw_passwd, m->pw_gecos, m->pw_dir, m->pw_shell };
    char **dst[5] = { &o->name, &o->passwd, &o->gecos, &o->dir, &o->shell };
    for (int i = 0; i < 5; i++) {
        size_t l = strlen(src[i] ? src[i] : "") + 1;
        if (p + l > e) { *res = NULL; return 34; }
        memcpy(p, src[i] ? src[i] : "", l); *dst[i] = p; p += l;
    }
    o->uid = m->pw_uid; o->gid = m->pw_gid; *res = o; return 0;
}
static int s_getpwuid_r(uint32_t uid, lpasswd *o, char *buf, size_t n, lpasswd **res) {
    struct passwd mp, *mr; char mb[4096];
    if (getpwuid_r(uid, &mp, mb, sizeof mb, &mr) || !mr) { *res = NULL; return 0; }
    return pw_copy(mr, o, buf, n, res);
}
static int s_getpwnam_r(const char *nm, lpasswd *o, char *buf, size_t n, lpasswd **res) {
    struct passwd mp, *mr; char mb[4096];
    if (getpwnam_r(nm, &mp, mb, sizeof mb, &mr) || !mr) { *res = NULL; return 0; }
    return pw_copy(mr, o, buf, n, res);
}

static int s_uname(char (*o)[65]) {
    struct utsname u; if (uname(&u)) return -1;
    memset(o, 0, 6 * 65);
    snprintf(o[0], 65, "Linux");
    snprintf(o[1], 65, "%s", u.nodename); snprintf(o[2], 65, "6.0.0"); snprintf(o[3], 65, "%s", u.version);
    snprintf(o[4], 65, "x86_64");
    return 0;
}

static void fenv_default(void *p) { fegetenv(p); }
static int s_fegetenv(void *e) { return fegetenv(lnx_obj(e, sizeof(fenv_t), fenv_default)); }
static int s_fesetenv(const void *e) {
    if (e == (const void *)-1) return fesetenv(FE_DFL_ENV);
    return fesetenv(lnx_obj(e, sizeof(fenv_t), fenv_default));
}

typedef struct { size_t v[10]; } lmallinfo2;
static lmallinfo2 s_mallinfo2(void) { lmallinfo2 z; memset(&z, 0, sizeof z); return z; }
typedef struct { int v[10]; } lmallinfo;
static lmallinfo s_mallinfo(void) { lmallinfo z; memset(&z, 0, sizeof z); return z; }

/*
 * Workaround for macOS x86_64 XNU bug (xnu-12377 / macOS 15.7.9 & 26.7.3):
 * _ml_fp_save_area_prealloc() tail-jumps into _fpnoextflt(), which executes
 * `fninit; ldmxcsr 0x1f80; call _vzeroall` when called while live FPU state
 * is in CPU registers (fp_valid == 0) — or on the 2nd back-to-back call inside
 * task_generate_corpse_internal() (_task_create_internal -> sub_2be890 ->
 * _task_copy_vmobjects). When a process crosses ActiveSoftMemoryLimit on a
 * demand-zero #PF mid-function (e.g. libvulkan_gf.so dxil_emit_* writing the
 * tail of a 0x830-byte dxil_instr on page P+1 while holding live pointers in
 * %xmm0/%xmm1/%xmm3), AST_LEDGER runs task_generate_corpse on the faulting
 * thread and silently zeroes %xmm0..15, causing movups to store NULL pointers
 * and SIGSEGV (cr2=0).
 *
 * Pre-faulting every 4 KiB page spanned by a Linux guest allocation BEFORE
 * returning from malloc/calloc/realloc/posix_memalign forces any demand-zero
 * #PF (and any resulting EXC_RESOURCE corpse) to occur inside the allocator
 * call, where all %xmm0..15 are caller-saved under the System V AMD64 ABI;
 * MXCSR is saved and restored around the touch.
 */
/*
 * Pre-faulting every 4 KiB page spanned by small/medium Linux guest allocations
 * (<= 64 KiB by default, covering 99.8% of allocations including 0x830-byte
 * dxil_instr structs and Mesa ralloc slabs) BEFORE returning from malloc/calloc/
 * realloc/posix_memalign forces demand-zero #PFs inside the allocator call,
 * where %xmm0..15 are caller-saved under the SysV AMD64 ABI, while preserving
 * MXCSR. Large scratch arenas (> 64 KiB, e.g. libSC.so's ~3.5 MiB compiler
 * slabs) only touch page 0 so untouched arena pages do not trigger gigabytes
 * of spurious demand-zero faults + madvise teardown. Override via
 * LS_VK_PREFAULT_MAX (bytes; 0 = page 0 only).
 */
#define LNX_PREFAULT_DEFAULT_BYTES (64u << 10)
static size_t g_prefault_max = LNX_PREFAULT_DEFAULT_BYTES;

__attribute__((constructor))
static void lnx_prefault_init(void) {
    const char *e = getenv("LS_VK_PREFAULT_MAX");
    if (e && e[0]) {
        char *end = NULL;
        unsigned long long v = strtoull(e, &end, 0);
        if (end != e) g_prefault_max = (size_t)v;
    }
}

static inline void lnx_prefault_pages(void *p, size_t sz, int zero_write) {
    if (!p || sz == 0) return;
    uint32_t mx0 = 0, mx1 = 0;
#if defined(__x86_64__)
    __asm__ volatile ("stmxcsr %0" : "=m"(mx0));
#endif
    volatile unsigned char *b = (volatile unsigned char *)p;
    uintptr_t off0 = (uintptr_t)p & 4095u;
    if (zero_write) {
        b[0] = 0;
        if (__builtin_expect(off0 + sz > 4096u, 0) && sz <= g_prefault_max) {
            for (size_t off = 4096u - off0; off < sz; off += 4096u)
                b[off] = 0;
            b[sz - 1] = 0;
        }
    } else {
        b[0] = b[0];
        if (__builtin_expect(off0 + sz > 4096u, 0) && sz <= g_prefault_max) {
            for (size_t off = 4096u - off0; off < sz; off += 4096u)
                b[off] = b[off];
            b[sz - 1] = b[sz - 1];
        }
    }
#if defined(__x86_64__)
    __asm__ volatile ("stmxcsr %0" : "=m"(mx1));
    if (__builtin_expect(mx1 != mx0, 0))
        __asm__ volatile ("ldmxcsr %0" : : "m"(mx0));
#endif
}

static void *s_malloc(size_t sz) {
    void *p = malloc(sz);
    lnx_prefault_pages(p, sz, 0);
    return p;
}

static void *s_calloc(size_t nmemb, size_t sz) {
    void *p = calloc(nmemb, sz);
    if (p && nmemb && sz && nmemb <= SIZE_MAX / sz)
        lnx_prefault_pages(p, nmemb * sz, 1);
    return p;
}

static void *s_realloc(void *ptr, size_t sz) {
    void *p = realloc(ptr, sz);
    lnx_prefault_pages(p, sz, 0);
    return p;
}

static int s_posix_memalign(void **memptr, size_t alignment, size_t sz) {
    int rc = posix_memalign(memptr, alignment, sz);
    if (rc == 0 && memptr)
        lnx_prefault_pages(*memptr, sz, 0);
    return rc;
}
static char *s_strerror_r(int e, char *b, size_t n) { strerror_r(e, b, n); return b; }
static int s_ioctl(int fd, unsigned long req, ...) { LLOG("ioctl(%d, 0x%lx) -> ENOTTY\n", fd, req); errno = ENOTTY; return -1; }
static int s_ppoll(struct pollfd *fds, nfds_t nfds, const struct timespec *tmo, const void *sigmask) {
    (void)sigmask;
    int ms = tmo ? (int)(tmo->tv_sec * 1000 + tmo->tv_nsec / 1000000) : -1;
    return poll(fds, nfds, ms);
}
static int s_memfd_create(const char *name, unsigned int flags) {
    (void)name; (void)flags;
    char tmpl[] = "/tmp/ls_memfd_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd >= 0) unlink(tmpl);
    return fd;
}

/* glibc fortify / assert / tinfo shims */
static void s_abort(void) {
    void *ra = __builtin_return_address(0);
    size_t off = 0;
    const char *mn = elfhost_find_addr(ra, &off);
    fprintf(stderr, "[elfhost] ABORT called from %p (%s + 0x%zx)\n", ra, mn ? mn : "host", off);
    _exit(134);
}
static void s_stack_chk_fail(void) {
    void *ra = __builtin_return_address(0);
    size_t off = 0;
    const char *mn = elfhost_find_addr(ra, &off);
    fprintf(stderr, "[elfhost] STACK_CHK_FAIL called from %p (%s + 0x%zx)\n", ra, mn ? mn : "host", off);
    _exit(134);
}
static void s_assert_fail(const char *expr, const char *file, unsigned line, const char *fn) {
    fprintf(stderr, "[elfhost] ASSERT FAILED: %s:%u: %s: %s\n", file, line, fn ? fn : "?", expr);
    abort();
}
static int s_fprintf_chk(FILE *f, int fl, const char *fmt, ...) {
    (void)fl; va_list ap; va_start(ap, fmt); int r = vfprintf(f, fmt, ap); va_end(ap); return r;
}
static int s_vfprintf_chk(FILE *f, int fl, const char *fmt, va_list ap) { (void)fl; return vfprintf(f, fmt, ap); }
static int s_printf_chk(int fl, const char *fmt, ...) {
    (void)fl; va_list ap; va_start(ap, fmt); int r = vprintf(fmt, ap); va_end(ap); return r;
}
static char *s_fgets_chk(char *s, size_t sz, int n, FILE *f) { (void)sz; return fgets(s, n, f); }
static char *s_realpath_chk(const char *p, char *res, size_t len) { (void)len; return realpath(p, res); }
static wchar_t *s_wcscpy_chk(wchar_t *d, const wchar_t *s, size_t n) { (void)n; return wcscpy(d, s); }
static void s_longjmp_chk(jmp_buf env, int val) { longjmp(env, val); }
static char g_single_threaded = 0;

/* libtinfo stubs (LLVM/libSC terminal colors) */
static int s_setupterm(const char *t, int fd, int *err) { (void)t; (void)fd; if (err) *err = -1; return -1; }
static void *s_set_curterm(void *p) { (void)p; return NULL; }
static int s_del_curterm(void *p) { (void)p; return 0; }
static int s_tigetnum(const char *cap) { (void)cap; return -1; }

/* Temporary Stage 0 shim for Linux std::ifstream/ofstream (Linux mbstate_t=8B vs macOS 128B).
 * Production Stage 1 will load real Linux libstdc++.so.6 + libgcc_s.so.1 via elfhost. */
static void s_ifstream_ctor(void *self, const char *path, int mode) {
    (void)mode;
    LLOG("ifstream(%s) -> failbit (Stage 0 shim)\n", path ? path : "(null)");
    memset(self, 0, 0x208);
    /* Linux basic_ifstream: ios_base::_M_streambuf_state at +0x120 -> ios_base::failbit (4) */
    *(uint32_t *)((uint8_t *)self + 0x120) = 4;
}
static void s_ifstream_dtor(void *self) { (void)self; }
static void s_ofstream_ctor(void *self, const char *path, int mode) {
    (void)mode;
    LLOG("ofstream(%s) -> failbit (Stage 0 shim)\n", path ? path : "(null)");
    memset(self, 0, 0x200);
    /* Linux basic_ofstream: ios_base::_M_streambuf_state at +0x118 -> ios_base::failbit (4) */
    *(uint32_t *)((uint8_t *)self + 0x118) = 4;
}
static void s_ofstream_dtor(void *self) { (void)self; }
static int s_basic_file_is_open(void *self) { (void)self; return 0; }
static void s_istream_swap(void *a, void *b) { (void)a; (void)b; }
static void *s_filebuf_move(void *a, void *b) { (void)b; return a; }
static void *s_getline_shim(void *is, void *str) {
    /* If stream has failbit set (our Stage 0 dummy ifstream), return immediately */
    if (*(uint32_t *)((uint8_t *)is + 0x120) & 4) return is;
    void *(*real_gl)(void *, void *) = (void *(*)(void *, void *))dlsym(RTLD_DEFAULT,
        "_ZSt7getlineIcSt11char_traitsIcESaIcEERSt13basic_istreamIT_T0_ES7_RNSt7__cxx1112basic_stringIS4_S5_T1_EE");
    return real_gl ? real_gl(is, str) : is;
}

/* libstdc++ once_call TLS globals */
static _Thread_local void *g_once_callable;
static _Thread_local void (*g_once_call)(void);

static unsigned short g_ctb[384]; static int32_t g_ctl[384], g_ctu[384];
static const unsigned short *g_ctb_p; static const int32_t *g_ctl_p, *g_ctu_p;
static pthread_once_t g_ct_once = PTHREAD_ONCE_INIT;
static void ct_init(void) {
    for (int i = -128; i < 256; i++) {
        int c = i < 0 ? i + 256 : i; unsigned short v = 0;
        if (c < 128) {
            if (isupper(c)) v |= 0x100; if (islower(c)) v |= 0x200; if (isalpha(c)) v |= 0x400; if (isdigit(c)) v |= 0x800;
            if (isxdigit(c)) v |= 0x1000; if (isspace(c)) v |= 0x2000; if (isprint(c)) v |= 0x4000; if (isgraph(c)) v |= 0x8000;
            if (c == ' ' || c == '\t') v |= 0x1; if (iscntrl(c)) v |= 0x2; if (ispunct(c)) v |= 0x4; if (isalnum(c)) v |= 0x8;
        }
        g_ctb[i + 128] = i < 0 ? 0 : v;
        g_ctl[i + 128] = (i >= 0 && c < 128) ? tolower(c) : i;
        g_ctu[i + 128] = (i >= 0 && c < 128) ? toupper(c) : i;
    }
    g_ctb_p = g_ctb + 128; g_ctl_p = g_ctl + 128; g_ctu_p = g_ctu + 128;
}
static const unsigned short **s_ctype_b_loc(void) { pthread_once(&g_ct_once, ct_init); return &g_ctb_p; }
static const int32_t **s_ctype_tolower_loc(void) { pthread_once(&g_ct_once, ct_init); return &g_ctl_p; }
static const int32_t **s_ctype_toupper_loc(void) { pthread_once(&g_ct_once, ct_init); return &g_ctu_p; }

static int s_net_refuse(void) { errno = EACCES; return -1; }
static int s_getaddrinfo(const char *h, const char *sv, const void *hint, void **res) { (void)h; (void)sv; (void)hint; *res = NULL; return -4; }
static void s_freeaddrinfo(void *p) { (void)p; }
static const char *s_gai_strerror(int e) { (void)e; return "network disabled"; }
static void *s_gethostbyname(const char *n) { (void)n; return NULL; }
static long s_shm_refuse(void) { errno = ENOSYS; return -1; }
static void *s_shmat(int id, const void *a, int f) { (void)id; (void)a; (void)f; errno = ENOSYS; return (void *)-1; }
static int s_tty_refuse(void) { errno = ENOTTY; return -1; }
static int s_mlock(const void *a, size_t n) { (void)a; (void)n; return 0; }
static void *s_signal(int sig, void *h) { (void)sig; (void)h; return NULL; }

static int s_fnmatch(const char *pat, const char *str, int fl) {
    int m = (fl & 1 ? FNM_PATHNAME : 0) | (fl & 2 ? FNM_NOESCAPE : 0) | (fl & 4 ? FNM_PERIOD : 0);
    return fnmatch(pat, str, m) ? 1 : 0;
}
static int s_xpg_strerror_r(int e, char *b, size_t n) { return strerror_r(e, b, n); }

static int s_alphasort(const ldirent **a, const ldirent **b) { return strcoll((*a)->name, (*b)->name); }
static int s_scandir(const char *dir, ldirent ***out, int (*filt)(const ldirent *), int (*cmp)(const ldirent **, const ldirent **)) {
    DIR *d = opendir(dir); if (!d) return -1;
    size_t n = 0, cap = 16; ldirent **v = malloc(cap * sizeof *v); struct dirent *e;
    while ((e = readdir(d))) {
        ldirent t = { e->d_ino, 0, sizeof(ldirent), e->d_type, {0} };
        snprintf(t.name, sizeof t.name, "%s", e->d_name);
        if (filt && !filt(&t)) continue;
        if (n == cap) v = realloc(v, (cap *= 2) * sizeof *v);
        v[n] = malloc(sizeof t); *v[n++] = t;
    }
    closedir(d);
    if (cmp) qsort(v, n, sizeof *v, (int (*)(const void *, const void *))cmp);
    *out = v; return (int)n;
}

static FILE *s_fopen(const char *p, const char *m) {
    if (p && strcmp(p, "arch_cmodel.ini") == 0 && m && m[0] == 'r') {
        const char *kv = getenv("LS_VK_INI_STR");
        if (kv && *kv) {
            static char s_ini_buf[4096];
            size_t off = (kv[0] == '[') ? 0 : (size_t)snprintf(s_ini_buf, sizeof s_ini_buf, "[driver_settings]\n");
            for (const char *q = kv; *q && off + 2 < sizeof s_ini_buf; q++)
                s_ini_buf[off++] = (*q == ';' || *q == ',') ? '\n' : *q;
            s_ini_buf[off++] = '\n';
            s_ini_buf[off] = '\0';
            FILE *mf = fmemopen(s_ini_buf, off, "r");
            syslog(LOG_NOTICE, "LS-VK-INI: pid=%d mem (%zu B) '%s' -> %s", (int)getpid(), off, kv, mf ? "ok" : "fail");
            fprintf(stderr, "LS-VK-INI: pid=%d mem (%zu B) '%s' -> %s\n", (int)getpid(), off, kv, mf ? "ok" : "fail");
            fflush(stderr);
            if (mf) return mf;
        }
        const char *ini = getenv("LS_VK_INI");
        if (ini && *ini) {
            FILE *rf = fopen(ini, m);
            syslog(LOG_NOTICE, "LS-VK-INI: pid=%d file '%s' -> %s", (int)getpid(), ini, rf ? "ok" : "fail");
            fprintf(stderr, "LS-VK-INI: pid=%d file '%s' -> %s\n", (int)getpid(), ini, rf ? "ok" : "fail");
            fflush(stderr);
            if (rf) return rf;
        }
    }
    if (p && strcmp(p, "/etc/os-release") == 0 && m && m[0] == 'r') {
        FILE *rf = fopen(p, m);
        if (rf) return rf;
        /* Grounding: libvulkan_gf.so loader_check_chip_support_os_for_device (0xa67e0..0xa69cf):
         *   - initializes os_name="ANY" (0xa682d), calls fopen("/etc/os-release","r") (0xa6842);
         *   - on NULL calls perror("fopen") (0xa69bf -> stderr spam) while keeping os_name="ANY";
         *   - chip_os[6] for 4c54:5006 only lists "Ubuntu", so NAME="macOS" would REJECT the GPU!
         *   - returning NAME="ANY"\n satisfies strstr(os_name,"ANY") (0xa692e) for all 4c54:5000..5006
         *     SKUs with identical behavior to the fallback path and zero stderr noise. */
        static char s_os_release[] = "NAME=\"ANY\"\n";
        FILE *mf = fmemopen(s_os_release, sizeof(s_os_release) - 1, "r");
        LLOG("fopen(%s, %s) -> mem:%s\n", p, m, mf ? "ok" : "fail");
        if (mf) return mf;
    }
    FILE *f = fopen(p, m);
    LLOG("fopen(%s, %s) -> %s\n", p, m, f ? "ok" : "fail");
    return f;
}
static int s_access(const char *p, int m) { int r = access(p, m); LLOG("access(%s, %d) -> %d\n", p, m, r); return r; }
static DIR *s_opendir(const char *p) { DIR *d = opendir(p); LLOG("opendir(%s) -> %s\n", p, d ? "ok" : "fail"); return d; }

static const struct { const char *name; void *addr; } g_lnx[] = {
    {"pthread_mutexattr_init", (void *)s_mutexattr_init}, {"pthread_mutexattr_destroy", (void *)s_mutexattr_destroy},
    {"pthread_mutexattr_settype", (void *)s_mutexattr_settype},
    {"pthread_mutex_init", (void *)s_mutex_init}, {"pthread_mutex_destroy", (void *)s_mutex_destroy},
    {"pthread_mutex_lock", (void *)s_mutex_lock}, {"pthread_mutex_unlock", (void *)s_mutex_unlock},
    {"pthread_mutex_trylock", (void *)s_mutex_trylock}, {"pthread_mutex_timedlock", (void *)s_mutex_timedlock},
    {"pthread_condattr_init", (void *)s_condattr_init}, {"pthread_condattr_destroy", (void *)s_condattr_destroy},
    {"pthread_condattr_setclock", (void *)s_condattr_setclock},
    {"pthread_cond_init", (void *)s_cond_init}, {"pthread_cond_destroy", (void *)s_cond_destroy},
    {"pthread_cond_signal", (void *)s_cond_signal}, {"pthread_cond_broadcast", (void *)s_cond_broadcast},
    {"pthread_cond_wait", (void *)s_cond_wait}, {"pthread_cond_timedwait", (void *)s_cond_timedwait},
    {"pthread_rwlock_init", (void *)s_rw_init}, {"pthread_rwlock_destroy", (void *)s_rw_destroy},
    {"pthread_rwlock_rdlock", (void *)s_rw_rd}, {"pthread_rwlock_wrlock", (void *)s_rw_wr},
    {"pthread_rwlock_unlock", (void *)s_rw_un},
    {"pthread_attr_init", (void *)s_attr_init}, {"pthread_attr_destroy", (void *)s_attr_destroy},
    {"pthread_attr_setstacksize", (void *)s_attr_setstacksize}, {"pthread_attr_setdetachstate", (void *)s_attr_setdetachstate},
    {"pthread_attr_setinheritsched", (void *)s_attr_sched_noop}, {"pthread_attr_setschedparam", (void *)s_attr_sched_noop},
    {"pthread_attr_setschedpolicy", (void *)s_attr_sched_noop},
    {"pthread_create", (void *)s_pthread_create},
    {"pthread_key_create", (void *)s_key_create}, {"__pthread_key_create", (void *)s_key_create},
    {"pthread_key_delete", (void *)s_key_delete}, {"pthread_getspecific", (void *)s_getspecific},
    {"pthread_setspecific", (void *)s_setspecific}, {"pthread_kill", (void *)s_pthread_kill},
    {"pthread_setname_np", (void *)s_pthread_setname_np},
    {"pthread_getaffinity_np", (void *)s_pthread_getaffinity_np}, {"pthread_setaffinity_np", (void *)s_pthread_setaffinity_np},
    {"pthread_sigmask", (void *)s_sigmask}, {"sigprocmask", (void *)s_sigmask}, {"sigaction", (void *)s_sigaction},
    {"sigemptyset", (void *)s_sigset_empty}, {"sigfillset", (void *)s_sigset_fill},
    {"sem_init", (void *)s_sem_init}, {"sem_destroy", (void *)s_sem_destroy}, {"sem_post", (void *)s_sem_post},
    {"sem_wait", (void *)s_sem_wait}, {"sem_trywait", (void *)s_sem_trywait},
    {"get_nprocs", (void *)s_get_nprocs}, {"sched_getaffinity", (void *)s_sched_getaffinity},
    {"__sched_cpucount", (void *)s_sched_cpucount}, {"sysconf", (void *)s_sysconf},
    {"mmap", (void *)s_mmap}, {"mmap64", (void *)s_mmap}, {"ftruncate64", (void *)ftruncate},
    {"__xstat", (void *)s_xstat}, {"__lxstat", (void *)s_lxstat}, {"__fxstat", (void *)s_fxstat},
    {"__fxstat64", (void *)s_fxstat}, {"stat", (void *)s_stat}, {"lstat", (void *)s_lstat}, {"fstat", (void *)s_fstat},
    {"statfs", (void *)s_statfs}, {"readdir", (void *)s_readdir}, {"readdir64", (void *)s_readdir},
    {"getpwuid_r", (void *)s_getpwuid_r}, {"getpwnam_r", (void *)s_getpwnam_r}, {"uname", (void *)s_uname},
    {"fegetenv", (void *)s_fegetenv}, {"fesetenv", (void *)s_fesetenv},
    {"mallinfo", (void *)s_mallinfo}, {"mallinfo2", (void *)s_mallinfo2}, {"malloc_usable_size", (void *)malloc_size},
    {"malloc", (void *)s_malloc}, {"calloc", (void *)s_calloc}, {"realloc", (void *)s_realloc}, {"posix_memalign", (void *)s_posix_memalign},
    {"strerror_r", (void *)s_strerror_r}, {"ioctl", (void *)s_ioctl}, {"ppoll", (void *)s_ppoll},
    {"memfd_create", (void *)s_memfd_create},
    {"__assert_fail", (void *)s_assert_fail},
    {"abort", (void *)s_abort}, {"__stack_chk_fail", (void *)s_stack_chk_fail},
    {"__fprintf_chk", (void *)s_fprintf_chk}, {"__vfprintf_chk", (void *)s_vfprintf_chk},
    {"__printf_chk", (void *)s_printf_chk}, {"__fgets_chk", (void *)s_fgets_chk},
    {"__realpath_chk", (void *)s_realpath_chk}, {"__wcscpy_chk", (void *)s_wcscpy_chk},
    {"__longjmp_chk", (void *)s_longjmp_chk}, {"__libc_single_threaded", (void *)&g_single_threaded},
    {"__isoc99_sscanf", (void *)sscanf}, {"__isoc99_fscanf", (void *)fscanf},
    {"_IO_getc", (void *)getc}, {"_IO_putc", (void *)putc},
    {"__strtok_r", (void *)strtok_r}, {"fopen64", (void *)s_fopen}, {"fopen", (void *)s_fopen}, {"lseek64", (void *)lseek},
    {"access", (void *)s_access}, {"opendir", (void *)s_opendir}, {"iconv", (void *)iconv},
    {"iconv_open", (void *)iconv_open}, {"iconv_close", (void *)iconv_close},
    {"__ctype_b_loc", (void *)s_ctype_b_loc}, {"__ctype_tolower_loc", (void *)s_ctype_tolower_loc},
    {"__ctype_toupper_loc", (void *)s_ctype_toupper_loc},
    {"setupterm", (void *)s_setupterm}, {"set_curterm", (void *)s_set_curterm},
    {"del_curterm", (void *)s_del_curterm}, {"tigetnum", (void *)s_tigetnum},
    {"socket", (void *)s_net_refuse}, {"bind", (void *)s_net_refuse}, {"connect", (void *)s_net_refuse},
    {"listen", (void *)s_net_refuse}, {"accept", (void *)s_net_refuse}, {"getpeername", (void *)s_net_refuse},
    {"getsockname", (void *)s_net_refuse}, {"getsockopt", (void *)s_net_refuse}, {"setsockopt", (void *)s_net_refuse},
    {"recvfrom", (void *)s_net_refuse}, {"recvmsg", (void *)s_net_refuse}, {"sendmsg", (void *)s_net_refuse},
    {"sendto", (void *)s_net_refuse}, {"shutdown", (void *)s_net_refuse}, {"getnameinfo", (void *)s_net_refuse},
    {"getaddrinfo", (void *)s_getaddrinfo}, {"freeaddrinfo", (void *)s_freeaddrinfo},
    {"gai_strerror", (void *)s_gai_strerror}, {"gethostbyname", (void *)s_gethostbyname},
    {"shmget", (void *)s_shm_refuse}, {"shmdt", (void *)s_shm_refuse}, {"shmat", (void *)s_shmat},
    {"tcgetattr", (void *)s_tty_refuse}, {"tcsetattr", (void *)s_tty_refuse},
    {"mlock", (void *)s_mlock}, {"signal", (void *)s_signal}, {"fnmatch", (void *)s_fnmatch},
    {"__xpg_strerror_r", (void *)s_xpg_strerror_r}, {"__strdup", (void *)strdup},
    {"scandir", (void *)s_scandir}, {"alphasort", (void *)s_alphasort},
    {"clock_gettime", (void *)lnx_clock_gettime},
};

#define LNX_HT_SIZE 512u
#define LNX_HT_MASK (LNX_HT_SIZE - 1u)
static uint16_t g_lnx_ht[LNX_HT_SIZE];
static pthread_once_t g_lnx_ht_once = PTHREAD_ONCE_INIT;

static uint32_t lnx_fnv1a(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static void lnx_ht_init(void) {
    _Static_assert(sizeof g_lnx / sizeof g_lnx[0] < LNX_HT_SIZE, "LNX_HT_SIZE too small");
    for (size_t i = 0; i < sizeof g_lnx / sizeof g_lnx[0]; i++) {
        size_t slot = lnx_fnv1a(g_lnx[i].name) & LNX_HT_MASK;
        while (g_lnx_ht[slot]) slot = (slot + 1) & LNX_HT_MASK;
        g_lnx_ht[slot] = (uint16_t)(i + 1);
    }
}

void *lnx_bind(const char *name) {
    if (name[0] == '_') {
        if (name[1] == 'Z') {
            if (!strcmp(name, "_ZNSt14basic_ifstreamIcSt11char_traitsIcEEC1EPKcSt13_Ios_Openmode")) return (void *)s_ifstream_ctor;
            if (!strcmp(name, "_ZNSt14basic_ifstreamIcSt11char_traitsIcEED1Ev")) return (void *)s_ifstream_dtor;
            if (!strcmp(name, "_ZNSt14basic_ofstreamIcSt11char_traitsIcEEC1EPKcSt13_Ios_Openmode")) return (void *)s_ofstream_ctor;
            if (!strcmp(name, "_ZNSt14basic_ofstreamIcSt11char_traitsIcEED1Ev")) return (void *)s_ofstream_dtor;
            if (!strcmp(name, "_ZNKSt12__basic_fileIcE7is_openEv")) return (void *)s_basic_file_is_open;
            if (!strcmp(name, "_ZNSi4swapERSi")) return (void *)s_istream_swap;
            if (!strcmp(name, "_ZNSt13basic_filebufIcSt11char_traitsIcEEaSEOS2_")) return (void *)s_filebuf_move;
            if (!strcmp(name, "_ZSt7getlineIcSt11char_traitsIcESaIcEERSt13basic_istreamIT_T0_ES7_RNSt7__cxx1112basic_stringIS4_S5_T1_EE")) return (void *)s_getline_shim;
            if (!strcmp(name, "_ZNSi5seekgElSt12_Ios_Seekdir")) return dlsym(RTLD_DEFAULT, "_ZNSi5seekgExSt12_Ios_Seekdir");
            if (!strcmp(name, "_ZSt11__once_call")) return (void *)&g_once_call;
            if (!strcmp(name, "_ZSt15__once_callable")) return (void *)&g_once_callable;
            return NULL;
        }
        if (!strcmp(name, "__environ") || !strcmp(name, "_environ")) return _NSGetEnviron();
    }
    pthread_once(&g_lnx_ht_once, lnx_ht_init);
    size_t slot = lnx_fnv1a(name) & LNX_HT_MASK;
    for (;;) {
        uint16_t idx = g_lnx_ht[slot];
        if (!idx) return NULL;
        if (!strcmp(g_lnx[idx - 1].name, name)) return g_lnx[idx - 1].addr;
        slot = (slot + 1) & LNX_HT_MASK;
    }
}

long lnx_clock_gettime(long id, struct timespec *ts) {
    clockid_t m;
    switch (id) {
    case 0: case 5: m = CLOCK_REALTIME; break;
    case 1: case 6: case 7: m = CLOCK_MONOTONIC; break;
    case 4: m = CLOCK_MONOTONIC_RAW; break;
    case 2: m = CLOCK_PROCESS_CPUTIME_ID; break;
    case 3: m = CLOCK_THREAD_CPUTIME_ID; break;
    default: errno = EINVAL; return -1;
    }
    return clock_gettime(m, ts);
}
