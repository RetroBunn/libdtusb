/*
 * arm.h - ARM920T (ARMv4T) CPU core for libdtusb
 *
 * Interpreter for the ARM and Thumb instruction sets with banked
 * processor modes, exceptions, and a CP15 MMU (section / coarse / fine
 * page tables) backed by a software TLB that caches host pointers.
 */
#ifndef DTUSB_ARM_H
#define DTUSB_ARM_H

#include <stdint.h>
#include <stddef.h>

/* Processor modes */
#define ARM_MODE_USR 0x10
#define ARM_MODE_FIQ 0x11
#define ARM_MODE_IRQ 0x12
#define ARM_MODE_SVC 0x13
#define ARM_MODE_ABT 0x17
#define ARM_MODE_UND 0x1b
#define ARM_MODE_SYS 0x1f

#define ARM_PSR_N 0x80000000u
#define ARM_PSR_Z 0x40000000u
#define ARM_PSR_C 0x20000000u
#define ARM_PSR_V 0x10000000u
#define ARM_PSR_I 0x80u
#define ARM_PSR_F 0x40u
#define ARM_PSR_T 0x20u

/* Physical bus callbacks for anything that is not plain memory. */
typedef uint32_t (*arm_bus_read_fn)(void *ctx, uint32_t pa, int size);
typedef void (*arm_bus_write_fn)(void *ctx, uint32_t pa, uint32_t val, int size);
/* Semihosting / debug hook for SWI 0x123456 (ARM) / 0xAB (Thumb). Return 1 if handled. */
typedef int (*arm_swi_fn)(void *ctx, uint32_t num);

/* A RAM-like physical region the TLB may map directly. */
typedef struct {
    uint32_t base, size;   /* physical base & size (size must be multiple of 4K) */
    uint8_t *mem;          /* host memory */
    int writable;          /* 0 = writes go to the bus write callback */
} arm_region;

#define ARM_MAX_REGIONS 8
#define ARM_TLB_PAGES (1u << 20) /* 4 KiB pages over 4 GiB */
#define ARM_TLB_TRACK 4096

typedef struct arm_cpu {
    uint32_t r[16];
    uint32_t cpsr;
    uint32_t spsr;            /* SPSR of the current mode */
    uint32_t pc;              /* address of next instruction to execute */

    /* banked registers, index by bank_index(mode) */
    uint32_t bank_r13[6], bank_r14[6], bank_spsr[6];
    uint32_t usr_r8_12[5], fiq_r8_12[5];

    /* CP15 */
    uint32_t cp15_ctrl, cp15_ttb, cp15_dacr, cp15_fsr, cp15_far, cp15_pid;
    uint32_t cp15_dfsr, cp15_ifsr;

    /* interrupts */
    volatile int irq_line, fiq_line;
    int halted;               /* in wait-for-interrupt */

    uint64_t cycles;          /* instructions executed */

    /* idle-loop detection: a backward branch reached twice with identical
     * registers and no memory content change in between means the CPU is
     * spinning; we halt until the next event instead of burning cycles. */
    int idle_detect;          /* enable flag */
    int idle_halt;            /* current halt was caused by idle detection */
    uint32_t idle_pc, idle_cpsr, idle_regs[15];
    uint64_t idle_memchg, mem_changes, idle_at;
    int idle_hits;
    uint64_t idle_skips;
    uint64_t stop_at;         /* run() returns when cycles >= stop_at */

    /* memory */
    arm_region regions[ARM_MAX_REGIONS];
    int nregions;
    uint8_t **tlb_r, **tlb_w; /* host page pointers, NULL = slow path */
    uint32_t *tlb_track;
    int tlb_ntrack, tlb_overflow;

    void *bus_ctx;
    arm_bus_read_fn bus_read;
    arm_bus_write_fn bus_write;
    arm_swi_fn swi_hook;

    /* diagnostics */
    int fault;                /* set on an unrecoverable emulation problem */
    char fault_msg[160];
    uint32_t last_abort_va;
    unsigned undef_count, abort_count;
} arm_cpu;

int  arm_init(arm_cpu *c);
void arm_free(arm_cpu *c);
int  arm_add_region(arm_cpu *c, uint32_t base, uint32_t size, uint8_t *mem, int writable);
void arm_reset(arm_cpu *c, uint32_t pc);
void arm_tlb_flush(arm_cpu *c);
void arm_set_irq(arm_cpu *c, int level);
void arm_set_fiq(arm_cpu *c, int level);
/* Run until c->cycles >= until (or halted with nothing pending). Returns cycles executed. */
uint64_t arm_run(arm_cpu *c, uint64_t until);

/* Debug accessors (virtual addresses, through the MMU, no side effects on faults) */
int arm_peek32(arm_cpu *c, uint32_t va, uint32_t *out);
int arm_peek8(arm_cpu *c, uint32_t va, uint8_t *out);
uint32_t arm_get_reg_mode(arm_cpu *c, int reg, int mode);

#endif
