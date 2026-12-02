/*
 * ls-vpu/test_va_load.c — VPU Phase 1 Stage 1A:
 *   Load official Linux VA-API driver (gf_drv_video.so) on macOS x86_64 via elfhost.c + lnxlibc.c,
 *   call __vaDriverInit_1_14(), trace every drmIoctl/ioctl/mmap call, and query supported codecs!
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <sys/mman.h>
#include "elfhost.h"
#include "lnxlibc.h"

/* Minimal libva 1.14 ABI structures (verified against gf_drv_video.so __vaDriverInit_1_14) */
typedef int VAStatus;
typedef int VAProfile;
typedef int VAEntrypoint;

typedef struct {
    int fd;
    int auth_type;
} ls_drm_state;

typedef struct {
    VAStatus (*vaTerminate)(void *ctx);
    VAStatus (*vaQueryConfigProfiles)(void *ctx, VAProfile *profile_list, int *num_profiles);
    VAStatus (*vaQueryConfigEntrypoints)(void *ctx, VAProfile profile, VAEntrypoint *entrypoint_list, int *num_entrypoints);
    void *rest[128];
} ls_va_vtable;

typedef struct {
    void *pDriverData;          /* +0x00 */
    ls_va_vtable *vtable;       /* +0x08 */
    void *vtable_glx;           /* +0x10 */
    void *vtable_egl;           /* +0x18 */
    void *vtable_tpi;           /* +0x20 */
    void *native_dpy;           /* +0x28 */
    int x11_screen;             /* +0x30 */
    uint32_t version_major;     /* +0x34 */
    uint32_t version_minor;     /* +0x38 */
    uint32_t max_profiles;      /* +0x3c */
    uint32_t max_entrypoints;   /* +0x40 */
    uint32_t max_attributes;    /* +0x44 */
    uint32_t max_image_formats; /* +0x48 */
    uint32_t max_subpic_formats;/* +0x4c */
    uint32_t max_display_attributes; /* +0x50 */
    uint32_t pad_54;            /* +0x54 */
    const char *str_vendor;     /* +0x58 */
    void *handle;               /* +0x60 */
    ls_drm_state *drm_state;    /* +0x68 (verified at 0x28d04) */
    void *glx;                  /* +0x70 */
    uint64_t display_type;      /* +0x78: VA_DISPLAY_DRM = 0x20 */
    void *vtable_wayland;       /* +0x80 */
    void *vtable_vpp;           /* +0x88 (verified at 0x289ef) */
    uint8_t pad_tail[512];
} ls_va_ctx;

/* Simple linear hash table for libdrm's drmHash* API */
typedef struct {
    unsigned long keys[1024];
    void *vals[1024];
    int used[1024];
} ls_drm_hash;

static void *my_drmHashCreate(void) { return calloc(1, sizeof(ls_drm_hash)); }
static int my_drmHashDestroy(void *t) { free(t); return 0; }
static int my_drmHashInsert(void *t, unsigned long key, void *value) {
    ls_drm_hash *h = (ls_drm_hash *)t;
    for (int i = 0; i < 1024; i++) {
        if (h->used[i] && h->keys[i] == key) { h->vals[i] = value; return 0; }
    }
    for (int i = 0; i < 1024; i++) {
        if (!h->used[i]) { h->used[i] = 1; h->keys[i] = key; h->vals[i] = value; return 0; }
    }
    return -1;
}
static int my_drmHashDelete(void *t, unsigned long key) {
    ls_drm_hash *h = (ls_drm_hash *)t;
    for (int i = 0; i < 1024; i++) {
        if (h->used[i] && h->keys[i] == key) { h->used[i] = 0; return 0; }
    }
    return -1;
}
static int my_drmHashLookup(void *t, unsigned long key, void **value) {
    ls_drm_hash *h = (ls_drm_hash *)t;
    for (int i = 0; i < 1024; i++) {
        if (h->used[i] && h->keys[i] == key) { if (value) *value = h->vals[i]; return 0; }
    }
    return -1;
}

typedef struct {
    int version_major, version_minor, version_patchlevel;
    int name_len; char *name;
    int date_len; char *date;
    int desc_len; char *desc;
} ls_drm_version;

static void *my_drmGetVersion(int fd) {
    (void)fd;
    ls_drm_version *v = (ls_drm_version *)calloc(1, sizeof(*v));
    v->version_major = 1; v->version_minor = 0; v->version_patchlevel = 0;
    v->name = strdup("lisuan"); v->name_len = 6;
    v->date = strdup("20260507"); v->date_len = 8;
    v->desc = strdup("Lisuan 7G100"); v->desc_len = 12;
    return v;
}
static void my_drmFreeVersion(void *p) {
    ls_drm_version *v = (ls_drm_version *)p;
    if (!v) return;
    free(v->name); free(v->date); free(v->desc); free(v);
}
static int g_live_mode = 0;

static int my_drmOpen(const char *name, const char *busid) {
    if (g_live_mode) {
        int fd = open("/dev/dri/renderD128", O_RDWR);
        printf("[drm] LIVE drmOpen -> /dev/dri/renderD128 fd=%d (errno=%d)\n", fd, fd < 0 ? errno : 0);
        return fd;
    }
    printf("[drm] drmOpen(name=%s, busid=%s) -> fd=42\n", name ? name : "NULL", busid ? busid : "NULL");
    return 42;
}
static int my_drmOpenWithType(const char *name, const char *busid, int type) {
    (void)type;
    return my_drmOpen(name, busid);
}
static int my_drmUnmap(void *addr, size_t size) {
    (void)addr; (void)size;
    return 0;
}

static int my_drmIoctl(int fd, unsigned long req, void *arg) {
    unsigned int nr = (unsigned int)(req & 0xffu);
    unsigned int sz = (unsigned int)((req >> 16) & 0x3fffu);
    unsigned int dir = (unsigned int)((req >> 30) & 0x3u);
    if (g_live_mode) {
        if (dir == 0 && sz == 0) return 0; /* 0-byte _IO() probe */
        /* Linux _IOC dir bits: 1=WRITE, 2=READ -> macOS _IOC: 0x80000000=WRITE, 0x40000000=READ */
        unsigned long mac_dir = 0;
        if (dir == 0) mac_dir = 0x20000000UL;
        if (dir & 1u) mac_dir |= 0x80000000UL;
        if (dir & 2u) mac_dir |= 0x40000000UL;
        unsigned long mac_req = mac_dir | ((unsigned long)sz << 16) | ((unsigned long)'d' << 8) | nr;
        int rc = ioctl(fd, mac_req, arg);
        if (rc < 0) {
            printf("[drmIoctl LIVE] fd=%d gf_cmd=0x%02x sz=%u -> ERR rc=%d errno=%d\n",
                   fd, nr >= 0x40 ? nr - 0x40 : 0, sz, rc, errno);
            return -errno;
        }
        return 0;
    }
    printf("[drmIoctl] fd=%d req=0x%08lx (dir=%u nr=0x%02x gf_cmd=0x%02x size=%u) arg=%p\n",
           fd, req, dir, nr, nr >= 0x40 ? nr - 0x40 : 0, sz, arg);

    if (nr < 0x40) return 0;
    unsigned int cmd = nr - 0x40;
    /* Respond minimally to VCMD discovery ioctls so init completes and reveals full call sequence */
    if (cmd == 0x25) { /* HANTRO_VCMD_IOCH_GET_CMDBUF_PARAMETER */
        uint8_t *pool = (uint8_t *)mmap(NULL, 9 * 1024 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        struct {
            size_t virt_cmdbuf_addr, phy_cmdbuf_addr;
            uint32_t mmu_phy_cmdbuf_addr, cmdbuf_total_size;
            uint16_t cmdbuf_unit_size;
            size_t virt_status_cmdbuf_addr, phy_status_cmdbuf_addr;
            uint32_t mmu_phy_status_cmdbuf_addr, status_cmdbuf_total_size;
            uint16_t status_cmdbuf_unit_size;
            size_t base_ddr_addr;
        } *p = arg;
        p->virt_cmdbuf_addr = (size_t)pool;
        p->phy_cmdbuf_addr = 0x1000000;
        p->cmdbuf_total_size = 4 * 1024 * 1024;
        p->cmdbuf_unit_size = 32768;
        p->virt_status_cmdbuf_addr = (size_t)(pool + 4 * 1024 * 1024);
        p->phy_status_cmdbuf_addr = 0x1400000;
        p->status_cmdbuf_total_size = 4 * 1024 * 1024;
        p->status_cmdbuf_unit_size = 32768;
        p->base_ddr_addr = 0;
        return 0;
    }
    if (cmd == 0x26) { /* HANTRO_VCMD_IOCH_GET_VCMD_PARAMETER */
        struct {
            uint16_t module_type, vcmd_core_num;
            uint16_t submodule_main_addr, submodule_dec400_addr, submodule_MMU_addr, submodule_MMUWrite_addr, submodule_axife_addr;
            uint16_t config_status_cmdbuf_id;
            uint32_t vcmd_hw_version_id;
        } *p = arg;
        printf("  -> DEC GET_VCMD_PARAMETER module_type=%u\n", p->module_type);
        p->vcmd_core_num = (p->module_type == 2 /* VCD */) ? 1 : 0;
        p->submodule_main_addr = 0x800;
        p->submodule_dec400_addr = 0xffff;
        p->submodule_MMU_addr = 0xffff;
        p->submodule_MMUWrite_addr = 0xffff;
        p->submodule_axife_addr = 0x400;
        p->config_status_cmdbuf_id = 0;
        p->vcmd_hw_version_id = 0x43421506;
        return 0;
    }
    if (cmd == 0x47) { /* HANTRO_IOCH_GET_VCMD_ENABLE (enc) */
        *(uint32_t *)arg = 1;
        return 0;
    }
    if (cmd == 0x48) { /* HANTRO_IOCH_GET_MMU_ENABLE (enc) */
        *(uint32_t *)arg = 0;
        return 0;
    }
    if (cmd == 0x40) { /* HANTRO_IOCH_GET_CMDBUF_PARAMETER (enc, 104 B) */
        uint8_t *pool = (uint8_t *)mmap(NULL, 9 * 1024 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        struct {
            uint64_t cmd_virt_addr, cmd_phy_addr, cmd_hw_addr;
            uint32_t cmd_total_size; uint16_t cmd_unit_size;
            uint64_t status_virt_addr, status_phy_addr, status_hw_addr;
            uint32_t status_total_size; uint16_t status_unit_size;
            uint64_t base_ddr_addr;
            uint64_t reg_virt_addr, reg_phy_addr, reg_hw_addr;
            uint32_t reg_total_size, reg_unit_size;
        } *p = arg;
        p->cmd_virt_addr    = (uint64_t)(uintptr_t)pool;
        p->cmd_phy_addr     = 0x2000000;
        p->cmd_hw_addr      = 0x2000000;
        p->cmd_total_size   = 4 * 1024 * 1024;
        p->cmd_unit_size    = 32768;
        p->status_virt_addr = (uint64_t)(uintptr_t)(pool + 4 * 1024 * 1024);
        p->status_phy_addr  = 0x2400000;
        p->status_hw_addr   = 0x2400000;
        p->status_total_size= 4 * 1024 * 1024;
        p->status_unit_size = 32768;
        p->base_ddr_addr    = 0;
        p->reg_virt_addr    = (uint64_t)(uintptr_t)(pool + 8 * 1024 * 1024);
        p->reg_phy_addr     = 0x2800000;
        p->reg_hw_addr      = 0x2800000;
        p->reg_total_size   = 1 * 1024 * 1024;
        p->reg_unit_size    = 32768;
        ((uint32_t *)(uintptr_t)p->reg_virt_addr)[0] = 0x90000000u;
        return 0;
    }
    if (cmd == 0x41) { /* HANTRO_IOCH_GET_VCMD_PARAMETER (enc, 56 B) */
        struct {
            uint16_t module_type, vcmd_core_num;
            uint16_t submodule_main_addr, status_main_addr;
            uint16_t submodule_dec400_addr, status_dec400_addr;
            uint16_t submodule_L2Cache_addr, status_L2Cache_addr;
            uint16_t submodule_MMU_addr[2], status_MMU_addr[2];
            uint16_t submodule_axife_addr[2], status_axife_addr[2];
            uint16_t submodule_ufbc_addr, status_ufbc_addr;
            uint32_t vcmd_hw_version_id;
            uint32_t vcmd_priority[4];
        } *p = arg;
        printf("  -> ENC GET_VCMD_PARAMETER module_type=%u\n", p->module_type);
        p->vcmd_core_num = (p->module_type == 0 || p->module_type == 1) ? 1 : 0;
        p->submodule_main_addr = 0x800; p->status_main_addr = 0;
        p->submodule_dec400_addr = 0xffff; p->submodule_L2Cache_addr = 0xffff;
        p->submodule_MMU_addr[0] = 0xffff; p->submodule_MMU_addr[1] = 0xffff;
        p->submodule_axife_addr[0] = 0x1000; p->submodule_axife_addr[1] = 0xffff;
        p->submodule_ufbc_addr = 0xffff;
        p->vcmd_hw_version_id = 0x43421506;
        return 0;
    }
    return 0;
}

static int my_drmCommandWriteRead(int fd, unsigned long drmCommandIndex, void *data, unsigned long size) {
    unsigned long req = (3UL << 30) | ((size & 0x3fffUL) << 16) | ((unsigned long)'d' << 8) | (0x40UL + drmCommandIndex);
    return my_drmIoctl(fd, req, data);
}

static void *my_memalign(size_t align, size_t size) {
    void *p = NULL;
    if (align < sizeof(void *)) align = sizeof(void *);
    if (posix_memalign(&p, align, size) != 0) return NULL;
    return p;
}
static int my_clock_nanosleep(int clockid, int flags, const struct timespec *req, struct timespec *rem) {
    (void)clockid; (void)flags;
    return nanosleep(req, rem);
}

static void *vpu_resolve(void *ctx, const char *name) {
    (void)ctx;
    if (strcmp(name, "memalign") == 0)            return (void *)my_memalign;
    if (strcmp(name, "clock_nanosleep") == 0)     return (void *)my_clock_nanosleep;
    if (strcmp(name, "drmIoctl") == 0)            return (void *)my_drmIoctl;
    if (strcmp(name, "ioctl") == 0)               return (void *)my_drmIoctl;
    if (strcmp(name, "drmCommandWriteRead") == 0) return (void *)my_drmCommandWriteRead;
    if (strcmp(name, "drmOpen") == 0)             return (void *)my_drmOpen;
    if (strcmp(name, "drmOpenWithType") == 0)     return (void *)my_drmOpenWithType;
    if (strcmp(name, "drmGetVersion") == 0)       return (void *)my_drmGetVersion;
    if (strcmp(name, "drmFreeVersion") == 0)      return (void *)my_drmFreeVersion;
    if (strcmp(name, "drmUnmap") == 0)            return (void *)my_drmUnmap;
    if (strcmp(name, "drmHashCreate") == 0)       return (void *)my_drmHashCreate;
    if (strcmp(name, "drmHashDestroy") == 0)      return (void *)my_drmHashDestroy;
    if (strcmp(name, "drmHashInsert") == 0)       return (void *)my_drmHashInsert;
    if (strcmp(name, "drmHashDelete") == 0)       return (void *)my_drmHashDelete;
    if (strcmp(name, "drmHashLookup") == 0)       return (void *)my_drmHashLookup;
    return NULL;
}

static const char *profile_name(int p) {
    switch (p) {
    case 0: return "MPEG2Simple"; case 1: return "MPEG2Main";
    case 5: return "H264Baseline"; case 6: return "H264Main"; case 7: return "H264High";
    case 13: return "H264ConstrainedBaseline";
    case 14: return "JPEGBaseline";
    case 17: return "HEVCMain"; case 18: return "HEVCMain10";
    case 19: return "VP9Profile0"; case 20: return "VP9Profile1";
    case 21: return "VP9Profile2"; case 22: return "VP9Profile3";
    case 32: return "AV1Profile0"; case 33: return "AV1Profile1";
    default: return "Other";
    }
}

static void segv_handler(int sig, siginfo_t *si, void *ucv) {
    ucontext_t *uc = (ucontext_t *)ucv;
    uint64_t rip = uc->uc_mcontext->__ss.__rip;
    size_t off = 0;
    const char *mod = elfhost_find_addr((void *)rip, &off);
    fprintf(stderr, "CRASH sig=%d addr=%p rip=0x%llx (%s + 0x%zx) rdi=0x%llx rsi=0x%llx rdx=0x%llx rax=0x%llx\n",
            sig, si->si_addr, (unsigned long long)rip, mod ? mod : "?", off,
            (unsigned long long)uc->uc_mcontext->__ss.__rdi,
            (unsigned long long)uc->uc_mcontext->__ss.__rsi,
            (unsigned long long)uc->uc_mcontext->__ss.__rdx,
            (unsigned long long)uc->uc_mcontext->__ss.__rax);
    _exit(139);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--live") == 0) g_live_mode = 1;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    const char *home = getenv("HOME");
    char so[512];
    snprintf(so, sizeof so, "%s/Downloads/Lisuan/driver-analysis/lib/usr/lib/x86_64-linux-gnu/dri/gf_drv_video.so", home ? home : ".");
    elfhost_resolver res = { .resolve = vpu_resolve };
    char err[512] = {0};
    printf("=== Loading %s via elfhost ===\n", so);
    elfhost_module *m = elfhost_load(so, &res, NULL, err, sizeof err);
    if (!m) {
        fprintf(stderr, "elfhost_load FAILED: %s\n", err);
        return 1;
    }
    printf("Loaded OK! unresolved=%d\n", elfhost_unresolved(m));

    typedef VAStatus (*va_init_fn)(ls_va_ctx *);
    va_init_fn init_fn = (va_init_fn)elfhost_sym(m, "__vaDriverInit_1_14");
    printf("__vaDriverInit_1_14 = %p\n", (void *)init_fn);
    if (!init_fn) return 2;

    ls_va_vtable vtable;
    memset(&vtable, 0, sizeof vtable);
    uint8_t vpp[512];
    memset(vpp, 0, sizeof vpp);
    int drm_fd = g_live_mode ? open("/dev/dri/renderD128", O_RDWR) : 42;
    if (drm_fd < 0) {
        fprintf(stderr, "open(/dev/dri/renderD128) failed: errno=%d\n", errno);
        return 3;
    }
    ls_drm_state dstate = { .fd = drm_fd, .auth_type = 2 };
    ls_va_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.vtable = &vtable;
    ctx.vtable_vpp = vpp;
    ctx.display_type = 0x20; /* VA_DISPLAY_DRM */
    ctx.drm_state = &dstate;

    printf("=== Calling __vaDriverInit_1_14(&ctx) ===\n");
    VAStatus st = init_fn(&ctx);
    printf("__vaDriverInit_1_14 returned %d, vendor=\"%s\", max_profiles=%u, max_entrypoints=%u\n",
           st, ctx.str_vendor ? ctx.str_vendor : "(null)", ctx.max_profiles, ctx.max_entrypoints);

    if (st == 0 && vtable.vaQueryConfigProfiles) {
        VAProfile profs[64];
        int nprof = 0;
        st = vtable.vaQueryConfigProfiles(&ctx, profs, &nprof);
        printf("vaQueryConfigProfiles -> st=%d, count=%d\n", st, nprof);
        for (int i = 0; i < nprof && i < 64; i++) {
            VAEntrypoint eps[16];
            int nep = 0;
            if (vtable.vaQueryConfigEntrypoints)
                vtable.vaQueryConfigEntrypoints(&ctx, profs[i], eps, &nep);
            printf("  profile[%2d] = %2d (%-24s) entrypoints(%d):", i, profs[i], profile_name(profs[i]), nep);
            for (int j = 0; j < nep && j < 16; j++) printf(" %d", eps[j]);
            printf("\n");
        }
    }
    return 0;
}
