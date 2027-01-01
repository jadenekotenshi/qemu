/*
 * sun4u: halt the CPU in the idle loop of the guest kernel
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen <hc@wsh.no>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * On a real UltraSPARC-II or -IIi nothing stops the processor: none of
 * the kernels that run on QEMU's sun4u has a way to do it there. Solaris
 * and illumos only halt an idle CPU through cpu_halt_cpu(), which only the
 * SPARC64-VI module provides; NetBSD and Linux only yield to the
 * hypervisor on sun4v, OpenBSD's sleep instruction is patched in only
 * on CPUs with several strands, and FreeBSD's cpu_idle() is empty on
 * sparc64. So an idle guest spins in its idle loop, and keeps a host core
 * busy for as long as the VM runs.
 *
 * The translator recognises the idle loops of the guests below by the
 * instructions around one call in them (gen_sparc64_idle() in
 * translate.c), and takes from those instructions where the loop keeps
 * the word that says that there is work:
 *
 *   NetBSD 9 and 11 idle_loop():
 *       if (!sched_curcpu_runnable_p()) {
 *           cpu_idle();                       <- here
 *           if (!sched_curcpu_runnable_p() && !ci->ci_want_resched)
 *               continue;
 *       }
 *     cpu_idle() does nothing on sun4u; the word is ci_want_resched.
 *
 *   OpenBSD sched_idle():
 *       while (spc->spc_whichqs == 0)
 *           cpu_idle_cycle();                 <- here
 *     cpu_idle_cycle() does nothing on sun4u; the word is spc_whichqs.
 *
 *   Solaris 7 to 10, illumos (Tribblix) idle(), with one CPU:
 *       while (ncpus == 1) {
 *           if (CPU->cpu_disp->disp_nrunnable == 0) {
 *               (*idle_cpu)();                <- here
 *               continue;
 *           }
 *           swtch();
 *       }
 *     idle_cpu is generic_idle_cpu(), which just returns, on every sun4u
 *     CPU module but SPARC64-VI's; the word is disp_nrunnable. Where the
 *     compiler has overwritten the cpu_disp pointer by the time of the
 *     call (gcc, Tribblix), the helper follows it again from the CPU
 *     structure.
 *
 *   FreeBSD 12 sched_idletd() (ULE), with one CPU:
 *       if (tdq->tdq_load == 0) {
 *           tdq->tdq_cpu_idle = 1;
 *           if (tdq->tdq_load == 0)
 *               cpu_idle(busy);               <- here
 *           tdq->tdq_cpu_idle = 0;
 *       }
 *     cpu_idle() does nothing on sparc64; the word is tdq_load. FreeBSD's
 *     kernel runs at TL 1 (the user's context stays in the primary
 *     context register), so the loop is halted there at TL 1. Between two
 *     calls the loop looks for work to steal and may spin for it itself
 *     (sched_idlespins), more than the 20 us that sparc64_idle_polled()
 *     allows between rounds, so it is halted at the first call; woken,
 *     the call and one round of the loop run before the next halt.
 *
 * With more than one CPU Solaris runs another loop, which is halted in
 * solaris_idle_mp.c. The other guests are halted with one CPU only.
 *
 * At the call helper_sparc64_idle() halts the CPU when the word is 0,
 * interrupts are enabled at level 0 and none is pending: the call is
 * where the kernel would stop the processor if it could. QEMU's sun4u has
 * one CPU, so only an interrupt handler can then give it work, and the
 * kernel's clock (%tick or %stick compare) interrupts at least 100 times a
 * second. The CPU goes on at the call after the next interrupt, so the
 * guest runs its loop as before and counts its idle time the same way.
 * The helper reads the word again, as an interrupt may have come since
 * the loop looked at it.
 *
 * As in the sun4m idle loops, the loop spins on for 100 us before the
 * first halt, as a disk request often completes that soon.
 *
 *   Linux arch_cpu_idle(), which the generic idle loop calls with
 *   interrupts disabled (%pil 14) once it has found need_resched() clear:
 *       if (tlb_type != hypervisor)
 *           touch_nmi_watchdog();             <- here
 *       else
 *           ... sun4v_cpu_yield() ...
 *     On sun4u it only touches the NMI watchdog, and the idle loop goes
 *     round again as soon as it has enabled interrupts; the word is
 *     need_resched()'s, the flags of current_thread_info() at %g6 + 8.
 *
 *   Linux 3.2 cpu_idle() (Debian 7), which spins with interrupts enabled:
 *       while (!need_resched() && !cpu_is_offline(cpu)) {
 *           if (tlb_type != hypervisor)
 *               touch_nmi_watchdog();         <- here
 *           else
 *               ... clear TIF_POLLING_NRFLAG, sun4v_cpu_yield() ...
 *       }
 *     The word is the same as in later kernels; the call is made at
 *     %pil 0, as in the BSDs' and Solaris's loops.
 *
 * Linux is halted at %pil 14 (3.2: at %pil 0) by
 * helper_sparc64_idle_linux(), as sun4v's cpu_yield and x86's mwait wait
 * with interrupts disabled. The tick and
 * stick compare interrupts and the interrupt vector wake a halted CPU
 * whatever %pil (hw/sparc64/sparc64.c), and the CPU goes on at the call;
 * the interrupt is taken when the idle loop enables interrupts again.
 *
 * At %pil 14 a tick or stick interrupt raises no CPU_INTERRUPT_HARD, so
 * nothing but cs->halted records that it came: the helper checks for it
 * and halts under the BQL, which tick_irq() and stick_irq() hold. At
 * %pil 0 (the BSDs, Solaris, Linux 3.2) the tick raises
 * CPU_INTERRUPT_HARD, which the vCPU thread checks under the BQL before
 * it sleeps, so a tick between helper_sparc64_idle()'s check and its halt
 * still wakes the CPU there.
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "accel/tcg/cpu-loop.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "accel/tcg/probe.h"
#include "exec/cpu-common.h"
#include "exec/helper-proto.h"
#include "exec/tlb-flags.h"
#include "trace.h"

/*
 * Spin on for this long after the loop first found no work. A round that
 * comes more than SPARC64_IDLE_GAP_NS after the one before means that the
 * guest left the loop between them.
 */
#define SPARC64_IDLE_POLL_NS  (100 * SCALE_US)
#define SPARC64_IDLE_GAP_NS   (20 * SCALE_US)

static bool sparc64_idle_polled(CPUSPARCState *env)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now - env->idle_halt_last > SPARC64_IDLE_GAP_NS) {
        env->idle_halt_since = now;
    }
    env->idle_halt_last = now;
    return now - env->idle_halt_since >= SPARC64_IDLE_POLL_NS;
}

/*
 * The host address of a 4- or 8-byte kernel word that the loop has just
 * loaded; NULL if it is not mapped RAM. Each CPU changes its own TLB only, so
 * nothing can take the entry away between the load and here.
 *
 * A probe that finds no mapping has still walked the guest's TLB, which
 * records the miss or the fault as for a trap: the exception and the
 * D-MMU's tag access, fault status and fault address registers. No trap
 * follows here, so put them back.
 */
static void *sparc64_idle_host(CPUSPARCState *env, target_ulong addr, int size)
{
    CPUState *cs = env_cpu(env);
    int32_t exception_index = cs->exception_index;
    uint64_t tag_access = env->dmmu.tag_access;
    uint64_t sfsr = env->dmmu.sfsr;
    uint64_t sfar = env->dmmu.sfar;
    void *host;
    int flags;

    if (addr & (size - 1)) {
        return NULL;
    }
    flags = probe_access_flags(env, addr, size, MMU_DATA_LOAD,
                               cpu_mmu_index(cs, false), true, &host, 0);
    if (flags & TLB_INVALID_MASK) {
        cs->exception_index = exception_index;
        env->dmmu.tag_access = tag_access;
        env->dmmu.sfsr = sfsr;
        env->dmmu.sfar = sfar;
        return NULL;
    }
    return host;
}

/* The same for the disp_nrunnable of a CPU, see solaris_idle_mp.c */
uint32_t *sparc_solaris_idle_host(CPUSPARCState *env, target_ulong addr)
{
    uint32_t *host = sparc64_idle_host(env, addr, 4);

    if (host) {
        qatomic_set(&env->solaris_idle_nr, host);
    }
    return host;
}

static bool sparc64_idle_read(CPUSPARCState *env, target_ulong addr,
                              int size, uint64_t *val)
{
    void *host = sparc64_idle_host(env, addr, size);

    if (!host) {
        return false;
    }
    *val = size == 8 ? ldq_be_p(host) : ldl_be_p(host);
    return true;
}

/*
 * The guest is at the call in its idle loop (pc) and the 4-byte word at
 * addr, or with indirect at off past the pointer at addr, says whether
 * there is work. Halt until the next interrupt when there is none, and go
 * on at the call then. kernel: SPARC64_IDLE_TL1 when the kernel runs its
 * idle loop at TL 1 rather than 0, SPARC64_IDLE_NO_POLL when the loop has
 * polled for work itself before the call (FreeBSD both).
 */
void HELPER(sparc64_idle)(CPUSPARCState *env, target_ulong pc,
                          target_ulong addr, target_ulong indirect,
                          target_ulong off, target_ulong kernel)
{
    CPUState *cs = env_cpu(env);
    uint64_t val;

    /*
     * Interrupts are enabled at level 0 and nothing is pending: no
     * interrupt, interrupt vector or soft interrupt
     */
    if (!(env->pstate & PS_IE) || env->psrpil ||
        env->tl > !!(kernel & SPARC64_IDLE_TL1) ||
        cpu_test_interrupt(cs, CPU_INTERRUPT_HARD) ||
        (env->ivec_status & 0x20) || env->softint || env->pil_in) {
        return;
    }
    if (indirect) {
        if (!sparc64_idle_read(env, addr, 8, &val)) {
            return;
        }
        addr = val + off;
    }
    if (!sparc64_idle_read(env, addr, 4, &val) || val) {
        return;
    }
    if (kernel & SPARC64_IDLE_NO_POLL) {
        /* Woken: the call and the loop run once before the next halt */
        if (env->idle_halted) {
            env->idle_halted = false;
            return;
        }
        env->idle_halted = true;
    } else if (!sparc64_idle_polled(env)) {
        return;
    }

    trace_sparc64_idle(pc);
    env->pc = pc;
    env->npc = pc + 4;
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

#define LINUX_TIF_NEED_RESCHED  (1 << 3)

/* An interrupt, interrupt vector or soft interrupt (the tick) is pending */
static bool sparc64_idle_pending(CPUSPARCState *env)
{
    return cpu_test_interrupt(env_cpu(env), CPU_INTERRUPT_HARD) ||
           (env->ivec_status & 0x20) || env->softint || env->pil_in;
}

/*
 * Linux, at the call in arch_cpu_idle() or, in 3.2, cpu_idle() (pc);
 * flags_addr is current_thread_info()->flags. Halt until the next
 * interrupt when %pil is what the idle loop runs the call at (14, as
 * local_irq_disable() writes; 0 in 3.2), none is pending and need_resched()
 * is clear, and go on at the call then: whatever %pil, the tick, stick and
 * interrupt vector set cs->halted to 0.
 */
void HELPER(sparc64_idle_linux)(CPUSPARCState *env, target_ulong pc,
                                target_ulong flags_addr, target_ulong pil)
{
    CPUState *cs = env_cpu(env);
    uint64_t flags;

    if (!(env->pstate & PS_IE) || env->psrpil != pil ||
        env->tl || sparc64_idle_pending(env)) {
        return;
    }
    if (!sparc64_idle_read(env, flags_addr, 8, &flags) ||
        (flags & LINUX_TIF_NEED_RESCHED)) {
        return;
    }
    if (!sparc64_idle_polled(env)) {
        return;
    }

    trace_sparc64_idle(pc);
    /*
     * A tick that fires from the check above on is masked at %pil 14: it
     * sets cs->halted to 0 and raises no interrupt request, so the CPU
     * would sleep through it if it halted after it. Check again and halt
     * under the BQL that the tick holds. (sun4u-idle-test holds the CPU
     * in the trace above until a tick has fired.)
     */
    bql_lock();
    if (sparc64_idle_pending(env)) {
        bql_unlock();
        return;
    }
    cs->halted = 1;
    bql_unlock();

    env->pc = pc;
    env->npc = pc + 4;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}
