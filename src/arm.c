/*
 * arm.c - ARM920T (ARMv4T) CPU core for libdtusb
 *
 * Plain interpreter. r[15] holds (instruction address + 8) in ARM state and
 * (instruction address + 4) in Thumb state while an instruction executes;
 * c->pc holds the address of the next instruction and is what branches set.
 */
#include "arm.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* GCC and Clang, clang-cl included (which does not define __GNUC__): measured,
 * the 32-bit DLL built with GCC or clang-cl runs the emulator a third faster
 * than with MSVC, whose own inlining hint (__forceinline) made no difference. */
#if defined(__GNUC__) || defined(__clang__)
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define INLINE static inline __attribute__((always_inline))
#else
#define LIKELY(x) (x)
#define UNLIKELY(x) (x)
#define INLINE static inline
#endif

/* ------------------------------------------------------------------ */
/* Condition table: bit (nzcv) of cond_tab[cond] set if cond passes    */
static uint16_t cond_tab[16];

static void build_cond_tab(void)
{
    for (int cond = 0; cond < 16; cond++) {
        uint16_t m = 0;
        for (int f = 0; f < 16; f++) {
            int n = (f >> 3) & 1, z = (f >> 2) & 1, cf = (f >> 1) & 1, v = f & 1;
            int ok = 0;
            switch (cond) {
            case 0x0: ok = z; break;
            case 0x1: ok = !z; break;
            case 0x2: ok = cf; break;
            case 0x3: ok = !cf; break;
            case 0x4: ok = n; break;
            case 0x5: ok = !n; break;
            case 0x6: ok = v; break;
            case 0x7: ok = !v; break;
            case 0x8: ok = cf && !z; break;
            case 0x9: ok = !cf || z; break;
            case 0xa: ok = n == v; break;
            case 0xb: ok = n != v; break;
            case 0xc: ok = !z && (n == v); break;
            case 0xd: ok = z || (n != v); break;
            case 0xe: ok = 1; break;
            case 0xf: ok = 0; break; /* NV on ARMv4 */
            }
            if (ok) m |= (uint16_t)(1u << f);
        }
        cond_tab[cond] = m;
    }
}

INLINE int cond_pass(uint32_t cpsr, uint32_t cond)
{
    return (cond_tab[cond] >> (cpsr >> 28)) & 1;
}

INLINE uint32_t ror32(uint32_t v, unsigned s)
{
    s &= 31;
    return s ? (v >> s) | (v << (32 - s)) : v;
}

/* ------------------------------------------------------------------ */
/* Modes and banking                                                    */

static int bank_index(uint32_t mode)
{
    switch (mode & 0x1f) {
    case ARM_MODE_FIQ: return 1;
    case ARM_MODE_IRQ: return 2;
    case ARM_MODE_SVC: return 3;
    case ARM_MODE_ABT: return 4;
    case ARM_MODE_UND: return 5;
    default: return 0;
    }
}

static void set_cpsr(arm_cpu *c, uint32_t v)
{
    uint32_t om = c->cpsr & 0x1f, nm = v & 0x1f;
    if (om != nm) {
        int oi = bank_index(om), ni = bank_index(nm);
        c->bank_r13[oi] = c->r[13];
        c->bank_r14[oi] = c->r[14];
        if (oi) c->bank_spsr[oi] = c->spsr;
        if (om == ARM_MODE_FIQ && nm != ARM_MODE_FIQ) {
            memcpy(c->fiq_r8_12, &c->r[8], sizeof c->fiq_r8_12);
            memcpy(&c->r[8], c->usr_r8_12, sizeof c->usr_r8_12);
        } else if (om != ARM_MODE_FIQ && nm == ARM_MODE_FIQ) {
            memcpy(c->usr_r8_12, &c->r[8], sizeof c->usr_r8_12);
            memcpy(&c->r[8], c->fiq_r8_12, sizeof c->fiq_r8_12);
        }
        c->r[13] = c->bank_r13[ni];
        c->r[14] = c->bank_r14[ni];
        c->spsr = ni ? c->bank_spsr[ni] : 0;
    }
    c->cpsr = v;
}

uint32_t arm_get_reg_mode(arm_cpu *c, int reg, int mode)
{
    uint32_t cur = c->cpsr & 0x1f;
    if (reg < 8 || reg == 15) return c->r[reg];
    if (reg < 13) {
        int want_fiq = (mode == ARM_MODE_FIQ), is_fiq = (cur == ARM_MODE_FIQ);
        if (want_fiq == is_fiq) return c->r[reg];
        return want_fiq ? c->fiq_r8_12[reg - 8] : c->usr_r8_12[reg - 8];
    }
    if (bank_index(mode) == bank_index(cur)) return c->r[reg];
    return reg == 13 ? c->bank_r13[bank_index(mode)] : c->bank_r14[bank_index(mode)];
}

static uint32_t get_user_reg(arm_cpu *c, int n)
{
    return arm_get_reg_mode(c, n, ARM_MODE_USR);
}

static void set_user_reg(arm_cpu *c, int n, uint32_t v)
{
    uint32_t cur = c->cpsr & 0x1f;
    if (n < 8 || n == 15) { c->r[n] = v; return; }
    if (n < 13) {
        if (cur == ARM_MODE_FIQ) c->usr_r8_12[n - 8] = v; else c->r[n] = v;
        return;
    }
    if (bank_index(cur) == 0) { c->r[n] = v; return; }
    if (n == 13) c->bank_r13[0] = v; else c->bank_r14[0] = v;
}

static void exception(arm_cpu *c, uint32_t mode, uint32_t vec, uint32_t lr, int mask_fiq)
{
    uint32_t old = c->cpsr;
    set_cpsr(c, (old & ~0x3fu) | ARM_PSR_I | (mask_fiq ? ARM_PSR_F : 0) | mode);
    c->cpsr &= ~ARM_PSR_T;
    c->spsr = old;
    c->r[14] = lr;
    c->pc = ((c->cp15_ctrl & 0x2000) ? 0xffff0000u : 0) + vec;
}

/* ------------------------------------------------------------------ */
/* Memory / MMU                                                         */

static arm_region *find_region(arm_cpu *c, uint32_t pa)
{
    for (int i = 0; i < c->nregions; i++) {
        arm_region *r = &c->regions[i];
        if (pa - r->base < r->size) return r;
    }
    return NULL;
}

static uint32_t phys_read32(arm_cpu *c, uint32_t pa)
{
    arm_region *r = find_region(c, pa);
    if (r) { uint32_t v; memcpy(&v, r->mem + ((pa - r->base) & ~3u), 4); return v; }
    return c->bus_read(c->bus_ctx, pa & ~3u, 4);
}

void arm_tlb_flush(arm_cpu *c)
{
    if (c->tlb_overflow) {
        memset(c->tlb_r, 0, ARM_TLB_PAGES * sizeof(uint8_t *));
        memset(c->tlb_w, 0, ARM_TLB_PAGES * sizeof(uint8_t *));
    } else {
        for (int i = 0; i < c->tlb_ntrack; i++) {
            c->tlb_r[c->tlb_track[i]] = NULL;
            c->tlb_w[c->tlb_track[i]] = NULL;
        }
    }
    c->tlb_ntrack = 0;
    c->tlb_overflow = 0;
}

/* Fault status codes (FSR[3:0]) */
#define FS_SECT_TRANS 0x5
#define FS_PAGE_TRANS 0x7
#define FS_SECT_DOMAIN 0x9
#define FS_PAGE_DOMAIN 0xb

/* Translate. Returns 0 ok, else FSR value. *whole4k set if the
 * translation is valid for the entire enclosing 4 KiB page. */
static int translate(arm_cpu *c, uint32_t va, uint32_t *pa, int *whole4k)
{
    uint32_t mva = va;
    if (mva < 0x02000000u) mva |= c->cp15_pid;
    *whole4k = 1;
    if (!(c->cp15_ctrl & 1)) { *pa = mva; return 0; }

    uint32_t d1 = phys_read32(c, (c->cp15_ttb & 0xffffc000u) | ((mva >> 18) & 0x3ffcu));
    uint32_t dom = (d1 >> 5) & 15;
    uint32_t dacc = (c->cp15_dacr >> (dom * 2)) & 3;
    uint32_t l2a;
    switch (d1 & 3) {
    case 0:
        return FS_SECT_TRANS;
    case 2:
        if (dacc == 0 || dacc == 2) return FS_SECT_DOMAIN | (dom << 4);
        *pa = (d1 & 0xfff00000u) | (mva & 0x000fffffu);
        return 0;
    case 1:
        l2a = (d1 & 0xfffffc00u) | ((mva >> 10) & 0x3fcu);
        break;
    default:
        l2a = (d1 & 0xfffff000u) | ((mva >> 8) & 0xffcu);
        break;
    }
    uint32_t d2 = phys_read32(c, l2a);
    if (dacc == 0 || dacc == 2) {
        if ((d2 & 3) == 0) return FS_PAGE_TRANS | (dom << 4);
        return FS_PAGE_DOMAIN | (dom << 4);
    }
    switch (d2 & 3) {
    case 0: return FS_PAGE_TRANS | (dom << 4);
    case 1: *pa = (d2 & 0xffff0000u) | (mva & 0xffffu); return 0;
    case 2: *pa = (d2 & 0xfffff000u) | (mva & 0xfffu); return 0;
    default:
        *pa = (d2 & 0xfffffc00u) | (mva & 0x3ffu);
        *whole4k = 0;
        return 0;
    }
}

/* abort signalling from memory accesses */
static int g_abort_flag; /* per-call scratch, reset by executor */

static void raise_data_abort(arm_cpu *c, uint32_t va, int fs)
{
    c->cp15_fsr = c->cp15_dfsr = (uint32_t)fs;
    c->cp15_far = va;
    c->last_abort_va = va;
    c->abort_count++;
    g_abort_flag = 1;
}

/* Resolve va for access; returns host pointer (page base) or NULL for bus. */
static uint8_t *tlb_fill(arm_cpu *c, uint32_t va, int write, uint32_t *pa_out, int *fault)
{
    uint32_t pa;
    int whole;
    int fs = translate(c, va, &pa, &whole);
    *fault = 0;
    if (fs) { *fault = fs; return NULL; }
    *pa_out = pa;
    arm_region *r = find_region(c, pa);
    if (!r) return NULL;
    if (write && !r->writable) return NULL;
    uint32_t page_pa = pa & ~0xfffu;
    if (whole && page_pa - r->base + 0x1000u <= r->size) {
        uint8_t *host = r->mem + (page_pa - r->base);
        uint32_t idx = va >> 12;
        if (c->tlb_ntrack < ARM_TLB_TRACK) c->tlb_track[c->tlb_ntrack++] = idx;
        else c->tlb_overflow = 1;
        c->tlb_r[idx] = host;
        if (r->writable) c->tlb_w[idx] = host;
        return host;
    }
    /* partial mapping (tiny pages): direct access without caching */
    return NULL;
}

static uint32_t read_slow(arm_cpu *c, uint32_t va, int size)
{
    uint32_t pa;
    int fault;
    uint8_t *host = tlb_fill(c, va, 0, &pa, &fault);
    if (fault) { raise_data_abort(c, va, fault); return 0; }
    if (host) {
        const uint8_t *p = host + (va & 0xfff);
        if (size == 4) { uint32_t v; memcpy(&v, p, 4); return v; }
        if (size == 2) { uint16_t v; memcpy(&v, p, 2); return v; }
        return *p;
    }
    arm_region *r = find_region(c, pa);
    if (r) {
        const uint8_t *p = r->mem + (pa - r->base);
        if (size == 4) { uint32_t v; memcpy(&v, p, 4); return v; }
        if (size == 2) { uint16_t v; memcpy(&v, p, 2); return v; }
        return *p;
    }
    return c->bus_read(c->bus_ctx, pa, size);
}

static void write_slow(arm_cpu *c, uint32_t va, uint32_t v, int size)
{
    uint32_t pa;
    int fault;
    uint8_t *host = tlb_fill(c, va, 1, &pa, &fault);
    if (fault) { raise_data_abort(c, va, fault | 0x800); return; }
    if (host) {
        uint8_t *p = host + (va & 0xfff);
        if (size == 4) memcpy(p, &v, 4);
        else if (size == 2) { uint16_t h = (uint16_t)v; memcpy(p, &h, 2); }
        else *p = (uint8_t)v;
        return;
    }
    arm_region *r = find_region(c, pa);
    if (r && r->writable) {
        uint8_t *p = r->mem + (pa - r->base);
        if (size == 4) memcpy(p, &v, 4);
        else if (size == 2) { uint16_t h = (uint16_t)v; memcpy(p, &h, 2); }
        else *p = (uint8_t)v;
        return;
    }
    c->bus_write(c->bus_ctx, pa, v, size);
}

INLINE uint32_t rd32(arm_cpu *c, uint32_t va)
{
    va &= ~3u;
    uint8_t *p = c->tlb_r[va >> 12];
    if (LIKELY(p != NULL)) { uint32_t v; memcpy(&v, p + (va & 0xfff), 4); return v; }
    return read_slow(c, va, 4);
}
INLINE uint32_t rd16(arm_cpu *c, uint32_t va)
{
    va &= ~1u;
    uint8_t *p = c->tlb_r[va >> 12];
    if (LIKELY(p != NULL)) { uint16_t v; memcpy(&v, p + (va & 0xfff), 2); return v; }
    return read_slow(c, va, 2);
}
INLINE uint32_t rd8(arm_cpu *c, uint32_t va)
{
    uint8_t *p = c->tlb_r[va >> 12];
    if (LIKELY(p != NULL)) return p[va & 0xfff];
    return read_slow(c, va, 1);
}
/* stores track whether memory content actually changed (idle detection) */
INLINE void wr32(arm_cpu *c, uint32_t va, uint32_t v)
{
    va &= ~3u;
    uint8_t *p = c->tlb_w[va >> 12];
    if (LIKELY(p != NULL)) {
        uint32_t o;
        p += va & 0xfff;
        memcpy(&o, p, 4);
        if (o != v) { memcpy(p, &v, 4); c->mem_changes++; }
        return;
    }
    c->mem_changes++;
    write_slow(c, va, v, 4);
}
INLINE void wr16(arm_cpu *c, uint32_t va, uint32_t v)
{
    va &= ~1u;
    uint8_t *p = c->tlb_w[va >> 12];
    if (LIKELY(p != NULL)) {
        uint16_t h = (uint16_t)v, o;
        p += va & 0xfff;
        memcpy(&o, p, 2);
        if (o != h) { memcpy(p, &h, 2); c->mem_changes++; }
        return;
    }
    c->mem_changes++;
    write_slow(c, va, v, 2);
}
INLINE void wr8(arm_cpu *c, uint32_t va, uint32_t v)
{
    uint8_t *p = c->tlb_w[va >> 12];
    if (LIKELY(p != NULL)) {
        p += va & 0xfff;
        if (*p != (uint8_t)v) { *p = (uint8_t)v; c->mem_changes++; }
        return;
    }
    c->mem_changes++;
    write_slow(c, va, v, 1);
}

/* called on taken backward branches */
static void idle_check(arm_cpu *c, uint32_t target)
{
    if (target == c->idle_pc && c->mem_changes == c->idle_memchg && c->cpsr == c->idle_cpsr
        && c->cycles - c->idle_at < 4096 && !memcmp(c->idle_regs, c->r, sizeof c->idle_regs)) {
        if (++c->idle_hits >= 2) {
            c->halted = 1;
            c->idle_halt = 1;
            c->idle_skips++;
            c->idle_hits = 0;
        }
    } else {
        c->idle_pc = target;
        c->idle_cpsr = c->cpsr;
        c->idle_memchg = c->mem_changes;
        memcpy(c->idle_regs, c->r, sizeof c->idle_regs);
        c->idle_hits = 0;
    }
    c->idle_at = c->cycles;
}

/* LDR with ARMv4 unaligned rotation */
INLINE uint32_t ldr_word(arm_cpu *c, uint32_t addr)
{
    uint32_t v = rd32(c, addr);
    return ror32(v, (addr & 3) * 8);
}

int arm_peek32(arm_cpu *c, uint32_t va, uint32_t *out)
{
    uint32_t pa;
    int whole;
    if (translate(c, va, &pa, &whole)) return 0;
    arm_region *r = find_region(c, pa);
    if (!r) return 0;
    memcpy(out, r->mem + ((pa - r->base) & ~3u), 4);
    return 1;
}

int arm_peek8(arm_cpu *c, uint32_t va, uint8_t *out)
{
    uint32_t pa;
    int whole;
    if (translate(c, va, &pa, &whole)) return 0;
    arm_region *r = find_region(c, pa);
    if (!r) return 0;
    *out = r->mem[pa - r->base];
    return 1;
}

/* ------------------------------------------------------------------ */
/* Instruction fetch with one-entry code page cache                     */

static uint32_t fetch_slow(arm_cpu *c, uint32_t va, int size, int *fault)
{
    uint32_t pa;
    int fs;
    uint8_t *host = tlb_fill(c, va, 0, &pa, &fs);
    *fault = fs;
    if (fs) return 0;
    if (host) {
        if (size == 4) { uint32_t v; memcpy(&v, host + (va & 0xfff), 4); return v; }
        uint16_t h; memcpy(&h, host + (va & 0xfff), 2); return h;
    }
    arm_region *r = find_region(c, pa);
    if (r) {
        if (size == 4) { uint32_t v; memcpy(&v, r->mem + (pa - r->base), 4); return v; }
        uint16_t h; memcpy(&h, r->mem + (pa - r->base), 2); return h;
    }
    return c->bus_read(c->bus_ctx, pa, size);
}

/* ------------------------------------------------------------------ */
/* CP15                                                                 */

static void cp15_write(arm_cpu *c, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t v)
{
    switch (crn) {
    case 1: {
        uint32_t old = c->cp15_ctrl;
        c->cp15_ctrl = v;
        if ((old ^ v) & 0x2301) arm_tlb_flush(c); /* M, S, R, V changes */
        break;
    }
    case 2: c->cp15_ttb = v; arm_tlb_flush(c); break;
    case 3: c->cp15_dacr = v; arm_tlb_flush(c); break;
    case 5: if (op2 == 1) c->cp15_ifsr = v; else c->cp15_fsr = c->cp15_dfsr = v; break;
    case 6: c->cp15_far = v; break;
    case 7:
        if (crm == 0 && op2 == 4) c->halted = 1; /* wait for interrupt */
        break; /* cache maintenance: nothing to do */
    case 8: arm_tlb_flush(c); break;
    case 13: c->cp15_pid = v & 0xfe000000u; arm_tlb_flush(c); break;
    default: break; /* c9, c10 lockdown, c15 test/clock: ignore */
    }
}

static uint32_t cp15_read(arm_cpu *c, uint32_t crn, uint32_t crm, uint32_t op2)
{
    (void)crm;
    switch (crn) {
    case 0: return op2 == 1 ? 0x0d172172u : 0x41129200u; /* cache type / ARM920T id */
    case 1: return c->cp15_ctrl;
    case 2: return c->cp15_ttb;
    case 3: return c->cp15_dacr;
    case 5: return op2 == 1 ? c->cp15_ifsr : c->cp15_fsr;
    case 6: return c->cp15_far;
    case 13: return c->cp15_pid;
    default: return 0;
    }
}

/* ------------------------------------------------------------------ */
/* Flag helpers                                                         */

#define NZ_MASK (ARM_PSR_N | ARM_PSR_Z)
#define NZCV_MASK (ARM_PSR_N | ARM_PSR_Z | ARM_PSR_C | ARM_PSR_V)

INLINE uint32_t nz_flags(uint32_t res)
{
    return (res & 0x80000000u) | (res == 0 ? ARM_PSR_Z : 0);
}

INLINE void set_nzc(arm_cpu *c, uint32_t res, uint32_t carry)
{
    c->cpsr = (c->cpsr & ~(NZ_MASK | ARM_PSR_C)) | nz_flags(res) | (carry ? ARM_PSR_C : 0);
}

INLINE void set_nz(arm_cpu *c, uint32_t res)
{
    c->cpsr = (c->cpsr & ~NZ_MASK) | nz_flags(res);
}

INLINE uint32_t add_flags(uint32_t a, uint32_t b, uint32_t cin, uint32_t *flags)
{
    uint64_t r64 = (uint64_t)a + b + cin;
    uint32_t res = (uint32_t)r64;
    uint32_t f = nz_flags(res);
    if (r64 >> 32) f |= ARM_PSR_C;
    if ((~(a ^ b) & (a ^ res)) & 0x80000000u) f |= ARM_PSR_V;
    *flags = f;
    return res;
}

/* a - b - !cin  ==  a + ~b + cin */
INLINE uint32_t sub_flags(uint32_t a, uint32_t b, uint32_t cin, uint32_t *flags)
{
    return add_flags(a, ~b, cin, flags);
}

/* ------------------------------------------------------------------ */
/* ARM shifter                                                          */

INLINE uint32_t shift_imm(arm_cpu *c, uint32_t op, uint32_t *carry)
{
    uint32_t rm = c->r[op & 15];
    uint32_t amt = (op >> 7) & 31;
    switch ((op >> 5) & 3) {
    case 0:
        if (amt == 0) { *carry = (c->cpsr >> 29) & 1; return rm; }
        *carry = (rm >> (32 - amt)) & 1;
        return rm << amt;
    case 1:
        if (amt == 0) { *carry = rm >> 31; return 0; }
        *carry = (rm >> (amt - 1)) & 1;
        return rm >> amt;
    case 2:
        if (amt == 0) { *carry = rm >> 31; return (uint32_t)((int32_t)rm >> 31); }
        *carry = (rm >> (amt - 1)) & 1;
        return (uint32_t)((int32_t)rm >> amt);
    default:
        if (amt == 0) { *carry = rm & 1; return (((c->cpsr >> 29) & 1) << 31) | (rm >> 1); }
        *carry = (rm >> (amt - 1)) & 1;
        return ror32(rm, amt);
    }
}

/* register-specified shift; caller has already adjusted r15 to +12 */
INLINE uint32_t shift_reg(arm_cpu *c, uint32_t op, uint32_t *carry)
{
    uint32_t rm = c->r[op & 15];
    uint32_t amt = c->r[(op >> 8) & 15] & 0xff;
    uint32_t cin = (c->cpsr >> 29) & 1;
    if (amt == 0) { *carry = cin; return rm; }
    switch ((op >> 5) & 3) {
    case 0:
        if (amt < 32) { *carry = (rm >> (32 - amt)) & 1; return rm << amt; }
        *carry = (amt == 32) ? (rm & 1) : 0;
        return 0;
    case 1:
        if (amt < 32) { *carry = (rm >> (amt - 1)) & 1; return rm >> amt; }
        *carry = (amt == 32) ? (rm >> 31) : 0;
        return 0;
    case 2:
        if (amt < 32) { *carry = (rm >> (amt - 1)) & 1; return (uint32_t)((int32_t)rm >> amt); }
        *carry = rm >> 31;
        return (uint32_t)((int32_t)rm >> 31);
    default:
        amt &= 31;
        if (amt == 0) { *carry = rm >> 31; return rm; }
        *carry = (rm >> (amt - 1)) & 1;
        return ror32(rm, amt);
    }
}

/* ------------------------------------------------------------------ */
/* Exception helpers                                                    */

static void undefined_insn(arm_cpu *c, uint32_t addr, uint32_t op, int thumb)
{
    c->undef_count++;
    if (c->undef_count <= 8)
        fprintf(stderr, "[arm] undefined %s instruction %08x at %08x\n", thumb ? "thumb" : "arm", op, addr);
    exception(c, ARM_MODE_UND, 0x04, addr + (thumb ? 2 : 4), 0);
}

static void write_pc_from_load(arm_cpu *c, uint32_t v)
{
    /* ARMv4T: loads into PC do not interwork */
    c->pc = (c->cpsr & ARM_PSR_T) ? (v & ~1u) : (v & ~3u);
}

static void restore_spsr(arm_cpu *c)
{
    if (bank_index(c->cpsr) == 0) return; /* no SPSR in usr/sys */
    set_cpsr(c, c->spsr);
}

/* ------------------------------------------------------------------ */
/* ARM instruction groups                                               */

static void arm_dataproc(arm_cpu *c, uint32_t op, uint32_t addr)
{
    uint32_t op2, sc;
    if (op & (1u << 25)) {
        uint32_t rot = ((op >> 8) & 15) * 2;
        op2 = ror32(op & 0xff, rot);
        sc = rot ? (op2 >> 31) : ((c->cpsr >> 29) & 1);
    } else if (op & 0x10) {
        c->r[15] = addr + 12;
        op2 = shift_reg(c, op, &sc);
    } else {
        op2 = shift_imm(c, op, &sc);
    }
    uint32_t rn = c->r[(op >> 16) & 15];
    uint32_t rd = (op >> 12) & 15;
    int s = (op >> 20) & 1;
    uint32_t res = 0, flags;
    uint32_t cin = (c->cpsr >> 29) & 1;
    int write = 1, logical = 0;

    switch ((op >> 21) & 15) {
    case 0x0: res = rn & op2; logical = 1; break;
    case 0x1: res = rn ^ op2; logical = 1; break;
    case 0x2: res = sub_flags(rn, op2, 1, &flags); break;
    case 0x3: res = sub_flags(op2, rn, 1, &flags); break;
    case 0x4: res = add_flags(rn, op2, 0, &flags); break;
    case 0x5: res = add_flags(rn, op2, cin, &flags); break;
    case 0x6: res = sub_flags(rn, op2, cin, &flags); break;
    case 0x7: res = sub_flags(op2, rn, cin, &flags); break;
    case 0x8: res = rn & op2; logical = 1; write = 0; break;
    case 0x9: res = rn ^ op2; logical = 1; write = 0; break;
    case 0xa: res = sub_flags(rn, op2, 1, &flags); write = 0; break;
    case 0xb: res = add_flags(rn, op2, 0, &flags); write = 0; break;
    case 0xc: res = rn | op2; logical = 1; break;
    case 0xd: res = op2; logical = 1; break;
    case 0xe: res = rn & ~op2; logical = 1; break;
    default: res = ~op2; logical = 1; break;
    }

    if (write) {
        if (rd == 15) {
            if (s) {
                restore_spsr(c);
                c->pc = (c->cpsr & ARM_PSR_T) ? (res & ~1u) : (res & ~3u);
            } else {
                c->pc = res & ~3u;
            }
            return;
        }
        c->r[rd] = res;
    }
    if (s) {
        if (rd == 15 && !write) {
            /* TSTP etc. (legacy 26-bit) - treat as flag set from SPSR */
            restore_spsr(c);
            return;
        }
        if (logical) set_nzc(c, res, sc);
        else c->cpsr = (c->cpsr & ~NZCV_MASK) | flags;
    }
}

static void arm_mrs_msr(arm_cpu *c, uint32_t op)
{
    int r = (op >> 22) & 1;
    if (!(op & (1u << 21))) { /* MRS */
        c->r[(op >> 12) & 15] = r ? c->spsr : c->cpsr;
        return;
    }
    uint32_t val;
    if (op & (1u << 25)) val = ror32(op & 0xff, ((op >> 8) & 15) * 2);
    else val = c->r[op & 15];
    uint32_t mask = 0;
    if (op & (1u << 16)) mask |= 0x000000ffu;
    if (op & (1u << 17)) mask |= 0x0000ff00u;
    if (op & (1u << 18)) mask |= 0x00ff0000u;
    if (op & (1u << 19)) mask |= 0xff000000u;
    if (r) {
        if (bank_index(c->cpsr)) c->spsr = (c->spsr & ~mask) | (val & mask);
        return;
    }
    if ((c->cpsr & 0x1f) == ARM_MODE_USR) mask &= 0xff000000u;
    uint32_t nv = (c->cpsr & ~mask) | (val & mask);
    nv = (nv & ~ARM_PSR_T) | (c->cpsr & ARM_PSR_T); /* MSR may not change T */
    set_cpsr(c, nv);
}

static void arm_multiply(arm_cpu *c, uint32_t op)
{
    uint32_t rd = (op >> 16) & 15, rn = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
    uint32_t res = c->r[rm] * c->r[rs];
    if (op & (1u << 21)) res += c->r[rn];
    c->r[rd] = res;
    if (op & (1u << 20)) set_nz(c, res);
}

static void arm_multiply_long(arm_cpu *c, uint32_t op)
{
    uint32_t hi = (op >> 16) & 15, lo = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
    uint64_t res;
    if (op & (1u << 22))
        res = (uint64_t)((int64_t)(int32_t)c->r[rm] * (int64_t)(int32_t)c->r[rs]);
    else
        res = (uint64_t)c->r[rm] * (uint64_t)c->r[rs];
    if (op & (1u << 21)) res += ((uint64_t)c->r[hi] << 32) | c->r[lo];
    c->r[lo] = (uint32_t)res;
    c->r[hi] = (uint32_t)(res >> 32);
    if (op & (1u << 20)) {
        uint32_t f = (uint32_t)(res >> 32) & 0x80000000u;
        if (res == 0) f |= ARM_PSR_Z;
        c->cpsr = (c->cpsr & ~NZ_MASK) | f;
    }
}

static void arm_swap(arm_cpu *c, uint32_t op)
{
    uint32_t addr = c->r[(op >> 16) & 15];
    uint32_t rd = (op >> 12) & 15, rm = op & 15;
    uint32_t src = c->r[rm];
    if (op & (1u << 22)) {
        uint32_t t = rd8(c, addr);
        if (g_abort_flag) return;
        wr8(c, addr, src);
        if (g_abort_flag) return;
        c->r[rd] = t;
    } else {
        uint32_t t = ldr_word(c, addr);
        if (g_abort_flag) return;
        wr32(c, addr, src);
        if (g_abort_flag) return;
        c->r[rd] = t;
    }
}

static void arm_halfword(arm_cpu *c, uint32_t op, uint32_t addr_insn)
{
    int p = (op >> 24) & 1, u = (op >> 23) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
    uint32_t rn = (op >> 16) & 15, rd = (op >> 12) & 15;
    uint32_t sh = (op >> 5) & 3;
    uint32_t off = (op & (1u << 22)) ? (((op >> 4) & 0xf0) | (op & 0xf)) : c->r[op & 15];
    uint32_t base = c->r[rn];
    uint32_t addr = p ? (u ? base + off : base - off) : base;
    uint32_t nb = u ? base + off : base - off;

    if (l) {
        uint32_t v;
        switch (sh) {
        case 1: v = rd16(c, addr); break;
        case 2: v = (uint32_t)(int32_t)(int8_t)rd8(c, addr); break;
        default: v = (uint32_t)(int32_t)(int16_t)rd16(c, addr); break;
        }
        if (g_abort_flag) return;
        if (!p || w) c->r[rn] = nb;
        if (rd == 15) write_pc_from_load(c, v); else c->r[rd] = v;
    } else {
        if (sh != 1) { undefined_insn(c, addr_insn, op, 0); return; } /* LDRD/STRD are v5E */
        uint32_t v = (rd == 15) ? addr_insn + 12 : c->r[rd];
        wr16(c, addr, v);
        if (g_abort_flag) return;
        if (!p || w) c->r[rn] = nb;
    }
}

static void arm_single(arm_cpu *c, uint32_t op, uint32_t addr_insn)
{
    int p = (op >> 24) & 1, u = (op >> 23) & 1, b = (op >> 22) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
    uint32_t rn = (op >> 16) & 15, rd = (op >> 12) & 15;
    uint32_t off;
    if (op & (1u << 25)) {
        uint32_t dummy;
        off = shift_imm(c, op, &dummy);
    } else {
        off = op & 0xfff;
    }
    uint32_t base = c->r[rn];
    uint32_t nb = u ? base + off : base - off;
    uint32_t addr = p ? nb : base;
    if (l) {
        uint32_t v = b ? rd8(c, addr) : ldr_word(c, addr);
        if (g_abort_flag) return;
        if (!p || w) c->r[rn] = nb;
        if (rd == 15) write_pc_from_load(c, v); else c->r[rd] = v;
    } else {
        uint32_t v = (rd == 15) ? addr_insn + 12 : c->r[rd];
        if (b) wr8(c, addr, v); else wr32(c, addr, v);
        if (g_abort_flag) return;
        if (!p || w) c->r[rn] = nb;
    }
}

static void arm_block(arm_cpu *c, uint32_t op, uint32_t addr_insn)
{
    int p = (op >> 24) & 1, u = (op >> 23) & 1, s = (op >> 22) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
    uint32_t rn = (op >> 16) & 15;
    uint32_t list = op & 0xffff;
    uint32_t n = 0;
    for (uint32_t t = list; t; t &= t - 1) n++;
    uint32_t base = c->r[rn];
    uint32_t start, nb;
    if (list == 0) { /* ARMv4 quirk: transfers PC, base +/- 0x40 */
        list = 0x8000; n = 1;
        nb = u ? base + 0x40 : base - 0x40;
        start = u ? (p ? base + 4 : base) : (p ? base - 0x40 : base - 0x3c);
    } else if (u) {
        start = p ? base + 4 : base;
        nb = base + 4 * n;
    } else {
        start = p ? base - 4 * n : base - 4 * n + 4;
        nb = base - 4 * n;
    }
    uint32_t a = start;
    if (l) {
        uint32_t vals[16];
        int user_bank = s && !(list & 0x8000);
        for (int i = 0; i < 16; i++) {
            if (list & (1u << i)) {
                vals[i] = rd32(c, a);
                if (g_abort_flag) return;
                a += 4;
            }
        }
        if (w) c->r[rn] = nb;
        for (int i = 0; i < 15; i++) {
            if (list & (1u << i)) {
                if (user_bank) set_user_reg(c, i, vals[i]);
                else c->r[i] = vals[i];
            }
        }
        if (list & 0x8000) {
            if (s) {
                restore_spsr(c);
                c->pc = (c->cpsr & ARM_PSR_T) ? (vals[15] & ~1u) : (vals[15] & ~3u);
            } else {
                write_pc_from_load(c, vals[15]);
            }
        }
    } else {
        int first = 1;
        for (int i = 0; i < 16; i++) {
            if (list & (1u << i)) {
                uint32_t v;
                if (i == 15) v = addr_insn + 12;
                else if (s) v = get_user_reg(c, i);
                else v = c->r[i];
                wr32(c, a, v);
                if (g_abort_flag) return;
                a += 4;
                if (first && w) c->r[rn] = nb; /* base stored as original only if first */
                first = 0;
            }
        }
        if (w) c->r[rn] = nb;
    }
}

static void arm_coproc_reg(arm_cpu *c, uint32_t op, uint32_t addr)
{
    uint32_t cp = (op >> 8) & 15;
    if (cp != 15) { undefined_insn(c, addr, op, 0); return; }
    uint32_t crn = (op >> 16) & 15, rd = (op >> 12) & 15, op2 = (op >> 5) & 7, crm = op & 15;
    if (op & (1u << 20)) {
        uint32_t v = cp15_read(c, crn, crm, op2);
        if (rd == 15) c->cpsr = (c->cpsr & ~NZCV_MASK) | (v & NZCV_MASK);
        else c->r[rd] = v;
    } else {
        cp15_write(c, crn, crm, op2, c->r[rd]);
    }
}

static void exec_arm(arm_cpu *c, uint32_t op, uint32_t addr)
{
    switch ((op >> 25) & 7) {
    case 0:
        if ((op & 0x0ffffff0u) == 0x012fff10u) { /* BX */
            uint32_t t = c->r[op & 15];
            if (t & 1) { c->cpsr |= ARM_PSR_T; c->pc = t & ~1u; }
            else { c->cpsr &= ~ARM_PSR_T; c->pc = t & ~3u; }
            return;
        }
        if ((op & 0x90) == 0x90) {
            if ((op & 0x60) == 0) {
                if ((op & 0x0fc00000u) == 0x00000000u) { arm_multiply(c, op); return; }
                if ((op & 0x0f800000u) == 0x00800000u) { arm_multiply_long(c, op); return; }
                if ((op & 0x0fb00f00u) == 0x01000000u) { arm_swap(c, op); return; }
                undefined_insn(c, addr, op, 0);
                return;
            }
            arm_halfword(c, op, addr);
            return;
        }
        if ((op & 0x01900000u) == 0x01000000u) { /* TST/TEQ/CMP/CMN with S=0 */
            if ((op & 0x0fbf0fffu) == 0x010f0000u || (op & 0x0fb0fff0u) == 0x0120f000u) {
                arm_mrs_msr(c, op);
                return;
            }
            undefined_insn(c, addr, op, 0);
            return;
        }
        arm_dataproc(c, op, addr);
        return;
    case 1:
        if ((op & 0x01900000u) == 0x01000000u) {
            if ((op & 0x0fb0f000u) == 0x0320f000u) { arm_mrs_msr(c, op); return; }
            undefined_insn(c, addr, op, 0);
            return;
        }
        arm_dataproc(c, op, addr);
        return;
    case 2:
        arm_single(c, op, addr);
        return;
    case 3:
        if (op & 0x10) { undefined_insn(c, addr, op, 0); return; }
        arm_single(c, op, addr);
        return;
    case 4:
        arm_block(c, op, addr);
        return;
    case 5: {
        int32_t off = ((int32_t)(op << 8)) >> 6;
        c->pc = addr + 8 + (uint32_t)off;
        if (op & (1u << 24)) c->r[14] = addr + 4;
        else if (off < 0 && c->idle_detect) idle_check(c, c->pc);
        return;
    }
    case 6:
        undefined_insn(c, addr, op, 0);
        return;
    default:
        if (op & (1u << 24)) { /* SWI */
            if (c->swi_hook && c->swi_hook(c->bus_ctx, op & 0xffffff)) return;
            exception(c, ARM_MODE_SVC, 0x08, addr + 4, 0);
            return;
        }
        if (op & 0x10) { arm_coproc_reg(c, op, addr); return; }
        undefined_insn(c, addr, op, 0);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Thumb                                                                */

static void exec_thumb(arm_cpu *c, uint32_t op, uint32_t addr)
{
    uint32_t *r = c->r;
    uint32_t flags;
    switch (op >> 11) {
    case 0x00: case 0x01: case 0x02: { /* shift by immediate */
        uint32_t rd = op & 7, rs = r[(op >> 3) & 7], amt = (op >> 6) & 31, res, carry;
        uint32_t type = (op >> 11) & 3;
        if (type == 0) {
            if (amt == 0) { res = rs; carry = (c->cpsr >> 29) & 1; }
            else { carry = (rs >> (32 - amt)) & 1; res = rs << amt; }
        } else if (type == 1) {
            if (amt == 0) { carry = rs >> 31; res = 0; }
            else { carry = (rs >> (amt - 1)) & 1; res = rs >> amt; }
        } else {
            if (amt == 0) { carry = rs >> 31; res = (uint32_t)((int32_t)rs >> 31); }
            else { carry = (rs >> (amt - 1)) & 1; res = (uint32_t)((int32_t)rs >> amt); }
        }
        r[rd] = res;
        set_nzc(c, res, carry);
        return;
    }
    case 0x03: { /* add/sub */
        uint32_t rd = op & 7, rs = r[(op >> 3) & 7];
        uint32_t v = (op & 0x400) ? ((op >> 6) & 7) : r[(op >> 6) & 7];
        uint32_t res = (op & 0x200) ? sub_flags(rs, v, 1, &flags) : add_flags(rs, v, 0, &flags);
        r[rd] = res;
        c->cpsr = (c->cpsr & ~NZCV_MASK) | flags;
        return;
    }
    case 0x04: { uint32_t rd = (op >> 8) & 7, v = op & 0xff; r[rd] = v; set_nz(c, v); return; }
    case 0x05: { sub_flags(r[(op >> 8) & 7], op & 0xff, 1, &flags); c->cpsr = (c->cpsr & ~NZCV_MASK) | flags; return; }
    case 0x06: { uint32_t rd = (op >> 8) & 7; r[rd] = add_flags(r[rd], op & 0xff, 0, &flags); c->cpsr = (c->cpsr & ~NZCV_MASK) | flags; return; }
    case 0x07: { uint32_t rd = (op >> 8) & 7; r[rd] = sub_flags(r[rd], op & 0xff, 1, &flags); c->cpsr = (c->cpsr & ~NZCV_MASK) | flags; return; }
    case 0x08:
        if (!(op & 0x400)) { /* ALU */
            uint32_t rd = op & 7, rs = r[(op >> 3) & 7], d = r[rd], res, carry;
            uint32_t cin = (c->cpsr >> 29) & 1;
            switch ((op >> 6) & 15) {
            case 0x0: res = d & rs; r[rd] = res; set_nz(c, res); return;
            case 0x1: res = d ^ rs; r[rd] = res; set_nz(c, res); return;
            case 0x2: { /* LSL */
                uint32_t a = rs & 0xff;
                if (a == 0) { res = d; carry = cin; }
                else if (a < 32) { carry = (d >> (32 - a)) & 1; res = d << a; }
                else if (a == 32) { carry = d & 1; res = 0; }
                else { carry = 0; res = 0; }
                r[rd] = res; set_nzc(c, res, carry); return;
            }
            case 0x3: { /* LSR */
                uint32_t a = rs & 0xff;
                if (a == 0) { res = d; carry = cin; }
                else if (a < 32) { carry = (d >> (a - 1)) & 1; res = d >> a; }
                else if (a == 32) { carry = d >> 31; res = 0; }
                else { carry = 0; res = 0; }
                r[rd] = res; set_nzc(c, res, carry); return;
            }
            case 0x4: { /* ASR */
                uint32_t a = rs & 0xff;
                if (a == 0) { res = d; carry = cin; }
                else if (a < 32) { carry = (d >> (a - 1)) & 1; res = (uint32_t)((int32_t)d >> a); }
                else { carry = d >> 31; res = (uint32_t)((int32_t)d >> 31); }
                r[rd] = res; set_nzc(c, res, carry); return;
            }
            case 0x5: res = add_flags(d, rs, cin, &flags); r[rd] = res; c->cpsr = (c->cpsr & ~NZCV_MASK) | flags; return;
            case 0x6: res = sub_flags(d, rs, cin, &flags); r[rd] = res; c->cpsr = (c->cpsr & ~NZCV_MASK) | flags; return;
            case 0x7: { /* ROR */
                uint32_t a = rs & 0xff;
                if (a == 0) { res = d; carry = cin; }
                else if ((a & 31) == 0) { res = d; carry = d >> 31; }
                else { res = ror32(d, a & 31); carry = (d >> ((a & 31) - 1)) & 1; }
                r[rd] = res; set_nzc(c, res, carry); return;
            }
            case 0x8: set_nz(c, d & rs); return;
            case 0x9: res = sub_flags(0, rs, 1, &flags); r[rd] = res; c->cpsr = (c->cpsr & ~NZCV_MASK) | flags; return;
            case 0xa: sub_flags(d, rs, 1, &flags); c->cpsr = (c->cpsr & ~NZCV_MASK) | flags; return;
            case 0xb: add_flags(d, rs, 0, &flags); c->cpsr = (c->cpsr & ~NZCV_MASK) | flags; return;
            case 0xc: res = d | rs; r[rd] = res; set_nz(c, res); return;
            case 0xd: res = d * rs; r[rd] = res; set_nz(c, res); return;
            case 0xe: res = d & ~rs; r[rd] = res; set_nz(c, res); return;
            default: res = ~rs; r[rd] = res; set_nz(c, res); return;
            }
        } else { /* hi register ops / BX */
            uint32_t rd = (op & 7) | ((op >> 4) & 8);
            uint32_t rs = (op >> 3) & 15;
            uint32_t v = r[rs];
            switch ((op >> 8) & 3) {
            case 0:
                if (rd == 15) c->pc = (r[15] + v) & ~1u;
                else r[rd] += v;
                return;
            case 1:
                sub_flags(r[rd], v, 1, &flags);
                c->cpsr = (c->cpsr & ~NZCV_MASK) | flags;
                return;
            case 2:
                if (rd == 15) c->pc = v & ~1u;
                else r[rd] = v;
                return;
            default: /* BX */
                if (v & 1) c->pc = v & ~1u;
                else { c->cpsr &= ~ARM_PSR_T; c->pc = v & ~3u; }
                return;
            }
        }
    case 0x09: { /* LDR pc-relative */
        uint32_t a = (r[15] & ~3u) + ((op & 0xff) << 2);
        uint32_t v = rd32(c, a);
        if (!g_abort_flag) r[(op >> 8) & 7] = v;
        return;
    }
    case 0x0a: case 0x0b: { /* load/store register offset */
        uint32_t rd = op & 7, a = r[(op >> 3) & 7] + r[(op >> 6) & 7];
        uint32_t v;
        switch ((op >> 9) & 7) {
        case 0: wr32(c, a, r[rd]); return;
        case 1: wr16(c, a, r[rd]); return;
        case 2: wr8(c, a, r[rd]); return;
        case 3: v = (uint32_t)(int32_t)(int8_t)rd8(c, a); break;
        case 4: v = ldr_word(c, a); break;
        case 5: v = rd16(c, a); break;
        case 6: v = rd8(c, a); break;
        default: v = (uint32_t)(int32_t)(int16_t)rd16(c, a); break;
        }
        if (!g_abort_flag) r[rd] = v;
        return;
    }
    case 0x0c: { uint32_t a = r[(op >> 3) & 7] + (((op >> 6) & 31) << 2); wr32(c, a, r[op & 7]); return; }
    case 0x0d: { uint32_t a = r[(op >> 3) & 7] + (((op >> 6) & 31) << 2); uint32_t v = ldr_word(c, a); if (!g_abort_flag) r[op & 7] = v; return; }
    case 0x0e: { uint32_t a = r[(op >> 3) & 7] + ((op >> 6) & 31); wr8(c, a, r[op & 7]); return; }
    case 0x0f: { uint32_t a = r[(op >> 3) & 7] + ((op >> 6) & 31); uint32_t v = rd8(c, a); if (!g_abort_flag) r[op & 7] = v; return; }
    case 0x10: { uint32_t a = r[(op >> 3) & 7] + (((op >> 6) & 31) << 1); wr16(c, a, r[op & 7]); return; }
    case 0x11: { uint32_t a = r[(op >> 3) & 7] + (((op >> 6) & 31) << 1); uint32_t v = rd16(c, a); if (!g_abort_flag) r[op & 7] = v; return; }
    case 0x12: { uint32_t a = r[13] + ((op & 0xff) << 2); wr32(c, a, r[(op >> 8) & 7]); return; }
    case 0x13: { uint32_t a = r[13] + ((op & 0xff) << 2); uint32_t v = ldr_word(c, a); if (!g_abort_flag) r[(op >> 8) & 7] = v; return; }
    case 0x14: r[(op >> 8) & 7] = (r[15] & ~3u) + ((op & 0xff) << 2); return;
    case 0x15: r[(op >> 8) & 7] = r[13] + ((op & 0xff) << 2); return;
    case 0x16: case 0x17:
        if ((op & 0x0f00) == 0x0000) { /* add/sub sp */
            uint32_t v = (op & 0x7f) << 2;
            if (op & 0x80) r[13] -= v; else r[13] += v;
            return;
        }
        if ((op & 0x0600) == 0x0400) { /* push/pop */
            uint32_t list = op & 0xff;
            int extra = (op >> 8) & 1;
            uint32_t n = 0;
            for (uint32_t t = list; t; t &= t - 1) n++;
            n += extra;
            if (op & 0x0800) { /* POP */
                uint32_t a = r[13];
                uint32_t vals[9];
                int k = 0;
                for (int i = 0; i < 8; i++) if (list & (1u << i)) { vals[k++] = rd32(c, a); a += 4; }
                uint32_t pcv = 0;
                if (extra) { pcv = rd32(c, a); a += 4; }
                if (g_abort_flag) return;
                k = 0;
                for (int i = 0; i < 8; i++) if (list & (1u << i)) r[i] = vals[k++];
                r[13] = a;
                if (extra) c->pc = pcv & ~1u;
            } else { /* PUSH */
                uint32_t a = r[13] - 4 * n;
                uint32_t sp = a;
                for (int i = 0; i < 8; i++) if (list & (1u << i)) { wr32(c, a, r[i]); a += 4; }
                if (extra) wr32(c, a, r[14]);
                if (g_abort_flag) return;
                r[13] = sp;
            }
            return;
        }
        undefined_insn(c, addr, op, 1);
        return;
    case 0x18: { /* STMIA */
        uint32_t rb = (op >> 8) & 7, list = op & 0xff, a = r[rb];
        uint32_t n = 0;
        for (uint32_t t = list; t; t &= t - 1) n++;
        if (!list) { r[rb] += 0x40; return; }
        uint32_t nb = a + 4 * n;
        int first = 1;
        for (int i = 0; i < 8; i++) {
            if (list & (1u << i)) {
                wr32(c, a, r[i]);
                a += 4;
                if (first) { first = 0; }
            }
        }
        if (g_abort_flag) return;
        r[rb] = nb;
        return;
    }
    case 0x19: { /* LDMIA */
        uint32_t rb = (op >> 8) & 7, list = op & 0xff, a = r[rb];
        uint32_t vals[8];
        if (!list) { r[rb] += 0x40; return; }
        for (int i = 0; i < 8; i++) if (list & (1u << i)) { vals[i] = rd32(c, a); a += 4; }
        if (g_abort_flag) return;
        r[rb] = a;
        for (int i = 0; i < 8; i++) if (list & (1u << i)) r[i] = vals[i];
        return;
    }
    case 0x1a: case 0x1b: { /* conditional branch / SWI */
        uint32_t cond = (op >> 8) & 15;
        if (cond == 15) {
            if (c->swi_hook && (op & 0xff) == 0xab && c->swi_hook(c->bus_ctx, 0x123456)) return;
            exception(c, ARM_MODE_SVC, 0x08, addr + 2, 0);
            return;
        }
        if (cond == 14) { undefined_insn(c, addr, op, 1); return; }
        if (cond_pass(c->cpsr, cond)) {
            int32_t off = (int32_t)(int8_t)(op & 0xff) * 2;
            c->pc = addr + 4 + (uint32_t)off;
            if (off < 0 && c->idle_detect) idle_check(c, c->pc);
        }
        return;
    }
    case 0x1c: { /* B */
        int32_t off = ((int32_t)(op << 21)) >> 20;
        c->pc = addr + 4 + (uint32_t)off;
        if (off < 0 && c->idle_detect) idle_check(c, c->pc);
        return;
    }
    case 0x1e: { /* BL prefix */
        int32_t off = ((int32_t)(op << 21)) >> 9;
        r[14] = addr + 4 + (uint32_t)off;
        return;
    }
    case 0x1f: { /* BL suffix */
        uint32_t target = r[14] + ((op & 0x7ff) << 1);
        r[14] = (addr + 2) | 1;
        c->pc = target & ~1u;
        return;
    }
    default:
        undefined_insn(c, addr, op, 1);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                           */

int arm_init(arm_cpu *c)
{
    static int tab_built;
    if (!tab_built) { build_cond_tab(); tab_built = 1; }
    memset(c, 0, sizeof *c);
    c->tlb_r = (uint8_t **)calloc(ARM_TLB_PAGES, sizeof(uint8_t *));
    c->tlb_w = (uint8_t **)calloc(ARM_TLB_PAGES, sizeof(uint8_t *));
    c->tlb_track = (uint32_t *)calloc(ARM_TLB_TRACK, sizeof(uint32_t));
    if (!c->tlb_r || !c->tlb_w || !c->tlb_track) { arm_free(c); return -1; }
    return 0;
}

void arm_free(arm_cpu *c)
{
    free(c->tlb_r);
    free(c->tlb_w);
    free(c->tlb_track);
    c->tlb_r = c->tlb_w = NULL;
    c->tlb_track = NULL;
}

int arm_add_region(arm_cpu *c, uint32_t base, uint32_t size, uint8_t *mem, int writable)
{
    if (c->nregions >= ARM_MAX_REGIONS) return -1;
    arm_region *r = &c->regions[c->nregions++];
    r->base = base;
    r->size = size;
    r->mem = mem;
    r->writable = writable;
    arm_tlb_flush(c);
    return 0;
}

void arm_reset(arm_cpu *c, uint32_t pc)
{
    memset(c->r, 0, sizeof c->r);
    memset(c->bank_r13, 0, sizeof c->bank_r13);
    memset(c->bank_r14, 0, sizeof c->bank_r14);
    memset(c->bank_spsr, 0, sizeof c->bank_spsr);
    c->cpsr = ARM_MODE_SVC | ARM_PSR_I | ARM_PSR_F;
    c->spsr = 0;
    c->cp15_ctrl = 0x78;
    c->cp15_ttb = c->cp15_dacr = c->cp15_fsr = c->cp15_far = c->cp15_pid = 0;
    c->halted = 0;
    c->pc = pc;
    arm_tlb_flush(c);
}

void arm_set_irq(arm_cpu *c, int level) { c->irq_line = level; }
void arm_set_fiq(arm_cpu *c, int level) { c->fiq_line = level; }

uint64_t arm_run(arm_cpu *c, uint64_t until)
{
    uint64_t start = c->cycles;

    while (c->cycles < until) {
        if (UNLIKELY(c->irq_line | c->fiq_line)) {
            if (c->fiq_line && !(c->cpsr & ARM_PSR_F)) {
                c->halted = 0;
                exception(c, ARM_MODE_FIQ, 0x1c, c->pc + 4, 1);
            } else if (c->irq_line && !(c->cpsr & ARM_PSR_I)) {
                c->halted = 0;
                exception(c, ARM_MODE_IRQ, 0x18, c->pc + 4, 0);
            } else if (c->halted) {
                c->halted = 0; /* WFI wakes on a pending interrupt even if masked */
            }
        }
        if (UNLIKELY(c->halted)) {
            c->cycles = until;
            break;
        }

        uint32_t addr = c->pc;
        uint8_t *code_host = c->tlb_r[addr >> 12];
        if (UNLIKELY(code_host == NULL)) {
            /* slow fetch (fills TLB if possible) */
            int fault;
            uint32_t pa;
            tlb_fill(c, addr, 0, &pa, &fault);
            if (fault) {
                c->cp15_ifsr = (uint32_t)fault;
                c->abort_count++;
                if (c->abort_count < 8)
                    fprintf(stderr, "[arm] prefetch abort at %08x\n", addr);
                exception(c, ARM_MODE_ABT, 0x0c, addr + 4, 0);
                c->cycles++;
                continue;
            }
            code_host = c->tlb_r[addr >> 12];
        }

        g_abort_flag = 0;
        if (c->cpsr & ARM_PSR_T) {
            uint32_t op;
            if (LIKELY(code_host != NULL)) { uint16_t h; memcpy(&h, code_host + (addr & 0xffe), 2); op = h; }
            else { int f; op = fetch_slow(c, addr, 2, &f); }
            c->r[15] = addr + 4;
            c->pc = addr + 2;
            exec_thumb(c, op, addr);
        } else {
            uint32_t op;
            if (LIKELY(code_host != NULL)) memcpy(&op, code_host + (addr & 0xffc), 4);
            else { int f; op = fetch_slow(c, addr, 4, &f); }
            c->pc = addr + 4;
            if (cond_pass(c->cpsr, op >> 28)) {
                c->r[15] = addr + 8;
                exec_arm(c, op, addr);
            }
        }
        if (UNLIKELY(g_abort_flag)) {
            g_abort_flag = 0;
            if (c->abort_count < 8)
                fprintf(stderr, "[arm] data abort at pc=%08x va=%08x fsr=%x\n", addr, c->cp15_far, c->cp15_fsr);
            exception(c, ARM_MODE_ABT, 0x10, addr + 8, 0);
        }
        c->cycles++;
    }
    return c->cycles - start;
}
