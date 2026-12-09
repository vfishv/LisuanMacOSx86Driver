// NVMTLMetal4.m - the Metal 4 command model, built on this driver's Metal 3 objects.
//
// Metal 4 changes how work is recorded (command allocators, command buffers committed to a queue, argument tables that
// carry GPU addresses and resource IDs, a separate compiler object), not what the GPU does. Every Metal 4 object here is
// therefore a thin adapter over the Metal 3 object that already runs the work:
//   - a Metal 4 command buffer owns one Metal 3 command buffer (made from a private queue, so MetalFX/DLSS encodes recorded
//     into a Metal 4 command buffer land in the same Vulkan command buffer as everything else);
//   - a Metal 4 compute encoder opens a Metal 3 compute, blit or acceleration encoder as the call needs and ends it when the
//     kind changes (Metal 4 has one encoder for all three);
//   - a Metal 4 render encoder wraps one Metal 3 render encoder; calls with the same signature are forwarded unchanged,
//     calls that take GPU addresses resolve the address to its buffer first;
//   - an argument table is a plain record of addresses/resource IDs, pushed onto the Metal 3 encoder when it changes;
//   - the compiler converts the Metal 4 descriptors to Metal 3 ones and uses the device's existing pipeline path.
// Commits go to one private serial Metal 3 queue, so every Metal 4 queue is ordered by commit order.
// NVMTL_METAL4=0 turns the whole layer off (supportsFamily:Metal4 answers NO and no Metal 4 object is made).

#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
#import <Metal/MTL4CommandQueue.h>

static BOOL nvmtl_m4_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_METAL4");
        BOOL knob = !(e && e[0] == '0');
        // The Metal 4 protocols and descriptor classes ship in the OS from macOS 26.
        on = knob && NSClassFromString(@"MTL4ComputePipelineDescriptor") != nil && NSClassFromString(@"MTL4CommandBufferOptions") != nil;
        nvlog("Metal 4: %s (NVMTL_METAL4=%s, MTL4 descriptor classes %s)", on ? "ON" : "off", e ? e : "unset",
              NSClassFromString(@"MTL4ComputePipelineDescriptor") ? "present" : "absent");
    }
    return on == 1;
}

// Opt A/B kill switch: NVMTL_M4_OPT=0 disables argument-table delta push, slot resolve caches,
// C-array range search, queue waitForEvent coalescing, and compute-encoder fast paths for A/B testing.
static int nvmtl_m4_opt_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_M4_OPT");
        on = !(e && e[0] == '0');
        nvlog("Metal 4: fast paths %s (NVMTL_M4_OPT=%s)", on ? "ON" : "off", e ? e : "unset");
    }
    return on;
}

// ---- GPU address -> buffer ----------------------------------------------------------------------------------------------
// An argument table holds addresses, the Metal 3 encoders want buffers. A buffer enters this table the first time the app
// asks for its gpuAddress (it cannot form an address before that), and the entry holds the buffer weakly.
// Boxes live in nvmtl_m4_ranges (ownership) with a parallel plain C array nvmtl_m4_centries kept in exact sorted lockstep
// under nvmtl_m4_lock, so binary search touches contiguous uint64_t keys with zero ObjC msgSend / ARC traffic.
@interface NVMTL4Range : NSObject { @public uint64_t base, end; __weak id buf; } @end
@implementation NVMTL4Range @end
typedef struct {
    uint64_t base;
    uint64_t end;
    __unsafe_unretained NVMTL4Range *range;   // owned by nvmtl_m4_ranges while nvmtl_m4_lock is held
} NVMTL4RangeEntry;
static NSMutableArray<NVMTL4Range *> *nvmtl_m4_ranges;
static NVMTL4RangeEntry *nvmtl_m4_centries;
static size_t nvmtl_m4_ccount, nvmtl_m4_ccap;
static os_unfair_lock nvmtl_m4_lock = OS_UNFAIR_LOCK_INIT;

// First index whose base is >= `base`.
static NSUInteger nvmtl_m4_lower(uint64_t base)
{
    if (nvmtl_m4_opt_on()) {
        NSUInteger lo = 0, hi = (NSUInteger)nvmtl_m4_ccount;
        const NVMTL4RangeEntry *e = nvmtl_m4_centries;
        while (lo < hi) { NSUInteger m = (lo + hi) >> 1; if (e[m].base < base) lo = m + 1; else hi = m; }
        return lo;
    }
    NSUInteger lo = 0, hi = nvmtl_m4_ranges.count;
    while (lo < hi) { NSUInteger m = (lo + hi) / 2; if (nvmtl_m4_ranges[m]->base < base) lo = m + 1; else hi = m; }
    return lo;
}
// Bumped whenever an existing entry changes owner or length. A buffer whose cached note carries the current epoch
// and the same base and end is still exactly what the table holds for it, so asking again changes nothing.
// Measured on Cyberpunk: every -gpuAddress took this lock, did a binary search through NSArray (a retain and
// release per probe) and re-stored the weak pointer. With nine render threads asking for the same buffers'
// addresses, that was 1,266 of 22,300 busy render-thread samples, half of it spinning on this one lock.
// NVMTL_M4_NOTE_FAST=0 puts every call back through the table.
static _Atomic uint64_t nvmtl_m4_epoch = 1;
static int nvmtl_m4_note_fast(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_M4_NOTE_FAST"); on = !(e && e[0] == '0');
        nvlog("Metal 4: gpuAddress table %s (NVMTL_M4_NOTE_FAST=%s)", on ? "skipped for a buffer already noted at the same range" : "updated on every call", e ? e : "unset"); }
    return on;
}
int nvmtl_m4_note_current(_Atomic uint64_t note[3], uint64_t addr, uint64_t length)
{
    if (!addr || !length) return 1;   // never entered in the table either
    if (!nvmtl_m4_note_fast()) return 0;
    const uint64_t epoch = atomic_load_explicit(&note[2], memory_order_acquire);
    return epoch && epoch == atomic_load_explicit(&nvmtl_m4_epoch, memory_order_acquire) &&
           atomic_load_explicit(&note[0], memory_order_relaxed) == addr &&
           atomic_load_explicit(&note[1], memory_order_relaxed) == addr + length;
}
static void nvmtl_m4_note_locked(id buf, uint64_t addr, uint64_t length);
void nvmtl_m4_note_buffer(id buf, uint64_t addr, uint64_t length)
{
    if (!addr || !length) return;
    os_unfair_lock_lock(&nvmtl_m4_lock);
    nvmtl_m4_note_locked(buf, addr, length);
    os_unfair_lock_unlock(&nvmtl_m4_lock);
}
void nvmtl_m4_note_buffer_cached(id buf, uint64_t addr, uint64_t length, _Atomic uint64_t note[3])
{
    if (!addr || !length) return;
    os_unfair_lock_lock(&nvmtl_m4_lock);
    nvmtl_m4_note_locked(buf, addr, length);
    // Read under the lock, after this call's own bump: a later owner change bumps again and invalidates the note.
    atomic_store_explicit(&note[0], addr, memory_order_relaxed);
    atomic_store_explicit(&note[1], addr + length, memory_order_relaxed);
    atomic_store_explicit(&note[2], atomic_load_explicit(&nvmtl_m4_epoch, memory_order_relaxed), memory_order_release);
    os_unfair_lock_unlock(&nvmtl_m4_lock);
}
static void nvmtl_m4_note_locked(id buf, uint64_t addr, uint64_t length)
{
    if (!nvmtl_m4_ranges) nvmtl_m4_ranges = [NSMutableArray new];
    NSUInteger i = nvmtl_m4_lower(addr);
    if (i < nvmtl_m4_ccount && nvmtl_m4_centries[i].base == addr) {      // the same base again: the newer buffer owns it
        NVMTL4Range *r = nvmtl_m4_centries[i].range;
        id prev = r->buf;
        if (prev != buf || r->end != addr + length) atomic_fetch_add_explicit(&nvmtl_m4_epoch, 1, memory_order_release);
        r->end = addr + length; r->buf = buf;
        nvmtl_m4_centries[i].end = r->end;
    } else {
        if (nvmtl_m4_ccount == nvmtl_m4_ccap) {
            size_t ncap = nvmtl_m4_ccap ? nvmtl_m4_ccap * 2 : 256;
            NVMTL4RangeEntry *ne = realloc(nvmtl_m4_centries, ncap * sizeof(NVMTL4RangeEntry));
            if (!ne) return;
            nvmtl_m4_centries = ne; nvmtl_m4_ccap = ncap;
        }
        // Only invalidate cached ranges if this insert overlaps an earlier entry (rare aliasing);
        // normal disjoint allocations leave nvmtl_m4_epoch untouched so -gpuAddress caches stay hot.
        if (i > 0 && nvmtl_m4_centries[i - 1].end > addr)
            atomic_fetch_add_explicit(&nvmtl_m4_epoch, 1, memory_order_release);
        NVMTL4Range *r = [NVMTL4Range new]; r->base = addr; r->end = addr + length; r->buf = buf;
        [nvmtl_m4_ranges insertObject:r atIndex:i];
        if (i < nvmtl_m4_ccount)
            memmove(&nvmtl_m4_centries[i + 1], &nvmtl_m4_centries[i], (nvmtl_m4_ccount - i) * sizeof(NVMTL4RangeEntry));
        nvmtl_m4_centries[i] = (NVMTL4RangeEntry){ addr, addr + length, r };
        nvmtl_m4_ccount++;
        // Drop entries whose buffer is gone when the table has doubled since the last sweep.
        static NSUInteger sweepAt = 1024;
        if (nvmtl_m4_ccount >= sweepAt) {
            NSMutableArray *live = [NSMutableArray arrayWithCapacity:nvmtl_m4_ccount];
            size_t dst = 0;
            for (size_t k = 0; k < nvmtl_m4_ccount; k++) {
                NVMTL4Range *x = nvmtl_m4_centries[k].range;
                if (x->buf) {
                    [live addObject:x];
                    nvmtl_m4_centries[dst++] = nvmtl_m4_centries[k];
                }
            }
            nvmtl_m4_ranges = live; nvmtl_m4_ccount = dst;
            sweepAt = MAX((NSUInteger)1024, (NSUInteger)dst * 2);
        }
    }
}
// The live buffer whose range holds `addr`, and the offset of `addr` in it. NO when none does (logged by the caller).
static BOOL nvmtl_m4_resolve_ex(uint64_t addr, id<MTLBuffer> *out, NSUInteger *off,
                                uint64_t *outBase, uint64_t *outEnd, uint64_t *outEpoch)
{
    if (!addr) return NO;
    BOOL ok = NO;
    os_unfair_lock_lock(&nvmtl_m4_lock);
    if (nvmtl_m4_opt_on()) {
        NSUInteger i = nvmtl_m4_ccount ? (addr + 1 > addr ? nvmtl_m4_lower(addr + 1) : (NSUInteger)nvmtl_m4_ccount) : 0;
        while (i > 0) {
            const NVMTL4RangeEntry *e = &nvmtl_m4_centries[i - 1];
            if (e->base <= addr && addr < e->end) {
                id b = e->range->buf;
                if (b) {
                    *out = b; *off = (NSUInteger)(addr - e->base);
                    if (outBase) *outBase = e->base;
                    if (outEnd) *outEnd = e->end;
                    if (outEpoch) *outEpoch = atomic_load_explicit(&nvmtl_m4_epoch, memory_order_relaxed);
                    ok = YES; break;
                }
            }
            if (e->base + (1ull << 32) < addr) break;       // far below: nothing earlier can span this
            i--;
        }
    } else {
        NSUInteger i = nvmtl_m4_ranges ? (addr + 1 > addr ? nvmtl_m4_lower(addr + 1) : nvmtl_m4_ranges.count) : 0;
        while (i > 0) {
            NVMTL4Range *r = nvmtl_m4_ranges[i - 1];
            id b = r->buf;
            if (b && r->base <= addr && addr < r->end) {
                *out = b; *off = (NSUInteger)(addr - r->base);
                if (outBase) *outBase = r->base;
                if (outEnd) *outEnd = r->end;
                if (outEpoch) *outEpoch = atomic_load_explicit(&nvmtl_m4_epoch, memory_order_relaxed);
                ok = YES; break;
            }
            if (r->base + (1ull << 32) < addr) break;
            i--;
        }
    }
    os_unfair_lock_unlock(&nvmtl_m4_lock);
    return ok;
}
static BOOL nvmtl_m4_resolve(uint64_t addr, id<MTLBuffer> *out, NSUInteger *off)
{
    return nvmtl_m4_resolve_ex(addr, out, off, NULL, NULL, NULL);
}
static void nvmtl_m4_unresolved(const char *what, uint64_t addr)
{
    static _Atomic int said;
    if (atomic_fetch_add(&said, 1) < 24)
        nvlog("Metal 4: %s: GPU address 0x%llx belongs to no buffer this app asked gpuAddress of - binding left empty", what, (unsigned long long)addr);
}

// Every method below belongs to a Metal 4 class; the plugin is built for macOS 15, where those types do not exist, so each is
// marked as introduced in macOS 26 (callers outside this file are guarded by nvmtl_m4_enabled()).
#pragma clang attribute push (__attribute__((availability(macos, introduced=26.0))), apply_to = objc_method)

// ---- allocator, argument table ------------------------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
// A counter heap is a timestamp sample buffer (the Vulkan query pool behind the Metal 3 counters). Timestamps are recorded through
// the underlying Metal 3 encoders; a heap resolve into a buffer happens when the command buffer completes, into CPU-visible memory.
@interface NVMTL4CounterHeap : NSObject <MTL4CounterHeap> { @public id<MTLCounterSampleBuffer> _sb; NSUInteger _count; NSString *_label; } @end
@implementation NVMTL4CounterHeap
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; }
- (NSUInteger)count { return _count; }
- (MTL4CounterHeapType)type { return MTL4CounterHeapTypeTimestamp; }
- (NSData *)resolveCounterRange:(NSRange)r { return [_sb resolveCounterRange:r]; }
- (void)invalidateCounterRange:(NSRange)r {}   // entries are overwritten by the next write; there is nothing to clear
@end
@interface NVMTL4Allocator : NSObject <MTL4CommandAllocator> {
    @public id<MTLDevice> _dev; NSString *_label; _Atomic uint64_t _allocBytes;
} @end
@implementation NVMTL4Allocator
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (uint64_t)allocatedSize { return nvmtl_m4_opt_on() ? atomic_load_explicit(&_allocBytes, memory_order_relaxed) : 0; }
- (void)reset { atomic_store_explicit(&_allocBytes, 0, memory_order_relaxed); }
@end

#define NVMTL4_MAX_BUFS  64u
#define NVMTL4_MAX_TEXS  256u
#define NVMTL4_MAX_SAMPS 64u
enum { NVMTL4_KIND_NONE = 0, NVMTL4_KIND_ADDR = 1, NVMTL4_KIND_HANDLE = 2 };
API_AVAILABLE(macos(26.0))
@interface NVMTL4ArgumentTable : NSObject <MTL4ArgumentTable> {
    @public id<MTLDevice> _dev; NSString *_label; NSUInteger _nb, _nt, _ns;
    uint8_t *_bk, *_tk, *_sk; uint64_t *_b, *_t, *_s; NSUInteger *_stride; BOOL *_hasStride; uint64_t _ver;
    // Opt A: occupied bitmasks + per-slot mutation versions + setter-populated weak resolve caches.
    // Push reads these fields without mutating the table, so one static table remains safe to bind across concurrent threads.
    uint64_t _bMask, _tMask[4], _sMask;
    uint64_t *_bVer, *_tVer, *_sVer;
    __weak id<MTLBuffer> _bCacheBuf[NVMTL4_MAX_BUFS];
    uint64_t _bCacheBase[NVMTL4_MAX_BUFS], _bCacheEnd[NVMTL4_MAX_BUFS], _bCacheEpoch[NVMTL4_MAX_BUFS];
    __weak id<MTLTexture> _tCacheObj[NVMTL4_MAX_TEXS];
    uint64_t _tCacheTok[NVMTL4_MAX_TEXS];
    __weak id<MTLSamplerState> _sCacheObj[NVMTL4_MAX_SAMPS];
    uint64_t _sCacheTok[NVMTL4_MAX_SAMPS];
}
@end
@implementation NVMTL4ArgumentTable
- (instancetype)initWithDescriptor:(MTL4ArgumentTableDescriptor *)d device:(id<MTLDevice>)dev {
    if (!(self = [super init])) return nil;
    _dev = dev; _label = [d.label copy];
    _nb = MIN(d.maxBufferBindCount, (NSUInteger)NVMTL4_MAX_BUFS);
    _nt = MIN(d.maxTextureBindCount, (NSUInteger)NVMTL4_MAX_TEXS);
    _ns = MIN(d.maxSamplerStateBindCount, (NSUInteger)NVMTL4_MAX_SAMPS);
    _bk = calloc(_nb + 1, 1); _tk = calloc(_nt + 1, 1); _sk = calloc(_ns + 1, 1);
    _b = calloc(_nb + 1, 8); _t = calloc(_nt + 1, 8); _s = calloc(_ns + 1, 8);
    _bVer = calloc(_nb + 1, 8); _tVer = calloc(_nt + 1, 8); _sVer = calloc(_ns + 1, 8);
    _stride = calloc(_nb + 1, sizeof(NSUInteger)); _hasStride = calloc(_nb + 1, sizeof(BOOL));
    _ver = 1;
    return self;
}
- (void)dealloc { free(_bk); free(_tk); free(_sk); free(_b); free(_t); free(_s); free(_bVer); free(_tVer); free(_sVer); free(_stride); free(_hasStride); }
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)nvmtlCacheBufferAddr:(MTLGPUAddress)a atIndex:(NSUInteger)i {
    const uint64_t ep = atomic_load_explicit(&nvmtl_m4_epoch, memory_order_acquire);
    if (_bCacheEpoch[i] == ep && _bCacheBase[i] <= a && a < _bCacheEnd[i] && _bCacheBuf[i] != nil) return;
    id<MTLBuffer> b = nil; NSUInteger off = 0; uint64_t base = 0, end = 0, rep = 0;
    if (nvmtl_m4_resolve_ex(a, &b, &off, &base, &end, &rep)) {
        _bCacheBuf[i] = b; _bCacheBase[i] = base; _bCacheEnd[i] = end; _bCacheEpoch[i] = rep;
    } else {
        _bCacheBuf[i] = nil; _bCacheEpoch[i] = 0;
    }
}
- (void)setAddress:(MTLGPUAddress)a atIndex:(NSUInteger)i {
    if (i >= _nb) { nvlog("Metal 4: argument table: buffer index %lu is past maxBufferBindCount %lu - ignored", (unsigned long)i, (unsigned long)_nb); return; }
    const uint8_t kind = a ? NVMTL4_KIND_ADDR : NVMTL4_KIND_NONE;
    const BOOL opt = nvmtl_m4_opt_on();
    if (opt && _bk[i] == kind && _b[i] == a && !_hasStride[i]) return;
    _bk[i] = kind; _b[i] = a; _hasStride[i] = NO;
    if (kind) { _bMask |= (1ull << i); if (opt) [self nvmtlCacheBufferAddr:a atIndex:i]; }
    else _bMask &= ~(1ull << i);
    _bVer[i] = ++_ver;
}
- (void)setAddress:(MTLGPUAddress)a attributeStride:(NSUInteger)st atIndex:(NSUInteger)i {
    if (i >= _nb) { nvlog("Metal 4: argument table: buffer index %lu is past maxBufferBindCount %lu - ignored", (unsigned long)i, (unsigned long)_nb); return; }
    const uint8_t kind = a ? NVMTL4_KIND_ADDR : NVMTL4_KIND_NONE;
    const BOOL opt = nvmtl_m4_opt_on();
    if (opt && _bk[i] == kind && _b[i] == a && _hasStride[i] && _stride[i] == st) return;
    _bk[i] = kind; _b[i] = a; _stride[i] = st; _hasStride[i] = YES;
    if (kind) { _bMask |= (1ull << i); if (opt) [self nvmtlCacheBufferAddr:a atIndex:i]; }
    else _bMask &= ~(1ull << i);
    _bVer[i] = ++_ver;
}
- (void)setResource:(MTLResourceID)r atBufferIndex:(NSUInteger)i {
    if (i >= _nb) { nvlog("Metal 4: argument table: buffer index %lu is past maxBufferBindCount %lu - ignored", (unsigned long)i, (unsigned long)_nb); return; }
    const uint8_t kind = r._impl ? NVMTL4_KIND_HANDLE : NVMTL4_KIND_NONE;
    if (nvmtl_m4_opt_on() && _bk[i] == kind && _b[i] == r._impl && !_hasStride[i]) return;
    _bk[i] = kind; _b[i] = r._impl; _hasStride[i] = NO;
    if (kind) _bMask |= (1ull << i); else _bMask &= ~(1ull << i);
    _bVer[i] = ++_ver;
}
- (void)setTexture:(MTLResourceID)r atIndex:(NSUInteger)i {
    if (i >= _nt) { nvlog("Metal 4: argument table: texture index %lu is past maxTextureBindCount %lu - ignored", (unsigned long)i, (unsigned long)_nt); return; }
    const uint8_t kind = r._impl ? NVMTL4_KIND_HANDLE : NVMTL4_KIND_NONE;
    const BOOL opt = nvmtl_m4_opt_on();
    if (opt && _tk[i] == kind && _t[i] == r._impl) return;
    _tk[i] = kind; _t[i] = r._impl;
    if (kind) {
        _tMask[i >> 6] |= (1ull << (i & 63));
        if (opt && !(_tCacheTok[i] == r._impl && _tCacheObj[i] != nil)) {
            _tCacheObj[i] = (id<MTLTexture>)nvmtl_resid_lookup(r._impl);
            _tCacheTok[i] = r._impl;
        }
    } else _tMask[i >> 6] &= ~(1ull << (i & 63));
    _tVer[i] = ++_ver;
}
- (void)setSamplerState:(MTLResourceID)r atIndex:(NSUInteger)i {
    if (i >= _ns) { nvlog("Metal 4: argument table: sampler index %lu is past maxSamplerStateBindCount %lu - ignored", (unsigned long)i, (unsigned long)_ns); return; }
    const uint8_t kind = r._impl ? NVMTL4_KIND_HANDLE : NVMTL4_KIND_NONE;
    const BOOL opt = nvmtl_m4_opt_on();
    if (opt && _sk[i] == kind && _s[i] == r._impl) return;
    _sk[i] = kind; _s[i] = r._impl;
    if (kind) {
        _sMask |= (1ull << i);
        if (opt && !(_sCacheTok[i] == r._impl && _sCacheObj[i] != nil)) {
            _sCacheObj[i] = (id<MTLSamplerState>)nvmtl_resid_lookup(r._impl);
            _sCacheTok[i] = r._impl;
        }
    } else _sMask &= ~(1ull << i);
    _sVer[i] = ++_ver;
}
@end

// Stage selector for pushing a table: the Metal 3 encoder method family differs per stage only by name.
typedef NS_ENUM(int, NVMTL4Stage) { NVMTL4_ST_COMPUTE, NVMTL4_ST_VERTEX, NVMTL4_ST_FRAGMENT, NVMTL4_ST_TILE, NVMTL4_ST_OBJECT, NVMTL4_ST_MESH };

API_AVAILABLE(macos(26.0))
static inline void nvmtl_m4_bind_buf_slot(NVMTL4ArgumentTable *t, NSUInteger i, id enc, NVMTL4Stage st, BOOL useCache, uint64_t curEpoch)
{
    if (t->_bk[i] == NVMTL4_KIND_HANDLE) {        // a resource ID in a buffer slot: the shader reads the 8-byte handle
        uint64_t h = t->_b[i];
        switch (st) {
            case NVMTL4_ST_COMPUTE: [(id<MTLComputeCommandEncoder>)enc setBytes:&h length:8 atIndex:i]; break;
            case NVMTL4_ST_VERTEX: [(id<MTLRenderCommandEncoder>)enc setVertexBytes:&h length:8 atIndex:i]; break;
            case NVMTL4_ST_FRAGMENT: [(id<MTLRenderCommandEncoder>)enc setFragmentBytes:&h length:8 atIndex:i]; break;
            case NVMTL4_ST_OBJECT: [(id<MTLRenderCommandEncoder>)enc setObjectBytes:&h length:8 atIndex:i]; break;
            case NVMTL4_ST_MESH: [(id<MTLRenderCommandEncoder>)enc setMeshBytes:&h length:8 atIndex:i]; break;
            case NVMTL4_ST_TILE: [(id<MTLRenderCommandEncoder>)enc setTileBytes:&h length:8 atIndex:i]; break;
        }
        return;
    }
    const uint64_t addr = t->_b[i];
    id<MTLBuffer> b = nil; NSUInteger off = 0;
    if (useCache && t->_bCacheEpoch[i] == curEpoch && t->_bCacheBase[i] <= addr && addr < t->_bCacheEnd[i]) {
        b = t->_bCacheBuf[i];
        if (b) off = (NSUInteger)(addr - t->_bCacheBase[i]);
    }
    if (!b && !nvmtl_m4_resolve(addr, &b, &off)) { nvmtl_m4_unresolved("argument table", addr); b = nil; off = 0; }
    switch (st) {
        case NVMTL4_ST_COMPUTE: [(id<MTLComputeCommandEncoder>)enc setBuffer:b offset:off atIndex:i]; break;
        case NVMTL4_ST_VERTEX:
            if (t->_hasStride[i]) [(id<MTLRenderCommandEncoder>)enc setVertexBuffer:b offset:off attributeStride:t->_stride[i] atIndex:i];
            else [(id<MTLRenderCommandEncoder>)enc setVertexBuffer:b offset:off atIndex:i];
            break;
        case NVMTL4_ST_FRAGMENT: [(id<MTLRenderCommandEncoder>)enc setFragmentBuffer:b offset:off atIndex:i]; break;
        case NVMTL4_ST_OBJECT: [(id<MTLRenderCommandEncoder>)enc setObjectBuffer:b offset:off atIndex:i]; break;
        case NVMTL4_ST_MESH: [(id<MTLRenderCommandEncoder>)enc setMeshBuffer:b offset:off atIndex:i]; break;
        case NVMTL4_ST_TILE: [(id<MTLRenderCommandEncoder>)enc setTileBuffer:b offset:off atIndex:i]; break;
    }
}

API_AVAILABLE(macos(26.0))
static inline void nvmtl_m4_bind_tex_slot(NVMTL4ArgumentTable *t, NSUInteger i, id enc, NVMTL4Stage st, BOOL useCache)
{
    const uint64_t tok = t->_t[i];
    id<MTLTexture> x = (useCache && t->_tCacheTok[i] == tok) ? t->_tCacheObj[i] : nil;
    if (!x) x = (id<MTLTexture>)nvmtl_resid_lookup(tok);
    if (!x) { nvlog("Metal 4: argument table: texture index %lu holds resource ID 0x%llx that is no live texture of this driver", (unsigned long)i, (unsigned long long)tok); return; }
    switch (st) {
        case NVMTL4_ST_COMPUTE: [(id<MTLComputeCommandEncoder>)enc setTexture:x atIndex:i]; break;
        case NVMTL4_ST_VERTEX: [(id<MTLRenderCommandEncoder>)enc setVertexTexture:x atIndex:i]; break;
        case NVMTL4_ST_FRAGMENT: [(id<MTLRenderCommandEncoder>)enc setFragmentTexture:x atIndex:i]; break;
        case NVMTL4_ST_OBJECT: [(id<MTLRenderCommandEncoder>)enc setObjectTexture:x atIndex:i]; break;
        case NVMTL4_ST_MESH: [(id<MTLRenderCommandEncoder>)enc setMeshTexture:x atIndex:i]; break;
        case NVMTL4_ST_TILE: [(id<MTLRenderCommandEncoder>)enc setTileTexture:x atIndex:i]; break;
    }
}

API_AVAILABLE(macos(26.0))
static inline void nvmtl_m4_bind_samp_slot(NVMTL4ArgumentTable *t, NSUInteger i, id enc, NVMTL4Stage st, BOOL useCache)
{
    const uint64_t tok = t->_s[i];
    id<MTLSamplerState> x = (useCache && t->_sCacheTok[i] == tok) ? t->_sCacheObj[i] : nil;
    if (!x) x = (id<MTLSamplerState>)nvmtl_resid_lookup(tok);
    if (!x) { nvlog("Metal 4: argument table: sampler index %lu holds resource ID 0x%llx that is no live sampler of this driver", (unsigned long)i, (unsigned long long)tok); return; }
    switch (st) {
        case NVMTL4_ST_COMPUTE: [(id<MTLComputeCommandEncoder>)enc setSamplerState:x atIndex:i]; break;
        case NVMTL4_ST_VERTEX: [(id<MTLRenderCommandEncoder>)enc setVertexSamplerState:x atIndex:i]; break;
        case NVMTL4_ST_FRAGMENT: [(id<MTLRenderCommandEncoder>)enc setFragmentSamplerState:x atIndex:i]; break;
        case NVMTL4_ST_OBJECT: [(id<MTLRenderCommandEncoder>)enc setObjectSamplerState:x atIndex:i]; break;
        case NVMTL4_ST_MESH: [(id<MTLRenderCommandEncoder>)enc setMeshSamplerState:x atIndex:i]; break;
        case NVMTL4_ST_TILE: [(id<MTLRenderCommandEncoder>)enc setTileSamplerState:x atIndex:i]; break;
    }
}

API_AVAILABLE(macos(26.0))
static void nvmtl_m4_push_table(NVMTL4ArgumentTable *t, id enc, NVMTL4Stage st, uint64_t sinceVer)
{
    if (!t || !enc) return;
    if (nvmtl_m4_opt_on()) {
        const uint64_t curEpoch = atomic_load_explicit(&nvmtl_m4_epoch, memory_order_acquire);
        uint64_t bm = t->_bMask;
        while (bm) {
            NSUInteger i = (NSUInteger)__builtin_ctzll(bm);
            bm &= bm - 1;
            if (t->_bVer[i] <= sinceVer) continue;
            nvmtl_m4_bind_buf_slot(t, i, enc, st, YES, curEpoch);
        }
        for (unsigned w = 0; w < 4; w++) {
            uint64_t tm = t->_tMask[w];
            while (tm) {
                NSUInteger i = ((NSUInteger)w << 6) | (NSUInteger)__builtin_ctzll(tm);
                tm &= tm - 1;
                if (t->_tVer[i] <= sinceVer) continue;
                nvmtl_m4_bind_tex_slot(t, i, enc, st, YES);
            }
        }
        uint64_t sm = t->_sMask;
        while (sm) {
            NSUInteger i = (NSUInteger)__builtin_ctzll(sm);
            sm &= sm - 1;
            if (t->_sVer[i] <= sinceVer) continue;
            nvmtl_m4_bind_samp_slot(t, i, enc, st, YES);
        }
        return;
    }
    for (NSUInteger i = 0; i < t->_nb; i++) {
        if (t->_bk[i] == NVMTL4_KIND_NONE) continue;
        nvmtl_m4_bind_buf_slot(t, i, enc, st, NO, 0);
    }
    for (NSUInteger i = 0; i < t->_nt; i++) {
        if (t->_tk[i] == NVMTL4_KIND_NONE) continue;
        nvmtl_m4_bind_tex_slot(t, i, enc, st, NO);
    }
    for (NSUInteger i = 0; i < t->_ns; i++) {
        if (t->_sk[i] == NVMTL4_KIND_NONE) continue;
        nvmtl_m4_bind_samp_slot(t, i, enc, st, NO);
    }
}

// ---- command buffer -----------------------------------------------------------------------------------------------------
// One private serial queue per device carries every Metal 4 command buffer.
static id<MTLCommandQueue> nvmtl_m4_hidden_queue(id<MTLDevice> dev)
{
    static id<MTLCommandQueue> q; static dispatch_once_t once;
    dispatch_once(&once, ^{ q = [dev newCommandQueue]; if (q) q.label = @"Metal 4 commit queue"; });
    return q;
}

@class NVMTL4CommandBuffer;
API_AVAILABLE(macos(26.0))
@interface NVMTL4CommandBuffer : NSObject <MTL4CommandBuffer> {
    @public id<MTLDevice> _dev; NSString *_label; id<MTLCommandBuffer> _u; BOOL _begun, _ended, _committed;
    __weak id _openEnc; __weak NVMTL4Allocator *_alloc; NSMutableArray *_sets; NSMutableArray *_groups;
}
- (id<MTLCommandBuffer>)nvmtlUnderlying;
@end

// The driver's command buffer under a Metal 4 one (or under a Metal 3 one, unchanged) - what MetalFX/DLSS record into.
static id<MTLCommandBuffer> nvmtl_m4_underlying(id cb)
{
    if (!cb) return nil;
    if (@available(macOS 26.0, *)) if ([cb isKindOfClass:[NVMTL4CommandBuffer class]]) return [(NVMTL4CommandBuffer *)cb nvmtlUnderlying];
    return cb;
}

// ---- compute / copy encoder ---------------------------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
@interface NVMTL4ComputeEncoder : NSObject <MTL4ComputeCommandEncoder> {
    @public NVMTL4CommandBuffer *_cb; int _kind; id _enc; NSString *_label; BOOL _ended;
    id<MTLComputePipelineState> _ps; NVMTL4ArgumentTable *_table; uint64_t _pushedVer; __weak NVMTL4ArgumentTable *_pushedTable; BOOL _needPush;
    NSUInteger _tgLen[32]; uint32_t _tgMask;
}
@end

static BOOL nvmtl_m4_is_blit_sel(SEL sel)
{
    static SEL sels[17];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        static const char *const names[17] = {
            "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:",
            "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:",
            "copyFromBuffer:sourceOffset:sourceBytesPerRow:sourceBytesPerImage:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:options:",
            "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:",
            "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:options:",
            "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toTexture:destinationSlice:destinationLevel:destinationOrigin:",
            "copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:sliceCount:levelCount:",
            "copyFromTexture:toTexture:", "fillBuffer:range:value:", "generateMipmapsForTexture:",
            "optimizeContentsForCPUAccess:", "optimizeContentsForCPUAccess:slice:level:",
            "optimizeContentsForGPUAccess:", "optimizeContentsForGPUAccess:slice:level:",
            "copyIndirectCommandBuffer:sourceRange:destination:destinationIndex:",
            "resetCommandsInBuffer:withRange:", "optimizeIndirectCommandBuffer:withRange:",
        };
        for (size_t i = 0; i < 17; i++) sels[i] = sel_registerName(names[i]);
    });
    for (size_t i = 0; i < 17; i++) if (sel == sels[i]) return YES;
    return NO;
}

@implementation NVMTL4ComputeEncoder
- (instancetype)initWithCommandBuffer:(NVMTL4CommandBuffer *)cb { if ((self = [super init])) { _cb = cb; } return self; }
- (id<MTL4CommandBuffer>)commandBuffer { return _cb; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; if (_enc) [(id)_enc setLabel:l]; }
- (MTLStages)stages { return MTLStageDispatch | MTLStageBlit; }
- (void)nvmtlCloseUnderlying { if (_enc) { [(id)_enc endEncoding]; _enc = nil; _kind = 0; } }
// Open (or keep) the Metal 3 compute encoder, with the state set so far.
- (id<MTLComputeCommandEncoder>)nvmtlCompute {
    if (_kind == 1) return _enc;
    [self nvmtlCloseUnderlying];
    id<MTLComputeCommandEncoder> e = [_cb->_u computeCommandEncoder];
    _enc = e; _kind = 1; if (_label) e.label = _label;
    if (_ps) [e setComputePipelineState:_ps];
    uint32_t tm = _tgMask;
    while (tm) { unsigned i = (unsigned)__builtin_ctz(tm); tm &= tm - 1; [e setThreadgroupMemoryLength:_tgLen[i] atIndex:i]; }
    _needPush = YES;
    return e;
}
- (id<MTLBlitCommandEncoder>)nvmtlBlit {
    if (_kind == 2) return _enc;
    [self nvmtlCloseUnderlying];
    id<MTLBlitCommandEncoder> e = [_cb->_u blitCommandEncoder];
    _enc = e; _kind = 2; if (_label) e.label = _label;
    return e;
}
- (void)nvmtlPush {
    id<MTLComputeCommandEncoder> e = [self nvmtlCompute];
    if (_needPush || _pushedTable != _table || (_table && _pushedVer != _table->_ver)) {
        if (_table) {
            const uint64_t since = (!_needPush && _pushedTable == _table && nvmtl_m4_opt_on()) ? _pushedVer : 0;
            nvmtl_m4_push_table(_table, e, NVMTL4_ST_COMPUTE, since);
        }
        _pushedTable = _table; _pushedVer = _table ? _table->_ver : 0; _needPush = NO;
    }
}
- (id)forwardingTargetForSelector:(SEL)sel {
    if (nvmtl_m4_is_blit_sel(sel)) return [self nvmtlBlit];
    return nil;
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)ps { _ps = ps; if (_kind == 1) [(id<MTLComputeCommandEncoder>)_enc setComputePipelineState:ps]; }
- (void)setArgumentTable:(id<MTL4ArgumentTable>)t {
    if (!nvmtl_m4_opt_on() || _table != (NVMTL4ArgumentTable *)t) { _table = (NVMTL4ArgumentTable *)t; _needPush = YES; }
}
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)i {
    if (i < 32) { _tgLen[i] = len; _tgMask |= (1u << i); }
    if (_kind == 1) [(id<MTLComputeCommandEncoder>)_enc setThreadgroupMemoryLength:len atIndex:i];
}
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h { nvlog("Metal 4: compute setImageblockWidth:height: (tile shading) is not implemented"); }
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { [self nvmtlPush]; [(id<MTLComputeCommandEncoder>)_enc dispatchThreadgroups:g threadsPerThreadgroup:t]; }
- (void)dispatchThreads:(MTLSize)g threadsPerThreadgroup:(MTLSize)t { [self nvmtlPush]; [(id<MTLComputeCommandEncoder>)_enc dispatchThreads:g threadsPerThreadgroup:t]; }
- (void)dispatchThreadgroupsWithIndirectBuffer:(MTLGPUAddress)a threadsPerThreadgroup:(MTLSize)t {
    id<MTLBuffer> b = nil; NSUInteger off = 0;
    if (!nvmtl_m4_resolve(a, &b, &off)) { nvmtl_m4_unresolved("dispatchThreadgroupsWithIndirectBuffer", a); return; }
    [self nvmtlPush]; [(id<MTLComputeCommandEncoder>)_enc dispatchThreadgroupsWithIndirectBuffer:b indirectBufferOffset:off threadsPerThreadgroup:t];
}
- (void)dispatchThreadsWithIndirectBuffer:(MTLGPUAddress)a { nvlog("Metal 4: dispatchThreadsWithIndirectBuffer: (threads, not threadgroups, from a buffer) is not implemented - dispatch dropped"); }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r { [self nvmtlPush]; [(id<MTLComputeCommandEncoder>)_enc executeCommandsInBuffer:icb withRange:r]; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb indirectBuffer:(MTLGPUAddress)a {
    id<MTLBuffer> b = nil; NSUInteger off = 0;
    if (!nvmtl_m4_resolve(a, &b, &off)) { nvmtl_m4_unresolved("executeCommandsInBuffer", a); return; }
    [self nvmtlPush]; [(id<MTLComputeCommandEncoder>)_enc executeCommandsInBuffer:icb indirectBuffer:b indirectBufferOffset:off];
}
// Serial dispatch already orders everything the encoder records; a barrier needs no further command.
- (void)barrierAfterQueueStages:(MTLStages)a beforeStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v {}
- (void)barrierAfterStages:(MTLStages)a beforeQueueStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v {}
- (void)barrierAfterEncoderStages:(MTLStages)a beforeEncoderStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v {}
- (void)updateFence:(id<MTLFence>)f afterEncoderStages:(MTLStages)s { if (!_enc) [self nvmtlCompute]; [(id)_enc updateFence:f]; }
- (void)waitForFence:(id<MTLFence>)f beforeEncoderStages:(MTLStages)s { if (!_enc) [self nvmtlCompute]; [(id)_enc waitForFence:f]; }
- (void)insertDebugSignpost:(NSString *)s {}
- (void)pushDebugGroup:(NSString *)s {}
- (void)popDebugGroup {}
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)g intoHeap:(id<MTL4CounterHeap>)h atIndex:(NSUInteger)i {
    if (![(id)h isKindOfClass:[NVMTL4CounterHeap class]]) { nvlog("Metal 4: writeTimestamp into a heap this device did not make - dropped"); return; }
    [self nvmtlPush]; [(id<MTLComputeCommandEncoder>)_enc sampleCountersInBuffer:((NVMTL4CounterHeap *)h)->_sb atSampleIndex:i withBarrier:g == MTL4TimestampGranularityPrecise];
}
- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)a descriptor:(MTL4AccelerationStructureDescriptor *)d scratchBuffer:(MTL4BufferRange)s { nvlog("Metal 4: MTL4 acceleration structure builds are not implemented"); }
- (void)endEncoding { if (_ended) return; _ended = YES; [self nvmtlCloseUnderlying]; _cb->_openEnc = nil; }
- (void)dealloc { if (!_ended) [self nvmtlCloseUnderlying]; }
@end

// ---- render encoder -----------------------------------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
@interface NVMTL4RenderEncoder : NSObject <MTL4RenderCommandEncoder> {
    @public NVMTL4CommandBuffer *_cb; id<MTLRenderCommandEncoder> _enc; NSString *_label; BOOL _ended;
    NVMTL4ArgumentTable *_tab[6]; __weak NVMTL4ArgumentTable *_pushedTab[6]; uint64_t _pushedVer[6];
    __weak id<MTLBuffer> _idxBuf; uint64_t _idxBase, _idxEnd, _idxEpoch;
}
@end
@implementation NVMTL4RenderEncoder
@dynamic tileHeight, tileWidth;
- (id<MTL4CommandBuffer>)commandBuffer { return _cb; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; _enc.label = l; }
- (id)forwardingTargetForSelector:(SEL)sel { return _enc; }   // every call whose signature Metal 3 shares: viewport, scissor, cull, depth bias, stencil, ...
- (void)nvmtlFlush {
    const BOOL opt = nvmtl_m4_opt_on();
    for (int s = NVMTL4_ST_VERTEX; s <= NVMTL4_ST_MESH; s++) {
        NVMTL4ArgumentTable *t = _tab[s];
        if (!t) continue;
        if (_pushedTab[s] == t && _pushedVer[s] == t->_ver) continue;
        const uint64_t since = (opt && _pushedTab[s] == t) ? _pushedVer[s] : 0;
        nvmtl_m4_push_table(t, _enc, (NVMTL4Stage)s, since);
        _pushedTab[s] = t; _pushedVer[s] = t->_ver;
    }
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)ps { [_enc setRenderPipelineState:ps]; }
- (void)setArgumentTable:(id<MTL4ArgumentTable>)t atStages:(MTLRenderStages)stages {
    NVMTL4ArgumentTable *tab = (NVMTL4ArgumentTable *)t;
    const BOOL opt = nvmtl_m4_opt_on();
    if (stages & MTLRenderStageVertex)   { if (!opt || _tab[NVMTL4_ST_VERTEX] != tab)   { _tab[NVMTL4_ST_VERTEX] = tab;   _pushedTab[NVMTL4_ST_VERTEX] = nil;   _pushedVer[NVMTL4_ST_VERTEX] = 0; } }
    if (stages & MTLRenderStageFragment) { if (!opt || _tab[NVMTL4_ST_FRAGMENT] != tab) { _tab[NVMTL4_ST_FRAGMENT] = tab; _pushedTab[NVMTL4_ST_FRAGMENT] = nil; _pushedVer[NVMTL4_ST_FRAGMENT] = 0; } }
    if (stages & MTLRenderStageTile)     { if (!opt || _tab[NVMTL4_ST_TILE] != tab)     { _tab[NVMTL4_ST_TILE] = tab;     _pushedTab[NVMTL4_ST_TILE] = nil;     _pushedVer[NVMTL4_ST_TILE] = 0; } }
    if (stages & MTLRenderStageObject)   { if (!opt || _tab[NVMTL4_ST_OBJECT] != tab)   { _tab[NVMTL4_ST_OBJECT] = tab;   _pushedTab[NVMTL4_ST_OBJECT] = nil;   _pushedVer[NVMTL4_ST_OBJECT] = 0; } }
    if (stages & MTLRenderStageMesh)     { if (!opt || _tab[NVMTL4_ST_MESH] != tab)     { _tab[NVMTL4_ST_MESH] = tab;     _pushedTab[NVMTL4_ST_MESH] = nil;     _pushedVer[NVMTL4_ST_MESH] = 0; } }
}
- (void)setColorAttachmentMap:(MTLLogicalToPhysicalColorAttachmentMap *)map { nvlog("Metal 4: setColorAttachmentMap: (logical-to-physical colour attachment mapping) is not implemented - identity kept"); }
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c { [self nvmtlFlush]; [_enc drawPrimitives:p vertexStart:s vertexCount:c]; }
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)n { [self nvmtlFlush]; [_enc drawPrimitives:p vertexStart:s vertexCount:c instanceCount:n]; }
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)n baseInstance:(NSUInteger)bi { [self nvmtlFlush]; [_enc drawPrimitives:p vertexStart:s vertexCount:c instanceCount:n baseInstance:bi]; }
- (BOOL)nvmtlIndex:(MTLGPUAddress)a buffer:(id<MTLBuffer> *)b offset:(NSUInteger *)o what:(const char *)w {
    if (nvmtl_m4_opt_on() && a) {
        const uint64_t ep = atomic_load_explicit(&nvmtl_m4_epoch, memory_order_acquire);
        if (_idxEpoch == ep && _idxBase <= a && a < _idxEnd) {
            id<MTLBuffer> cb = _idxBuf;
            if (cb) { *b = cb; *o = (NSUInteger)(a - _idxBase); return YES; }
        }
        uint64_t base = 0, end = 0, rep = 0;
        if (nvmtl_m4_resolve_ex(a, b, o, &base, &end, &rep)) {
            _idxBuf = *b; _idxBase = base; _idxEnd = end; _idxEpoch = rep;
            return YES;
        }
        nvmtl_m4_unresolved(w, a); return NO;
    }
    if (nvmtl_m4_resolve(a, b, o)) return YES;
    nvmtl_m4_unresolved(w, a); return NO;
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(MTLGPUAddress)a indexBufferLength:(NSUInteger)len {
    id<MTLBuffer> b; NSUInteger o; if (![self nvmtlIndex:a buffer:&b offset:&o what:"drawIndexedPrimitives"]) return;
    [self nvmtlFlush]; [_enc drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:b indexBufferOffset:o];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(MTLGPUAddress)a indexBufferLength:(NSUInteger)len instanceCount:(NSUInteger)ic {
    id<MTLBuffer> b; NSUInteger o; if (![self nvmtlIndex:a buffer:&b offset:&o what:"drawIndexedPrimitives"]) return;
    [self nvmtlFlush]; [_enc drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:b indexBufferOffset:o instanceCount:ic];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t indexBuffer:(MTLGPUAddress)a indexBufferLength:(NSUInteger)len
                instanceCount:(NSUInteger)ic baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    id<MTLBuffer> b; NSUInteger o; if (![self nvmtlIndex:a buffer:&b offset:&o what:"drawIndexedPrimitives"]) return;
    [self nvmtlFlush]; [_enc drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:b indexBufferOffset:o instanceCount:ic baseVertex:bv baseInstance:bi];
}
- (void)drawPrimitives:(MTLPrimitiveType)p indirectBuffer:(MTLGPUAddress)a {
    id<MTLBuffer> b; NSUInteger o; if (![self nvmtlIndex:a buffer:&b offset:&o what:"drawPrimitives indirect"]) return;
    [self nvmtlFlush]; [_enc drawPrimitives:p indirectBuffer:b indirectBufferOffset:o];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexType:(MTLIndexType)t indexBuffer:(MTLGPUAddress)a indexBufferLength:(NSUInteger)len indirectBuffer:(MTLGPUAddress)ia {
    id<MTLBuffer> b, ib; NSUInteger o, io;
    if (![self nvmtlIndex:a buffer:&b offset:&o what:"drawIndexedPrimitives indirect index"] || ![self nvmtlIndex:ia buffer:&ib offset:&io what:"drawIndexedPrimitives indirect args"]) return;
    [self nvmtlFlush]; [_enc drawIndexedPrimitives:p indexType:t indexBuffer:b indexBufferOffset:o indirectBuffer:ib indirectBufferOffset:io];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r { [self nvmtlFlush]; [_enc executeCommandsInBuffer:icb withRange:r]; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb indirectBuffer:(MTLGPUAddress)a {
    id<MTLBuffer> b; NSUInteger o; if (![self nvmtlIndex:a buffer:&b offset:&o what:"executeCommandsInBuffer"]) return;
    [self nvmtlFlush]; [_enc executeCommandsInBuffer:icb indirectBuffer:b indirectBufferOffset:o];
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)i { [_enc setObjectThreadgroupMemoryLength:len atIndex:i]; }
- (void)drawMeshThreadgroups:(MTLSize)g threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m { [self nvmtlFlush]; [_enc drawMeshThreadgroups:g threadsPerObjectThreadgroup:o threadsPerMeshThreadgroup:m]; }
- (void)drawMeshThreads:(MTLSize)g threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m { [self nvmtlFlush]; [_enc drawMeshThreads:g threadsPerObjectThreadgroup:o threadsPerMeshThreadgroup:m]; }
- (void)drawMeshThreadgroupsWithIndirectBuffer:(MTLGPUAddress)a threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m {
    id<MTLBuffer> b; NSUInteger off; if (![self nvmtlIndex:a buffer:&b offset:&off what:"drawMeshThreadgroupsWithIndirectBuffer"]) return;
    [self nvmtlFlush]; [_enc drawMeshThreadgroupsWithIndirectBuffer:b indirectBufferOffset:off threadsPerObjectThreadgroup:o threadsPerMeshThreadgroup:m];
}
- (void)dispatchThreadsPerTile:(MTLSize)s { [self nvmtlFlush]; [_enc dispatchThreadsPerTile:s]; }
- (void)barrierAfterQueueStages:(MTLStages)a beforeStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v {}
- (void)barrierAfterStages:(MTLStages)a beforeQueueStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v {}
// A barrier between draws of one render pass: the Metal 3 encoder orders its draws; texture self-dependencies go through
// the encoder's own barrier when the app marks them.
- (void)barrierAfterEncoderStages:(MTLStages)a beforeEncoderStages:(MTLStages)b visibilityOptions:(MTL4VisibilityOptions)v {
    if ([_enc respondsToSelector:@selector(memoryBarrierWithScope:afterStages:beforeStages:)])
        [_enc memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures | MTLBarrierScopeRenderTargets afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b];
}
- (void)updateFence:(id<MTLFence>)f afterEncoderStages:(MTLStages)s { [_enc updateFence:f afterStages:(MTLRenderStages)s]; }
- (void)waitForFence:(id<MTLFence>)f beforeEncoderStages:(MTLStages)s { [_enc waitForFence:f beforeStages:(MTLRenderStages)s]; }
- (void)insertDebugSignpost:(NSString *)s {}
- (void)pushDebugGroup:(NSString *)s {}
- (void)popDebugGroup {}
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)g afterStage:(MTLRenderStages)st intoHeap:(id<MTL4CounterHeap>)h atIndex:(NSUInteger)i {
    if (![(id)h isKindOfClass:[NVMTL4CounterHeap class]]) { nvlog("Metal 4: writeTimestamp into a heap this device did not make - dropped"); return; }
    [self nvmtlFlush]; [(id<MTLRenderCommandEncoder>)_enc sampleCountersInBuffer:((NVMTL4CounterHeap *)h)->_sb atSampleIndex:i withBarrier:st != MTLRenderStageVertex];
}
- (void)endEncoding { if (_ended) return; _ended = YES; [_enc endEncoding]; _cb->_openEnc = nil; }
- (void)dealloc { if (!_ended) [_enc endEncoding]; }
@end

// ---- command buffer methods ---------------------------------------------------------------------------------------------
@implementation NVMTL4CommandBuffer
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l { _label = [l copy]; _u.label = l; }
- (id<MTLCommandBuffer>)nvmtlUnderlying {
    if (!_u) { _u = [nvmtl_m4_hidden_queue(_dev) commandBuffer]; if (_label) _u.label = _label; }
    return _u;
}
// Contract with the MetalFX side: the Metal 3 recording object between begin and end, nil outside that window.
- (NVMTLCommandBuffer *)nvmtl_recordingCommandBuffer { return (_begun && !_ended && [_u isKindOfClass:[NVMTLCommandBuffer class]]) ? (NVMTLCommandBuffer *)_u : nil; }
- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)a {
    if (_committed) { nvlog("Metal 4: beginCommandBufferWithAllocator: on a command buffer that was committed - a new recording starts"); _u = nil; _committed = NO; }
    _u = nil; [self nvmtlUnderlying]; _begun = YES; _ended = NO; [_sets removeAllObjects];
    _alloc = [a isKindOfClass:[NVMTL4Allocator class]] ? (NVMTL4Allocator *)a : nil;
    if (_alloc) atomic_fetch_add_explicit(&_alloc->_allocBytes, 4096, memory_order_relaxed);
}
- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)a options:(MTL4CommandBufferOptions *)o { [self beginCommandBufferWithAllocator:a]; }
- (void)endCommandBuffer {
    if (_openEnc) { nvlog("Metal 4: endCommandBuffer with an open encoder - ended for the app"); [(id)_openEnc endEncoding]; }
    _ended = YES;
}
- (id<MTL4ComputeCommandEncoder>)computeCommandEncoder {
    if (!_begun) { nvlog("Metal 4: computeCommandEncoder before beginCommandBufferWithAllocator:"); return nil; }
    NVMTL4ComputeEncoder *e = [[NVMTL4ComputeEncoder alloc] initWithCommandBuffer:self];
    [self nvmtlUnderlying]; _openEnc = e;
    NVMTL4Allocator *al = _alloc; if (al) atomic_fetch_add_explicit(&al->_allocBytes, 1024, memory_order_relaxed);
    return e;
}
- (id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)d {
    return [self renderCommandEncoderWithDescriptor:d options:MTL4RenderEncoderOptionNone];
}
- (id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)d options:(MTL4RenderEncoderOptions)o {
    if (!_begun) { nvlog("Metal 4: renderCommandEncoderWithDescriptor: before beginCommandBufferWithAllocator:"); return nil; }
    const BOOL resuming = (o & MTL4RenderEncoderOptionResuming) != 0;
    const BOOL suspending = (o & MTL4RenderEncoderOptionSuspending) != 0;
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *c = d.colorAttachments[i];
        if (!c.texture) continue;
        MTLRenderPassColorAttachmentDescriptor *cp = [c copy];
        if (resuming) cp.loadAction = MTLLoadActionLoad;
        if (suspending && cp.storeAction != MTLStoreActionStore) cp.storeAction = MTLStoreActionStore;
        p.colorAttachments[i] = cp;
    }
    if (d.depthAttachment.texture) {
        MTLRenderPassDepthAttachmentDescriptor *dp = [d.depthAttachment copy];
        if (resuming) dp.loadAction = MTLLoadActionLoad;
        if (suspending && dp.storeAction != MTLStoreActionStore) dp.storeAction = MTLStoreActionStore;
        p.depthAttachment = dp;
    }
    if (d.stencilAttachment.texture) {
        MTLRenderPassStencilAttachmentDescriptor *sp = [d.stencilAttachment copy];
        if (resuming) sp.loadAction = MTLLoadActionLoad;
        if (suspending && sp.storeAction != MTLStoreActionStore) sp.storeAction = MTLStoreActionStore;
        p.stencilAttachment = sp;
    }
    p.renderTargetArrayLength = d.renderTargetArrayLength; p.imageblockSampleLength = d.imageblockSampleLength;
    p.threadgroupMemoryLength = d.threadgroupMemoryLength; p.tileWidth = d.tileWidth; p.tileHeight = d.tileHeight;
    p.defaultRasterSampleCount = d.defaultRasterSampleCount; p.renderTargetWidth = d.renderTargetWidth; p.renderTargetHeight = d.renderTargetHeight;
    p.rasterizationRateMap = d.rasterizationRateMap; p.visibilityResultBuffer = d.visibilityResultBuffer;
    id<MTLRenderCommandEncoder> r = [[self nvmtlUnderlying] renderCommandEncoderWithDescriptor:p];
    if (!r) return nil;
    NVMTL4RenderEncoder *e = [NVMTL4RenderEncoder new]; e->_cb = self; e->_enc = r; _openEnc = e;
    NVMTL4Allocator *al = _alloc; if (al) atomic_fetch_add_explicit(&al->_allocBytes, 1024, memory_order_relaxed);
    return e;
}
- (id<MTL4MachineLearningCommandEncoder>)machineLearningCommandEncoder { nvlog("Metal 4: machine learning encoders are not implemented"); return nil; }
- (void)useResidencySet:(id<MTLResidencySet>)s { if (!_sets) _sets = [NSMutableArray new]; if (s) [_sets addObject:s]; }   // held until commit; residency is implicit here
- (void)useResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])s count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self useResidencySet:s[i]]; }
- (void)pushDebugGroup:(NSString *)s { [[self nvmtlUnderlying] pushDebugGroup:s]; }
- (void)popDebugGroup { [[self nvmtlUnderlying] popDebugGroup]; }
- (void)writeTimestampIntoHeap:(id<MTL4CounterHeap>)h atIndex:(NSUInteger)i {
    if (![(id)h isKindOfClass:[NVMTL4CounterHeap class]]) { nvlog("Metal 4: writeTimestamp into a heap this device did not make - dropped"); return; }
    id<MTLBlitCommandEncoder> e = [[self nvmtlUnderlying] blitCommandEncoder];   // a command buffer level timestamp sits between encoders
    [e sampleCountersInBuffer:((NVMTL4CounterHeap *)h)->_sb atSampleIndex:i withBarrier:YES]; [e endEncoding];
}
// The resolve is done on the CPU when this command buffer has completed (the timestamps are read back then, as the Metal 3 counters
// are), so the destination must be CPU-visible; the fences are not needed for that order and are ignored.
- (void)resolveCounterHeap:(id<MTL4CounterHeap>)h withRange:(NSRange)r intoBuffer:(MTL4BufferRange)b waitFence:(id<MTLFence>)w updateFence:(id<MTLFence>)u {
    id<MTLBuffer> dst = nil; NSUInteger off = 0;
    if (![(id)h isKindOfClass:[NVMTL4CounterHeap class]] || !nvmtl_m4_resolve(b.bufferAddress, &dst, &off) || !dst.contents || !nvmtl_heap_resolve_fits(r.length, off, dst.length)) {
        nvlog("Metal 4: resolveCounterHeap: unusable heap, range or destination (it must be CPU-visible and hold %lu entries) - dropped", (unsigned long)r.length); return; }
    id<MTL4CounterHeap> heap = h;
    [[self nvmtlUnderlying] addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        NSData *d = [heap resolveCounterRange:r];
        if (d.length == r.length * 8u) memcpy((uint8_t *)dst.contents + off, d.bytes, d.length); else nvlog("Metal 4: resolveCounterHeap: the timestamps could not be read back");
    }];
}
@end

// ---- commit feedback ----------------------------------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
@interface NVMTL4Feedback : NSObject <MTL4CommitFeedback> { @public NSError *_err; CFTimeInterval _t0, _t1; } @end
@implementation NVMTL4Feedback
- (NSError *)error { return _err; }
- (CFTimeInterval)GPUStartTime { return _t0; }
- (CFTimeInterval)GPUEndTime { return _t1; }
@end

// On macOS 26.x, MTL4CommitOptions stores handlers in an internal _MTL4CommitFeedbackDispatch object
// exposed via -commitFeedbackDispatch, which dispatches them with -executeBlocksWithCommitFeedback:.
// Never cast an arbitrary ivar object to a block pointer (on 26.5.2 _commitFeedbackDispatch holds a
// C++ std::vector of blocks, so invoking it as a block jumps into a heap pointer and triggers SIGBUS).
API_AVAILABLE(macos(26.0))
static id nvmtl_m4_feedback_target(MTL4CommitOptions *o)
{
    if (!o) return nil;
    static SEL selDisp, selExec;
    static Class blockCls;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        selDisp = sel_registerName("commitFeedbackDispatch");
        selExec = sel_registerName("executeBlocksWithCommitFeedback:");
        blockCls = NSClassFromString(@"NSBlock");
    });
    if ([o respondsToSelector:selDisp]) {
        id d = ((id (*)(id, SEL))objc_msgSend)(o, selDisp);
        if (d && [d respondsToSelector:selExec]) return d;
        return nil;
    }
    // Defensive fallback if another macOS release stores an NSArray of blocks directly.
    static Ivar iv; static dispatch_once_t ivOnce;
    dispatch_once(&ivOnce, ^{
        unsigned n = 0; Ivar *l = class_copyIvarList([MTL4CommitOptions class], &n);
        for (unsigned i = 0; i < n; i++) {
            const char *nm = ivar_getName(l[i]);
            const char *ty = ivar_getTypeEncoding(l[i]);
            if (nm && ty && ty[0] == '@' && (strstr(nm, "andler") || strstr(nm, "eedback"))) { iv = l[i]; break; }
        }
        free(l);
        if (!iv) nvlog("Metal 4: MTL4CommitOptions has no recognised feedback dispatch or handler ivar - commit feedback handlers will not run");
    });
    if (!iv) return nil;
    id v = object_getIvar(o, iv);
    if (!v) return nil;
    if ([v respondsToSelector:selExec]) return v;
    if ([v isKindOfClass:[NSArray class]]) return [(NSArray *)v copy];
    if (blockCls && [v isKindOfClass:blockCls]) return @[v];
    nvlog("Metal 4: MTL4CommitOptions feedback ivar holds unexpected class %s - skipped safely", class_getName([v class]));
    return nil;
}

API_AVAILABLE(macos(26.0))
static void nvmtl_m4_fire_feedback(id target, id<MTL4CommitFeedback> fb)
{
    if (!target) return;
    static SEL selExec;
    static Class blockCls;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        selExec = sel_registerName("executeBlocksWithCommitFeedback:");
        blockCls = NSClassFromString(@"NSBlock");
    });
    if ([target respondsToSelector:selExec]) {
        ((void (*)(id, SEL, id))objc_msgSend)(target, selExec, fb);
    } else if ([target isKindOfClass:[NSArray class]]) {
        for (id h in (NSArray *)target) {
            if (!blockCls || [h isKindOfClass:blockCls]) ((MTL4CommitFeedbackHandler)h)(fb);
        }
    }
}

// ---- queue --------------------------------------------------------------------------------------------------------------
@interface NVMTL4PendingWait : NSObject { @public id<MTLEvent> _ev; uint64_t _val; } @end
@implementation NVMTL4PendingWait @end

API_AVAILABLE(macos(26.0))
@interface NVMTL4Queue : NSObject <MTL4CommandQueue> {
    @public id<MTLDevice> _dev; NSString *_label; dispatch_queue_t _fb; NSMutableArray *_sets;
    os_unfair_lock _waitLock; NSMutableArray<NVMTL4PendingWait *> *_pendingWaits;
} @end
@implementation NVMTL4Queue
- (instancetype)init {
    if ((self = [super init])) _waitLock = OS_UNFAIR_LOCK_INIT;
    return self;
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (NSArray<NVMTL4PendingWait *> *)nvmtlTakePendingWaits {
    os_unfair_lock_lock(&_waitLock);
    NSArray<NVMTL4PendingWait *> *w = _pendingWaits.count ? _pendingWaits : nil;
    _pendingWaits = nil;
    os_unfair_lock_unlock(&_waitLock);
    return w;
}
- (void)commit:(const id<MTL4CommandBuffer> __unsafe_unretained [])cbs count:(NSUInteger)n { [self nvmtlCommit:cbs count:n options:nil]; }
- (void)commit:(const id<MTL4CommandBuffer> __unsafe_unretained [])cbs count:(NSUInteger)n options:(MTL4CommitOptions *)options { [self nvmtlCommit:cbs count:n options:options]; }
- (void)nvmtlCommit:(const id<MTL4CommandBuffer> __unsafe_unretained [])cbs count:(NSUInteger)n options:(MTL4CommitOptions *)options {
    id fbTarget = nvmtl_m4_feedback_target(options);
    NSArray<NVMTL4PendingWait *> *waits = [self nvmtlTakePendingWaits];
    NSUInteger firstValid = NSNotFound, lastValid = NSNotFound;
    for (NSUInteger i = 0; i < n; i++) {
        NVMTL4CommandBuffer *c = (NVMTL4CommandBuffer *)cbs[i];
        if ([c isKindOfClass:[NVMTL4CommandBuffer class]] && c->_u) {
            if (firstValid == NSNotFound) firstValid = i;
            lastValid = i;
        }
    }
    if (lastValid == NSNotFound) {
        if (waits.count) {
            id<MTLCommandBuffer> wc = [nvmtl_m4_hidden_queue(_dev) commandBuffer];
            for (NVMTL4PendingWait *w in waits) [wc encodeWaitForEvent:w->_ev value:w->_val];
            if (fbTarget) {
                dispatch_queue_t fq = _fb ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
                [wc addCompletedHandler:^(id<MTLCommandBuffer> done) {
                    NVMTL4Feedback *fb = [NVMTL4Feedback new]; fb->_err = done.error; fb->_t0 = done.GPUStartTime; fb->_t1 = done.GPUEndTime;
                    dispatch_async(fq, ^{ nvmtl_m4_fire_feedback(fbTarget, fb); });
                }];
            }
            [wc commit];
        } else if (fbTarget) {
            dispatch_queue_t fq = _fb ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
            dispatch_async(fq, ^{ nvmtl_m4_fire_feedback(fbTarget, [NVMTL4Feedback new]); });
        }
        return;
    }
    for (NSUInteger i = 0; i < n; i++) {
        NVMTL4CommandBuffer *c = (NVMTL4CommandBuffer *)cbs[i];
        if (![c isKindOfClass:[NVMTL4CommandBuffer class]]) { nvlog("Metal 4: commit: a command buffer that is not this driver's - skipped"); continue; }
        if (!c->_ended) { nvlog("Metal 4: commit: a command buffer that was not ended (endCommandBuffer) - ended for the app"); [c endCommandBuffer]; }
        id<MTLCommandBuffer> u = c->_u;
        if (!u) { nvlog("Metal 4: commit: an empty command buffer"); continue; }
        if (i == firstValid && waits.count) {
            if ([u isKindOfClass:[NVMTLCommandBuffer class]]) {
                NVMTLCommandBuffer *nu = (NVMTLCommandBuffer *)u;
                for (NSUInteger k = waits.count; k > 0; k--)
                    [nu nvmtlPrependWait:waits[k - 1]->_ev value:waits[k - 1]->_val];
            } else {
                id<MTLCommandBuffer> wc = [nvmtl_m4_hidden_queue(_dev) commandBuffer];
                for (NVMTL4PendingWait *w in waits) [wc encodeWaitForEvent:w->_ev value:w->_val];
                [wc commit];
            }
            waits = nil;
        }
        NSArray *sets = [c->_sets copy];                                    // keep the sets alive until the GPU is done
        BOOL wantFb = (i == lastValid && fbTarget != nil);
        if (sets.count || wantFb) {
            dispatch_queue_t fq = _fb ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
            [u addCompletedHandler:^(id<MTLCommandBuffer> done) {
                (void)sets;
                if (!wantFb) return;
                NVMTL4Feedback *fb = [NVMTL4Feedback new]; fb->_err = done.error; fb->_t0 = done.GPUStartTime; fb->_t1 = done.GPUEndTime;
                dispatch_async(fq, ^{ nvmtl_m4_fire_feedback(fbTarget, fb); });
            }];
        }
        c->_committed = YES; c->_u = nil; c->_begun = NO;                   // a later begin starts a fresh recording
        [u commit];
    }
}
// Queue-level waits coalesce onto the head of the next commit (or flush ahead of signalEvent/signalDrawable) so
// typical waitForEvent -> commit sequences avoid creating and submitting an extra empty Metal 3 command buffer.
- (void)signalEvent:(id<MTLEvent>)e value:(uint64_t)v {
    NSArray<NVMTL4PendingWait *> *waits = [self nvmtlTakePendingWaits];
    id<MTLCommandBuffer> c = [nvmtl_m4_hidden_queue(_dev) commandBuffer];
    for (NVMTL4PendingWait *w in waits) [c encodeWaitForEvent:w->_ev value:w->_val];
    [c encodeSignalEvent:e value:v]; [c commit];
}
- (void)waitForEvent:(id<MTLEvent>)e value:(uint64_t)v {
    if (!e) return;
    if (nvmtl_m4_opt_on()) {
        // Mirror NVMTLCommandBuffer's G79C_WAITHELD fast path: an event whose signaledValue has already reached `v`
        // (monotonic in Metal) needs no queue wait part and must not stall the ahead-submit lane.
        if ([(id)e respondsToSelector:@selector(signaledValue)] &&
            ((uint64_t (*)(id, SEL))objc_msgSend)(e, @selector(signaledValue)) >= v)
            return;
        NVMTL4PendingWait *w = [NVMTL4PendingWait new]; w->_ev = e; w->_val = v;
        os_unfair_lock_lock(&_waitLock);
        if (!_pendingWaits) _pendingWaits = [NSMutableArray new];
        [_pendingWaits addObject:w];
        os_unfair_lock_unlock(&_waitLock);
        return;
    }
    id<MTLCommandBuffer> c = [nvmtl_m4_hidden_queue(_dev) commandBuffer]; [c encodeWaitForEvent:e value:v]; [c commit];
}
// The app presents the drawable itself after signalDrawable:. The drawable's contents are flushed by a command buffer that
// presents nothing, so the later -present finds the frame complete.
- (void)signalDrawable:(id<MTLDrawable>)d {
    NSArray<NVMTL4PendingWait *> *waits = [self nvmtlTakePendingWaits];
    id<MTLCommandBuffer> c = [nvmtl_m4_hidden_queue(_dev) commandBuffer];
    for (NVMTL4PendingWait *w in waits) [c encodeWaitForEvent:w->_ev value:w->_val];
    if ([c isKindOfClass:[NVMTLCommandBuffer class]]) [(NVMTLCommandBuffer *)c nvmtlRecordDrawable:d presentation:^{}];
    [c commit];
}
- (void)waitForDrawable:(id<MTLDrawable>)d {}
- (void)addResidencySet:(id<MTLResidencySet>)s { @synchronized (self) { if (!_sets) _sets = [NSMutableArray new]; if (s && ![_sets containsObject:s]) [_sets addObject:s]; } }
- (void)addResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])s count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self addResidencySet:s[i]]; }
- (void)removeResidencySet:(id<MTLResidencySet>)s { @synchronized (self) { [_sets removeObject:s]; } }
- (void)removeResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])s count:(NSUInteger)n { for (NSUInteger i = 0; i < n; i++) [self removeResidencySet:s[i]]; }
- (void)updateTextureMappings:(id<MTLTexture>)t heap:(id<MTLHeap>)h operations:(const MTL4UpdateSparseTextureMappingOperation [])o count:(NSUInteger)n { nvlog("Metal 4: sparse texture mapping updates through the queue are not implemented"); }
- (void)copyTextureMappingsFromTexture:(id<MTLTexture>)s toTexture:(id<MTLTexture>)d operations:(const MTL4CopySparseTextureMappingOperation [])o count:(NSUInteger)n { nvlog("Metal 4: sparse texture mapping copies through the queue are not implemented"); }
- (void)updateBufferMappings:(id<MTLBuffer>)b heap:(id<MTLHeap>)h operations:(const MTL4UpdateSparseBufferMappingOperation [])o count:(NSUInteger)n { nvlog("Metal 4: sparse buffer mapping updates through the queue are not implemented"); }
- (void)copyBufferMappingsFromBuffer:(id<MTLBuffer>)s toBuffer:(id<MTLBuffer>)d operations:(const MTL4CopySparseBufferMappingOperation [])o count:(NSUInteger)n { nvlog("Metal 4: sparse buffer mapping copies through the queue are not implemented"); }
@end

// ---- compiler -----------------------------------------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
@interface NVMTL4CompilerTask : NSObject <MTL4CompilerTask> { @public id<MTL4Compiler> _comp; dispatch_semaphore_t _done; MTL4CompilerTaskStatus _st; } @end
@implementation NVMTL4CompilerTask
- (id<MTL4Compiler>)compiler { return _comp; }
- (MTL4CompilerTaskStatus)status { return _st; }
- (void)waitUntilCompleted { if (_done) dispatch_semaphore_wait(_done, DISPATCH_TIME_FOREVER), dispatch_semaphore_signal(_done); }
@end

API_AVAILABLE(macos(26.0))
@interface NVMTL4Compiler : NSObject <MTL4Compiler> { @public id<MTLDevice> _dev; NSString *_label; id<MTL4PipelineDataSetSerializer> _ser; } @end

// A Metal 4 function descriptor as a Metal 3 function.
API_AVAILABLE(macos(26.0))
static id<MTLFunction> nvmtl_m4_function(MTL4FunctionDescriptor *fd, NSError **err)
{
    if (!fd) return nil;
    if ([fd isKindOfClass:[MTL4LibraryFunctionDescriptor class]]) {
        MTL4LibraryFunctionDescriptor *l = (MTL4LibraryFunctionDescriptor *)fd;
        id<MTLFunction> f = l.name ? [l.library newFunctionWithName:l.name] : nil;
        if (!f && err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Function '%@' not found in the library", l.name ?: @"(nil)"] }];
        return f;
    }
    if ([fd isKindOfClass:[MTL4SpecializedFunctionDescriptor class]]) {
        MTL4SpecializedFunctionDescriptor *s = (MTL4SpecializedFunctionDescriptor *)fd;
        if (![s.functionDescriptor isKindOfClass:[MTL4LibraryFunctionDescriptor class]]) {
            if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{ NSLocalizedDescriptionKey: @"Metal 4: a specialized function must wrap a library function descriptor" }];
            return nil;
        }
        MTL4LibraryFunctionDescriptor *l = (MTL4LibraryFunctionDescriptor *)s.functionDescriptor;
        MTLFunctionDescriptor *d = [MTLFunctionDescriptor functionDescriptor];
        d.name = l.name; d.specializedName = s.specializedName; d.constantValues = s.constantValues;
        return [l.library newFunctionWithDescriptor:d error:err];
    }
    if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Metal 4: %@ function descriptors are not implemented", NSStringFromClass([fd class])] }];
    return nil;
}

API_AVAILABLE(macos(26.0))
static void nvmtl_m4_convert_attachments(MTL4RenderPipelineColorAttachmentDescriptorArray *src, MTLRenderPipelineColorAttachmentDescriptorArray *dst)
{
    for (NSUInteger i = 0; i < 8; i++) {
        MTL4RenderPipelineColorAttachmentDescriptor *s = src[i]; MTLRenderPipelineColorAttachmentDescriptor *d = dst[i];
        d.pixelFormat = s.pixelFormat; d.blendingEnabled = s.blendingState == MTL4BlendStateEnabled;
        d.sourceRGBBlendFactor = s.sourceRGBBlendFactor; d.destinationRGBBlendFactor = s.destinationRGBBlendFactor; d.rgbBlendOperation = s.rgbBlendOperation;
        d.sourceAlphaBlendFactor = s.sourceAlphaBlendFactor; d.destinationAlphaBlendFactor = s.destinationAlphaBlendFactor; d.alphaBlendOperation = s.alphaBlendOperation;
        d.writeMask = s.writeMask;
    }
}

@implementation NVMTL4Compiler
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (id<MTL4PipelineDataSetSerializer>)pipelineDataSetSerializer { return _ser; }
- (id<MTLLibrary>)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)d error:(NSError **)err {
    if (!d.source) { if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{ NSLocalizedDescriptionKey: @"Metal 4: a library descriptor needs source" }]; return nil; }
    id<MTLLibrary> l = [_dev newLibraryWithSource:d.source options:d.options error:err];
    if (l && d.name) l.label = d.name;
    return l;
}
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)lib error:(NSError **)err { return [_dev newDynamicLibrary:lib error:err]; }
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)err { return [_dev newDynamicLibraryWithURL:url error:err]; }
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d compilerTaskOptions:(MTL4CompilerTaskOptions *)o error:(NSError **)err {
    id<MTLFunction> f = nvmtl_m4_function(d.computeFunctionDescriptor, err);
    if (!f) return nil;
    MTLComputePipelineDescriptor *p = [MTLComputePipelineDescriptor new];
    if (d.label) p.label = d.label;   /* Metal asserts on a nil label */ p.computeFunction = f;
    p.threadGroupSizeIsMultipleOfThreadExecutionWidth = d.threadGroupSizeIsMultipleOfThreadExecutionWidth;
    if (d.maxTotalThreadsPerThreadgroup) p.maxTotalThreadsPerThreadgroup = d.maxTotalThreadsPerThreadgroup;
    p.supportIndirectCommandBuffers = d.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
    return [_dev newComputePipelineStateWithDescriptor:p options:MTLPipelineOptionNone reflection:nil error:err];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)dl compilerTaskOptions:(MTL4CompilerTaskOptions *)o error:(NSError **)err {
    if (dl) nvlog("Metal 4: dynamic linking descriptors are not implemented - the pipeline is built without them");
    return [self newComputePipelineStateWithDescriptor:d compilerTaskOptions:o error:err];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)desc compilerTaskOptions:(MTL4CompilerTaskOptions *)o error:(NSError **)err {
    if ([desc isKindOfClass:[MTL4RenderPipelineDescriptor class]]) {
        MTL4RenderPipelineDescriptor *d = (MTL4RenderPipelineDescriptor *)desc;
        MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
        if (d.label) p.label = d.label;   /* Metal asserts on a nil label */
        p.vertexFunction = nvmtl_m4_function(d.vertexFunctionDescriptor, err);
        if (d.vertexFunctionDescriptor && !p.vertexFunction) return nil;
        p.fragmentFunction = nvmtl_m4_function(d.fragmentFunctionDescriptor, err);
        if (d.fragmentFunctionDescriptor && !p.fragmentFunction) return nil;
        p.vertexDescriptor = d.vertexDescriptor; p.rasterSampleCount = d.rasterSampleCount;
        p.alphaToCoverageEnabled = d.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
        p.alphaToOneEnabled = d.alphaToOneState == MTL4AlphaToOneStateEnabled;
        p.rasterizationEnabled = d.rasterizationEnabled; p.maxVertexAmplificationCount = d.maxVertexAmplificationCount;
        p.inputPrimitiveTopology = d.inputPrimitiveTopology;
        p.supportIndirectCommandBuffers = d.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
        nvmtl_m4_convert_attachments(d.colorAttachments, p.colorAttachments);
        return [_dev newRenderPipelineStateWithDescriptor:p error:err];
    }
    if ([desc isKindOfClass:[MTL4MeshRenderPipelineDescriptor class]]) {
        MTL4MeshRenderPipelineDescriptor *d = (MTL4MeshRenderPipelineDescriptor *)desc;
        MTLMeshRenderPipelineDescriptor *p = [MTLMeshRenderPipelineDescriptor new];
        if (d.label) p.label = d.label;   /* Metal asserts on a nil label */
        p.objectFunction = nvmtl_m4_function(d.objectFunctionDescriptor, err);
        if (d.objectFunctionDescriptor && !p.objectFunction) return nil;
        p.meshFunction = nvmtl_m4_function(d.meshFunctionDescriptor, err);
        if (d.meshFunctionDescriptor && !p.meshFunction) return nil;
        p.fragmentFunction = nvmtl_m4_function(d.fragmentFunctionDescriptor, err);
        if (d.fragmentFunctionDescriptor && !p.fragmentFunction) return nil;
        p.maxTotalThreadsPerObjectThreadgroup = d.maxTotalThreadsPerObjectThreadgroup; p.maxTotalThreadsPerMeshThreadgroup = d.maxTotalThreadsPerMeshThreadgroup;
        p.requiredThreadsPerObjectThreadgroup = d.requiredThreadsPerObjectThreadgroup; p.requiredThreadsPerMeshThreadgroup = d.requiredThreadsPerMeshThreadgroup;
        p.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = d.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth;
        p.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = d.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth;
        p.payloadMemoryLength = d.payloadMemoryLength; p.maxTotalThreadgroupsPerMeshGrid = d.maxTotalThreadgroupsPerMeshGrid;
        p.rasterSampleCount = d.rasterSampleCount;
        p.alphaToCoverageEnabled = d.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
        p.alphaToOneEnabled = d.alphaToOneState == MTL4AlphaToOneStateEnabled;
        p.rasterizationEnabled = d.rasterizationEnabled; p.maxVertexAmplificationCount = d.maxVertexAmplificationCount;
        p.supportIndirectCommandBuffers = d.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
        nvmtl_m4_convert_attachments(d.colorAttachments, p.colorAttachments);
        return [_dev newRenderPipelineStateWithMeshDescriptor:p options:MTLPipelineOptionNone reflection:nil error:err];
    }
    if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Metal 4: %@ render pipelines are not implemented", NSStringFromClass([desc class])] }];
    return nil;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)d dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)dl compilerTaskOptions:(MTL4CompilerTaskOptions *)o error:(NSError **)err {
    if (dl) nvlog("Metal 4: dynamic linking descriptors are not implemented - the pipeline is built without them");
    return [self newRenderPipelineStateWithDescriptor:d compilerTaskOptions:o error:err];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)d pipeline:(id<MTLRenderPipelineState>)p error:(NSError **)err {
    return [self newRenderPipelineStateWithDescriptor:d compilerTaskOptions:nil error:err];   // specialization is an optimisation; a full build gives the same pipeline
}
- (id<MTL4BinaryFunction>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)d compilerTaskOptions:(MTL4CompilerTaskOptions *)o error:(NSError **)err {
    if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{ NSLocalizedDescriptionKey: @"Metal 4: binary functions are not implemented" }];
    return nil;
}
- (id<MTL4MachineLearningPipelineState>)newMachineLearningPipelineStateWithDescriptor:(MTL4MachineLearningPipelineDescriptor *)d error:(NSError **)err {
    if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{ NSLocalizedDescriptionKey: @"Metal 4: machine learning pipelines are not implemented" }];
    return nil;
}
// The completion-handler forms run the synchronous build on a global queue and report through the handler.
- (id<MTL4CompilerTask>)nvmtlTask:(void (^)(void))work {
    NVMTL4CompilerTask *t = [NVMTL4CompilerTask new]; t->_comp = self; t->_done = dispatch_semaphore_create(1); t->_st = MTL4CompilerTaskStatusScheduled;
    dispatch_semaphore_wait(t->_done, DISPATCH_TIME_FOREVER);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ t->_st = MTL4CompilerTaskStatusCompiling; work(); t->_st = MTL4CompilerTaskStatusFinished; dispatch_semaphore_signal(t->_done); });
    return t;
}
- (id<MTL4CompilerTask>)newLibraryWithDescriptor:(MTL4LibraryDescriptor *)d completionHandler:(MTLNewLibraryCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTLLibrary> l = [self newLibraryWithDescriptor:d error:&e]; h(l, e); }];
}
- (id<MTL4CompilerTask>)newDynamicLibrary:(id<MTLLibrary>)lib completionHandler:(MTLNewDynamicLibraryCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTLDynamicLibrary> l = [self newDynamicLibrary:lib error:&e]; h(l, e); }];
}
- (id<MTL4CompilerTask>)newDynamicLibraryWithURL:(NSURL *)url completionHandler:(MTLNewDynamicLibraryCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTLDynamicLibrary> l = [self newDynamicLibraryWithURL:url error:&e]; h(l, e); }];
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d compilerTaskOptions:(MTL4CompilerTaskOptions *)o completionHandler:(MTLNewComputePipelineStateCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTLComputePipelineState> p = [self newComputePipelineStateWithDescriptor:d compilerTaskOptions:o error:&e]; h(p, e); }];
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)d dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)dl compilerTaskOptions:(MTL4CompilerTaskOptions *)o completionHandler:(MTLNewComputePipelineStateCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTLComputePipelineState> p = [self newComputePipelineStateWithDescriptor:d dynamicLinkingDescriptor:dl compilerTaskOptions:o error:&e]; h(p, e); }];
}
- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)d compilerTaskOptions:(MTL4CompilerTaskOptions *)o completionHandler:(MTLNewRenderPipelineStateCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTLRenderPipelineState> p = [self newRenderPipelineStateWithDescriptor:d compilerTaskOptions:o error:&e]; h(p, e); }];
}
- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)d dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)dl compilerTaskOptions:(MTL4CompilerTaskOptions *)o completionHandler:(MTLNewRenderPipelineStateCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTLRenderPipelineState> p = [self newRenderPipelineStateWithDescriptor:d dynamicLinkingDescriptor:dl compilerTaskOptions:o error:&e]; h(p, e); }];
}
- (id<MTL4CompilerTask>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)d pipeline:(id<MTLRenderPipelineState>)p completionHandler:(MTLNewRenderPipelineStateCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTLRenderPipelineState> r = [self newRenderPipelineStateBySpecializationWithDescriptor:d pipeline:p error:&e]; h(r, e); }];
}
- (id<MTL4CompilerTask>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)d compilerTaskOptions:(MTL4CompilerTaskOptions *)o completionHandler:(MTL4NewBinaryFunctionCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTL4BinaryFunction> f = [self newBinaryFunctionWithDescriptor:d compilerTaskOptions:o error:&e]; h(f, e); }];
}
- (id<MTL4CompilerTask>)newMachineLearningPipelineStateWithDescriptor:(MTL4MachineLearningPipelineDescriptor *)d completionHandler:(MTL4NewMachineLearningPipelineStateCompletionHandler)h {
    return [self nvmtlTask:^{ NSError *e = nil; id<MTL4MachineLearningPipelineState> p = [self newMachineLearningPipelineStateWithDescriptor:d error:&e]; h(p, e); }];
}
@end

// ---- the device's Metal 4 entry points ----------------------------------------------------------------------------------
// Signatures use plain `id` (the Metal 4 protocol types do not exist on macOS 15, which this plugin also loads on) and every
// body is guarded; with the knob off or on an older OS each answers nil, as a device without Metal 4 does.
@implementation NVMTLDevice (NVMTLMetal4)
- (id)newMTL4CommandQueue {
    if (@available(macOS 26.0, *)) {
        if (!nvmtl_m4_enabled() || !nvmtl_m4_hidden_queue(self)) return nil;
        NVMTL4Queue *q = [NVMTL4Queue new]; q->_dev = self; nvlog("Metal 4: newMTL4CommandQueue -> %p", (__bridge void *)q); return q;
    }
    return nil;
}
- (id)newMTL4CommandQueueWithDescriptor:(id)descriptor error:(NSError **)err {
    if (@available(macOS 26.0, *)) {
        MTL4CommandQueueDescriptor *d = descriptor;
        NVMTL4Queue *q = (NVMTL4Queue *)[self newMTL4CommandQueue];
        if (!q) { if (err) *err = [NSError errorWithDomain:MTL4CommandQueueErrorDomain code:MTL4CommandQueueErrorNotPermitted userInfo:@{ NSLocalizedDescriptionKey: @"Metal 4 is off (NVMTL_METAL4=0) or the queue could not be made" }]; return nil; }
        q->_label = [d.label copy]; q->_fb = d.feedbackQueue;
        return q;
    }
    return nil;
}
- (id)newCommandAllocator {
    if (@available(macOS 26.0, *)) { if (!nvmtl_m4_enabled()) return nil; NVMTL4Allocator *a = [NVMTL4Allocator new]; a->_dev = self; return a; }
    return nil;
}
- (id)newCommandAllocatorWithDescriptor:(id)descriptor error:(NSError **)err {
    if (@available(macOS 26.0, *)) {
        MTL4CommandAllocatorDescriptor *d = descriptor;
        NVMTL4Allocator *a = (NVMTL4Allocator *)[self newCommandAllocator];
        if (a) a->_label = [d.label copy];
        return a;
    }
    return nil;
}
- (id)newCommandBuffer {
    if (@available(macOS 26.0, *)) { if (!nvmtl_m4_enabled()) return nil; NVMTL4CommandBuffer *c = [NVMTL4CommandBuffer new]; c->_dev = self; return c; }
    return nil;
}
- (id)newArgumentTableWithDescriptor:(id)descriptor error:(NSError **)err {
    if (@available(macOS 26.0, *)) {
        if (!nvmtl_m4_enabled()) return nil;
        return [[NVMTL4ArgumentTable alloc] initWithDescriptor:descriptor device:self];
    }
    return nil;
}
- (id)newCompilerWithDescriptor:(id)descriptor error:(NSError **)err {
    if (@available(macOS 26.0, *)) {
        MTL4CompilerDescriptor *d = descriptor;
        if (!nvmtl_m4_enabled()) return nil;
        NVMTL4Compiler *c = [NVMTL4Compiler new]; c->_dev = self; c->_label = [d.label copy]; c->_ser = d.pipelineDataSetSerializer; return c;
    }
    return nil;
}
- (id)newArchiveWithURL:(NSURL *)url error:(NSError **)err {
    if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:@{ NSLocalizedDescriptionKey: @"Metal 4: pipeline archives are not implemented" }];
    return nil;
}
- (id)newCounterHeapWithDescriptor:(id)descriptor error:(NSError **)err {
    if (@available(macOS 26.0, *)) {
    MTL4CounterHeapDescriptor *d = descriptor;
    const char *why = nvmtl_heap_refusal((int)d.type, d.count, nvmtl_vk_timestamp_frequency());
    id<MTLCounterSampleBuffer> sb = nil;
    if (!why) {
        MTLCounterSampleBufferDescriptor *sd = [MTLCounterSampleBufferDescriptor new];
        sd.counterSet = [(NSArray *)[(id<MTLDevice>)self counterSets] firstObject]; sd.sampleCount = d.count; sd.storageMode = MTLStorageModeShared;
        NSError *e = nil; sb = [(id<MTLDevice>)self newCounterSampleBufferWithDescriptor:sd error:&e];
        if (!sb) why = "the query pool behind the heap could not be made";
    }
    if (why) {
        nvlog("Metal 4: newCounterHeap refused - %s", why);
        if (err) *err = [NSError errorWithDomain:MTLCounterErrorDomain code:MTLCounterSampleBufferErrorInvalid userInfo:@{ NSLocalizedDescriptionKey: [NSString stringWithFormat:@"counter heap refused: %s", why] }];
        return nil;
    }
    NVMTL4CounterHeap *h = [NVMTL4CounterHeap new]; h->_sb = sb; h->_count = d.count;
    if (err) *err = nil;
    return h;
    }
    return nil;
}

@end
#pragma clang attribute pop
#else
static BOOL nvmtl_m4_enabled(void) { return NO; }
static id<MTLCommandBuffer> nvmtl_m4_underlying(id cb) { (void)cb; return nil; }
void nvmtl_m4_note_buffer(id buf, uint64_t addr, uint64_t length) { (void)buf; (void)addr; (void)length; }
int nvmtl_m4_note_current(_Atomic uint64_t note[3], uint64_t addr, uint64_t length) { (void)note; (void)addr; (void)length; return 1; }
void nvmtl_m4_note_buffer_cached(id buf, uint64_t addr, uint64_t length, _Atomic uint64_t note[3]) { (void)buf; (void)addr; (void)length; (void)note; }
#endif
