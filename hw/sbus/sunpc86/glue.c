/*
 * 86Box's 386/486 interpreter as the SunPC card's 5x86
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <math.h>
#include <86box/86box.h>
#include "cpu.h"
#include "x86.h"
#include "x86_ops.h"
#include "x86seg_common.h"
#include "x86seg.h"
#include "x87_sf.h"
#include "x87.h"
#include <86box/io.h>
#include <86box/nmi.h>
#include <86box/mem.h>
#include <86box/pic.h>
#include <86box/timer.h>
#include <86box/pit.h>
#include <86box/fdd.h>
#include <86box/fdc.h>
#include <86box/machine.h>
#include <86box/gdbstub.h>
#include <86box/debugger.h>
#include <86box/automation.h>
#include <86box/device.h>
#include <86box/dma.h>
#include <86box/pci.h>
#include <86box/ppi.h>
#include <86box/smram.h>
#include <86box/cpu_events.h>
#include "386_common.h"
#include "x87_timings.h"
#include "vars.h.inc"
#include "sunpc_cpu.h"
uint32_t cpu_features;
cpu_state_t cpu_state; fpu_state_t fpu_state; __thread int is_cpu_thread;
uint32_t rammask; uint8_t cpu_lapic_extint_live[256]; uint8_t io_turbo_map[65536];

/* A 133 MHz Am5x86 */
static cpu_family_t sunpc_family = { .manufacturer = "AMD" };
static CPU sunpc_model = {
    .name = "133 (P75)", .cpu_type = CPU_ENH_Am486DX, .rspeed = 133333333,
    .multi = 4.0, .edx_reset = 0x4e0, .cpuid_model = 0x4e0,
};
cpu_family_t *cpu_f = &sunpc_family;
CPU *cpu_s = &sunpc_model;
const machine_t machines[1];

static const SunPCCPUOps *ops;
static void *opaque;

/* Memory: one mapping for the whole address space */

static uint8_t map_rb(uint32_t a, void *p) { return ops->mem_read(opaque, a, 1); }
static uint16_t map_rw(uint32_t a, void *p) { return ops->mem_read(opaque, a, 2); }
static uint32_t map_rl(uint32_t a, void *p) { return ops->mem_read(opaque, a, 4); }
static void map_wb(uint32_t a, uint8_t v, void *p) { ops->mem_write(opaque, a, v, 1); }
static void map_ww(uint32_t a, uint16_t v, void *p) { ops->mem_write(opaque, a, v, 2); }
static void map_wl(uint32_t a, uint32_t v, void *p) { ops->mem_write(opaque, a, v, 4); }

static mem_mapping_t everything = {
    .enable = 1,
    .read_b = map_rb, .read_w = map_rw, .read_l = map_rl,
    .write_b = map_wb, .write_w = map_ww, .write_l = map_wl,
};

page_t *mem_held_write_page(uint32_t page) { return NULL; }
void mmu_walk_forget(void) {}
void mem_a20_recalc(void) {}
void mem_a20_reset_line_arm(int open) {}
void mem_a20_reset_vector_bypass_once(void) {}
void resetreadlookup(void) {}
void flushmmucache(void) {}
void flushmmucache_pc(void) {}
void flushmmucache_nopc(void) {}
void flushmmucache_write(void) {}
void flushmmucache_ring3(void) {}

/* the core's fast paths, without their tables */
#define SAME(ret, name, params, args) \
    ret name params { return name##_2386 args; }
#define SAME_NH(ret, name, params, args) \
    SAME(ret, name, params, args) \
    ret name##_nh params { return name##_2386 args; }
SAME_NH(uint8_t, readmembl, (uint32_t a), (a))
SAME_NH(uint16_t, readmemwl, (uint32_t a), (a))
SAME_NH(uint32_t, readmemll, (uint32_t a), (a))
SAME_NH(void, writemembl, (uint32_t a, uint8_t v), (a, v))
SAME_NH(void, writememwl, (uint32_t a, uint16_t v), (a, v))
SAME_NH(void, writememll, (uint32_t a, uint32_t v), (a, v))
SAME(void, writememql, (uint32_t a, uint64_t v), (a, v))
SAME_NH(uint8_t, readmembl_no_mmut, (uint32_t a, uint32_t b), (a, b))
SAME_NH(void, writemembl_no_mmut, (uint32_t a, uint32_t b, uint8_t v),
        (a, b, v))
uint64_t mmutranslatereal_2386(uint32_t a, int rw);
uint64_t mmutranslate_noabrt_2386(uint32_t a, int rw);
SAME(uint64_t, mmutranslatereal, (uint32_t a, int rw), (a, rw))
SAME(uint64_t, mmutranslate_noabrt, (uint32_t a, int rw), (a, rw))

/* Ports */

uint8_t inb(uint16_t port) { return ops->io_read(opaque, port, 1); }
uint16_t inw(uint16_t port) { return ops->io_read(opaque, port, 2); }
uint32_t inl(uint16_t port) { return ops->io_read(opaque, port, 4); }
void outb(uint16_t port, uint8_t val) { ops->io_write(opaque, port, val, 1); }
void outw(uint16_t port, uint16_t val) { ops->io_write(opaque, port, val, 2); }
void outl(uint16_t port, uint32_t val) { ops->io_write(opaque, port, val, 4); }

/* Interrupts */

int picinterrupt(void) { return ops->intack(opaque); }
void picint_common(uint16_t num, int level, int set, uint8_t *irq_state)
{
    if (set) {
        ops->ferr(opaque);
    }
}
void fpu_int_set(int level) {}

/* The processor */

int cpu_has_feature(int feature) { return cpu_features & feature; }
int cpu_init_keeps_state(void) { return 0; }
int cpu_soft_reset_keeps_fpu(void) { return 0; }
int cpu_is_p5(void) { return 0; }
void cpu_set_edx(void) { EDX = cpu_s->edx_reset; }
void cpu_RDMSR(void) { x86gpf(NULL, 0); }
void cpu_WRMSR(void) { x86gpf(NULL, 0); }
void cpu_CPUID(void)
{
    if (EAX == 0) {
        EAX = 1;
        EBX = 0x68747541;                       /* AuthenticAMD */
        ECX = 0x444d4163;
        EDX = 0x69746e65;
    } else if (EAX == 1) {
        EAX = CPUID;
        EBX = ECX = 0;
        EDX = 1;
    } else {
        EAX = EBX = ECX = EDX = 0;
    }
}
/* the cache's test registers */
static uint32_t test_regs[8];
uint32_t cpu_tr_read(int reg) { return test_regs[reg & 7]; }
void cpu_tr_write(int reg, uint32_t val) { test_regs[reg & 7] = val; }
void cpu_tr_reset(void) { memset(test_regs, 0, sizeof(test_regs)); }

void timer_process(void) { timer_target = tsc + 100000; }
void timer_disable(pc_timer_t *timer) {}
void timer_on_auto(pc_timer_t *timer, double period) {}

void pclog(const char *fmt, ...) {}
void fatal(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    abort();
}

static void on_halt(void *p)
{
    ops->halt(opaque);
    if (pic.int_pending && (cpu_state.flags & I_FLAG)) {
        /* the interrupt that is taken next returns past the HLT */
        cpu_state.pc++;
    }
}

void sunpc_cpu_init(const SunPCCPUOps *o, void *p)
{
    ops = o;
    opaque = p;
    for (unsigned i = 0; i < MEM_MAPPINGS_NO; i++) {
        read_mapping[i] = write_mapping[i] = &everything;
    }
    memset(readlookup2, 0xff, sizeof(readlookup2));
    memset(writelookup2, 0xff, sizeof(writelookup2));
    is286 = is386 = is486 = is_am486 = 1;
    cpu_inited = hascache = 1;
    cpu_multi = 4;
    CPUID = cpu_s->cpuid_model;
    fpu_type = FPU_INTERNAL;
    fpu_irq = 13;
    fpu_ferr_timing = FPU_FERR_486;
    cascade = 0;
    hlt_hook = on_halt;

    retf_checks_eip_limit = RETF_EIP_TEST_PMODE;
    retf_stack_test = RETF_STACK_TEST_FRAME_FIRST;
    call_far_stack_test = CALL_FAR_TEST_PMODE;
    call_far_checks_eip_limit = CALL_FAR_TEST_PMODE;
    int_frame_fault_restores = 1;

    x86_2386_opcodes = ops_2386_386;
    x86_2386_opcodes_0f = ops_2386_486_0f;
    x86_2386_opcodes_REPE = ops_2386_REPE;
    x86_2386_opcodes_REPNE = ops_2386_REPNE;
#define FPU(n) x86_2386_opcodes_##n##_a16 = ops_2386_fpu_##n##_a16; \
               x86_2386_opcodes_##n##_a32 = ops_2386_fpu_##n##_a32
    FPU(d8); FPU(d9); FPU(da); FPU(db); FPU(dc); FPU(dd); FPU(de); FPU(df);

    timing_rr = timing_bnt = 1;
    timing_rm = timing_rml = timing_bt = 2;
    timing_mr = timing_mm = timing_mml = timing_misaligned = 3;
    timing_int = 4;
    timing_int_rm = 26;
    timing_int_pm = 44;
    timing_int_pm_outer = 71;
    timing_iret_rm = 15;
    timing_iret_v86 = timing_iret_pm_outer = 36;
    timing_iret_pm = 20;
    timing_call_rm = 18;
    timing_call_pm = 20;
    timing_call_pm_gate = 35;
    timing_call_pm_gate_inner = 69;
    timing_retf_rm = 13;
    timing_retf_pm = 17;
    timing_retf_pm_outer = 35;
    timing_jmp_rm = 17;
    timing_jmp_pm = 19;
    timing_jmp_pm_gate = 32;
    x87_timings = x87_timings_486;
    x87_concurrency = x87_concurrency_486;
    sunpc_cpu_reset();
}

void sunpc_cpu_reset(void)
{
    cycles = 0;
    timer_process();
    pic.int_pending = 0;
    resetx86();
    x86_was_reset = 0;
}

void sunpc_cpu_run(int n)
{
    is_cpu_thread = 1;
    cycles = 0;
    exec386_2386(n);
}

void sunpc_cpu_stop(void) { cycles = 0; timer_target = tsc; }
void sunpc_cpu_set_intr(bool level)
{
    __atomic_store_n(&pic.int_pending, level, __ATOMIC_SEQ_CST);
}
bool sunpc_cpu_intr_enabled(void) { return cpu_state.flags & I_FLAG; }
bool sunpc_cpu_ferr(void) { return fpu_ferr; }
void sunpc_cpu_ignne(void) { fpu_ignne = fpu_ferr; }
void sunpc_cpu_mask_a20(bool mask) { rammask = mask ? 0xffefffff : 0xffffffff; }
void sunpc_cpu_describe(char *buf, unsigned len)
{
    snprintf(buf, len, "%04x:%08x ax %08x bx %08x cx %08x dx %08x si %08x "
             "di %08x bp %08x ss:sp %04x:%08x ds %04x es %04x cr0 %08x fl %04x",
             CS, cpu_state.pc, EAX, EBX, ECX, EDX, ESI, EDI, EBP, SS, ESP,
             DS, ES, cr0, cpu_state.flags);
}
