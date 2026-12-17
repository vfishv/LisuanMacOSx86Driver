/*
 * ls_metal_multiproc_footprint.m — Multi-process macOS Desktop Daemon Footprint
 * Probe for Lisuan LX 7G100 (Metal 3 / NVMTLDriver + LsDRM.kext).
 *
 * Spawns N lightweight child processes strictly serially (so there is zero GPU
 * submit storm or CPU contention), holds all N live simultaneously, and measures:
 *   - debug.lsdrm_vms        (active GPU VMs & teardown cleanliness)
 *   - debug.lsdrm_bos        (active kernel BOs / process)
 *   - debug.lsdrm_vram_mb    (BAR0 CPU-visible VRAM MiB / process)
 *   - debug.lsdrm_invis_mb   (High GDDR6 VRAM MiB / process)
 *   - debug.lsdrm_umaps      (active user CPU mmap mappings / process)
 *   - Child RSS via ps       (resident RAM MiB / process, Jetsam pressure)
 *   - GPU health             (reset_count, mhb_pf, faulted deltas == 0)
 *
 * Modes:
 *   Default (Metal 3):
 *     Each child opens the Lisuan MTLDevice via MTLCopyAllDevices(), compiles a
 *     minimal render pipeline, allocates a Shared buffer + 256x256 RT, renders
 *     1 frame, and stays resident until the parent finishes sampling.
 *
 *   --bundle <path/to/NVMTLDriver> (Direct bundle A/B without installing):
 *     Each child dlopen()s a locally built NVMTLDriver binary directly, runs
 *     nvmtl_vk_init(), allocates small internal (host_visible=1) + Shared
 *     (host_visible=2) buffers, and stays resident. Allows live hardware A/B
 *     of NVMTLDriver pool/BAR0 changes without touching /Library/GPUBundles/.
 *
 * Build:
 *   xcrun clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -Wextra -Werror \
 *       -fobjc-arc tools/ls_metal_multiproc_footprint.m \
 *       -framework Foundation -framework Metal -o tools/build/ls_metal_multiproc_footprint
 *
 * Usage:
 *   ./tools/build/ls_metal_multiproc_footprint [--procs 16] [--shared-kb 64]
 *   ./tools/build/ls_metal_multiproc_footprint --procs 16 \
 *       --bundle ls-metal-plugin/build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

/* Exact prefix match of nvk_buffer (ls-metal-plugin/src/nvmtl_vk.h) with tail slack. */
typedef struct {
    void    *buf;
    void    *mem;
    void    *map;
    size_t   size;
    size_t   alloc;
    int      placed;
    void    *pool;
    size_t   poff;
    int      imported;
    int      bar1;
    size_t   moff;
    int      sparse;
    int      sysmem;
    int      mtype1;
    uint32_t reg;
    int      fresh;
    uint64_t parked_ns;
    void    *lost_mem;
    int      bind_lost;
    uint8_t  hz_ut;
    uint8_t  tiled;
    uint8_t  newly_created;
    uint64_t bda;
    uint8_t  _pad[64];
} probe_nvk_buffer;

static int64_t read_sysctl_i64(const char *name) {
    int64_t v64 = -1;
    size_t sz = sizeof(v64);
    if (sysctlbyname(name, &v64, &sz, NULL, 0) == 0) {
        if (sz == 4) return (int32_t)v64;
        return v64;
    }
    int32_t v32 = -1;
    sz = sizeof(v32);
    if (sysctlbyname(name, &v32, &sz, NULL, 0) == 0) return v32;
    return -1;
}

static int run_metal_child(int ready_fd, int hold_fd, size_t shared_bytes) {
    @autoreleasepool {
        NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
        id<MTLDevice> dev = nil;
        for (id<MTLDevice> d in devs) {
            if ([d.name containsString:@"Lisuan"]) {
                dev = d;
                break;
            }
        }
        if (!dev) {
            fprintf(stderr, "[child %d] No Lisuan MTLDevice found\n", getpid());
            return 2;
        }

        static NSString *const kSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 vs_main(uint vid [[vertex_id]], constant float4 *u [[buffer(0)]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  return float4(p[vid], 0, 1) + u[0] * 0.0;\n"
             "}\n"
             "fragment float4 fs_main() { return float4(0.25, 0.5, 0.75, 1.0); }\n";

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "[child %d] newLibrary failed: %s\n",
                    getpid(), err.localizedDescription.UTF8String);
            return 3;
        }
        MTLRenderPipelineDescriptor *pdesc = [MTLRenderPipelineDescriptor new];
        pdesc.vertexFunction = [lib newFunctionWithName:@"vs_main"];
        pdesc.fragmentFunction = [lib newFunctionWithName:@"fs_main"];
        pdesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pdesc error:&err];
        if (!pso) {
            fprintf(stderr, "[child %d] newPSO failed: %s\n",
                    getpid(), err.localizedDescription.UTF8String);
            return 4;
        }

        id<MTLBuffer> sharedBuf = [dev newBufferWithLength:shared_bytes options:MTLResourceStorageModeShared];
        if (!sharedBuf) {
            fprintf(stderr, "[child %d] newBufferWithLength(%zu) failed\n", getpid(), shared_bytes);
            return 5;
        }
        memset(sharedBuf.contents, 0, shared_bytes);

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:256
                                                                                     height:256
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:sharedBuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        char msg[192];
        int n = snprintf(msg, sizeof(msg), "OK:%s\n", dev.name.UTF8String);
        if (n <= 0 || write(ready_fd, msg, (size_t)n) != n) return 6;
        close(ready_fd);

        char hold[4];
        (void)read(hold_fd, hold, sizeof(hold));
        close(hold_fd);
        (void)rt; (void)sharedBuf; (void)pso; (void)q; (void)lib; (void)dev;
    }
    return 0;
}

static int run_bundle_child(int ready_fd, int hold_fd, const char *bundle_path, size_t shared_bytes) {
    void *hb = dlopen(bundle_path, RTLD_NOW | RTLD_LOCAL);
    if (!hb) {
        fprintf(stderr, "[child %d] dlopen(%s) failed: %s\n", getpid(), bundle_path, dlerror());
        return 2;
    }
    typedef int (*fn_init_t)(void);
    typedef int (*fn_buf_create_t)(size_t size, int host_visible, void *out);
    typedef void (*fn_buf_destroy_t)(void *b);
    typedef const char *(*fn_devname_t)(void);

    fn_init_t p_init = (fn_init_t)dlsym(hb, "nvmtl_vk_init");
    fn_buf_create_t p_create = (fn_buf_create_t)dlsym(hb, "nvmtl_vk_buffer_create");
    fn_buf_destroy_t p_destroy = (fn_buf_destroy_t)dlsym(hb, "nvmtl_vk_buffer_destroy");
    fn_devname_t p_name = (fn_devname_t)dlsym(hb, "nvmtl_vk_device_name");

    if (!p_init || !p_create || !p_destroy) {
        fprintf(stderr, "[child %d] missing nvmtl_vk_* symbols in %s\n", getpid(), bundle_path);
        return 3;
    }
    if (p_init() != 0) {
        fprintf(stderr, "[child %d] nvmtl_vk_init() failed\n", getpid());
        return 4;
    }

    /* Representative daemon buffer mix: small internal host_visible=1 + Shared host_visible=2 */
    probe_nvk_buffer b_int1, b_int2, b_shared;
    memset(&b_int1, 0, sizeof(b_int1));
    memset(&b_int2, 0, sizeof(b_int2));
    memset(&b_shared, 0, sizeof(b_shared));
    if (p_create(256, 1, &b_int1) != 0 ||
        p_create(65536, 1, &b_int2) != 0 ||
        p_create(shared_bytes, 2, &b_shared) != 0) {
        fprintf(stderr, "[child %d] nvmtl_vk_buffer_create failed\n", getpid());
        return 5;
    }
    if (b_shared.map) memset(b_shared.map, 0x5A, shared_bytes);

    const char *dname = p_name ? p_name() : "unknown";
    char msg[256];
    int n = snprintf(msg, sizeof(msg), "OK:%s|bar1=%d\n", dname ? dname : "unknown", b_shared.bar1);
    if (n <= 0 || write(ready_fd, msg, (size_t)n) != n) return 6;
    close(ready_fd);

    char hold[4];
    (void)read(hold_fd, hold, sizeof(hold));
    close(hold_fd);

    p_destroy(&b_shared);
    p_destroy(&b_int2);
    p_destroy(&b_int1);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--procs N] [--shared-kb K] [--bundle /path/to/NVMTLDriver]\n"
            "  --procs N        Number of concurrent live child processes (1..32, default 16)\n"
            "  --shared-kb K    Shared buffer size per child in KiB (default 64)\n"
            "  --bundle PATH    Direct dlopen A/B mode on a local NVMTLDriver binary\n",
            prog);
}

int main(int argc, char **argv) {
    if (argc >= 5 && strcmp(argv[1], "--child-metal") == 0) {
        return run_metal_child(atoi(argv[2]), atoi(argv[3]), (size_t)strtoull(argv[4], NULL, 10));
    }
    if (argc >= 6 && strcmp(argv[1], "--child-bundle") == 0) {
        return run_bundle_child(atoi(argv[2]), atoi(argv[3]), argv[4], (size_t)strtoull(argv[5], NULL, 10));
    }

    int n = 16;
    size_t shared_kb = 64;
    const char *bundle_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--procs") == 0 && i + 1 < argc) {
            n = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--shared-kb") == 0 && i + 1 < argc) {
            shared_kb = (size_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) {
            bundle_path = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (n < 1) n = 1;
    if (n > 32) n = 32;
    if (shared_kb < 4) shared_kb = 4;
    size_t shared_bytes = shared_kb * 1024u;

    int64_t vms0   = read_sysctl_i64("debug.lsdrm_vms");
    int64_t bos0   = read_sysctl_i64("debug.lsdrm_bos");
    int64_t vram0  = read_sysctl_i64("debug.lsdrm_vram_mb");
    int64_t invis0 = read_sysctl_i64("debug.lsdrm_invis_mb");
    int64_t umaps0 = read_sysctl_i64("debug.lsdrm_umaps");
    int64_t rst0   = read_sysctl_i64("debug.lsdrm_reset_count");
    int64_t pf0    = read_sysctl_i64("debug.lsdrm_mhb_pf");
    int64_t flt0   = read_sysctl_i64("debug.lsdrm_faulted");

    pid_t pids[32];
    int hold_w[32];
    int spawned = 0;
    int bar1_hits = 0;
    char dev_label[192] = "(unknown)";

    for (int i = 0; i < n; i++) {
        int rp[2], hp[2];
        if (pipe(rp) != 0 || pipe(hp) != 0) {
            perror("pipe");
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            close(rp[0]);
            close(hp[1]);
            char fd1[16], fd2[16], ssz[32];
            snprintf(fd1, sizeof(fd1), "%d", rp[1]);
            snprintf(fd2, sizeof(fd2), "%d", hp[0]);
            snprintf(ssz, sizeof(ssz), "%zu", shared_bytes);
            if (bundle_path) {
                execl(argv[0], argv[0], "--child-bundle", fd1, fd2, bundle_path, ssz, (char *)NULL);
            } else {
                execl(argv[0], argv[0], "--child-metal", fd1, fd2, ssz, (char *)NULL);
            }
            _exit(127);
        }
        close(rp[1]);
        close(hp[0]);

        char msg[256];
        ssize_t got = 0;
        while (got < (ssize_t)sizeof(msg) - 1) {
            ssize_t r = read(rp[0], msg + got, (size_t)((ssize_t)sizeof(msg) - 1 - got));
            if (r <= 0) break;
            got += r;
            if (memchr(msg, '\n', (size_t)got)) break;
        }
        close(rp[0]);
        msg[got] = '\0';

        if (got < 3 || strncmp(msg, "OK:", 3) != 0) {
            fprintf(stderr, "Child %d (pid %d) failed to become ready\n", i, pid);
            close(hp[1]);
            waitpid(pid, NULL, 0);
            break;
        }
        char *nl = strchr(msg, '\n');
        if (nl) *nl = '\0';
        char *bar1_tag = strstr(msg + 3, "|bar1=");
        if (bar1_tag) {
            if (atoi(bar1_tag + 6) != 0) bar1_hits++;
            *bar1_tag = '\0';
        }
        if (spawned == 0) {
            snprintf(dev_label, sizeof(dev_label), "%s", msg + 3);
        }

        pids[spawned] = pid;
        hold_w[spawned] = hp[1];
        spawned++;
    }

    usleep(100000);
    int64_t vms1   = read_sysctl_i64("debug.lsdrm_vms");
    int64_t bos1   = read_sysctl_i64("debug.lsdrm_bos");
    int64_t vram1  = read_sysctl_i64("debug.lsdrm_vram_mb");
    int64_t invis1 = read_sysctl_i64("debug.lsdrm_invis_mb");
    int64_t umaps1 = read_sysctl_i64("debug.lsdrm_umaps");
    int64_t rst1   = read_sysctl_i64("debug.lsdrm_reset_count");
    int64_t pf1    = read_sysctl_i64("debug.lsdrm_mhb_pf");
    int64_t flt1   = read_sysctl_i64("debug.lsdrm_faulted");

    long rss_sum_kb = 0;
    long rss_min_kb = 1L << 30;
    long rss_max_kb = 0;
    for (int i = 0; i < spawned; i++) {
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "ps -o rss= -p %d", pids[i]);
        FILE *fp = popen(cmd, "r");
        long kb = 0;
        if (fp) {
            if (fscanf(fp, "%ld", &kb) != 1) kb = 0;
            pclose(fp);
        }
        rss_sum_kb += kb;
        if (kb < rss_min_kb) rss_min_kb = kb;
        if (kb > rss_max_kb) rss_max_kb = kb;
    }

    for (int i = 0; i < spawned; i++) close(hold_w[i]);
    for (int i = 0; i < spawned; i++) waitpid(pids[i], NULL, 0);
    usleep(150000);

    int64_t vms2   = read_sysctl_i64("debug.lsdrm_vms");
    int64_t bos2   = read_sysctl_i64("debug.lsdrm_bos");
    int64_t vram2  = read_sysctl_i64("debug.lsdrm_vram_mb");
    int64_t invis2 = read_sysctl_i64("debug.lsdrm_invis_mb");
    int64_t umaps2 = read_sysctl_i64("debug.lsdrm_umaps");
    int64_t rst2   = read_sysctl_i64("debug.lsdrm_reset_count");
    int64_t pf2    = read_sysctl_i64("debug.lsdrm_mhb_pf");
    int64_t flt2   = read_sysctl_i64("debug.lsdrm_faulted");

    const char *icd = getenv("NVMTL_ICD_LIB");
    printf("Mode          : %s\n", bundle_path ? "Direct NVMTLDriver bundle" : "Metal 3 (MTLCopyAllDevices)");
    if (bundle_path) printf("Bundle        : %s\n", bundle_path);
    printf("ICD           : %s\n", icd ? icd : "(default /Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib)");
    printf("Device        : %s\n", dev_label);
    printf("Live Children : %d/%d (shared_buf=%zu KiB%s", spawned, n, shared_kb, bundle_path ? "" : " + 256x256 RT + PSO + 1st frame");
    if (bundle_path) printf(", shared_in_BAR1=%d/%d", bar1_hits, spawned);
    printf(")\n");
    printf("  lsdrm_vms     : %lld -> %lld (+%lld) -> %lld\n", vms0, vms1, vms1 - vms0, vms2);
    printf("  lsdrm_bos     : %lld -> %lld (+%lld, %.1f/proc) -> %lld\n",
           bos0, bos1, bos1 - bos0, spawned > 0 ? (double)(bos1 - bos0) / spawned : 0.0, bos2);
    printf("  lsdrm_vram_mb : %lld -> %lld (+%lld MiB, %.2f MiB/proc) -> %lld\n",
           vram0, vram1, vram1 - vram0, spawned > 0 ? (double)(vram1 - vram0) / spawned : 0.0, vram2);
    printf("  lsdrm_invis_mb: %lld -> %lld (+%lld MiB, %.2f MiB/proc) -> %lld\n",
           invis0, invis1, invis1 - invis0, spawned > 0 ? (double)(invis1 - invis0) / spawned : 0.0, invis2);
    printf("  lsdrm_umaps   : %lld -> %lld (+%lld, %.1f/proc) -> %lld\n",
           umaps0, umaps1, umaps1 - umaps0, spawned > 0 ? (double)(umaps1 - umaps0) / spawned : 0.0, umaps2);
    printf("  Child RSS     : avg=%.2f MiB (min=%.2f, max=%.2f)\n",
           spawned > 0 ? (double)rss_sum_kb / spawned / 1024.0 : 0.0,
           spawned > 0 ? (double)rss_min_kb / 1024.0 : 0.0,
           spawned > 0 ? (double)rss_max_kb / 1024.0 : 0.0);
    printf("  GPU health    : reset=%lld->%lld->%lld, mhb_pf=%lld->%lld->%lld, faulted=%lld->%lld->%lld\n",
           rst0, rst1, rst2, pf0, pf1, pf2, flt0, flt1, flt2);

    return (spawned == n && rst2 == rst0 && pf2 == pf0 && flt2 == flt0) ? 0 : 1;
}
