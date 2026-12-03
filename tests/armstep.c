/*
 * armstep.c - single-step shim around the libdtusb ARM core, loaded by
 * tests/difftest.py to compare against Unicorn instruction by instruction.
 */
#include "../src/arm.h"
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif
#define RAM_SIZE 0x20000

typedef struct {
    arm_cpu cpu;
    uint8_t ram[RAM_SIZE];
} tcpu;

static uint32_t bus_rd(void *ctx, uint32_t pa, int size) { (void)ctx; (void)pa; (void)size; return 0; }
static void bus_wr(void *ctx, uint32_t pa, uint32_t v, int size) { (void)ctx; (void)pa; (void)v; (void)size; }

EXPORT void *t_new(void)
{
    tcpu *t = (tcpu *)calloc(1, sizeof *t);
    arm_init(&t->cpu);
    t->cpu.bus_read = bus_rd;
    t->cpu.bus_write = bus_wr;
    t->cpu.bus_ctx = t;
    arm_add_region(&t->cpu, 0, RAM_SIZE, t->ram, 1);
    return t;
}

EXPORT void t_free(void *p)
{
    tcpu *t = (tcpu *)p;
    arm_free(&t->cpu);
    free(t);
}

EXPORT void t_set(void *p, const uint32_t *regs, uint32_t cpsr)
{
    tcpu *t = (tcpu *)p;
    arm_reset(&t->cpu, regs[15]);
    /* switch to the requested mode with banking, then load registers */
    t->cpu.cpsr = (t->cpu.cpsr & ~0x1fu) | (cpsr & 0x1f);
    memcpy(t->cpu.r, regs, 15 * 4);
    t->cpu.cpsr = cpsr;
    t->cpu.spsr = 0;
    t->cpu.pc = regs[15];
}

EXPORT void t_get(void *p, uint32_t *regs, uint32_t *cpsr)
{
    tcpu *t = (tcpu *)p;
    memcpy(regs, t->cpu.r, 15 * 4);
    regs[15] = t->cpu.pc;
    *cpsr = t->cpu.cpsr;
}

EXPORT void t_mem(void *p, uint32_t addr, const uint8_t *data, uint32_t len, int write)
{
    tcpu *t = (tcpu *)p;
    if (addr + len > RAM_SIZE) return;
    if (write) memcpy(t->ram + addr, data, len);
    else memcpy((uint8_t *)data, t->ram + addr, len);
}

EXPORT int t_step(void *p)
{
    tcpu *t = (tcpu *)p;
    unsigned u = t->cpu.undef_count, a = t->cpu.abort_count;
    arm_run(&t->cpu, t->cpu.cycles + 1);
    return (t->cpu.undef_count != u ? 1 : 0) | (t->cpu.abort_count != a ? 2 : 0);
}
