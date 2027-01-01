/*
 * Motorola 88000 exceptions, address translation and control registers
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Reference: MC88100 RISC Microprocessor User's Manual, second edition,
 * section 6, "Exceptions".
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/plugin.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "accel/tcg/probe.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/cputlb.h"
#include "exec/helper-proto.h"
#include "exec/page-protection.h"
#include "exec/target_page.h"

/* How long to spin, and the longest sleep, in a loop which waits */
#define IDLE_LOOPS      10000
#define IDLE_NS         (1 * SCALE_MS)
#define IDLE_RAM_LOOPS  50
#define IDLE_RAM_NS     (10 * SCALE_MS)

const char *m88k_exception_name(int index)
{
    static const char * const names[] = {
        [EXCP_RESET] = "reset",
        [EXCP_IRQ] = "interrupt",
        [EXCP_INSN_ACCESS] = "instruction access",
        [EXCP_DATA_ACCESS] = "data access",
        [EXCP_MISALIGNED] = "misaligned access",
        [EXCP_UNIMPLEMENTED] = "unimplemented opcode",
        [EXCP_PRIVILEGE] = "privilege violation",
        [EXCP_BOUNDS] = "bounds check violation",
        [EXCP_DIVIDE] = "integer divide",
        [EXCP_OVERFLOW] = "integer overflow",
        [EXCP_ERROR] = "error",
    };

    index &= M88K_NR_VECTORS - 1;
    if (index < ARRAY_SIZE(names)) {
        return names[index];
    }
    switch (index) {
    case EXCP_SFU1_PRECISE:
        return "SFU1 precise";
    case EXCP_SFU1_IMPRECISE:
        return "SFU1 imprecise";
    }
    return index >= 128 ? "trap" : "reserved";
}

G_NORETURN void m88k_raise(CPUM88KState *env, int excp, uintptr_t ra)
{
    CPUState *cs = env_cpu(env);

    cs->exception_index = excp;
    cpu_loop_exit_restore(cs, ra);
}

/*
 * The data unit's pipeline has the transactions which did not complete. The
 * handler does them on its own, and goes on with the next instruction.
 */
static void m88k_set_transactions(CPUM88KState *env)
{
    uint32_t insn = env->insn;
    uint32_t addr = env->fault_addr;
    uint32_t *cr = env->cr;
    int d = extract32(insn, 21, 5);
    int d2 = (d + 1) & 31;
    bool reg = extract32(insn, 26, 6) == 0x3d;
    unsigned op = reg ? extract32(insn, 10, 5) : extract32(insn, 26, 5);
    bool user = reg && extract32(insn, 8, 1);
    uint32_t dmt = DMT_VALID, en;

    /* ld.hu ld.bu ld.d ld ld.h ld.b st.d st st.h st.b, after the two xmems */
    static const uint8_t size[] = { 1, 4, 2, 1, 8, 4, 2, 1, 8, 4, 2, 1 };

    if (op >= ARRAY_SIZE(size)) {
        qemu_log_mask(LOG_UNIMP, "m88k: data access fault of insn 0x%08x\n",
                      insn);
        return;
    }

    if (m88k_is_super(env) && !user) {
        dmt |= DMT_DAS;
    }
    if (env->cr[CR_PSR] & PSR_BO) {
        dmt |= DMT_BO;
    }
    /* Byte enables: the most significant byte is EN3, at address 0 */
    en = size[op] >= 4 ? DMT_EN
         : ((DMT_EN << (4 - size[op])) & DMT_EN) >> (addr & 3);

    if (op < 2) {
        /* xmem: a load, then a store */
        dmt |= DMT_LOCK | en | (d << DMT_DREG_SHIFT);
        cr[CR_DMT0] = dmt;
        cr[CR_DMA0] = addr & ~3;
        cr[CR_DMT1] = dmt | DMT_WRITE;
        cr[CR_DMA1] = addr & ~3;
        cr[CR_DMD1] = env->r[d];
    } else if (op < 8) {
        dmt |= en;
        cr[CR_DMT0] = dmt | (d << DMT_DREG_SHIFT) |
                      (op == 6 || op == 7 ? DMT_SIGNED : 0);
        cr[CR_DMA0] = addr & ~3;
        if (size[op] == 8) {
            cr[CR_DMT0] |= DMT_DOUB1;
            cr[CR_DMA0] = addr & ~7;
            cr[CR_DMT1] = dmt | (d2 << DMT_DREG_SHIFT);
            cr[CR_DMA1] = (addr & ~7) + 4;
        }
    } else {
        dmt |= en | DMT_WRITE;
        cr[CR_DMT0] = dmt;
        cr[CR_DMA0] = addr & ~3;
        cr[CR_DMD0] = env->r[d];
        if (size[op] == 8) {
            cr[CR_DMT0] |= DMT_DOUB1;
            cr[CR_DMA0] = addr & ~7;
            cr[CR_DMT1] = dmt;
            cr[CR_DMA1] = (addr & ~7) + 4;
            cr[CR_DMD1] = env->r[d2];
        }
    }
}

void m88k_cpu_do_interrupt(CPUState *cs)
{
    CPUM88KState *env = cpu_env(cs);
    int vector = cs->exception_index & (M88K_NR_VECTORS - 1);
    bool trap = cs->exception_index & EXCP_TRAP;
    uint32_t *cr = env->cr;
    uint32_t xip, nip, fip;
    vaddr last_pc = env->pc;

    /* NIP and FIP: the two instructions after the one that failed */
    xip = env->pc;
    nip = env->dflag ? env->jmp_pc : xip + 4;
    fip = nip + 4;

    memset(&cr[CR_DMT0], 0, sizeof(uint32_t) * (CR_DMA2 - CR_DMT0 + 1));

    switch (trap ? -1 : vector) {
    case EXCP_IRQ:
        /* XIP is the last instruction that was completed; a guess */
        fip = nip;
        nip = xip;
        xip -= 4;
        break;
    case EXCP_DATA_ACCESS:
        /*
         * The data unit works in parallel with the integer unit, so XIP is
         * one further by now. The monitor ROM of the LUNA-88K returns to it.
         */
        xip = nip;
        m88k_set_transactions(env);
        break;
    }

    qemu_log_mask(CPU_LOG_INT, "INT: %s (vector %d) pc 0x%08x psr 0x%08x "
                  "r1 0x%08x r31 0x%08x\n", m88k_exception_name(vector),
                  vector, env->pc, m88k_get_psr(env), env->r[1], env->r[31]);
    if (!trap && vector == EXCP_DATA_ACCESS) {
        qemu_log_mask(CPU_LOG_INT, "INT: DMT0 0x%08x DMD0 0x%08x "
                      "DMA0 0x%08x\n", cr[CR_DMT0], cr[CR_DMD0], cr[CR_DMA0]);
    }

    if (!(cr[CR_PSR] & PSR_SFRZ)) {
        cr[CR_SSBR] = 0;
        cr[CR_SXIP] = xip | XIP_V;
        cr[CR_SNIP] = nip | XIP_V;
        cr[CR_SFIP] = fip | XIP_V;
        cr[CR_EPSR] = m88k_get_psr(env);
        if (!trap && vector == EXCP_INSN_ACCESS) {
            cr[CR_SXIP] |= XIP_E;
        }
    } else if (!trap) {
        vector = EXCP_ERROR;
    }

    cr[CR_PSR] |= PSR_MODE | PSR_SFD1 | PSR_IND | PSR_SFRZ;
    env->pc = (cr[CR_VBR] & 0xfffff000) | (vector << 3);
    env->dflag = 0;
    cs->exception_index = -1;

    if (!trap && vector == EXCP_IRQ) {
        qemu_plugin_vcpu_interrupt_cb(cs, last_pc);
    } else {
        qemu_plugin_vcpu_exception_cb(cs, last_pc);
    }
}

bool m88k_cpu_exec_interrupt(CPUState *cs, int interrupt_request)
{
    if ((interrupt_request & CPU_INTERRUPT_HARD) &&
        m88k_irq_pending(cpu_env(cs))) {
        cs->exception_index = EXCP_IRQ;
        m88k_cpu_do_interrupt(cs);
        return true;
    }
    return false;
}

/* -------- memory -------- */

static G_NORETURN void m88k_access_fault(CPUState *cs, vaddr addr,
                                         MMUAccessType access_type,
                                         uint32_t pfsr, uint32_t pfar,
                                         uintptr_t ra)
{
    M88KCPU *cpu = M88K_CPU(cs);
    bool fetch = access_type == MMU_INST_FETCH;

    mc88200_set_fault(fetch ? cpu->cmmu_code : cpu->cmmu_data, pfsr, pfar);
    cpu->env.fault_addr = addr;
    m88k_raise(&cpu->env, fetch ? EXCP_INSN_ACCESS : EXCP_DATA_ACCESS, ra);
}

bool m88k_cpu_tlb_fill(CPUState *cs, vaddr addr, int size,
                       MMUAccessType access_type, int mmu_idx,
                       bool probe, uintptr_t retaddr)
{
    M88KCPU *cpu = M88K_CPU(cs);
    bool code = mmu_idx >= MMU_CODE_USER_IDX;
    bool super = mmu_idx == MMU_CODE_SUPER_IDX || mmu_idx == MMU_DATA_SUPER_IDX;
    MC88200Result res;
    int prot;

    if (mc88200_translate(code ? cpu->cmmu_code : cpu->cmmu_data, addr, super,
                          access_type == MMU_DATA_STORE, false, &res)) {
        prot = code ? PAGE_EXEC : PAGE_READ | (res.writable ? PAGE_WRITE : 0);
        tlb_set_page(cs, addr & TARGET_PAGE_MASK, res.phys & TARGET_PAGE_MASK,
                     prot, mmu_idx, TARGET_PAGE_SIZE);
        return true;
    }
    if (probe) {
        return false;
    }
    m88k_access_fault(cs, addr, access_type, res.pfsr, res.pfar, retaddr);
}

void m88k_cpu_do_transaction_failed(CPUState *cs, hwaddr physaddr,
                                    vaddr addr, unsigned size,
                                    MMUAccessType access_type, int mmu_idx,
                                    MemTxAttrs attrs, MemTxResult response,
                                    uintptr_t retaddr)
{
    m88k_access_fault(cs, addr, access_type, PFSR_BUS_ERROR, physaddr,
                      retaddr);
}

void m88k_cpu_do_unaligned_access(CPUState *cs, vaddr addr,
                                  MMUAccessType access_type,
                                  int mmu_idx, uintptr_t retaddr)
{
    m88k_raise(cpu_env(cs), EXCP_MISALIGNED, retaddr);
}

bool m88k_cpu_translate_for_debug(CPUState *cs, vaddr addr,
                                  TranslateForDebugResult *result)
{
    M88KCPU *cpu = M88K_CPU(cs);
    bool super = m88k_is_super(&cpu->env);
    MC88200Result res;

    if (!mc88200_translate(cpu->cmmu_data, addr, super, false, true, &res) &&
        !mc88200_translate(cpu->cmmu_code, addr, super, false, true, &res)) {
        return false;
    }
    *result = (TranslateForDebugResult) {
        .physaddr = res.phys,
        .lg_page_size = TARGET_PAGE_BITS,
        .attrs.debug = 1,
    };
    return true;
}

/* -------- instructions -------- */

void HELPER(raise)(CPUM88KState *env, uint32_t excp)
{
    m88k_raise(env, excp, GETPC());
}

static G_NORETURN void m88k_divide_exception(CPUM88KState *env, uint32_t a,
                                             uint32_t b, uintptr_t ra)
{
    cpu_restore_state(env_cpu(env), ra);

    /* Section 6.8.3: the operands, and the number of the destination */
    env->fcr[FCR_FPHS1] = 0;
    env->fcr[FCR_FPLS1] = a;
    env->fcr[FCR_FPHS2] = 0;
    env->fcr[FCR_FPLS2] = b;
    env->fcr[FCR_FPPT] = extract32(env->insn, 21, 5);
    m88k_raise(env, EXCP_DIVIDE, 0);
}

uint32_t HELPER(divu)(CPUM88KState *env, uint32_t a, uint32_t b)
{
    if (unlikely(b == 0)) {
        m88k_divide_exception(env, a, b, GETPC());
    }
    return a / b;
}

/* The chip only divides positive numbers, and leaves the others to software */
uint32_t HELPER(div)(CPUM88KState *env, uint32_t a, uint32_t b)
{
    if (unlikely((int32_t)a < 0 || (int32_t)b <= 0)) {
        m88k_divide_exception(env, a, b, GETPC());
    }
    return a / b;
}

uint32_t HELPER(ldcr)(CPUM88KState *env, uint32_t n)
{
    return n == CR_PSR ? m88k_get_psr(env) : env->cr[n];
}

void HELPER(stcr)(CPUM88KState *env, uint32_t n, uint32_t val)
{
    switch (n) {
    case CR_PID:
    case CR_SXIP:
        /* Read-only */
        break;
    case CR_PSR:
        if (val & ~env->cr[CR_PSR] & PSR_BO) {
            qemu_log_mask(LOG_UNIMP, "m88k: little endian byte order\n");
        }
        if (val & ~env->cr[CR_PSR] & PSR_SFRZ) {
            /* The shadow registers keep what they have now */
            cpu_restore_state(env_cpu(env), GETPC());
            env->cr[CR_SSBR] = 0;
            env->cr[CR_SXIP] = env->pc | XIP_V;
            env->cr[CR_SNIP] = (env->dflag ? env->jmp_pc : env->pc + 4) | XIP_V;
            env->cr[CR_SFIP] = (env->cr[CR_SNIP] + 4) | XIP_V;
        }
        m88k_set_psr(env, val);
        break;
    case CR_EPSR:
        env->cr[n] = (val & PSR_WMASK) | PSR_SFD2_7;
        break;
    case CR_VBR:
        env->cr[n] = val & 0xfffff000;
        break;
    default:
        env->cr[n] = val;
        break;
    }
}

/*
 * The pipeline is filled from the shadow registers: NIP runs, and then FIP,
 * each only if its V bit is set. The fetch after them is from FIP + 4.
 */
void HELPER(rte)(CPUM88KState *env)
{
    uint32_t nip = env->cr[CR_SNIP];
    uint32_t fip = env->cr[CR_SFIP];

    m88k_set_psr(env, env->cr[CR_EPSR]);

    if (!(fip & XIP_V)) {
        fip += 4;
    }
    fip &= ~3;
    if (nip & XIP_V) {
        env->pc = nip & ~3;
        env->jmp_pc = fip;
        env->dflag = fip != env->pc + 4;
    } else {
        env->pc = fip;
        env->dflag = 0;
    }
}

/*
 * The translator calls this from a loop in supervisor mode which does nothing
 * but look at memory. If that goes on and on, and an interrupt can end it,
 * then let the host sleep until one comes.
 *
 * With a single load, from RAM, nothing but an interrupt will end the loop: it
 * is the idle loop of a kernel. Other loops may wait for a device that gives
 * no interrupt. That is mostly short, and the timer ends the sleep.
 */
void HELPER(idle)(CPUM88KState *env, uint32_t addr, uint32_t loads)
{
    M88KCPU *cpu = env_archcpu(env);
    CPUState *cs = CPU(cpu);
    bool ram;

    if (env->idle_pc != env->pc) {
        env->idle_pc = env->pc;
        env->idle_count = 0;
    }
    if (++env->idle_count < IDLE_RAM_LOOPS || (env->cr[CR_PSR] & PSR_IND)) {
        return;
    }
    ram = loads == 1 && tlb_vaddr_to_host(env, addr, MMU_DATA_LOAD,
                                          MMU_DATA_SUPER_IDX);
    if (!ram && env->idle_count < IDLE_LOOPS) {
        return;
    }
    env->idle_count = 0;
    env->idle = true;
    timer_mod(cpu->idle_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                               (ram ? IDLE_RAM_NS : IDLE_NS));
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}
