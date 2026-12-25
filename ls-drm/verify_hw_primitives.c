/*
 * verify_hw_primitives.c - Offline bit-for-bit differential verifier on macOS x86-64.
 *
 * Loads the official Linux relocatable ELF objects (gf_hw_misc.o & gf_hw_cmds.o)
 * into executable memory, binds their 7 OS hooks to a deterministic MMIO/memory
 * recorder, and runs EVERY ONE of our 28 pure-C ls_gf_* functions side-by-side
 * against the official .o functions across multiple inputs & edge cases.
 *
 * Exit 0 ONLY if every output byte, return value, pointer delta, and (mmio_off, val)
 * register write sequence matches 100.000% bit-for-bit!
 */
#include "ls_hw_primitives.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- Minimal ELF64 relocatable (.o) loader for macOS x86-64 ---- */
typedef struct {
    unsigned char ident[16]; uint16_t type, machine; uint32_t version;
    uint64_t entry, phoff, shoff; uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Ehdr;
typedef struct {
    uint32_t name, type; uint64_t flags, addr, offset, size;
    uint32_t link, info; uint64_t addralign, entsize;
} Shdr;
typedef struct { uint32_t name; unsigned char info, other; uint16_t shndx; uint64_t value, size; } Sym;
typedef struct { uint64_t offset, info; int64_t addend; } Rela;

enum { SHT_PROGBITS = 1, SHT_SYMTAB = 2, SHT_RELA = 4, SHT_NOBITS = 8 };
enum { R_X86_64_64 = 1, R_X86_64_PC32 = 2, R_X86_64_PLT32 = 4, R_X86_64_32 = 10, R_X86_64_32S = 11 };

/* ---- Deterministic MMIO trace & fake register bank ---- */
#define MAX_LOG 256
typedef struct { int is_write; uint32_t off; uint32_t val; } mmio_ev;
static mmio_ev  g_log_ref[MAX_LOG], g_log_c[MAX_LOG];
static size_t   g_nlog_ref, g_nlog_c;
static int      g_rec_c = 0;
static uint8_t *g_mmio_base = (uint8_t *)0x10000000ULL;
static uint32_t g_fake_read_seq = 0;
static uint32_t g_fake_read_or_mask = 0;
static uint32_t g_fake_mbox_status = 0;
static int      g_fake_spi_mode = 0; /* 0=normal, 1=idle(0)+rx=0x001540ef, 2=bus-dead(0xffffffff), 3=stuck-busy(1) */

static uint32_t rec_r32(const volatile uint8_t *addr) {
    uint32_t off = (uint32_t)((const uint8_t *)addr - g_mmio_base);
    uint32_t val;
    if (off == 0x22e004u) {
        val = g_fake_mbox_status;
    } else if (g_fake_spi_mode != 0 && off >= 0x271000u && off <= 0x27101cu) {
        if (g_fake_spi_mode == 2)      val = 0xffffffffu;
        else if (g_fake_spi_mode == 3) val = (off == 0x271014u) ? 1u : 0u;
        else                           val = (off == 0x27101cu) ? (0x001540efu ^ (g_fake_read_seq++)) : 0u;
    } else {
        val = ((0x12340000u ^ (off & 0xffffu) ^ ((g_fake_read_seq++) << 8)) | g_fake_read_or_mask);
    }
    if (g_rec_c) {
        if (g_nlog_c < MAX_LOG) g_log_c[g_nlog_c++] = (mmio_ev){ 0, off, val };
    } else {
        if (g_nlog_ref < MAX_LOG) g_log_ref[g_nlog_ref++] = (mmio_ev){ 0, off, val };
    }
    return val;
}
static void rec_w32(volatile uint8_t *addr, uint32_t val) {
    uint32_t off = (uint32_t)((uint8_t *)addr - g_mmio_base);
    if (g_rec_c) {
        if (g_nlog_c < MAX_LOG) g_log_c[g_nlog_c++] = (mmio_ev){ 1, off, val };
    } else {
        if (g_nlog_ref < MAX_LOG) g_log_ref[g_nlog_ref++] = (mmio_ev){ 1, off, val };
    }
}
static void *rec_zalloc(size_t n) { return calloc(1, n); }
static void  rec_zfree(void *p) { free(p); }

/* Hooks called by Linux .o blobs */
static void     hook_fentry(void) {}
static uint32_t hook_gf_read_mmio32(const uint8_t *a) { return rec_r32(a); }
static void     hook_gf_write_mmio32(uint8_t *a, uint32_t v) { rec_w32(a, v); }
static void    *hook_gf_calloc(size_t n) { return calloc(1, n); }
static void     hook_gf_free(void *p) { free(p); }
static void    *hook_gf_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
static void     hook_gf_assert(int cond) { if (!cond) { fprintf(stderr, "gf_assert failed!\n"); abort(); } }
static int      hook_gf_printk(int lvl, const char *fmt, ...) { (void)lvl; (void)fmt; return 0; }
static void     hook_stub(void) {}

typedef struct { const char *name; void *addr; } ext_sym;
static const ext_sym g_ext[] = {
    {"__fentry__",        (void *)hook_fentry},
    {"gf_read_mmio32",    (void *)hook_gf_read_mmio32},
    {"gf_write_mmio32",   (void *)hook_gf_write_mmio32},
    {"gf_calloc",         (void *)hook_gf_calloc},
    {"gf_free",           (void *)hook_gf_free},
    {"gf_memcpy",         (void *)hook_gf_memcpy},
    {"gf_assert",         (void *)hook_gf_assert},
    {"gf_printk",         (void *)hook_gf_printk},
    {"gf_msleep",         (void *)hook_stub},
    {"gf_usleep_range",   (void *)hook_stub},
    {"gf_get_ktime",      (void *)hook_stub},
    {"gf_vsnprintf",      (void *)hook_stub},
    {"gf_create_filp",    (void *)hook_stub},
    {"gf_write_filp",     (void *)hook_stub},
    {"gf_close_filp",     (void *)hook_stub},
    {"gf_pci_msi_set_enable", (void *)hook_stub},
    {"sscanf",            (void *)sscanf},
    {"__x86_return_thunk",(void *)hook_fentry},
};

typedef struct {
    uint8_t *arena;
    size_t   arena_sz;
    uint8_t *sec_addr[64];
    const Sym *syms;
    size_t     nsyms;
    const char *strtab;
    uint8_t *raw;
    size_t   raw_sz;
} rel_obj;

static void *find_ext(const char *nm) {
    for (size_t i = 0; i < sizeof g_ext / sizeof g_ext[0]; i++)
        if (!strcmp(g_ext[i].name, nm)) return g_ext[i].addr;
    return (void *)hook_stub;
}

static rel_obj *load_rel_obj(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror(path); exit(1); }
    struct stat st; fstat(fd, &st);
    uint8_t *raw = malloc((size_t)st.st_size);
    if (read(fd, raw, (size_t)st.st_size) != st.st_size) { perror("read"); exit(1); }
    close(fd);

    const Ehdr *eh = (const Ehdr *)raw;
    const Shdr *sh = (const Shdr *)(raw + eh->shoff);
    rel_obj *o = calloc(1, sizeof *o);
    o->raw = raw; o->raw_sz = (size_t)st.st_size;

    /* Allocate single 2 MiB RWX arena below 2 GiB (with -Wl,-pagezero_size,0x1000) so R_X86_64_32S works! */
    o->arena_sz = 2 * 1024 * 1024;
    static uintptr_t s_hint = 0x20000000ULL;
    o->arena = mmap((void *)s_hint, o->arena_sz, PROT_READ | PROT_WRITE | PROT_EXEC,
                    MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    s_hint += 0x400000ULL;
    if (o->arena == MAP_FAILED) { perror("mmap arena"); exit(1); }
    memset(o->arena, 0, o->arena_sz);

    size_t cur = 0;
    for (uint16_t i = 1; i < eh->shnum && i < 64; i++) {
        if (sh[i].type == SHT_SYMTAB) {
            o->syms = (const Sym *)(raw + sh[i].offset);
            o->nsyms = (size_t)(sh[i].size / sizeof(Sym));
            o->strtab = (const char *)(raw + sh[sh[i].link].offset);
        }
        if ((sh[i].flags & 2) && (sh[i].type == SHT_PROGBITS || sh[i].type == SHT_NOBITS)) {
            size_t al = sh[i].addralign ? (size_t)sh[i].addralign : 16;
            cur = (cur + al - 1) & ~(al - 1);
            o->sec_addr[i] = o->arena + cur;
            if (sh[i].type == SHT_PROGBITS && sh[i].size)
                memcpy(o->sec_addr[i], raw + sh[i].offset, (size_t)sh[i].size);
            cur += (size_t)sh[i].size;
        }
    }

    /* Emit 16-byte absolute-jump stubs inside the arena for external symbols (movabs rax, addr; jmp rax) */
    cur = (cur + 15) & ~15ULL;
    uint8_t *stub_cur = o->arena + cur;
    uint8_t *sym_stub[256] = {0};

    /* Apply SHT_RELA relocations */
    for (uint16_t i = 1; i < eh->shnum; i++) {
        if (sh[i].type != SHT_RELA) continue;
        uint32_t target_sec = sh[i].info;
        if (!o->sec_addr[target_sec]) continue;
        const Rela *r = (const Rela *)(raw + sh[i].offset);
        size_t nr = (size_t)(sh[i].size / sizeof(Rela));
        for (size_t k = 0; k < nr; k++) {
            uint32_t type = (uint32_t)r[k].info;
            uint32_t si = (uint32_t)(r[k].info >> 32);
            const Sym *sym = &o->syms[si];
            uint64_t S = 0;
            if (sym->shndx == 0) {
                const char *nm = o->strtab + sym->name;
                if (!sym_stub[si]) {
                    void *fn = find_ext(nm);
                    uint64_t fn64 = (uint64_t)(uintptr_t)fn;
                    stub_cur[0] = 0x48; stub_cur[1] = 0xb8;
                    memcpy(stub_cur + 2, &fn64, 8);
                    stub_cur[10] = 0xff; stub_cur[11] = 0xe0; /* jmp *%rax */
                    sym_stub[si] = stub_cur;
                    stub_cur += 16;
                }
                S = (uint64_t)(uintptr_t)sym_stub[si];
            } else if (sym->shndx < 64 && o->sec_addr[sym->shndx]) {
                S = (uint64_t)(uintptr_t)(o->sec_addr[sym->shndx] + sym->value);
            } else {
                continue;
            }
            uint8_t *P = o->sec_addr[target_sec] + r[k].offset;
            uint64_t Pv = (uint64_t)(uintptr_t)P;
            int64_t A = r[k].addend;
            switch (type) {
            case R_X86_64_64: { uint64_t v = S + (uint64_t)A; memcpy(P, &v, 8); break; }
            case R_X86_64_PC32:
            case R_X86_64_PLT32: { int32_t v = (int32_t)((int64_t)S + A - (int64_t)Pv); memcpy(P, &v, 4); break; }
            case R_X86_64_32:
            case R_X86_64_32S: { uint32_t v = (uint32_t)(S + (uint64_t)A); memcpy(P, &v, 4); break; }
            default: fprintf(stderr, "Unhandled reloc %u\n", type); exit(1);
            }
        }
    }
    return o;
}

static void *obj_sym(const rel_obj *o, const char *name) {
    for (size_t i = 1; i < o->nsyms; i++) {
        const Sym *s = &o->syms[i];
        if (s->shndx && s->shndx < 64 && o->sec_addr[s->shndx] && !strcmp(o->strtab + s->name, name))
            return o->sec_addr[s->shndx] + s->value;
    }
    fprintf(stderr, "Symbol not found: %s\n", name);
    exit(1);
}

static int g_pass = 0, g_fail = 0;

static void check_mmio(const char *tag) {
    if (g_nlog_ref != g_nlog_c || memcmp(g_log_ref, g_log_c, g_nlog_ref * sizeof(mmio_ev)) != 0) {
        printf("  [FAIL] %s: MMIO trace mismatch (ref=%zu vs c=%zu)\n", tag, g_nlog_ref, g_nlog_c);
        size_t n = g_nlog_ref > g_nlog_c ? g_nlog_ref : g_nlog_c;
        for (size_t i = 0; i < n; i++) {
            if (i >= g_nlog_ref || i >= g_nlog_c ||
                g_log_ref[i].is_write != g_log_c[i].is_write ||
                g_log_ref[i].off != g_log_c[i].off ||
                g_log_ref[i].val != g_log_c[i].val) {
                printf("    idx %zu: ref=(%s 0x%x 0x%08x) vs c=(%s 0x%x 0x%08x)\n", i,
                       i < g_nlog_ref ? (g_log_ref[i].is_write ? "W" : "R") : "-",
                       i < g_nlog_ref ? g_log_ref[i].off : 0, i < g_nlog_ref ? g_log_ref[i].val : 0,
                       i < g_nlog_c ? (g_log_c[i].is_write ? "W" : "R") : "-",
                       i < g_nlog_c ? g_log_c[i].off : 0, i < g_nlog_c ? g_log_c[i].val : 0);
            }
        }
        g_fail++;
    } else {
        printf("  [PASS] %-42s (%zu MMIO ops bit-identical)\n", tag, g_nlog_ref);
        g_pass++;
    }
}

static void check_bytes(const char *tag, const void *a, size_t na, const void *b, size_t nb) {
    if (na != nb || memcmp(a, b, na) != 0) {
        printf("  [FAIL] %s: byte mismatch (ref=%zu B vs c=%zu B)\n", tag, na, nb);
        const uint8_t *pa = a, *pb = b;
        size_t m = na < nb ? na : nb;
        for (size_t i = 0; i < m; i++) {
            if (pa[i] != pb[i]) { printf("    first diff @+0x%zx: ref=0x%02x c=0x%02x\n", i, pa[i], pb[i]); break; }
        }
        g_fail++;
    } else {
        printf("  [PASS] %-42s (%zu B bit-identical)\n", tag, na);
        g_pass++;
    }
}

#define BEGIN_MMIO() do { g_nlog_ref = g_nlog_c = 0; g_rec_c = 0; g_fake_read_seq = 0; } while (0)
#define SWITCH_C()   do { g_rec_c = 1; g_fake_read_seq = 0; } while (0)

static int g_msi_toggles = 0;
static void test_msi_toggle_cb(void *ctx, int enable) {
    (void)ctx;
    (void)enable;
    g_msi_toggles++;
}

int main(void) {
    ls_hw_ops ops = { rec_r32, rec_w32, rec_zalloc, rec_zfree, NULL, NULL };
    ls_hw_set_ops(&ops);

    const char *home = getenv("HOME");
    char p_misc[512], p_cmds[512];
    snprintf(p_misc, sizeof p_misc, "%s/Downloads/Lisuan/driver-analysis/proprietary/gf_hw_misc.o", home ? home : ".");
    snprintf(p_cmds, sizeof p_cmds, "%s/Downloads/Lisuan/driver-analysis/proprietary/gf_hw_cmds.o", home ? home : ".");
    rel_obj *misc = load_rel_obj(p_misc);
    rel_obj *cmds = load_rel_obj(p_cmds);

    printf("=== PART 1: Bit-for-bit verification of gf_hw_misc.o primitives ===\n");
    /* 1. gf_init_pwm_setting */
    {
        void (*ref)(uint8_t *, bool, bool) = obj_sym(misc, "gf_init_pwm_setting");
        BEGIN_MMIO(); ref(g_mmio_base, true, false); ref(g_mmio_base, false, false); ref(g_mmio_base, true, true);
        SWITCH_C();   ls_gf_init_pwm_setting(g_mmio_base, true, false); ls_gf_init_pwm_setting(g_mmio_base, false, false); ls_gf_init_pwm_setting(g_mmio_base, true, true);
        check_mmio("gf_init_pwm_setting (cg=1/0, vf=0/1)");
    }
    /* 2. gf_pci_mem_config_init */
    {
        void (*ref)(uint8_t *, bool, bool) = obj_sym(misc, "gf_pci_mem_config_init");
        BEGIN_MMIO(); ref(g_mmio_base, true, false);
        SWITCH_C();   ls_gf_pci_mem_config_init(g_mmio_base, true, false);
        check_mmio("gf_pci_mem_config_init");
    }
    /* 3. gf_hw_mhb_init */
    {
        int (*ref)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, int, bool) = obj_sym(misc, "gf_hw_mhb_init");
        BEGIN_MMIO();
        ref(g_mmio_base, 12288, 0x12345, 3, 0x0, 6, false);
        ref(g_mmio_base, 12288, 0x20000, 2, 0x15, 3, false);
        ref(g_mmio_base, 12288, 0x30000, 1, 0x2a, 4, false);
        ref(g_mmio_base, 12288, 0x40000, 3, 0x0, 6, true);
        SWITCH_C();
        ls_gf_hw_mhb_init(g_mmio_base, 12288, 0x12345, 3, 0x0, 6, false);
        ls_gf_hw_mhb_init(g_mmio_base, 12288, 0x20000, 2, 0x15, 3, false);
        ls_gf_hw_mhb_init(g_mmio_base, 12288, 0x30000, 1, 0x2a, 4, false);
        ls_gf_hw_mhb_init(g_mmio_base, 12288, 0x40000, 3, 0x0, 6, true);
        check_mmio("gf_hw_mhb_init (mhb=6/3/4, vf=0/1)");
    }
    /* 4. gf_init_rb_hw */
    {
        int (*ref)(int, uint8_t *, bool, uint64_t, uint64_t, uint8_t **, uint8_t **, uint8_t **, uint8_t **) = obj_sym(misc, "gf_init_rb_hw");
        uint8_t *rs1[4], *cs1[4];
        BEGIN_MMIO();
        for (int rb = 0; rb < 3; rb++) ref(rb, g_mmio_base, false, 0x12345000ULL, 0x10000, &rs1[0], &rs1[1], &rs1[2], &rs1[3]);
        SWITCH_C();
        for (int rb = 0; rb < 3; rb++) ls_gf_init_rb_hw(rb, g_mmio_base, false, 0x12345000ULL, 0x10000, &cs1[0], &cs1[1], &cs1[2], &cs1[3]);
        check_mmio("gf_init_rb_hw (rb=0/1/2)");
        check_bytes("gf_init_rb_hw reg pointers", rs1, sizeof rs1, cs1, sizeof cs1);
    }
    /* 5. MMU bypass & pid0 */
    {
        void (*ref_pid)(uint8_t *, int, uint32_t) = obj_sym(misc, "gf_set_mmu_pid_0_entry");
        void (*ref_beg)(uint8_t *, uint32_t) = obj_sym(misc, "gf_set_mmu_bypass_begin");
        void (*ref_end)(uint8_t *, uint32_t) = obj_sym(misc, "gf_set_mmu_bypass_end");
        void (*ref_inv)(uint8_t *) = obj_sym(misc, "gf_mmu_bypass_inv");
        void (*ref_vf)(uint8_t *, uint32_t, uint32_t) = obj_sym(misc, "gf_set_mhb_fb_vf");
        BEGIN_MMIO();
        ref_pid(g_mmio_base, 0, 0xdeadbeef); ref_pid(g_mmio_base, 7, 0x12345678);
        ref_beg(g_mmio_base, 0x30000); ref_end(g_mmio_base, 0x60000); ref_inv(g_mmio_base);
        ref_vf(g_mmio_base, 0, 12288); ref_vf(g_mmio_base, 0x100, 0x2000);
        SWITCH_C();
        ls_gf_set_mmu_pid_0_entry(g_mmio_base, 0, 0xdeadbeef); ls_gf_set_mmu_pid_0_entry(g_mmio_base, 7, 0x12345678);
        ls_gf_set_mmu_bypass_begin(g_mmio_base, 0x30000); ls_gf_set_mmu_bypass_end(g_mmio_base, 0x60000); ls_gf_mmu_bypass_inv(g_mmio_base);
        ls_gf_set_mhb_fb_vf(g_mmio_base, 0, 12288); ls_gf_set_mhb_fb_vf(g_mmio_base, 0x100, 0x2000);
        check_mmio("gf_set_mmu_* & gf_set_mhb_fb_vf");
    }
    /* 6. PTE encoders */
    {
        void (*r0)(uint32_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) = obj_sym(misc, "gf_hw_init_tlb_level0_pte");
        void (*r1)(uint32_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) = obj_sym(misc, "gf_hw_init_tlb_level1_pte");
        void (*r2)(uint32_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) = obj_sym(misc, "gf_hw_init_tlb_level2_pte");
        uint32_t ra[3] = { 0x30, 0, 0 }, ca[3] = { 0x30, 0, 0 };
        r0(&ra[0], 1, 0, 1, 1, 0x12345); r1(&ra[1], 1, 1, 0, 1, 1, 1, 0x23456); r2(&ra[2], 1, 0, 1, 0, 0xabcdef);
        ls_gf_hw_init_tlb_level0_pte(&ca[0], 1, 0, 1, 1, 0x12345);
        ls_gf_hw_init_tlb_level1_pte(&ca[1], 1, 1, 0, 1, 1, 1, 0x23456);
        ls_gf_hw_init_tlb_level2_pte(&ca[2], 1, 0, 1, 0, 0xabcdef);
        check_bytes("gf_hw_init_tlb_level{0,1,2}_pte", ra, sizeof ra, ca, sizeof ca);
    }
    /* 7. IRQ + Timestamp + CF buffer */
    {
        void (*r_en)(uint8_t *, uint32_t) = obj_sym(misc, "gf_interrupt_enable");
        void (*r_dis)(uint8_t *, uint32_t) = obj_sym(misc, "gf_interrupt_disable");
        void (*r_get)(uint8_t *, uint32_t *, uint32_t *, uint32_t *) = obj_sym(misc, "gf_get_hw_irq");
        void (*r_clr)(uint8_t *, const uint32_t *, const uint32_t *, uint32_t) = obj_sym(misc, "gf_clear_hw_irq");
        void (*r_cf)(uint8_t *) = obj_sym(misc, "gf_clear_fence_irq");
        void (*r_ts)(uint8_t *, uint32_t *, uint32_t *) = obj_sym(misc, "gf_get_time_stamp");
        void (*r_mapcf)(uint8_t *) = obj_sym(misc, "gf_map_cf_buffer");
        uint32_t rs1=0, rr1=0, rs2=0, rhi=0, rlo=0;
        uint32_t cs1=0, cr1=0, cs2=0, chi=0, clo=0;
        BEGIN_MMIO();
        r_en(g_mmio_base, 0); r_dis(g_mmio_base, 0);
        r_get(g_mmio_base, &rs1, &rr1, &rs2); r_clr(g_mmio_base, &rs1, &rs2, 0); r_cf(g_mmio_base);
        r_ts(g_mmio_base, &rhi, &rlo); r_mapcf(g_mmio_base);
        SWITCH_C();
        ls_gf_interrupt_enable(g_mmio_base, 0); ls_gf_interrupt_disable(g_mmio_base, 0);
        ls_gf_get_hw_irq(g_mmio_base, &cs1, &cr1, &cs2); ls_gf_clear_hw_irq(g_mmio_base, &cs1, &cs2, 0); ls_gf_clear_fence_irq(g_mmio_base);
        ls_gf_get_time_stamp(g_mmio_base, &chi, &clo); ls_gf_map_cf_buffer(g_mmio_base);
        check_mmio("gf_interrupt/irq/timestamp/map_cf");
        uint32_t rout[5] = {rs1, rr1, rs2, rhi, rlo}, cout[5] = {cs1, cr1, cs2, chi, clo};
        check_bytes("gf_get_hw_irq + gf_get_time_stamp outs", rout, sizeof rout, cout, sizeof cout);
    }

    printf("\n=== PART 2: Bit-for-bit verification of gf_hw_cmds.o primitives ===\n");
    void *rtmpl = NULL, *ctmpl = NULL;
    {
        void (*r_init)(void **, uint32_t) = obj_sym(cmds, "gf_init_cmd_template");
        r_init(&rtmpl, 0x00ffffffu);
        ls_gf_init_cmd_template(&ctmpl, 0x00ffffffu);
        check_bytes("gf_init_cmd_template (100 B)", rtmpl, 0x64, ctmpl, 0x64);
    }
    {
        int (*r_sr)(uint32_t, void **, void **, uint64_t) = obj_sym(cmds, "gf_hw_init_save_restore_cmds");
        uint8_t rs[64] = {0}, rr[64] = {0}, cs[64] = {0}, cr[64] = {0};
        void *rsp = rs, *rrp = rr, *csp = cs, *crp = cr;
        r_sr(0, &rsp, &rrp, 0x1234567890ULL); r_sr(1, &rsp, &rrp, 0x1234567890ULL);
        ls_gf_hw_init_save_restore_cmds(0, &csp, &crp, 0x1234567890ULL);
        ls_gf_hw_init_save_restore_cmds(1, &csp, &crp, 0x1234567890ULL);
        check_bytes("gf_hw_init_save_restore_cmds (save)", rs, (size_t)((uint8_t*)rsp - rs), cs, (size_t)((uint8_t*)csp - cs));
        check_bytes("gf_hw_init_save_restore_cmds (restore)", rr, (size_t)((uint8_t*)rrp - rr), cr, (size_t)((uint8_t*)crp - cr));
    }
    {
        void (*r_st)(uint32_t **, void *, bool, bool) = obj_sym(cmds, "gf_hw_get_init_gpu_state_cmds");
        uint8_t rb[512] = {0}, cb[512] = {0};
        uint32_t *rp = (uint32_t *)rb, *cp = (uint32_t *)cb;
        r_st(&rp, rtmpl, false, false); r_st(&rp, rtmpl, false, true); r_st(&rp, rtmpl, true, true);
        ls_gf_hw_get_init_gpu_state_cmds(&cp, ctmpl, false, false);
        ls_gf_hw_get_init_gpu_state_cmds(&cp, ctmpl, false, true);
        ls_gf_hw_get_init_gpu_state_cmds(&cp, ctmpl, true, true);
        check_bytes("gf_hw_get_init_gpu_state_cmds (all modes)", rb, (size_t)((uint8_t*)rp - rb), cb, (size_t)((uint8_t*)cp - cb));
    }
    {
        uint32_t (*r_sz)(uint32_t, bool, int) = obj_sym(cmds, "gf_hw_get_job_run_rb_size");
        uint32_t rvals[12], cvals[12]; int k = 0;
        for (int t = 0; t < 3; t++) for (int vf = 0; vf < 2; vf++) for (uint32_t cnt = 1; cnt <= 3; cnt += 2) {
            rvals[k] = r_sz(cnt, vf != 0, t);
            cvals[k] = ls_gf_hw_get_job_run_rb_size(cnt, vf != 0, (enum ls_gf_cmd_type)t);
            k++;
        }
        check_bytes("gf_hw_get_job_run_rb_size (12 combos)", rvals, sizeof rvals, cvals, sizeof cvals);
    }
    {
        void (*r_beg)(uint8_t **, int, void *, int) = obj_sym(cmds, "gf_hw_get_job_run_begin_cmds");
        void (*r_dma)(uint8_t **, int, uint32_t, uint32_t, uint64_t, bool, void *) = obj_sym(cmds, "gf_hw_get_job_run_dma_cmds");
        void (*r_fen)(uint8_t **, bool, uint64_t, uint64_t, void *, int) = obj_sym(cmds, "gf_hw_get_job_run_fence_cmds");
        void (*r_end)(uint8_t **, int, uint8_t *, uint32_t, void *) = obj_sym(cmds, "gf_hw_get_job_run_end_cmds");
        uint8_t rb[512] = {0}, cb[512] = {0};
        uint8_t *rp = rb, *cp = cb;
        uint32_t rbsz = ls_gf_hw_get_job_run_rb_size(3, false, LS_GF_CMD_TYPE_GFX);
        r_beg(&rp, 5, rtmpl, 0);
        r_dma(&rp, 2, 1, 220, 0x1001f0000ULL, false, rtmpl);
        r_dma(&rp, -1, 0, 128, 0x2000a0000ULL, false, rtmpl);
        r_fen(&rp, false, 0x300001000ULL, 0x000000123456789aULL, rtmpl, 0);
        r_end(&rp, 5, rb, rbsz, rtmpl);

        ls_gf_hw_get_job_run_begin_cmds(&cp, 5, ctmpl, LS_GF_CMD_TYPE_GFX);
        ls_gf_hw_get_job_run_dma_cmds(&cp, 2, 1, 220, 0x1001f0000ULL, false, ctmpl);
        ls_gf_hw_get_job_run_dma_cmds(&cp, -1, 0, 128, 0x2000a0000ULL, false, ctmpl);
        ls_gf_hw_get_job_run_fence_cmds(&cp, false, 0x300001000ULL, 0x000000123456789aULL, ctmpl, LS_GF_CMD_TYPE_GFX);
        ls_gf_hw_get_job_run_end_cmds(&cp, 5, cb, rbsz, ctmpl);

        check_bytes("Full Job Packet (begin+dma+fence+end)", rb, (size_t)rbsz * 4, cb, (size_t)rbsz * 4);
    }
    {
        void (*r_skip)(char **, uint32_t, uint32_t, uint64_t, uint64_t, uint64_t, uint64_t, void *) = obj_sym(cmds, "gf_send_skip_cmd");
        uint8_t rb[128] = {0}, cb[128] = {0};
        char *rp = (char *)rb, *cp = (char *)cb;
        r_skip(&rp, 96, 0, 0x110000000ULL, 16, 0x120000000ULL, 28, rtmpl);
        ls_gf_send_skip_cmd(&cp, 96, 0, 0x110000000ULL, 16, 0x120000000ULL, 28, ctmpl);
        check_bytes("gf_send_skip_cmd (96 B)", rb, 96, cb, 96);
    }
    {
        int (*r_tlb)(uint32_t **, uint32_t, int, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t) = obj_sym(cmds, "gf_get_tlb_inv_cmd");
        uint8_t rb[512] = {0}, cb[512] = {0};
        uint32_t *rp = (uint32_t *)rb, *cp = (uint32_t *)cb;
        ls_gf_reset_tlb_seq();
        r_tlb(&rp, 0, 3, 0x12345000ULL, 0x1000ULL, 1, 1, 1, 1);
        r_tlb(&rp, 1, 5, 0x54321000ULL, 0x1000ULL, 0, 1, 0, 0);
        r_tlb(&rp, 2, 7, 0xabcde000ULL, 0x1000ULL, 1, 0, 1, 1);

        ls_gf_get_tlb_inv_cmd(&cp, 0, 3, 0x12345000ULL, 0x1000ULL, 1, 1, 1, 1);
        ls_gf_get_tlb_inv_cmd(&cp, 1, 5, 0x54321000ULL, 0x1000ULL, 0, 1, 0, 0);
        ls_gf_get_tlb_inv_cmd(&cp, 2, 7, 0xabcde000ULL, 0x1000ULL, 1, 0, 1, 1);
        check_bytes("gf_get_tlb_inv_cmd (rb=0/1/2 all dirty)", rb, (size_t)((uint8_t*)rp - rb), cb, (size_t)((uint8_t*)cp - cb));
    }
    {
        void (*r_blit)(uint32_t **, uint32_t, uint64_t, uint64_t, uint32_t, void *, bool) = obj_sym(cmds, "gf_hw_get_raw_blit_cmds");
        void (*r_ifence)(uint32_t **, uint32_t, uint64_t, bool) = obj_sym(cmds, "gf_hw_get_ifence_wait_cmds");
        uint32_t rb[64] = {0}, cb[64] = {0};
        uint32_t *rp = rb, *cp = cb;
        r_blit(&rp, 0, 0x1000000000ULL, 0x2000000000ULL, 14745600u, NULL, false);
        r_blit(&rp, 0, 0x1001234000ULL, 0x2002000000ULL, 36000000u, NULL, true);
        ls_gf_hw_get_raw_blit_cmds(&cp, 0, 0x1000000000ULL, 0x2000000000ULL, 14745600u, NULL, false);
        ls_gf_hw_get_raw_blit_cmds(&cp, 0, 0x1001234000ULL, 0x2002000000ULL, 36000000u, NULL, true);
        check_bytes("gf_hw_get_raw_blit_cmds (2K + >32MiB + gl2)", rb, (size_t)((uint8_t*)rp - (uint8_t*)rb),
                    cb, (size_t)((uint8_t*)cp - (uint8_t*)cb));

        memset(rb, 0, sizeof rb); memset(cb, 0, sizeof cb);
        rp = rb; cp = cb;
        ls_gf_reset_ifence_seq();
        r_ifence(&rp, 0, 0x3000002000ULL, false);
        r_ifence(&rp, 0, 0x3000002000ULL, false);
        ls_gf_hw_get_ifence_wait_cmds(&cp, 0, 0x3000002000ULL, false);
        ls_gf_hw_get_ifence_wait_cmds(&cp, 0, 0x3000002000ULL, false);
        check_bytes("gf_hw_get_ifence_wait_cmds (rb=0, 2x seq)", rb, (size_t)((uint8_t*)rp - (uint8_t*)rb),
                    cb, (size_t)((uint8_t*)cp - (uint8_t*)cb));

        /* GCE Ring1 (rb_index=1) primitives: size + gce_blt + raw_blit(rb=1) + ifence_wait(rb=1, gl2=0/1) + GCE job pkt */
        uint32_t (*r_gce_sz)(uint32_t) = obj_sym(cmds, "gf_hw_get_gce_cmd_size");
        void (*r_gce_init)(void **) = obj_sym(cmds, "gf_hw_init_gce_blt_cmds");
        uint32_t rsz[4], csz[4];
        for (uint32_t k = 0; k < 4; k++) { rsz[k] = r_gce_sz(k); csz[k] = ls_gf_hw_get_gce_cmd_size(k); }
        check_bytes("gf_hw_get_gce_cmd_size (0..3)", rsz, sizeof rsz, csz, sizeof csz);

        uint8_t rgce[128] = {0}, cgce[128] = {0};
        void *rgcep = rgce, *cgcep = cgce;
        r_gce_init(&rgcep);
        ls_gf_hw_init_gce_blt_cmds(&cgcep);
        check_bytes("gf_hw_init_gce_blt_cmds (88 B)", rgce, 0x58, cgce, 0x58);

        uint32_t grb[256] = {0}, gcb[256] = {0};
        uint32_t *grp = grb, *gcp = gcb;
        /* Cover all 3 GCE raw_blit branches: 4K exact (33 MiB), odd tail (4K+4096+1280), and >256 MiB */
        r_blit(&grp, 1, 0x000180000000ULL, 0x000002000000ULL, 3840u * 2160u * 4u, rgce, false);
        r_blit(&grp, 1, 0x000210000100ULL, 0x000004000200ULL, 36864u + 1280u, rgce, true);
        r_blit(&grp, 1, 0x000020000000ULL, 0x000100000000ULL, 0x10004500u, rgce, false);
        ls_gf_hw_get_raw_blit_cmds(&gcp, 1, 0x000180000000ULL, 0x000002000000ULL, 3840u * 2160u * 4u, cgce, false);
        ls_gf_hw_get_raw_blit_cmds(&gcp, 1, 0x000210000100ULL, 0x000004000200ULL, 36864u + 1280u, cgce, true);
        ls_gf_hw_get_raw_blit_cmds(&gcp, 1, 0x000020000000ULL, 0x000100000000ULL, 0x10004500u, cgce, false);
        check_bytes("gf_hw_get_raw_blit_cmds (rb=1 GCE all)", grb, (size_t)((uint8_t*)grp - (uint8_t*)grb),
                    gcb, (size_t)((uint8_t*)gcp - (uint8_t*)gcb));

        memset(grb, 0, sizeof grb); memset(gcb, 0, sizeof gcb);
        grp = grb; gcp = gcb;
        r_ifence(&grp, 1, 0x000008002000ULL, false);
        r_ifence(&grp, 1, 0x000008002000ULL, true);
        r_ifence(&grp, 1, 0x000008002000ULL, false);
        ls_gf_hw_get_ifence_wait_cmds(&gcp, 1, 0x000008002000ULL, false);
        ls_gf_hw_get_ifence_wait_cmds(&gcp, 1, 0x000008002000ULL, true);
        ls_gf_hw_get_ifence_wait_cmds(&gcp, 1, 0x000008002000ULL, false);
        check_bytes("gf_hw_get_ifence_wait_cmds (rb=1 gl2=0/1)", grb, (size_t)((uint8_t*)grp - (uint8_t*)grb),
                    gcb, (size_t)((uint8_t*)gcp - (uint8_t*)gcb));

        void (*r_beg)(uint8_t **, int, void *, int) = obj_sym(cmds, "gf_hw_get_job_run_begin_cmds");
        void (*r_dma)(uint8_t **, int, uint32_t, uint32_t, uint64_t, bool, void *) = obj_sym(cmds, "gf_hw_get_job_run_dma_cmds");
        void (*r_fen)(uint8_t **, bool, uint64_t, uint64_t, void *, int) = obj_sym(cmds, "gf_hw_get_job_run_fence_cmds");
        void (*r_end)(uint8_t **, int, uint8_t *, uint32_t, void *) = obj_sym(cmds, "gf_hw_get_job_run_end_cmds");
        uint8_t jrb[512] = {0}, jcb[512] = {0};
        uint8_t *jrp = jrb, *jcp = jcb;
        uint32_t gsz = ls_gf_hw_get_job_run_rb_size(1, false, LS_GF_CMD_TYPE_GCE);
        r_beg(&jrp, 0, rtmpl, 1);
        r_dma(&jrp, -1, 0, 200, 0x000008014000ULL, false, rtmpl);
        r_fen(&jrp, false, 0x000008013000ULL, 0x0000000000001234ULL, rtmpl, 1);
        r_end(&jrp, 0, jrb, gsz, rtmpl);
        ls_gf_hw_get_job_run_begin_cmds(&jcp, 0, ctmpl, LS_GF_CMD_TYPE_GCE);
        ls_gf_hw_get_job_run_dma_cmds(&jcp, -1, 0, 200, 0x000008014000ULL, false, ctmpl);
        ls_gf_hw_get_job_run_fence_cmds(&jcp, false, 0x000008013000ULL, 0x0000000000001234ULL, ctmpl, LS_GF_CMD_TYPE_GCE);
        ls_gf_hw_get_job_run_end_cmds(&jcp, 0, jcb, gsz, ctmpl);
        check_bytes("Full GCE Job Packet (procid=0, TYPE_GCE)", jrb, (size_t)gsz * 4, jcb, (size_t)gsz * 4);
    }

    /* ---- MCU Mailbox Sensor Primitives (misc.dis:0x07c0..0x0ed0) ---- */
    {
        uint8_t *saved_base = g_mmio_base;
        uint8_t *fake_mmio = calloc(1, 0x80000);
        memcpy(fake_mmio + 0x70030, "v2.7.2_80a8b7", 14);
        g_mmio_base = fake_mmio;

        /* 1. gf_get_hw_FM_version + static FM mem code (0x70028) & build timestamp (0x7003E) */
        void (*r_fm)(uint8_t *, char *) = obj_sym(misc, "gf_get_hw_FM_version");
        char rfm[32] = {0}, cfm[32] = {0};
        r_fm(fake_mmio, rfm);
        ls_gf_get_hw_fm_version(fake_mmio, cfm);
        check_bytes("gf_get_hw_FM_version", rfm, 32, cfm, 32);

        {
            uint32_t fm_code = 0x00020112u;
            memcpy(fake_mmio + 0x70028u, &fm_code, 4);
            uint32_t got_code = ls_gf_get_hw_fm_mem_code(fake_mmio);
            check_bytes("ls_gf_get_hw_fm_mem_code (0x00020112)", &fm_code, 4, &got_code, 4);
            uint32_t dead = 0xffffffffu, exp_zero = 0u;
            memcpy(fake_mmio + 0x70028u, &dead, 4);
            uint32_t got_dead = ls_gf_get_hw_fm_mem_code(fake_mmio);
            check_bytes("ls_gf_get_hw_fm_mem_code (0xffffffff -> 0)", &exp_zero, 4, &got_dead, 4);
            memcpy(fake_mmio + 0x70028u, &fm_code, 4);

            const char exp_bt[32] = "2026-04-20 16:49:41";
            memcpy(fake_mmio + 0x7003eu, exp_bt, 20);
            char got_bt[32] = {0};
            ls_gf_get_hw_fm_build_time(fake_mmio, got_bt);
            check_bytes("ls_gf_get_hw_fm_build_time (0x7003E aligned)", exp_bt, 32, got_bt, 32);

            memset(fake_mmio + 0x7003cu, 0xff, 28);
            char empty_bt[32] = {0}, got_bad_bt[32] = {0};
            ls_gf_get_hw_fm_build_time(fake_mmio, got_bad_bt);
            check_bytes("ls_gf_get_hw_fm_build_time (0xff -> empty)", empty_bt, 32, got_bad_bt, 32);
        }

        /* 2. gf_get_hw_clk */
        void (*r_clk)(uint8_t *, ls_gf_module_clk *) = obj_sym(misc, "gf_get_hw_clk");
        ls_gf_module_clk rclk = {0}, cclk = {0};
        g_nlog_ref = g_nlog_c = 0; g_fake_read_seq = 1; g_rec_c = 0;
        r_clk(fake_mmio, &rclk);
        g_fake_read_seq = 1; g_rec_c = 1;
        ls_gf_get_hw_clk(fake_mmio, &cclk);
        check_mmio("gf_get_hw_clk (MMIO)");
        check_bytes("gf_get_hw_clk (struct)", &rclk, sizeof rclk, &cclk, sizeof cclk);

        /* 3. gf_get_hw_voltage */
        void (*r_vol)(uint8_t *, ls_gf_voltage *) = obj_sym(misc, "gf_get_hw_voltage");
        ls_gf_voltage rvol = {0}, cvol = {0};
        g_nlog_ref = g_nlog_c = 0; g_fake_read_seq = 1; g_rec_c = 0;
        r_vol(fake_mmio, &rvol);
        g_fake_read_seq = 1; g_rec_c = 1;
        ls_gf_get_hw_voltage(fake_mmio, &cvol);
        check_mmio("gf_get_hw_voltage (MMIO)");
        check_bytes("gf_get_hw_voltage (struct)", &rvol, sizeof rvol, &cvol, sizeof cvol);

        /* 4. gf_get_hw_therm_fan_speed */
        void (*r_fan)(uint8_t *, uint32_t *) = obj_sym(misc, "gf_get_hw_therm_fan_speed");
        uint32_t rfan = 0, cfan = 0;
        g_nlog_ref = g_nlog_c = 0; g_fake_read_seq = 1; g_rec_c = 0;
        r_fan(fake_mmio, &rfan);
        g_fake_read_seq = 1; g_rec_c = 1;
        ls_gf_get_hw_therm_fan_speed(fake_mmio, &cfan);
        check_mmio("gf_get_hw_therm_fan_speed (MMIO)");
        check_bytes("gf_get_hw_therm_fan_speed (val)", &rfan, sizeof rfan, &cfan, sizeof cfan);

        /* 5. gf_get_hw_therm */
        void (*r_thr)(uint8_t *, ls_gf_therm *) = obj_sym(misc, "gf_get_hw_therm");
        ls_gf_therm rthr = {0}, cthr = {0};
        g_nlog_ref = g_nlog_c = 0; g_fake_read_seq = 1; g_rec_c = 0;
        r_thr(fake_mmio, &rthr);
        g_fake_read_seq = 1; g_rec_c = 1;
        ls_gf_get_hw_therm(fake_mmio, &cthr);
        check_mmio("gf_get_hw_therm (MMIO)");
        check_bytes("gf_get_hw_therm (struct)", &rthr, sizeof rthr, &cthr, sizeof cthr);

        /* 6. gf_reset_hw (PF crtc=0xff + VF id=0..3) */
        void (*r_rst)(uint8_t *, uint32_t, uint32_t, uint8_t) = obj_sym(misc, "gf_reset_hw");
        g_nlog_ref = g_nlog_c = 0; g_fake_read_seq = 1; g_rec_c = 0;
        r_rst(fake_mmio, 0, 0, 0xff);
        r_rst(fake_mmio, 1, 2, 0xff);
        g_fake_read_seq = 1; g_rec_c = 1;
        ls_gf_reset_hw(fake_mmio, 0, 0, 0xff);
        ls_gf_reset_hw(fake_mmio, 1, 2, 0xff);
        check_mmio("gf_reset_hw (PF + VF2, crtc=0xff)");

        /* 7. gf_hw_get_vcmd_fill_indicator_and_end_cmds (cmds.o:0x1920..0x1a34) */
        void (*r_vcmd)(uint32_t **, uint32_t, int, uint32_t, uint64_t, uint64_t) =
            obj_sym(cmds, "gf_hw_get_vcmd_fill_indicator_and_end_cmds");
        uint32_t rb[64], cb[64];
        memset(rb, 0xaa, sizeof rb); memset(cb, 0xaa, sizeof cb);
        rb[0] = cb[0] = 0x08050000u; rb[6] = cb[6] = 0x08050000u;
        rb[12] = cb[12] = 0x08050000u; rb[58] = cb[58] = 0x08010000u;
        uint32_t *rp = rb, *cp = cb;
        r_vcmd(&rp, sizeof rb, 7, 0x00123456u, 0x0000000234567890ULL, 0x1122334455667788ULL);
        ls_gf_hw_get_vcmd_fill_indicator_and_end_cmds(&cp, sizeof cb, 7, 0x00123456u, 0x0000000234567890ULL, 0x1122334455667788ULL);
        check_bytes("gf_hw_get_vcmd_fill_indicator_and_end_cmds", rb, sizeof rb, cb, sizeof cb);

        /* 8. gf_hw_get_do_auto_clear_cmds (cmds.o:0x0df0..0x0f32) */
        void (*r_ac)(uint32_t **, uint64_t, uint64_t, uint64_t, int) =
            obj_sym(cmds, "gf_hw_get_do_auto_clear_cmds");
        static const struct {
            const char *label; uint64_t dum; uint64_t s; uint64_t e; int sz;
        } ac_cases[] = {
            { "gf_hw_get_do_auto_clear_cmds (256 B)",     0x000008012000ULL, 0x00000000ULL, 0x00000108ULL, 256 },
            { "gf_hw_get_do_auto_clear_cmds (0x1ffff B)", 0x000008012000ULL, 0x00123400ULL, 0x00145600ULL, 0x1ffff },
            { "gf_hw_get_do_auto_clear_cmds (2 chunks)",  0x000008012000ULL, 0x01000000ULL, 0x01021000ULL, 0x20000 },
            { "gf_hw_get_do_auto_clear_cmds (multi+hi)",  0x000008012000ULL, 0x0000ffff0000ULL, 0x000100035678ULL, 0x45678 },
            { "gf_hw_get_do_auto_clear_cmds (fill=0)",    0x000008012000ULL, 0x00000000ULL, 0x00000000ULL, 0 },
        };
        for (size_t i = 0; i < sizeof(ac_cases) / sizeof(ac_cases[0]); i++) {
            uint32_t arb[128], acb[128];
            memset(arb, 0x5a, sizeof arb); memset(acb, 0x5a, sizeof acb);
            uint32_t *arp = arb, *acp = acb;
            r_ac(&arp, ac_cases[i].dum, ac_cases[i].s, ac_cases[i].e, ac_cases[i].sz);
            ls_gf_hw_get_do_auto_clear_cmds(&acp, ac_cases[i].dum, ac_cases[i].s, ac_cases[i].e, ac_cases[i].sz);
            check_bytes(ac_cases[i].label, arb, (size_t)((uint8_t *)arp - (uint8_t *)arb),
                        acb, (size_t)((uint8_t *)acp - (uint8_t *)acb));
        }

        /* 9. ls_gf_set_boost_lock (LSGKMD.sys 0x14000faec / 0x140027081..0x1400270cb / 0x140014e52..0x140014ee8) */
        {
            static const mmio_ev exp_on[4] = {
                { 1, 0x22e000u, 0x000c0100u },
                { 1, 0x22e004u, 0x000000ffu },
                { 1, 0x22e008u, 0x00000003u },
                { 1, 0x22e080u, 0x00000001u },
            };
            static const mmio_ev exp_off[4] = {
                { 1, 0x22e000u, 0x000c0100u },
                { 1, 0x22e004u, 0x000000ffu },
                { 1, 0x22e008u, 0x00000000u },
                { 1, 0x22e080u, 0x00000001u },
            };
            g_nlog_ref = 4; memcpy(g_log_ref, exp_on, sizeof exp_on);
            g_nlog_c = 0; g_rec_c = 1;
            ls_gf_set_boost_lock(fake_mmio, 1u);
            check_mmio("ls_gf_set_boost_lock (ON: arg0=3, LSGKMD.sys)");

            g_nlog_ref = 4; memcpy(g_log_ref, exp_off, sizeof exp_off);
            g_nlog_c = 0; g_rec_c = 1;
            ls_gf_set_boost_lock(fake_mmio, 0u);
            check_mmio("ls_gf_set_boost_lock (OFF: arg0=0, LSGKMD.sys)");
        }

        /* 9b. ls_gf_query_boost_cap (LSGKMD.sys 0x140010d68..0x140010df6 & 0x140014e29..0x140014e75) */
        {
            uint32_t w0[6] = { 9u, 9u, 9u, 9u, 9u, 9u };
            static const mmio_ev exp_cap0[10] = {
                { 1, 0x22e000u, 0x00080241u },
                { 1, 0x22e004u, 0x000000ffu },
                { 1, 0x22e080u, 0x00000001u },
                { 0, 0x22e004u, 0x00000000u },
                { 0, 0x22e008u, 0x1234e008u },
                { 0, 0x22e00cu, 0x1234e10cu },
                { 0, 0x22e010u, 0x1234e210u },
                { 0, 0x22e014u, 0x1234e314u },
                { 0, 0x22e018u, 0x1234e418u },
                { 0, 0x22e01cu, 0x1234e51cu },
            };
            g_fake_mbox_status = 0u; g_fake_read_or_mask = 0u; g_fake_read_seq = 0u;
            g_nlog_ref = 10; memcpy(g_log_ref, exp_cap0, sizeof exp_cap0);
            g_nlog_c = 0; g_rec_c = 1;
            int rc0 = ls_gf_query_boost_cap(fake_mmio, w0);
            check_mmio("ls_gf_query_boost_cap (MMIO trace, unit=0x41 func=0x02)");
            int exp_rc0 = 0;
            check_bytes("ls_gf_query_boost_cap (word5 bit0=0 -> rc=0)", &exp_rc0, sizeof exp_rc0, &rc0, sizeof rc0);

            uint32_t w1[6] = { 0 };
            g_fake_mbox_status = 0u; g_fake_read_or_mask = 1u; g_fake_read_seq = 0u;
            g_nlog_c = 0; g_rec_c = 1;
            int rc1 = ls_gf_query_boost_cap(fake_mmio, w1);
            g_fake_read_or_mask = 0u;
            int exp_rc1 = 1;
            check_bytes("ls_gf_query_boost_cap (word5 bit0=1 -> rc=1)", &exp_rc1, sizeof exp_rc1, &rc1, sizeof rc1);

            static const mmio_ev exp_rej[4] = {
                { 1, 0x22e000u, 0x00080241u },
                { 1, 0x22e004u, 0x000000ffu },
                { 1, 0x22e080u, 0x00000001u },
                { 0, 0x22e004u, 0x00000001u },
            };
            g_fake_mbox_status = 1u; g_fake_read_seq = 0u;
            g_nlog_ref = 4; memcpy(g_log_ref, exp_rej, sizeof exp_rej);
            g_nlog_c = 0; g_rec_c = 1;
            int rcr = ls_gf_query_boost_cap(fake_mmio, w0);
            g_fake_mbox_status = 0u;
            check_mmio("ls_gf_query_boost_cap (status=1 fast-reject MMIO trace)");
            int exp_rcr = -2;
            check_bytes("ls_gf_query_boost_cap (status=1 -> rc=-2)", &exp_rcr, sizeof exp_rcr, &rcr, sizeof rcr);

            int rcn = ls_gf_query_boost_cap(NULL, w0);
            int exp_rcn = -1;
            check_bytes("ls_gf_query_boost_cap (NULL mmio -> rc=-1)", &exp_rcn, sizeof exp_rcn, &rcn, sizeof rcn);
        }

        /* 10. ls_gf_msi_sync_mmio bit-for-bit vs gf_msi_init (misc.dis:0x510..0x6cc) + bounded timeout */
        {
            void (*r_msi)(void *, void *, uint8_t *, int, uint32_t, uint32_t,
                          uint16_t, uint16_t, uint32_t, uint32_t, uint32_t,
                          uint32_t, uint32_t) = obj_sym(misc, "gf_msi_init");
            /* At g_fake_read_seq=0: r32(0x22c004)=0x1234c004, r32(0x22c008)=0x1234c108 -> low16=0xc108 */
            uint32_t hi = 0, lo = 0, dt = 0;
            BEGIN_MMIO();
            r_msi(NULL, NULL, fake_mmio, 0x50, 0u, 0x1234c004u, 0x0081u, 0xc108u, 1u, 1u, 0u, 0u, 0x50u);
            SWITCH_C();
            int rc64 = ls_gf_msi_sync_mmio(fake_mmio, 0x1234c004u, 0xc108u, 1u, 0u, 1u, 0u,
                                           test_msi_toggle_cb, NULL, &hi, &lo, &dt);
            check_mmio("gf_msi_init vs ls_gf_msi_sync_mmio (64b)");
            int exp0 = 0;
            check_bytes("ls_gf_msi_sync_mmio (64b rc==0)", &exp0, sizeof exp0, &rc64, sizeof rc64);

            /* 32-bit MSI variant (skips 0x22c000 read, writes 0x22c00c = 0x01) */
            BEGIN_MMIO();
            r_msi(NULL, NULL, fake_mmio, 0x50, 0u, 0x1234c004u, 0x0001u, 0xc108u, 0u, 1u, 0u, 0u, 0x50u);
            SWITCH_C();
            int rc32 = ls_gf_msi_sync_mmio(fake_mmio, 0x1234c004u, 0xc108u, 0u, 0u, 1u, 0u,
                                           test_msi_toggle_cb, NULL, &hi, &lo, &dt);
            check_mmio("gf_msi_init vs ls_gf_msi_sync_mmio (32b)");
            check_bytes("ls_gf_msi_sync_mmio (32b rc==0)", &exp0, sizeof exp0, &rc32, sizeof rc32);

            /* Bounded timeout check: unlatched addr must retry 20x (40 toggles), return -1, and NEVER write 0x22c00c */
            g_msi_toggles = 0;
            g_nlog_c = 0; g_rec_c = 1; g_fake_read_seq = 0;
            int rc_to = ls_gf_msi_sync_mmio(fake_mmio, 0xfee00000u, 0x0041u, 1u, 0u, 1u, 0u,
                                            test_msi_toggle_cb, NULL, &hi, &lo, &dt);
            int wrote_00c = 0;
            for (size_t i = 0; i < g_nlog_c; i++) {
                if (g_log_c[i].is_write && g_log_c[i].off == 0x22c00cu) wrote_00c = 1;
            }
            int exp_to[3] = { -1, 40, 0 };
            int got_to[3] = { rc_to, g_msi_toggles, wrote_00c };
            check_bytes("ls_gf_msi_sync_mmio (bounded timeout)", exp_to, sizeof exp_to, got_to, sizeof got_to);
        }

        /* 11. ls_gf_interrupt_enable_mask (Phb-only 0x10 mask, zero DPE/VPU/MailBox bits) */
        {
            g_nlog_c = 0; g_rec_c = 1; g_fake_read_seq = 0;
            ls_gf_interrupt_enable_mask(fake_mmio, LS_GF_IRQ_BIT_PHB, 0u);
            /* Expect exact 11 ops: 9 writes + 1 read(0x22c00c) + 1 write(0x22c00c | 1) */
            uint32_t r00c_val = 0x12340000u ^ 0xc00cu ^ 0u;
            mmio_ev exp_phb[11] = {
                { 1, 0x22f348u, 0x00000003u },
                { 1, 0x22c028u, LS_GF_IRQ_BIT_PHB },
                { 1, 0x22c02cu, 0x00000000u },
                { 1, 0x22c034u, 0x00000000u },
                { 1, 0x22c038u, 0x00000000u },
                { 1, 0x22c054u, 0x00000000u },
                { 1, 0x22c058u, 0x00000000u },
                { 1, 0x22c03cu, 0xffffffffu },
                { 1, 0x22c040u, 0xffffffffu },
                { 0, 0x22c00cu, r00c_val },
                { 1, 0x22c00cu, r00c_val | 1u },
            };
            g_nlog_ref = 11; memcpy(g_log_ref, exp_phb, sizeof exp_phb);
            check_mmio("ls_gf_interrupt_enable_mask (Phb 0x10)");
        }

        /* 12. ls_gf_clear_mail_box_irq_flag bit-for-bit vs gf_clear_mail_box_irq_flag (misc.dis:0x7a0) */
        {
            void (*r_clr_mbx)(uint8_t *) = obj_sym(misc, "gf_clear_mail_box_irq_flag");
            BEGIN_MMIO();
            r_clr_mbx(fake_mmio);
            SWITCH_C();
            ls_gf_clear_mail_box_irq_flag(fake_mmio);
            check_mmio("gf_clear_mail_box_irq_flag vs ls_gf_clear_mail_box_irq_flag");
        }

        /* 13. ls_gf_handle_mhb_irq bit-for-bit vs gf_handle_mhb_irq (misc.dis:0x15b0..0x17e3) */
        {
            void (*r_mhb_irq)(uint8_t *, uint32_t, uint32_t, uint32_t) = obj_sym(misc, "gf_handle_mhb_irq");
            ls_gf_mhb_fault_summary sum;
            BEGIN_MMIO();
            r_mhb_irq(fake_mmio, 0u, 0u, 6u);
            SWITCH_C();
            ls_gf_handle_mhb_irq(fake_mmio, 0u, 0u, 6u, &sum);
            check_mmio("gf_handle_mhb_irq vs ls_gf_handle_mhb_irq (PF, mhb_num=6)");

            /* Also verify mhb_num=0 edge case (PHB-only L0 PF check + 0x180b4 clear) */
            BEGIN_MMIO();
            r_mhb_irq(fake_mmio, 0u, 0u, 0u);
            SWITCH_C();
            ls_gf_handle_mhb_irq(fake_mmio, 0u, 0u, 0u, &sum);
            check_mmio("gf_handle_mhb_irq vs ls_gf_handle_mhb_irq (PF, mhb_num=0)");

            /* Active fault path: force bits 0+1 set so Cl_illegal + PF + PHB L0 PF + 0x180b4 clear ALL run */
            g_fake_read_or_mask = 0x3u;
            BEGIN_MMIO();
            r_mhb_irq(fake_mmio, 0u, 0u, 6u);
            SWITCH_C();
            ls_gf_handle_mhb_irq(fake_mmio, 0u, 0u, 6u, &sum);
            g_fake_read_or_mask = 0u;
            check_mmio("gf_handle_mhb_irq vs ls_gf_handle_mhb_irq (ALL FAULTS + clear)");
            uint32_t exp_cnts[3] = { 7u, 6u, 1u }; /* 6 MHB PF + 1 PHB L0 PF = 7, 6 Cl_ill, 1 PHB L0 */
            uint32_t got_cnts[3] = { sum.pf_count, sum.cl_ill_count, sum.phb_l0_pf_count };
            check_bytes("ls_gf_handle_mhb_irq fault counters", exp_cnts, sizeof exp_cnts, got_cnts, sizeof got_cnts);
        }

        /* 14. ls_gf_dpe_clear_intr_status (BAR2 0xad2c read + W1C, disp_intr.c:130,142) */
        {
            g_nlog_c = 0; g_rec_c = 1; g_fake_read_seq = 0;
            uint32_t st = ls_gf_dpe_clear_intr_status(fake_mmio);
            uint32_t exp_st = 0x12340000u ^ 0xad2cu ^ 0u;
            mmio_ev exp_dpe[2] = {
                { 0, 0xad2cu, exp_st },
                { 1, 0xad2cu, exp_st },
            };
            g_nlog_ref = 2; memcpy(g_log_ref, exp_dpe, sizeof exp_dpe);
            check_mmio("ls_gf_dpe_clear_intr_status (0xad2c W1C)");
            check_bytes("ls_gf_dpe_clear_intr_status ret", &exp_st, sizeof exp_st, &st, sizeof st);
        }

        /* 14b. ls_gf_dpe_set_intr_enable(enable=1 & enable=0) + decode (disp_intr.c:95-194)
         * Verifies exact RMW on 0xad34/0xad2c/0xad20/0xad24 and ZERO touches to 0xad28 (MCU mask). */
        {
            g_nlog_c = 0; g_rec_c = 1; g_fake_read_seq = 0; g_fake_read_or_mask = 1u;
            ls_gf_dpe_set_intr_enable(fake_mmio, LS_GF_DPE_MASK_VSYNC_HPD, 1);
            g_fake_read_or_mask = 0u;
            uint32_t r5 = (0x12340000u ^ 0xad34u ^ (0u << 8)) | 1u;
            uint32_t r3 = (0x12340000u ^ 0xad2cu ^ (1u << 8)) | 1u;
            uint32_t r0 = (0x12340000u ^ 0xad20u ^ (2u << 8)) | 1u;
            uint32_t r1 = (0x12340000u ^ 0xad24u ^ (3u << 8)) | 1u;
            mmio_ev exp_en[8] = {
                { 0, 0xad34u, r5 },
                { 1, 0xad34u, r5 & ~1u },
                { 0, 0xad2cu, r3 },
                { 1, 0xad2cu, r3 },
                { 0, 0xad20u, r0 },
                { 1, 0xad20u, r0 | LS_GF_DPE_MASK_VSYNC_HPD },
                { 0, 0xad24u, r1 },
                { 1, 0xad24u, r1 | LS_GF_DPE_MASK_VSYNC_HPD },
            };
            g_nlog_ref = 8; memcpy(g_log_ref, exp_en, sizeof exp_en);
            check_mmio("ls_gf_dpe_set_intr_enable(1) 0xad34/2c/20/24 (0xad28 untouched)");

            g_nlog_c = 0; g_rec_c = 1; g_fake_read_seq = 0;
            ls_gf_dpe_set_intr_enable(fake_mmio, LS_GF_DPE_MASK_VSYNC_HPD, 0);
            uint32_t d0 = 0x12340000u ^ 0xad20u ^ (0u << 8);
            uint32_t d1 = 0x12340000u ^ 0xad24u ^ (1u << 8);
            uint32_t d3 = 0x12340000u ^ 0xad2cu ^ (2u << 8);
            mmio_ev exp_dis[6] = {
                { 0, 0xad20u, d0 },
                { 1, 0xad20u, d0 & ~LS_GF_DPE_MASK_VSYNC_HPD },
                { 0, 0xad24u, d1 },
                { 1, 0xad24u, d1 & ~LS_GF_DPE_MASK_VSYNC_HPD },
                { 0, 0xad2cu, d3 },
                { 1, 0xad2cu, d3 },
            };
            g_nlog_ref = 6; memcpy(g_log_ref, exp_dis, sizeof exp_dis);
            check_mmio("ls_gf_dpe_set_intr_enable(0) 0xad20/24/2c (0xad28 untouched)");

            /* Verify ls_gf_dpe_decode_vsync_hpd bit mapping across all 8 VSync/HPD bits + ignored bits */
            uint32_t vm = 0u, hm = 0u;
            ls_gf_dpe_decode_vsync_hpd(0x00000010u | 0x00000080u | 0x00001000u | 0x00100000u | 0x0f000002u, &vm, &hm);
            uint32_t got_dec[2] = { vm, hm };
            uint32_t exp_dec[2] = { 0x9u, 0xau }; /* Vsynca+d (bits 0,3), Dpb+d HPD (bits 1,3) */
            check_bytes("ls_gf_dpe_decode_vsync_hpd bit mapping", exp_dec, sizeof exp_dec, got_dec, sizeof got_dec);
        }

        /* 15. ls_gf_hw_get_gce_2d_detile_cmds (112 B golden captures from libvulkan_gf.so:0x197150) */
        {
            /* Golden capture 1: BGRA8 3840x2160 tight (row=15360, src=0x111a40000, dst=0x113a20000) */
            const uint32_t exp_4k[28] = {
                0xb0600000u, 0x18800001u, 0x00000000u, 0x18801806u,
                0x0113a200u, 0x04380f00u, 0x00004000u, 0x01003c40u,
                0x00000000u, 0x00006600u, 0x18803006u, 0x0111a400u,
                0x04400f00u, 0x00004000u, 0x01003c40u, 0x00000000u,
                0x00006640u, 0x18801401u, 0x00000000u, 0x18800c01u,
                0x00000000u, 0x18801001u, 0x00000000u, 0xb8820003u,
                0x00000effu, 0x0000086fu, 0x00000000u, 0xb0700000u,
            };
            uint32_t got[32];
            memset(got, 0xaa, sizeof got);
            uint32_t *cp = got;
            int rc1 = ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x111a40000ULL, 0x113a20000ULL,
                                                      3840u, 2160u, 4u, 0x0ccu, 15360u, false);
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (BGRA8 3840x2160)", exp_4k, sizeof exp_4k,
                        got, (rc1 == 0) ? (size_t)((uint8_t *)cp - (uint8_t *)got) : 0u);

            /* Golden capture 2: BGRA8 777x555 padded (row=3328, src=0x117ca0000, dst=0x117ed0000) */
            const uint32_t exp_odd[28] = {
                0xb0600000u, 0x18800001u, 0x00000000u, 0x18801806u,
                0x0117ed00u, 0x01158340u, 0x00004000u, 0x01003c40u,
                0x00000000u, 0x00006600u, 0x18803006u, 0x0117ca00u,
                0x01400380u, 0x00004000u, 0x01003c40u, 0x00000000u,
                0x00006640u, 0x18801401u, 0x00000000u, 0x18800c01u,
                0x00000000u, 0x18801001u, 0x00000000u, 0xb8820003u,
                0x00000308u, 0x0000022au, 0x00000000u, 0xb0700000u,
            };
            cp = got;
            int rc2 = ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x117ca0000ULL, 0x117ed0000ULL,
                                                      777u, 555u, 4u, 0x0ccu, 3328u, false);
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (BGRA8 777x555 pad256)", exp_odd, sizeof exp_odd,
                        got, (rc2 == 0) ? (size_t)((uint8_t *)cp - (uint8_t *)got) : 0u);

            /* Golden capture 3: RGBA16F 2560x1440 (bpp=8, tile 128x64, src=0x11eda0000, dst=0x120a60000) */
            const uint32_t exp_16f[28] = {
                0xb0600000u, 0x18800001u, 0x00000000u, 0x18801806u,
                0x0120a600u, 0x02d00a00u, 0x00004000u, 0x01003c40u,
                0x00000000u, 0x00006800u, 0x18803006u, 0x011eda00u,
                0x02e00a00u, 0x00004000u, 0x01003c40u, 0x00000000u,
                0x00006840u, 0x18801401u, 0x00000000u, 0x18800c01u,
                0x00000000u, 0x18801001u, 0x00000000u, 0xb8820003u,
                0x000009ffu, 0x0000059fu, 0x00000000u, 0xb0700000u,
            };
            cp = got;
            int rc3 = ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x11eda0000ULL, 0x120a60000ULL,
                                                      2560u, 1440u, 8u, 0x0d0u, 20480u, false);
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (RGBA16F 2560x1440)", exp_16f, sizeof exp_16f,
                        got, (rc3 == 0) ? (size_t)((uint8_t *)cp - (uint8_t *)got) : 0u);

            /* Golden capture 4: R8 1000x700 padded (bpp=1, tile 256x256, src=0x123180000, dst=0x123240000) */
            const uint32_t exp_r8[28] = {
                0xb0600000u, 0x18800001u, 0x00000000u, 0x18801806u,
                0x01232400u, 0x015e0400u, 0x00004000u, 0x01003c40u,
                0x00000000u, 0x00000180u, 0x18803006u, 0x01231800u,
                0x01800400u, 0x00004000u, 0x01003c40u, 0x00000000u,
                0x000001c0u, 0x18801401u, 0x00000000u, 0x18800c01u,
                0x00000000u, 0x18801001u, 0x00000000u, 0xb8820003u,
                0x000003e7u, 0x000002bbu, 0x00000000u, 0xb0700000u,
            };
            cp = got;
            int rc4 = ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x123180000ULL, 0x123240000ULL,
                                                      1000u, 700u, 1u, 0x003u, 1024u, false);
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (R8 1000x700 pad256)", exp_r8, sizeof exp_r8,
                        got, (rc4 == 0) ? (size_t)((uint8_t *)cp - (uint8_t *)got) : 0u);

            /* 1.3.34 Golden capture 5: BGRA8 2560x38 menu-bar strip (64x64 sub-tile: 2560x64, dw[12]=0x00200a00) */
            const uint32_t exp_strip[28] = {
                0xb0600000u, 0x18800001u, 0x00000000u, 0x18801806u,
                0x0111c600u, 0x00130a00u, 0x00004000u, 0x01003c40u,
                0x00000000u, 0x00006600u, 0x18803006u, 0x0111bc00u,
                0x00200a00u, 0x00004000u, 0x01003c40u, 0x00000000u,
                0x00006640u, 0x18801401u, 0x00000000u, 0x18800c01u,
                0x00000000u, 0x18801001u, 0x00000000u, 0xb8820003u,
                0x000009ffu, 0x00000025u, 0x00000000u, 0xb0700000u,
            };
            cp = got;
            int rc5 = ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x111bc0000ULL, 0x111c60000ULL,
                                                      2560u, 38u, 4u, 0x0ccu, 10240u, false);
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (BGRA8 2560x38 subtile)", exp_strip, sizeof exp_strip,
                        got, (rc5 == 0) ? (size_t)((uint8_t *)cp - (uint8_t *)got) : 0u);

            /* 1.3.34 Golden capture 6: BGRA8 192x38 (64x64 sub-tile: 192x64, NOT 256x64!) */
            const uint32_t exp_192x38[28] = {
                0xb0600000u, 0x18800001u, 0x00000000u, 0x18801806u,
                0x0111a900u, 0x001300c0u, 0x00004000u, 0x01003c40u,
                0x00000000u, 0x00006600u, 0x18803006u, 0x0111a800u,
                0x002000c0u, 0x00004000u, 0x01003c40u, 0x00000000u,
                0x00006640u, 0x18801401u, 0x00000000u, 0x18800c01u,
                0x00000000u, 0x18801001u, 0x00000000u, 0xb8820003u,
                0x000000bfu, 0x00000025u, 0x00000000u, 0xb0700000u,
            };
            cp = got;
            int rc6 = ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x111a80000ULL, 0x111a90000ULL,
                                                      192u, 38u, 4u, 0x0ccu, 768u, false);
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (BGRA8 192x38 subtile)", exp_192x38, sizeof exp_192x38,
                        got, (rc6 == 0) ? (size_t)((uint8_t *)cp - (uint8_t *)got) : 0u);

            /* 1.3.34 Golden capture 7: RGBA16F 38x300 tall strip (64x64 sub-tile: 64x320) */
            const uint32_t exp_tall[28] = {
                0xb0600000u, 0x18800001u, 0x00000000u, 0x18801806u,
                0x01120a00u, 0x00960040u, 0x00004000u, 0x01003c40u,
                0x00000000u, 0x00006800u, 0x18803006u, 0x01120700u,
                0x00a00040u, 0x00004000u, 0x01003c40u, 0x00000000u,
                0x00006840u, 0x18801401u, 0x00000000u, 0x18800c01u,
                0x00000000u, 0x18801001u, 0x00000000u, 0xb8820003u,
                0x00000025u, 0x0000012bu, 0x00000000u, 0xb0700000u,
            };
            cp = got;
            int rc7 = ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x112070000ULL, 0x1120a0000ULL,
                                                      38u, 300u, 8u, 0x0d0u, 512u, false);
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (RGBA16F 38x300 subtile)", exp_tall, sizeof exp_tall,
                        got, (rc7 == 0) ? (size_t)((uint8_t *)cp - (uint8_t *)got) : 0u);

            /* 1.3.34 Golden capture 8: R8 300x38 wide strip (64x64 sub-tile: 320x64, NOT 512x64!) */
            const uint32_t exp_r8_strip[28] = {
                0xb0600000u, 0x18800001u, 0x00000000u, 0x18801806u,
                0x01120e00u, 0x00130200u, 0x00004000u, 0x01003c40u,
                0x00000000u, 0x00000180u, 0x18803006u, 0x01120d00u,
                0x00200140u, 0x00004000u, 0x01003c40u, 0x00000000u,
                0x000001c0u, 0x18801401u, 0x00000000u, 0x18800c01u,
                0x00000000u, 0x18801001u, 0x00000000u, 0xb8820003u,
                0x0000012bu, 0x00000025u, 0x00000000u, 0xb0700000u,
            };
            cp = got;
            int rc8 = ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x1120d0000ULL, 0x1120e0000ULL,
                                                      300u, 38u, 1u, 0x003u, 512u, false);
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (R8 300x38 subtile)", exp_r8_strip, sizeof exp_r8_strip,
                        got, (rc8 == 0) ? (size_t)((uint8_t *)cp - (uint8_t *)got) : 0u);

            /* 1.3.35 Non-256B 32B-aligned linear DST pitch (dst_sub256 = ((row >> 5) & 7) << 7, libvulkan_gf.so:0x1977fb..0x197819) */
            const uint32_t exp_1008x512[28] = {
                0xb0600000u, 0x18800001u, 0x00000000u, 0x18801806u,
                0x01130000u, 0x010003f0u, 0x00004000u, 0x01003f40u,
                0x00000000u, 0x00006600u, 0x18803006u, 0x01120000u,
                0x01000400u, 0x00004000u, 0x01003c40u, 0x00000000u,
                0x00006640u, 0x18801401u, 0x00000000u, 0x18800c01u,
                0x00000000u, 0x18801001u, 0x00000000u, 0xb8820003u,
                0x000003efu, 0x000001ffu, 0x00000000u, 0xb0700000u,
            };
            cp = got;
            int rc9 = ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x112000000ULL, 0x113000000ULL,
                                                      1008u, 512u, 4u, 0x0ccu, 4032u, false);
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (BGRA8 1008x512 row=4032 sub256=6)", exp_1008x512, sizeof exp_1008x512,
                        got, (rc9 == 0) ? (size_t)((uint8_t *)cp - (uint8_t *)got) : 0u);

            int sub256_ok = 1;
            for (uint32_t s = 1u; s <= 7u; s++) {
                uint32_t row_s = 4096u + s * 32u;
                uint32_t w_s = row_s / 4u;
                cp = got;
                if (ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x112000000ULL, 0x113000000ULL,
                                                    w_s, 256u, 4u, 0x0ccu, row_s, false) != 0 ||
                    got[5] != ((256u << 15) | w_s) ||
                    got[7] != (0x01003c40u | (s << 7))) {
                    sub256_ok = 0;
                }
            }
            int exp_sub256_ok = 1;
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (all 7 dst_sub256 remainders +32..+224)", &exp_sub256_ok, sizeof exp_sub256_ok,
                        &sub256_ok, sizeof sub256_ok);

            /* Invalid args MUST be rejected (-1) without advancing *ppCmd (incl. non-32B row_pitch=4048) */
            cp = got;
            int bad[5] = {
                ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x1004ULL, 0x2000ULL, 64u, 64u, 4u, 0x0ccu, 256u, false),
                ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x1000ULL, 0x2000ULL, 64u, 64u, 3u, 0x0ccu, 256u, false),
                ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x1000ULL, 0x2000ULL, 100u, 64u, 4u, 0x0ccu, 256u, false),
                ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x1000ULL, 0x2000ULL, 0u, 64u, 4u, 0x0ccu, 256u, false),
                ls_gf_hw_get_gce_2d_detile_cmds(&cp, 0x1000ULL, 0x2000ULL, 1004u, 512u, 4u, 0x0ccu, 4048u, false),
            };
            int exp_bad[5] = { -1, -1, -1, -1, -1 };
            check_bytes("ls_gf_hw_get_gce_2d_detile_cmds (invalid arg rejection)", exp_bad, sizeof exp_bad, bad, sizeof bad);
        }

        /* 1.3.62 ls_gf_get_hw_max_temp_c: single-mailbox 0x80002 max die temp across 6 sensors */
        {
            ls_gf_therm ref_t;
            memset(&ref_t, 0, sizeof ref_t);
            g_nlog_ref = g_nlog_c = 0; g_fake_read_seq = 1; g_rec_c = 1;
            ls_gf_get_hw_therm(fake_mmio, &ref_t);
            uint32_t exp_mx = 0u;
            for (int i = 0; i < 6; i++) {
                if (ref_t.therm[i] >= 1u && ref_t.therm[i] <= 124u && ref_t.therm[i] > exp_mx) exp_mx = ref_t.therm[i];
            }
            uint32_t got_mx = 999u;
            g_fake_read_seq = 1; g_rec_c = 1;
            int rc_ok = ls_gf_get_hw_max_temp_c(fake_mmio, &got_mx);
            int exp_ok = 0;
            check_bytes("ls_gf_get_hw_max_temp_c (rc==0)", &exp_ok, sizeof exp_ok, &rc_ok, sizeof rc_ok);
            check_bytes("ls_gf_get_hw_max_temp_c (matches max of ls_gf_get_hw_therm)", &exp_mx, sizeof exp_mx, &got_mx, sizeof got_mx);

            int rc_null = ls_gf_get_hw_max_temp_c(NULL, &got_mx);
            int exp_null = -22;
            check_bytes("ls_gf_get_hw_max_temp_c (NULL arg rejection)", &exp_null, sizeof exp_null, &rc_null, sizeof rc_null);

            /* MCU status=1 fast-reject across checked 0x*2 mailbox queries (4 MMIO ops, rc=-2, zero sleep) */
            static const mmio_ev exp_thr_rej[4] = {
                { 1, 0x22e000u, 0x00080002u },
                { 1, 0x22e004u, 0x000000ffu },
                { 1, 0x22e080u, 0x00000001u },
                { 0, 0x22e004u, 0x00000001u },
            };
            ls_gf_therm thr_rej;
            memset(&thr_rej, 0xaa, sizeof thr_rej);
            g_fake_mbox_status = 1u; g_fake_read_seq = 0u;
            g_nlog_ref = 4; memcpy(g_log_ref, exp_thr_rej, sizeof exp_thr_rej);
            g_nlog_c = 0; g_rec_c = 1;
            int rc_tr = ls_gf_query_hw_therm(fake_mmio, &thr_rej);
            check_mmio("ls_gf_query_hw_therm (status=1 fast-reject MMIO trace)");
            int exp_rej_rc = -2;
            check_bytes("ls_gf_query_hw_therm (status=1 -> rc=-2)", &exp_rej_rc, sizeof exp_rej_rc, &rc_tr, sizeof rc_tr);
            ls_gf_therm zero_thr;
            memset(&zero_thr, 0, sizeof zero_thr);
            check_bytes("ls_gf_query_hw_therm (zeroed on reject)", &zero_thr, sizeof zero_thr, &thr_rej, sizeof thr_rej);

            ls_gf_voltage vol_rej;
            ls_gf_module_clk clk_rej;
            uint32_t fan_rej = 777u;
            int rej_rcs[4] = {
                ls_gf_query_hw_voltage(fake_mmio, &vol_rej),
                ls_gf_query_hw_clk(fake_mmio, &clk_rej),
                ls_gf_query_hw_therm_fan_speed(fake_mmio, &fan_rej),
                ls_gf_get_hw_max_temp_c(fake_mmio, &got_mx),
            };
            g_fake_mbox_status = 0u;
            int exp_rej4[4] = { -2, -2, -2, -2 };
            check_bytes("ls_gf_query_hw_{voltage,clk,fan,max_temp} (status=1 -> -2)", exp_rej4, sizeof exp_rej4, rej_rcs, sizeof rej_rcs);
        }

        /* 1.3.70 M2 Admin primitives: Fan Control (0x00100202), 18-Ch PVT (0x00080302), SPI RO (0x271000) */
        {
            /* 1) Fan mode 3 (Manual 65%) exact MMIO trace + speed clamp >100 -> 100 + bad mode rejection */
            static const mmio_ev exp_fan_ok[6] = {
                { 1, 0x22e008u, 3u },
                { 1, 0x22e00cu, 65u },
                { 1, 0x22e000u, 0x00100202u },
                { 1, 0x22e004u, 0x000000ffu },
                { 1, 0x22e080u, 0x00000001u },
                { 0, 0x22e004u, 0x00000000u },
            };
            g_fake_mbox_status = 0u; g_nlog_ref = 6; memcpy(g_log_ref, exp_fan_ok, sizeof exp_fan_ok);
            g_nlog_c = 0; g_rec_c = 1;
            int rc_fan = ls_gf_set_hw_fan_mode(fake_mmio, 3u, 65u);
            check_mmio("ls_gf_set_hw_fan_mode (manual 65% MMIO trace)");
            int exp0 = 0, exp22 = -22, exp_rej = -2;
            check_bytes("ls_gf_set_hw_fan_mode (rc==0)", &exp0, sizeof exp0, &rc_fan, sizeof rc_fan);

            /* Speed > 100 clamps to 100; mode > 3 rejects with -22; status=1 fast-rejects with -2 */
            g_nlog_c = 0; g_rec_c = 1;
            int rc_clamp = ls_gf_set_hw_fan_mode(fake_mmio, 3u, 250u);
            uint32_t clamped_val = (g_nlog_c >= 2) ? g_log_c[1].val : 0u;
            uint32_t exp100 = 100u;
            check_bytes("ls_gf_set_hw_fan_mode (pct>100 clamped to 100)", &exp100, sizeof exp100, &clamped_val, sizeof clamped_val);
            check_bytes("ls_gf_set_hw_fan_mode (clamped rc==0)", &exp0, sizeof exp0, &rc_clamp, sizeof rc_clamp);
            int rc_badm = ls_gf_set_hw_fan_mode(fake_mmio, 4u, 50u);
            check_bytes("ls_gf_set_hw_fan_mode (mode=4 -> -22)", &exp22, sizeof exp22, &rc_badm, sizeof rc_badm);
            g_fake_mbox_status = 1u;
            int rc_frej = ls_gf_set_hw_fan_mode(fake_mmio, 1u, 0u);
            g_fake_mbox_status = 0u;
            check_bytes("ls_gf_set_hw_fan_mode (status=1 -> -2)", &exp_rej, sizeof exp_rej, &rc_frej, sizeof rc_frej);

            /* 2) 18-Ch PVT query (0x00080302): reads 0x22e008..0x22e04c (6x LVT, 6x ULVT, 6x SVT) */
            uint32_t lvt[6], ulvt[6], svt[6];
            g_fake_read_seq = 1u; g_nlog_c = 0; g_rec_c = 1;
            int rc_pvt = ls_gf_query_hw_pvt18(fake_mmio, lvt, ulvt, svt);
            check_bytes("ls_gf_query_hw_pvt18 (rc==0)", &exp0, sizeof exp0, &rc_pvt, sizeof rc_pvt);
            int pvt_trace_ok = (g_nlog_c == 22 &&
                                g_log_c[0].is_write == 1 && g_log_c[0].off == 0x22e000u && g_log_c[0].val == 0x00080302u &&
                                g_log_c[4].is_write == 0 && g_log_c[4].off == 0x22e008u &&
                                g_log_c[5].is_write == 0 && g_log_c[5].off == 0x22e020u &&
                                g_log_c[6].is_write == 0 && g_log_c[6].off == 0x22e038u &&
                                g_log_c[21].is_write == 0 && g_log_c[21].off == 0x22e04cu);
            int exp_yes = 1;
            check_bytes("ls_gf_query_hw_pvt18 (cmd=0x00080302 + 18-ch offsets)", &exp_yes, sizeof exp_yes, &pvt_trace_ok, sizeof pvt_trace_ok);

            /* 3) SPI Read-Only JEDEC ID (0x9F) & Read Words (0x03) + bus-dead (0xFFFFFFFF) & stuck-busy guards */
            uint32_t jid = 0u, spi_w[2] = {0u, 0u};
            g_fake_spi_mode = 1; g_fake_read_seq = 0u; g_nlog_c = 0; g_rec_c = 1;
            int rc_jid = ls_gf_spi_read_jedec_id(fake_mmio, &jid);
            uint32_t exp_jid = 0x001540efu;
            check_bytes("ls_gf_spi_read_jedec_id (rc==0)", &exp0, sizeof exp0, &rc_jid, sizeof rc_jid);
            check_bytes("ls_gf_spi_read_jedec_id (rx_data=0x001540ef)", &exp_jid, sizeof exp_jid, &jid, sizeof jid);

            g_fake_read_seq = 0u; g_nlog_c = 0; g_rec_c = 1;
            int rc_srd = ls_gf_spi_read_words(fake_mmio, 0x010000u, spi_w, 2u);
            check_bytes("ls_gf_spi_read_words (2 words rc==0)", &exp0, sizeof exp0, &rc_srd, sizeof rc_srd);
            uint32_t exp_sw[2] = { 0x001540efu, 0x001540eeu };
            check_bytes("ls_gf_spi_read_words (2 words rx_data)", exp_sw, sizeof exp_sw, spi_w, sizeof spi_w);

            /* Bus-dead 0xFFFFFFFF guard: MUST fail with -19 BEFORE issuing any SPI write! */
            g_fake_spi_mode = 2; g_nlog_c = 0; g_rec_c = 1;
            int rc_dead = ls_gf_spi_read_jedec_id(fake_mmio, &jid);
            int exp_dead = -19;
            int zero_writes = (g_nlog_c == 1 && g_log_c[0].is_write == 0 && g_log_c[0].off == 0x271014u);
            check_bytes("ls_gf_spi_read_jedec_id (0xFFFFFFFF -> -19)", &exp_dead, sizeof exp_dead, &rc_dead, sizeof rc_dead);
            check_bytes("ls_gf_spi_read_jedec_id (0xFFFFFFFF -> zero writes)", &exp_yes, sizeof exp_yes, &zero_writes, sizeof zero_writes);

            /* Stuck-busy guard: MUST time out cleanly (-1) */
            g_fake_spi_mode = 3; g_nlog_c = 0; g_rec_c = 1;
            int rc_tmo = ls_gf_spi_read_words(fake_mmio, 0x0u, spi_w, 1u);
            int exp_tmo = -1;
            check_bytes("ls_gf_spi_read_words (stuck busy -> -1 timeout)", &exp_tmo, sizeof exp_tmo, &rc_tmo, sizeof rc_tmo);
            g_fake_spi_mode = 0;
        }

        free(fake_mmio);
        g_mmio_base = saved_base;
    }

    printf("\n=== SUMMARY: %d PASSED, %d FAILED ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
