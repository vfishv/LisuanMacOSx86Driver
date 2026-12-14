/*
 * pe_asmlang.c - Native macOS x86_64 PE32+ host for Lisuan's official asmlang.dll.
 *
 * Loads asmlang.dll in-process with zero Wine/VM: applies PE base relocations,
 * patches Win64 %gs:0x10/0x30/0x58 TEB loads to RIP-relative fake TEB slots,
 * resolves KERNEL32.dll imports via __attribute__((ms_abi)), and invokes
 * disasm_from_memory() cleanly.
 *
 * Build:
 *   clang -O2 tools/pe_asmlang.c -o tools/build/pe_asmlang
 * Usage:
 *   pe_asmlang [-q] <code.bin> [fancy=0|1]
 *   (Override DLL path with env ASMLANG_DLL=/path/to/asmlang.dll)
 */
#include <errno.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

#define MSABI __attribute__((ms_abi))

/* ---- Minimal Win32 KERNEL32 stubs (all MS x64 ABI) ---- */
static uint32_t g_last_err = 0;
static void *g_tls_slots[256];
static int   g_tls_used[256];
static void *g_fls_slots[256];
static int   g_fls_used[256];
static uint8_t *g_img_base = NULL;

static MSABI void *k32_GetProcessHeap(void) { return (void *)0x1001; }
static MSABI void *k32_HeapAlloc(void *h, uint32_t flags, size_t sz) {
    (void)h;
    if (sz == 0) sz = 1;
    return (flags & 8u) ? calloc(1, sz) : malloc(sz);
}
static MSABI void *k32_HeapReAlloc(void *h, uint32_t flags, void *p, size_t sz) {
    (void)h;
    if (!p) return k32_HeapAlloc(h, flags, sz);
    size_t old_sz = malloc_size(p);
    void *np = realloc(p, sz ? sz : 1);
    if (np && (flags & 8u) && sz > old_sz) memset((uint8_t *)np + old_sz, 0, sz - old_sz);
    return np;
}
static MSABI int k32_HeapFree(void *h, uint32_t flags, void *p) { (void)h; (void)flags; free(p); return 1; }
static MSABI size_t k32_HeapSize(void *h, uint32_t flags, const void *p) { (void)h; (void)flags; return p ? malloc_size(p) : 0; }
static MSABI int k32_HeapQueryInformation(void *h, int cls, void *info, size_t len, size_t *ret) {
    (void)h; (void)cls; (void)info; (void)len; if (ret) *ret = 0; return 0;
}

static MSABI uint32_t k32_GetLastError(void) { return g_last_err; }
static MSABI void k32_SetLastError(uint32_t e) { g_last_err = e; }
static MSABI uint32_t k32_GetCurrentThreadId(void) { return (uint32_t)(uintptr_t)pthread_self(); }
static MSABI uint32_t k32_GetCurrentProcessId(void) { return (uint32_t)getpid(); }
static MSABI void *k32_GetCurrentProcess(void) { return (void *)(uintptr_t)-1; }
static MSABI int k32_IsDebuggerPresent(void) { return 0; }
static MSABI int k32_IsProcessorFeaturePresent(uint32_t f) {
    return (f == 6 || f == 10 || f == 12 || f == 13 || f == 17 || f == 18 || f == 20) ? 1 : 0;
}
static MSABI void *k32_EncodePointer(void *p) { return p; }
static MSABI void *k32_DecodePointer(void *p) { return p; }

static MSABI void k32_InitializeCriticalSection(void *cs) { if (cs) memset(cs, 0, 40); }
static MSABI int  k32_InitializeCriticalSectionEx(void *cs, uint32_t spin, uint32_t fl) { (void)spin; (void)fl; if (cs) memset(cs, 0, 40); return 1; }
static MSABI int  k32_InitializeCriticalSectionAndSpinCount(void *cs, uint32_t spin) { (void)spin; if (cs) memset(cs, 0, 40); return 1; }
static MSABI void k32_EnterCriticalSection(void *cs) { (void)cs; }
static MSABI void k32_LeaveCriticalSection(void *cs) { (void)cs; }
static MSABI void k32_DeleteCriticalSection(void *cs) { (void)cs; }
static MSABI void k32_AcquireSRWLockExclusive(void *l) { (void)l; }
static MSABI int  k32_TryAcquireSRWLockExclusive(void *l) { (void)l; return 1; }
static MSABI void k32_ReleaseSRWLockExclusive(void *l) { (void)l; }
static MSABI void k32_WakeAllConditionVariable(void *cv) { (void)cv; }
static MSABI int  k32_SleepConditionVariableSRW(void *cv, void *l, uint32_t ms, uint32_t fl) { (void)cv; (void)l; (void)ms; (void)fl; return 1; }
static MSABI void k32_InitializeSListHead(void *h) { if (h) memset(h, 0, 16); }
static MSABI void *k32_InterlockedFlushSList(void *h) { (void)h; return NULL; }

static MSABI int k32_InitOnceBeginInitialize(uint64_t *once, uint32_t flags, int *pending, void **ctx) {
    if (!once || !pending) return 0;
    if (*once == 2) { *pending = 0; if (ctx) *ctx = NULL; return 1; }
    if (flags & 1u) { *pending = 0; return 0; }
    *pending = 1;
    return 1;
}
static MSABI int k32_InitOnceComplete(uint64_t *once, uint32_t flags, void *ctx) {
    (void)flags; (void)ctx;
    if (once) *once = 2;
    return 1;
}

static MSABI uint32_t k32_TlsAlloc(void) {
    for (uint32_t i = 0; i < 256; i++) if (!g_tls_used[i]) { g_tls_used[i] = 1; g_tls_slots[i] = NULL; return i; }
    return 0xFFFFFFFFu;
}
static MSABI void *k32_TlsGetValue(uint32_t idx) { g_last_err = 0; return idx < 256 ? g_tls_slots[idx] : NULL; }
static MSABI int   k32_TlsSetValue(uint32_t idx, void *v) { if (idx >= 256) return 0; g_tls_slots[idx] = v; return 1; }
static MSABI int   k32_TlsFree(uint32_t idx) { if (idx >= 256) return 0; g_tls_used[idx] = 0; g_tls_slots[idx] = NULL; return 1; }

static MSABI uint32_t k32_FlsAlloc(void *cb) {
    (void)cb;
    for (uint32_t i = 0; i < 256; i++) if (!g_fls_used[i]) { g_fls_used[i] = 1; g_fls_slots[i] = NULL; return i; }
    return 0xFFFFFFFFu;
}
static MSABI void *k32_FlsGetValue(uint32_t idx) { g_last_err = 0; return idx < 256 ? g_fls_slots[idx] : NULL; }
static MSABI int   k32_FlsSetValue(uint32_t idx, void *v) { if (idx >= 256) return 0; g_fls_slots[idx] = v; return 1; }
static MSABI int   k32_FlsFree(uint32_t idx) { if (idx >= 256) return 0; g_fls_used[idx] = 0; g_fls_slots[idx] = NULL; return 1; }

static MSABI int k32_QueryPerformanceCounter(int64_t *out) {
    struct timeval tv; gettimeofday(&tv, NULL);
    if (out) *out = (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec;
    return 1;
}
static MSABI void k32_GetSystemTimeAsFileTime(uint64_t *ft) {
    struct timeval tv; gettimeofday(&tv, NULL);
    if (ft) *ft = ((uint64_t)tv.tv_sec + 11644473600ULL) * 10000000ULL + (uint64_t)tv.tv_usec * 10ULL;
}
static MSABI uint32_t k32_GetTempPath2W(uint32_t n, uint16_t *buf) {
    static const char tmp[] = "/tmp/";
    uint32_t i = 0; for (; i + 1 < n && tmp[i]; i++) buf[i] = (uint8_t)tmp[i];
    if (n) buf[i] = 0; return i;
}

static MSABI int k32_MultiByteToWideChar(uint32_t cp, uint32_t fl, const char *src, int srclen, uint16_t *dst, int dstlen) {
    (void)cp; (void)fl;
    if (!src) return 0;
    int n = (srclen < 0) ? (int)strlen(src) + 1 : srclen;
    if (dstlen == 0) return n;
    int m = (n < dstlen) ? n : dstlen;
    for (int i = 0; i < m; i++) dst[i] = (uint8_t)src[i];
    return m;
}
static MSABI int k32_WideCharToMultiByte(uint32_t cp, uint32_t fl, const uint16_t *src, int srclen, char *dst, int dstlen, const char *def, int *used) {
    (void)cp; (void)fl; (void)def;
    if (used) *used = 0;
    if (!src) return 0;
    int n = 0;
    if (srclen < 0) { while (src[n]) n++; n++; } else n = srclen;
    if (dstlen == 0) return n;
    int m = (n < dstlen) ? n : dstlen;
    for (int i = 0; i < m; i++) dst[i] = (char)(src[i] & 0xFF);
    return m;
}
static MSABI uint32_t k32_GetACP(void) { return 65001; }
static MSABI uint32_t k32_GetOEMCP(void) { return 65001; }
static MSABI int k32_IsValidCodePage(uint32_t cp) { (void)cp; return 1; }
static MSABI int k32_GetCPInfo(uint32_t cp, void *info) {
    (void)cp;
    if (!info) return 0;
    memset(info, 0, 20);
    *(uint32_t *)info = 1;
    ((uint8_t *)info)[4] = '?';
    return 1;
}
static MSABI int k32_GetStringTypeW(uint32_t infoType, const uint16_t *src, int cch, uint16_t *out) {
    (void)infoType;
    if (!src || !out) return 0;
    int n = (cch < 0) ? 0 : cch;
    if (cch < 0) { while (src[n]) n++; n++; }
    for (int i = 0; i < n; i++) {
        uint16_t ch = src[i];
        uint16_t t = 0;
        if (ch >= 'A' && ch <= 'Z') t |= 0x0001 | 0x0100;
        if (ch >= 'a' && ch <= 'z') t |= 0x0002 | 0x0100;
        if (ch >= '0' && ch <= '9') t |= 0x0004 | 0x0080;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') t |= 0x0008;
        if ((ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f')) t |= 0x0080;
        if (ch < 0x20 || ch == 0x7F) t |= 0x0020;
        if (ch == ' ' || ch == '\t') t |= 0x0040;
        out[i] = t;
    }
    return 1;
}
static MSABI int k32_LCMapStringW(uint32_t loc, uint32_t fl, const uint16_t *src, int cchSrc, uint16_t *dst, int cchDst) {
    (void)loc;
    if (!src) return 0;
    int n = 0;
    if (cchSrc < 0) { while (src[n]) n++; n++; } else n = cchSrc;
    if (cchDst == 0) return n;
    int m = (n < cchDst) ? n : cchDst;
    for (int i = 0; i < m; i++) {
        uint16_t c = src[i];
        if ((fl & 0x100u) && c >= 'A' && c <= 'Z') c += 32;
        else if ((fl & 0x200u) && c >= 'a' && c <= 'z') c -= 32;
        dst[i] = c;
    }
    return m;
}
static MSABI int k32_LCMapStringEx(const uint16_t *loc, uint32_t fl, const uint16_t *src, int cchSrc, uint16_t *dst, int cchDst, void *a, void *b, intptr_t c) {
    (void)loc; (void)a; (void)b; (void)c;
    return k32_LCMapStringW(0, fl, src, cchSrc, dst, cchDst);
}
static MSABI int k32_GetLocaleInfoW(uint32_t l, uint32_t t, uint16_t *buf, int n) { (void)l; (void)t; if (buf && n > 0) buf[0] = 0; return 1; }
static MSABI int k32_IsValidLocale(uint32_t l, uint32_t fl) { (void)l; (void)fl; return 1; }
static MSABI uint32_t k32_GetUserDefaultLCID(void) { return 0x0409; }
static MSABI int k32_EnumSystemLocalesW(void *cb, uint32_t fl) { (void)cb; (void)fl; return 1; }

static MSABI void *k32_GetStdHandle(uint32_t h) {
    if (h == (uint32_t)-10) return (void *)0x10;
    if (h == (uint32_t)-11) return (void *)0x11;
    if (h == (uint32_t)-12) return (void *)0x12;
    return (void *)(uintptr_t)-1;
}
static MSABI int k32_SetStdHandle(uint32_t a, void *b) { (void)a; (void)b; return 1; }
static MSABI uint32_t k32_GetFileType(void *h) { (void)h; return 3; }
static MSABI int k32_WriteFile(void *h, const void *buf, uint32_t n, uint32_t *wr, void *ov) {
    (void)ov;
    int fd = (h == (void *)0x12) ? 2 : 1;
    ssize_t r = write(fd, buf, n);
    if (wr) *wr = (r > 0) ? (uint32_t)r : 0;
    return r >= 0 ? 1 : 0;
}
static MSABI int k32_WriteConsoleW(void *h, const uint16_t *buf, uint32_t n, uint32_t *wr, void *res) {
    (void)res;
    int fd = (h == (void *)0x12) ? 2 : 1;
    for (uint32_t i = 0; i < n; i++) { char c = (char)(buf[i] & 0xFF); (void)write(fd, &c, 1); }
    if (wr) *wr = n;
    return 1;
}
static MSABI int k32_ReadFile(void *h, void *buf, uint32_t n, uint32_t *rd, void *ov) { (void)h; (void)buf; (void)n; (void)ov; if (rd) *rd = 0; return 0; }
static MSABI int k32_ReadConsoleW(void *h, void *buf, uint32_t n, uint32_t *rd, void *ctrl) { (void)h; (void)buf; (void)n; (void)ctrl; if (rd) *rd = 0; return 0; }
static MSABI int k32_FlushFileBuffers(void *h) { (void)h; fflush(stdout); fflush(stderr); return 1; }
static MSABI int k32_CloseHandle(void *h) { (void)h; return 1; }
static MSABI int k32_SetEndOfFile(void *h) { (void)h; return 1; }
static MSABI int k32_GetFileSizeEx(void *h, int64_t *sz) { (void)h; if (sz) *sz = 0; return 0; }
static MSABI int k32_SetFilePointerEx(void *h, int64_t dist, int64_t *np, uint32_t m) { (void)h; (void)dist; (void)m; if (np) *np = 0; return 0; }
static MSABI void *k32_CreateFileW(const uint16_t *fn, uint32_t acc, uint32_t sh, void *sa, uint32_t disp, uint32_t fl, void *tmpl) {
    (void)fn; (void)acc; (void)sh; (void)sa; (void)disp; (void)fl; (void)tmpl;
    g_last_err = 2; return (void *)(uintptr_t)-1;
}
static MSABI uint32_t k32_GetConsoleOutputCP(void) { return 65001; }
static MSABI int k32_GetConsoleMode(void *h, uint32_t *m) { (void)h; (void)m; return 0; }
static MSABI void k32_OutputDebugStringW(const uint16_t *s) { (void)s; }
static MSABI void k32_GetStartupInfoW(void *si) { if (si) { memset(si, 0, 104); *(uint32_t *)si = 104; } }
static MSABI char *k32_GetCommandLineA(void) { static char s[] = "asmlang"; return s; }
static MSABI uint16_t *k32_GetCommandLineW(void) { static uint16_t s[] = {'a','s','m',0}; return s; }
static MSABI uint16_t *k32_GetEnvironmentStringsW(void) { static uint16_t s[2] = {0, 0}; return s; }
static MSABI int k32_FreeEnvironmentStringsW(uint16_t *p) { (void)p; return 1; }
static MSABI void *k32_GetModuleHandleW(const uint16_t *n) { return n ? NULL : (void *)g_img_base; }
static MSABI int k32_GetModuleHandleExW(uint32_t fl, const uint16_t *n, void **out) { (void)fl; if (out) *out = n ? NULL : (void *)g_img_base; return 1; }
static MSABI uint32_t k32_GetModuleFileNameW(void *m, uint16_t *buf, uint32_t n) {
    (void)m; static const char nm[] = "asmlang.dll";
    uint32_t i = 0; for (; i + 1 < n && nm[i]; i++) buf[i] = (uint8_t)nm[i];
    if (n) buf[i] = 0; return i;
}
static MSABI void *k32_LoadLibraryExW(const uint16_t *n, void *f, uint32_t fl) { (void)n; (void)f; (void)fl; return NULL; }
static MSABI int k32_FreeLibrary(void *m) { (void)m; return 1; }
static MSABI int k32_VirtualProtect(void *a, size_t sz, uint32_t np, uint32_t *op) { (void)a; (void)sz; (void)np; if (op) *op = 0x40; return 1; }
static MSABI void *k32_FindFirstFileExW(void *a, int b, void *c, int d, void *e, uint32_t f) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f; return (void *)(uintptr_t)-1; }
static MSABI int k32_FindNextFileW(void *a, void *b) { (void)a;(void)b; return 0; }
static MSABI int k32_FindClose(void *a) { (void)a; return 1; }
static MSABI void k32_ExitProcess(uint32_t c) { fprintf(stderr, "[pe_asmlang] ExitProcess(%u)\n", c); exit((int)c); }
static MSABI int k32_TerminateProcess(void *p, uint32_t c) { (void)p; fprintf(stderr, "[pe_asmlang] TerminateProcess(%u)\n", c); exit((int)c); }
static MSABI void *k32_SetUnhandledExceptionFilter(void *f) { (void)f; return NULL; }
static MSABI uint32_t k32_UnhandledExceptionFilter(void *e) { (void)e; return 0; }
static MSABI void k32_RtlCaptureContext(void *c) { if (c) memset(c, 0, 1232); }
static MSABI void *k32_RtlLookupFunctionEntry(uint64_t pc, uint64_t *base, void *hist) { (void)pc; if (base) *base = 0; (void)hist; return NULL; }
static MSABI void *k32_RtlVirtualUnwind(uint32_t t, uint64_t b, uint64_t pc, void *fe, void *ctx, void **hd, uint64_t *es, void *nv) {
    (void)t;(void)b;(void)pc;(void)fe;(void)ctx;(void)hd;(void)es;(void)nv; return NULL;
}
static MSABI void *k32_RtlPcToFileHeader(void *pc, void **base) { (void)pc; if (base) *base = g_img_base; return g_img_base; }
static MSABI void k32_RaiseException(uint32_t code, uint32_t fl, uint32_t n, const uintptr_t *args) {
    (void)fl; (void)n; (void)args;
    fprintf(stderr, "[pe_asmlang] RaiseException(0x%08x)\n", code);
    abort();
}
static MSABI void k32_RtlUnwind(void *a, void *b, void *c, void *d) { (void)a;(void)b;(void)c;(void)d; }
static MSABI void k32_RtlUnwindEx(void *a, void *b, void *c, void *d, void *e, void *f) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f; }

static void *resolve_k32(const char *name);
static MSABI void *k32_GetProcAddress(void *mod, const char *name) {
    (void)mod;
    if (!name || ((uintptr_t)name < 0x10000)) return NULL;
    return resolve_k32(name);
}

static MSABI uint64_t k32_unimpl(void) {
    fprintf(stderr, "[pe_asmlang] WARNING: unimplemented KERNEL32 stub called\n");
    return 0;
}

typedef struct { const char *name; void *fn; } SymEnt;
static const SymEnt kSyms[] = {
    {"GetProcessHeap", (void *)k32_GetProcessHeap},
    {"HeapAlloc", (void *)k32_HeapAlloc},
    {"HeapReAlloc", (void *)k32_HeapReAlloc},
    {"HeapFree", (void *)k32_HeapFree},
    {"HeapSize", (void *)k32_HeapSize},
    {"HeapQueryInformation", (void *)k32_HeapQueryInformation},
    {"GetLastError", (void *)k32_GetLastError},
    {"SetLastError", (void *)k32_SetLastError},
    {"GetCurrentThreadId", (void *)k32_GetCurrentThreadId},
    {"GetCurrentProcessId", (void *)k32_GetCurrentProcessId},
    {"GetCurrentProcess", (void *)k32_GetCurrentProcess},
    {"IsDebuggerPresent", (void *)k32_IsDebuggerPresent},
    {"IsProcessorFeaturePresent", (void *)k32_IsProcessorFeaturePresent},
    {"EncodePointer", (void *)k32_EncodePointer},
    {"DecodePointer", (void *)k32_DecodePointer},
    {"InitializeCriticalSection", (void *)k32_InitializeCriticalSection},
    {"InitializeCriticalSectionEx", (void *)k32_InitializeCriticalSectionEx},
    {"InitializeCriticalSectionAndSpinCount", (void *)k32_InitializeCriticalSectionAndSpinCount},
    {"EnterCriticalSection", (void *)k32_EnterCriticalSection},
    {"LeaveCriticalSection", (void *)k32_LeaveCriticalSection},
    {"DeleteCriticalSection", (void *)k32_DeleteCriticalSection},
    {"AcquireSRWLockExclusive", (void *)k32_AcquireSRWLockExclusive},
    {"TryAcquireSRWLockExclusive", (void *)k32_TryAcquireSRWLockExclusive},
    {"ReleaseSRWLockExclusive", (void *)k32_ReleaseSRWLockExclusive},
    {"WakeAllConditionVariable", (void *)k32_WakeAllConditionVariable},
    {"SleepConditionVariableSRW", (void *)k32_SleepConditionVariableSRW},
    {"InitializeSListHead", (void *)k32_InitializeSListHead},
    {"InterlockedFlushSList", (void *)k32_InterlockedFlushSList},
    {"InitOnceBeginInitialize", (void *)k32_InitOnceBeginInitialize},
    {"InitOnceComplete", (void *)k32_InitOnceComplete},
    {"TlsAlloc", (void *)k32_TlsAlloc},
    {"TlsGetValue", (void *)k32_TlsGetValue},
    {"TlsSetValue", (void *)k32_TlsSetValue},
    {"TlsFree", (void *)k32_TlsFree},
    {"FlsAlloc", (void *)k32_FlsAlloc},
    {"FlsGetValue", (void *)k32_FlsGetValue},
    {"FlsSetValue", (void *)k32_FlsSetValue},
    {"FlsFree", (void *)k32_FlsFree},
    {"QueryPerformanceCounter", (void *)k32_QueryPerformanceCounter},
    {"GetSystemTimeAsFileTime", (void *)k32_GetSystemTimeAsFileTime},
    {"GetSystemTimePreciseAsFileTime", (void *)k32_GetSystemTimeAsFileTime},
    {"GetTempPath2W", (void *)k32_GetTempPath2W},
    {"MultiByteToWideChar", (void *)k32_MultiByteToWideChar},
    {"WideCharToMultiByte", (void *)k32_WideCharToMultiByte},
    {"GetACP", (void *)k32_GetACP},
    {"GetOEMCP", (void *)k32_GetOEMCP},
    {"IsValidCodePage", (void *)k32_IsValidCodePage},
    {"GetCPInfo", (void *)k32_GetCPInfo},
    {"GetStringTypeW", (void *)k32_GetStringTypeW},
    {"LCMapStringW", (void *)k32_LCMapStringW},
    {"LCMapStringEx", (void *)k32_LCMapStringEx},
    {"GetLocaleInfoW", (void *)k32_GetLocaleInfoW},
    {"IsValidLocale", (void *)k32_IsValidLocale},
    {"GetUserDefaultLCID", (void *)k32_GetUserDefaultLCID},
    {"EnumSystemLocalesW", (void *)k32_EnumSystemLocalesW},
    {"GetStdHandle", (void *)k32_GetStdHandle},
    {"SetStdHandle", (void *)k32_SetStdHandle},
    {"GetFileType", (void *)k32_GetFileType},
    {"WriteFile", (void *)k32_WriteFile},
    {"WriteConsoleW", (void *)k32_WriteConsoleW},
    {"ReadFile", (void *)k32_ReadFile},
    {"ReadConsoleW", (void *)k32_ReadConsoleW},
    {"FlushFileBuffers", (void *)k32_FlushFileBuffers},
    {"CloseHandle", (void *)k32_CloseHandle},
    {"SetEndOfFile", (void *)k32_SetEndOfFile},
    {"GetFileSizeEx", (void *)k32_GetFileSizeEx},
    {"SetFilePointerEx", (void *)k32_SetFilePointerEx},
    {"CreateFileW", (void *)k32_CreateFileW},
    {"GetConsoleOutputCP", (void *)k32_GetConsoleOutputCP},
    {"GetConsoleMode", (void *)k32_GetConsoleMode},
    {"OutputDebugStringW", (void *)k32_OutputDebugStringW},
    {"GetStartupInfoW", (void *)k32_GetStartupInfoW},
    {"GetCommandLineA", (void *)k32_GetCommandLineA},
    {"GetCommandLineW", (void *)k32_GetCommandLineW},
    {"GetEnvironmentStringsW", (void *)k32_GetEnvironmentStringsW},
    {"FreeEnvironmentStringsW", (void *)k32_FreeEnvironmentStringsW},
    {"GetModuleHandleW", (void *)k32_GetModuleHandleW},
    {"GetModuleHandleExW", (void *)k32_GetModuleHandleExW},
    {"GetModuleFileNameW", (void *)k32_GetModuleFileNameW},
    {"GetProcAddress", (void *)k32_GetProcAddress},
    {"LoadLibraryExW", (void *)k32_LoadLibraryExW},
    {"FreeLibrary", (void *)k32_FreeLibrary},
    {"VirtualProtect", (void *)k32_VirtualProtect},
    {"FindFirstFileExW", (void *)k32_FindFirstFileExW},
    {"FindNextFileW", (void *)k32_FindNextFileW},
    {"FindClose", (void *)k32_FindClose},
    {"ExitProcess", (void *)k32_ExitProcess},
    {"TerminateProcess", (void *)k32_TerminateProcess},
    {"SetUnhandledExceptionFilter", (void *)k32_SetUnhandledExceptionFilter},
    {"UnhandledExceptionFilter", (void *)k32_UnhandledExceptionFilter},
    {"RtlCaptureContext", (void *)k32_RtlCaptureContext},
    {"RtlLookupFunctionEntry", (void *)k32_RtlLookupFunctionEntry},
    {"RtlVirtualUnwind", (void *)k32_RtlVirtualUnwind},
    {"RtlPcToFileHeader", (void *)k32_RtlPcToFileHeader},
    {"RaiseException", (void *)k32_RaiseException},
    {"RtlUnwind", (void *)k32_RtlUnwind},
    {"RtlUnwindEx", (void *)k32_RtlUnwindEx},
    {NULL, NULL}
};

static void *resolve_k32(const char *name) {
    for (int i = 0; kSyms[i].name; i++) {
        if (strcmp(kSyms[i].name, name) == 0) return kSyms[i].fn;
    }
    fprintf(stderr, "[pe_asmlang] WARN: unresolved KERNEL32 import: %s\n", name);
    return (void *)k32_unimpl;
}

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static uint8_t *load_file(const char *path, size_t *sz_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *b = malloc((size_t)sz);
    if (!b || fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return NULL; }
    fclose(f);
    *sz_out = (size_t)sz;
    return b;
}

static void *find_pe_export(uint8_t *base, uint32_t exp_rva, const char *want) {
    uint32_t n_names = rd32(base + exp_rva + 24);
    uint32_t fn_rva  = rd32(base + exp_rva + 28);
    uint32_t nm_rva  = rd32(base + exp_rva + 32);
    uint32_t ord_rva = rd32(base + exp_rva + 36);
    for (uint32_t i = 0; i < n_names; i++) {
        const char *nm = (const char *)(base + rd32(base + nm_rva + i * 4));
        if (strcmp(nm, want) == 0) {
            uint16_t ord = rd16(base + ord_rva + i * 2);
            return base + rd32(base + fn_rva + ord * 4);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    int quiet = 0;
    int argi = 1;
    if (argi < argc && strcmp(argv[argi], "-q") == 0) { quiet = 1; argi++; }
    if (argi >= argc) {
        fprintf(stderr, "usage: %s [-q] <code.bin> [fancy=0|1]\n", argv[0]);
        return 2;
    }
    const char *bin_path = argv[argi];
    int fancy = (argi + 1 < argc) ? atoi(argv[argi + 1]) : 0;

    const char *dll_path = getenv("ASMLANG_DLL");
    if (!dll_path || !*dll_path) {
        dll_path = "/Users/q/Downloads/Lisuan/driver-analysis/test/tools/asmlang.dll";
    }

    size_t pe_sz = 0;
    uint8_t *pe = load_file(dll_path, &pe_sz);
    if (!pe) { fprintf(stderr, "failed to open asmlang.dll at %s (override with ASMLANG_DLL=...)\n", dll_path); return 1; }

    uint32_t pe_off = rd32(pe + 0x3c);
    uint16_t n_sec  = rd16(pe + pe_off + 6);
    uint16_t opt_sz = rd16(pe + pe_off + 20);
    const uint8_t *opt = pe + pe_off + 24;
    uint32_t ep_rva   = rd32(opt + 16);
    uint64_t pref_base = rd64(opt + 24);
    uint32_t img_sz   = rd32(opt + 56);
    uint32_t hdr_sz   = rd32(opt + 60);
    const uint8_t *dd = opt + 112;
    uint32_t exp_rva  = rd32(dd + 0 * 8);
    uint32_t imp_rva  = rd32(dd + 1 * 8);
    uint32_t rel_rva  = rd32(dd + 5 * 8);
    uint32_t rel_sz   = rd32(dd + 5 * 8 + 4);
    uint32_t tls_rva  = rd32(dd + 9 * 8);

    size_t map_sz = ((size_t)img_sz + 0x4000u + 0xfffu) & ~0xfffULL;
    uint8_t *base = mmap(NULL, map_sz, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) { perror("mmap"); return 1; }
    memset(base, 0, map_sz);
    g_img_base = base;

    memcpy(base, pe, hdr_sz);
    const uint8_t *sec = opt + opt_sz;
    uint32_t text_rva = 0, text_sz = 0;
    for (uint16_t i = 0; i < n_sec; i++, sec += 40) {
        uint32_t vsize = rd32(sec + 8);
        uint32_t vrva  = rd32(sec + 12);
        uint32_t rsize = rd32(sec + 16);
        uint32_t rptr  = rd32(sec + 20);
        if (rsize && rptr + rsize <= pe_sz) memcpy(base + vrva, pe + rptr, rsize);
        if (memcmp(sec, ".text", 5) == 0) { text_rva = vrva; text_sz = vsize; }
    }

    int64_t delta = (int64_t)((uintptr_t)base - (uintptr_t)pref_base);
    if (rel_rva && rel_sz && delta != 0) {
        uint32_t off = 0;
        while (off + 8 <= rel_sz) {
            uint32_t page_rva = rd32(base + rel_rva + off);
            uint32_t blk_sz   = rd32(base + rel_rva + off + 4);
            if (blk_sz < 8) break;
            uint32_t cnt = (blk_sz - 8) / 2;
            for (uint32_t i = 0; i < cnt; i++) {
                uint16_t e = rd16(base + rel_rva + off + 8 + i * 2);
                uint16_t ty = e >> 12, ro = e & 0xfff;
                if (ty == 10) {
                    uint64_t v = rd64(base + page_rva + ro) + (uint64_t)delta;
                    memcpy(base + page_rva + ro, &v, 8);
                }
            }
            off += blk_sz;
        }
    }

    uint8_t  *teb      = base + img_sz;
    uint64_t *tls_arr  = (uint64_t *)(base + img_sz + 0x1000);
    uint8_t  *tls_data = base + img_sz + 0x2000;
    uint64_t *slots    = (uint64_t *)(base + img_sz + 0x3000);
    volatile int stack_anchor = 0;
    uint64_t stack_lim = (uint64_t)(uintptr_t)&stack_anchor - 0x400000ULL;
    if (tls_rva) {
        uint64_t s = rd64(base + tls_rva + 0);
        uint64_t e = rd64(base + tls_rva + 8);
        uint64_t idx_va = rd64(base + tls_rva + 16);
        if (idx_va >= (uintptr_t)base && idx_va < (uintptr_t)(base + img_sz)) {
            *(uint32_t *)(uintptr_t)idx_va = 0;
        }
        if (e > s && (e - s) <= 0x1000) memcpy(tls_data, (void *)(uintptr_t)s, (size_t)(e - s));
    }
    tls_arr[0] = (uint64_t)(uintptr_t)tls_data;
    memcpy(teb + 0x10, &stack_lim, 8);
    uint64_t teb_va = (uint64_t)(uintptr_t)teb;
    uint64_t arr_va = (uint64_t)(uintptr_t)tls_arr;
    memcpy(teb + 0x30, &teb_va, 8);
    memcpy(teb + 0x58, &arr_va, 8);
    slots[0] = stack_lim;
    slots[1] = teb_va;
    slots[2] = arr_va;

    int patched = 0;
    for (uint32_t i = 0; i + 9 <= text_sz; i++) {
        uint8_t *p = base + text_rva + i;
        if (p[0] != 0x65 || (p[1] != 0x48 && p[1] != 0x4c) || p[2] != 0x8b || p[4] != 0x25) continue;
        uint32_t imm = rd32(p + 5);
        int sidx = (imm == 0x10) ? 0 : (imm == 0x30) ? 1 : (imm == 0x58) ? 2 : -1;
        if (sidx < 0) continue;
        uint8_t modrm = 0;
        if (p[1] == 0x48 && p[3] == 0x04) modrm = 0x05;
        else if (p[1] == 0x48 && p[3] == 0x0c) modrm = 0x0d;
        else if (p[1] == 0x4c && p[3] == 0x1c) modrm = 0x1d;
        else continue;
        int32_t rel32 = (int32_t)((int64_t)((uintptr_t)&slots[sidx] - (uintptr_t)(p + 7)));
        p[0] = p[1];
        p[1] = 0x8b;
        p[2] = modrm;
        memcpy(p + 3, &rel32, 4);
        p[7] = 0x90;
        p[8] = 0x90;
        patched++;
    }
    if (!quiet) fprintf(stderr, "[pe_asmlang] loaded %s (%d TEB patches)\n", dll_path, patched);

    if (imp_rva) {
        for (uint32_t off = imp_rva; ; off += 20) {
            uint32_t ilt = rd32(base + off + 0);
            uint32_t nm  = rd32(base + off + 12);
            uint32_t iat = rd32(base + off + 16);
            if (!nm && !iat) break;
            uint32_t src = ilt ? ilt : iat;
            for (uint32_t k = 0; ; k++) {
                uint64_t ent = rd64(base + src + k * 8);
                if (!ent) break;
                const char *fn_name = (const char *)(base + (uint32_t)ent + 2);
                void *fn = resolve_k32(fn_name);
                memcpy(base + iat + k * 8, &fn, 8);
            }
        }
    }

    typedef int (MSABI *DllMainFn)(void *, uint32_t, void *);
    DllMainFn dll_main = (DllMainFn)(base + ep_rva);
    (void)dll_main(base, 1, NULL);

    typedef int (MSABI *DisasmMemFn)(const void *, int, void **, size_t *, int, int, int);
    DisasmMemFn disasm = (DisasmMemFn)find_pe_export(base, exp_rva, "disasm_from_memory");
    if (!disasm) { fprintf(stderr, "disasm_from_memory export not found\n"); return 1; }

    size_t code_sz = 0;
    uint8_t *code = load_file(bin_path, &code_sz);
    if (!code) { fprintf(stderr, "failed to open %s\n", bin_path); return 1; }

    void *out = NULL;
    size_t out_sz = 4u << 20;
    int rc = disasm(code, (int)code_sz, &out, &out_sz, fancy, 0, 0);
    if (rc != 0 || !out) {
        fprintf(stderr, "[pe_asmlang] disasm_from_memory failed rc=%d\n", rc);
        return 1;
    }
    /* Strip trailing NUL bytes emitted by asmlang.dll so output is pure UTF-8 text. */
    const uint8_t *bytes = (const uint8_t *)out;
    while (out_sz > 0 && bytes[out_sz - 1] == '\0') out_sz--;
    fwrite(bytes, 1, out_sz, stdout);
    if (out_sz > 0 && bytes[out_sz - 1] != '\n') fputc('\n', stdout);
    fflush(stdout);
    return 0;
}
