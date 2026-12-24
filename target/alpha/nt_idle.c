/*
 * Alpha: halt the vCPU in the idle loops of Windows NT, DEC OSF/1 and OpenVMS
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * Windows NT for Alpha spins when it is idle. KiIdleLoop checks its DPC
 * queue and its next thread over and over; in NT 3.51 and 4.0 it also calls
 * HalProcessorIdle, which just enables interrupts and returns. The
 * translator finds the loop (gen_nt_idle()) and calls helper_nt_idle() with
 * interrupts enabled, which halts the vCPU until the next interrupt when
 * there is no work. With one CPU only an interrupt can bring work.
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "internals.h"
#include "accel/tcg/cpu-loop.h"
#include "accel/tcg/probe.h"
#include "exec/helper-proto.h"
#include "exec/tlb-flags.h"
#include "qemu/bswap.h"
#include "system/memory.h"
#include "trace.h"

/*
 * Spin on for NT_IDLE_POLL_NS after the idle loop was entered, as an I/O
 * often completes that soon and waking a halted vCPU takes longer (KVM's
 * halt polling does the same). A call more than NT_IDLE_GAP_NS after the
 * previous one means the loop was left between.
 */
#define NT_IDLE_POLL_NS     (100 * SCALE_US)
#define NT_IDLE_GAP_NS      (20 * SCALE_US)

/*
 * Read a longword of NT kernel data straight from guest memory. NT keeps
 * it in KSEG0, the superpage that maps the first GB of physical memory.
 */
static bool nt_idle_read(CPUAlphaState *env, uint64_t va, uint32_t *val)
{
    MemTxResult res;

    if ((va >> 30) != 0x3fffffffeULL || (va & 3)) {
        return false;
    }
    *val = address_space_ldl_le(env_cpu(env)->as, va & 0x3fffffff,
                                MEMTXATTRS_UNSPECIFIED, &res);
    return res == MEMTX_OK;
}

/* The address that the ldl instruction insn loads from */
static uint64_t nt_idle_addr(CPUAlphaState *env, uint32_t insn)
{
    return env->gpregs[extract32(insn, 16, 5)] + sextract32(insn, 0, 16);
}

/*
 * Whether interrupts are enabled and none is waiting. Any IRQ line wakes
 * a halted vCPU, even a masked one.
 */
static bool alpha_idle_enabled(CPUAlphaState *env)
{
    return alpha_get_eien(env) && !alpha_get_eir(env) &&
           !(alpha_get_sir(env) & alpha_get_sien(env)) &&
           !alpha_pending_ast(env);
}

/* Whether to spin on for now; with -icount this is the TB's last insn */
static bool alpha_idle_poll(CPUAlphaState *env)
{
    AlphaCPU *cpu = env_archcpu(env);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now - cpu->nt_idle_last > NT_IDLE_GAP_NS) {
        cpu->nt_idle_since = now;
    }
    cpu->nt_idle_last = now;
    return now - cpu->nt_idle_since < NT_IDLE_POLL_NS;
}

/* Halt until the next interrupt, after cpu_restore_state() */
static G_NORETURN void alpha_idle_halt(CPUAlphaState *env)
{
    CPUState *cs = env_cpu(env);

    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

/*
 * The idle loop runs with interrupts enabled at this instruction. If
 * there is no work, halt until the next interrupt: no interrupt pending,
 * the DPC queue that the ldl dpc loads from is empty and the next thread
 * that the ldl next loads is 0. With list, dpc loads the head of the DPC
 * list, which is empty when it points to itself; otherwise dpc loads a
 * count. The vCPU resumes at this instruction and the loop looks for
 * work again.
 */
void HELPER(nt_idle)(CPUAlphaState *env, uint32_t dpc, uint32_t next,
                     uint32_t list)
{
    CPUState *cs = env_cpu(env);
    uint64_t dpc_addr = nt_idle_addr(env, dpc);
    uint32_t val;

    if (!alpha_idle_enabled(env)) {
        return;
    }
    if (!nt_idle_read(env, dpc_addr, &val) ||
        val != (list ? (uint32_t)dpc_addr : 0)) {
        return;
    }
    if (!nt_idle_read(env, nt_idle_addr(env, next), &val) || val) {
        return;
    }

    if (alpha_idle_poll(env)) {
        return;
    }
    cpu_restore_state(cs, GETPC());
    trace_alpha_nt_idle(cs->cpu_index, env->pc);
    alpha_idle_halt(env);
}

/*
 * DEC OSF/1's idle_thread() spins at IPL 0 on a few words: a hook flag
 * (the loop calls the hook while it is set), the next thread (a quad),
 * two run queue counts and a context switch flag; V3.0 also a page
 * zeroing flag. w0 to w5 say where they are (OSF_IDLE_WORD). With all
 * of them 0 and no interrupt pending there is no work: halt until the
 * next interrupt.
 */
/* Read a quad or a longword (sign extended) of kernel data, without faults */
static bool osf_idle_read(CPUAlphaState *env, uint64_t va, bool quad,
                          int64_t *val)
{
    MemTxResult res;
    void *host;
    int flags;

    if (va & (quad ? 7 : 3)) {
        return false;
    }

    /* Most of it is in KSEG, the superpage of physical memory */
    if ((va >> 41) == 0x7ffffe) {
        va &= MAKE_64BIT_MASK(0, 34);
        if (quad) {
            *val = address_space_ldq_le(env_cpu(env)->as, va,
                                        MEMTXATTRS_UNSPECIFIED, &res);
        } else {
            *val = (int32_t)address_space_ldl_le(env_cpu(env)->as, va,
                                                 MEMTXATTRS_UNSPECIFIED, &res);
        }
        return res == MEMTX_OK;
    }

    /*
     * V3.0's context switch flag is on the kernel stack, in mapped kernel
     * space. The loop reads it each round, so the TLB has it; don't fault.
     */
    flags = probe_access_flags(env, va, quad ? 8 : 4, MMU_DATA_LOAD,
                               AlphaMMUIdx_Kernel, true, &host, 0);
    if (!host || (flags & (TLB_INVALID_MASK | TLB_MMIO))) {
        return false;
    }
    *val = quad ? ldq_le_p(host) : (int32_t)ldl_le_p(host);
    return true;
}

static bool osf_idle_zero(CPUAlphaState *env, uint64_t word)
{
    int reg = extract64(word, 32, 5);
    int64_t val;

    if (reg == 31) {
        return true;
    }
    return osf_idle_read(env, (env->gpregs[reg] & ~extract64(word, 40, 16)) +
                         (int32_t)word, extract64(word, 37, 1), &val) &&
           val == 0;
}

/* Whether the word is 0, for the words that do not fit helper_osf_idle() */
uint32_t HELPER(osf_idle_word)(CPUAlphaState *env, uint64_t word)
{
    return osf_idle_zero(env, word);
}

void HELPER(osf_idle)(CPUAlphaState *env, uint64_t w0, uint64_t w1,
                      uint64_t w2, uint64_t w3, uint64_t w4, uint64_t w5)
{
    CPUState *cs = env_cpu(env);

    if (!alpha_idle_enabled(env) ||
        !osf_idle_zero(env, w0) || !osf_idle_zero(env, w1) ||
        !osf_idle_zero(env, w2) || !osf_idle_zero(env, w3) ||
        !osf_idle_zero(env, w4) || !osf_idle_zero(env, w5)) {
        return;
    }
    if (alpha_idle_poll(env)) {
        return;
    }
    cpu_restore_state(cs, GETPC());
    trace_alpha_osf_idle(cs->cpu_index, env->pc);
    alpha_idle_halt(env);
}

/* Whether the word at disp from the pointer at sp + slot is 0 */
static bool tru64_idle_zero(CPUAlphaState *env, int slot, int disp, bool quad)
{
    int64_t ptr, val;

    return osf_idle_read(env, env->gpregs[IR_SP] + slot, true, &ptr) &&
           osf_idle_read(env, ptr + disp, quad, &val) && val == 0;
}

/*
 * Tru64 UNIX V5.1B's idle_thread(), at the head of tru64_51b_idle_loop in
 * translate.c. Halt if the loop would come back here without a call: no
 * next thread, empty run queues, no context switch wanted, no work for the
 * hooks and no pages to zero.
 */
void HELPER(tru64_idle)(CPUAlphaState *env)
{
    CPUState *cs = env_cpu(env);
    uint64_t *r = env->gpregs;
    int64_t val, limit;

    if (!alpha_idle_enabled(env) ||
        !tru64_idle_zero(env, 80, 0, true) ||       /* next thread */
        !tru64_idle_zero(env, 112, 0, false) ||     /* run queues */
        !tru64_idle_zero(env, 88, 0, false) ||
        !tru64_idle_zero(env, 120, 0, false) ||
        !osf_idle_read(env, (r[IR_SP] & ~0x7fffull) + 31972, false, &val) ||
        val != 0 ||                                 /* csw needed */
        !tru64_idle_zero(env, 96, 280, true) ||     /* work for the hooks */
        !osf_idle_read(env, r[IR_S5], true, &val) || val != 0 ||
        !osf_idle_read(env, r[IR_S0], true, &val) || val != 0) {
        return;
    }
    if ((int64_t)r[IR_S2] > 0 && !tru64_idle_zero(env, 96, 100, false)) {
        return;                                     /* pages to zero */
    }
    if (!osf_idle_read(env, r[IR_S1] + 480, false, &val) || val == 0 ||
        !osf_idle_read(env, r[IR_S1] + 32, false, &val) || val > 0) {
        return;                                     /* this CPU's state */
    }
    /* A flag that lets the loop call another hook, now and then */
    if (!osf_idle_read(env, r[IR_S4], false, &val)) {
        return;
    }
    if (val != 0 &&
        (!osf_idle_read(env, r[IR_S1] + 168, true, &val) ||
         !osf_idle_read(env, r[IR_SP] + 128, true, &limit) || val > limit)) {
        return;
    }

    if (alpha_idle_poll(env)) {
        return;
    }
    cpu_restore_state(cs, GETPC());
    trace_alpha_osf_idle(cs->cpu_index, env->pc);
    alpha_idle_halt(env);
}

/*
 * Digital UNIX V4.0G's idle_thread(), at the head of osf40_idle_loop in
 * translate.c. As helper_tru64_idle(): zero, work and hook say where the
 * flag for pages to zero, the work queue and the flag of a hook are.
 */
void HELPER(osf40_idle)(CPUAlphaState *env, uint64_t zero, uint64_t work,
                        uint64_t hook)
{
    CPUState *cs = env_cpu(env);
    uint64_t *r = env->gpregs;
    int64_t val;

    if (!alpha_idle_enabled(env) ||
        !tru64_idle_zero(env, 88, 0, true) ||       /* next thread */
        !osf_idle_read(env, r[IR_S2], false, &val) || val != 0 ||
        !osf_idle_read(env, r[IR_S5], false, &val) || val != 0 ||
        !osf_idle_read(env, (r[IR_SP] & ~0x3fffull) + 15644, false, &val) ||
        val != 0 ||                                 /* csw needed */
        (r[IR_S0] != 0 && !osf_idle_zero(env, zero)) ||
        !osf_idle_zero(env, work) || !osf_idle_zero(env, hook) ||
        !osf_idle_read(env, r[IR_S4] + 1524, false, &val) || val > 0 ||
        !osf_idle_read(env, r[IR_S1], false, &val) || val != 0) {
        return;
    }

    if (alpha_idle_poll(env)) {
        return;
    }
    cpu_restore_state(cs, GETPC());
    trace_alpha_osf_idle(cs->cpu_index, env->pc);
    alpha_idle_halt(env);
}

/*
 * OpenVMS V8.4's SCH$IDLE, at vms84_idle_loop in translate.c. The scheduler
 * takes this CPU's bit out of the mask of idle CPUs when a process can run.
 * Until then the loop only zeroes free pages, and counts them. Halt while
 * the bit is set and no page was zeroed since the last call. With more CPUs
 * another one may clear the bit without an interrupt: let the loop spin.
 */
void HELPER(vms_idle)(CPUAlphaState *env)
{
    CPUState *cs = env_cpu(env);
    AlphaCPU *cpu = env_archcpu(env);
    uint64_t *r = env->gpregs;
    int64_t idle_cpus, zeroed;

    if (!alpha_idle_enabled(env) || CPU_NEXT(first_cpu) ||
        !osf_idle_read(env, r[IR_FP] + 21608, true, &idle_cpus) ||
        !(idle_cpus & (1ull << (r[IR_T4] & 63))) ||
        !osf_idle_read(env, r[IR_T5] + 1432, true, &zeroed)) {
        return;
    }
    if (alpha_idle_poll(env)) {
        cpu->vms_idle_zeroed = zeroed;
        return;
    }
    if (zeroed != cpu->vms_idle_zeroed) {
        cpu->vms_idle_zeroed = zeroed;
        cpu->nt_idle_since = cpu->nt_idle_last;
        return;
    }
    cpu_restore_state(cs, GETPC());
    trace_alpha_vms_idle(cs->cpu_index, env->pc);
    alpha_idle_halt(env);
}
