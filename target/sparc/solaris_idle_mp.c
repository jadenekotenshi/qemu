/*
 * Solaris 2.x to 10 with more than one CPU, on sun4m and sun4u: halt a CPU
 * in the idle loop
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen <hc@wsh.no>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/cpu-common.h"
#include "exec/helper-proto.h"
#include "trace.h"

/*
 * Spin on for this long after the loop first found no work. A round that
 * comes more than SOLARIS_IDLE_GAP_NS after the one before means that the
 * guest left the loop between them.
 */
#define SOLARIS_IDLE_POLL_NS  (100 * SCALE_US)
#define SOLARIS_IDLE_GAP_NS   (20 * SCALE_US)

/*
 * With more than one CPU, the idle thread runs this loop instead:
 *
 *   for (;;) {
 *       while (CPU->cpu_flags & CPU_QUIESCED)
 *           ;
 *       if (CPU->cpu_disp.disp_nrunnable != 0) {
 *           swtch();
 *       } else {
 *           if (CPU->cpu_flags & CPU_OFFLINE)
 *               continue;
 *           if ((t = disp_getwork(CPU)) == NULL)   <- the translator's hook
 *               continue;
 *           swtch_to(t);
 *       }
 *   }
 *
 * On sun4m it never calls idle_cpu. Solaris 9 and 10 on sun4u do, after
 * disp_getwork() has found nothing, but no CPU module has a way to stop an
 * UltraSPARC there (sparc64_idle.c). disp_getwork() takes a thread from the
 * partition's kernel preemption queue or from another CPU that has more
 * than one queued. No interrupt tells an idle CPU that it has work:
 * setbackdq() and setfrontdq() put a thread on its queue and count it in
 * disp_nrunnable, but cpu_resched() pokes only a CPU that runs a thread,
 * and only one CPU takes the clock.
 *
 * So the halt at the call of disp_getwork is bounded and comes with two
 * wake-ups of its own:
 *
 * - The CPU that queues the thread wakes the halted one. Solaris queues
 *   threads at a raised interrupt level and lowers it with a write to
 *   %psr, on sun4u to %pil, afterwards; helper_wrpsr() and helper_wrpil()
 *   call sparc_solaris_idle_mp_poke(), which wakes every CPU halted here
 *   whose disp_nrunnable is no longer 0, and one of them when the writing
 *   CPU has more than one thread queued (the work that disp_getwork()
 *   would take).
 * - A timer wakes the CPU SOLARIS_IDLE_MP_NS after it halted, so work that
 *   reaches it in any other way (a thread on the kernel preemption queue,
 *   a race) waits at most that long. The CPU polls once then and halts
 *   again.
 *
 * Interrupts (cross-calls, pokes, the clock) wake it as with one CPU.
 * Either way the CPU goes on at the call of disp_getwork.
 */
#define SOLARIS_IDLE_MP_NS    (10 * SCALE_MS)

/* env->solaris_idle_mp_timeout */
enum {
    SOLARIS_IDLE_MP_NONE,
    SOLARIS_IDLE_MP_WOKEN,      /* the timer ended the halt */
    SOLARIS_IDLE_MP_LOOKED,     /* and disp_getwork has run once since */
};

/* The CPUs halted in the multiprocessor idle loop, by cpu_index */
static uint32_t solaris_idle_mp_halted;

static bool solaris_idle_mp_polled(CPUSPARCState *env)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    switch (env->solaris_idle_mp_timeout) {
    case SOLARIS_IDLE_MP_WOKEN:
        /* The timer ended the halt: let disp_getwork look once */
        env->solaris_idle_mp_timeout = SOLARIS_IDLE_MP_LOOKED;
        env->solaris_idle_last = now;
        return false;
    case SOLARIS_IDLE_MP_LOOKED:
        /* It found nothing: halt again without polling */
        env->solaris_idle_mp_timeout = SOLARIS_IDLE_MP_NONE;
        if (now - env->solaris_idle_last <= SOLARIS_IDLE_GAP_NS) {
            env->solaris_idle_last = now;
            return true;
        }
        break;
    }
    if (now - env->solaris_idle_last > SOLARIS_IDLE_GAP_NS) {
        env->solaris_idle_since = now;
    }
    env->solaris_idle_last = now;
    return now - env->solaris_idle_since >= SOLARIS_IDLE_POLL_NS;
}

/* Called with the BQL held, so that the vCPU can't miss the kick */
static void solaris_idle_mp_kick(CPUState *cs, const char *why)
{
    CPUSPARCState *env = cpu_env(cs);

    if (!qatomic_read(&env->solaris_idle_kick)) {
        trace_sparc_solaris_idle_mp_wake(cs->cpu_index, why);
        qatomic_set(&env->solaris_idle_kick, true);
        qemu_cpu_kick(cs);
    }
}

static void solaris_idle_mp_timer(void *opaque)
{
    CPUState *cs = opaque;
    CPUSPARCState *env = cpu_env(cs);

    if (qatomic_read(&env->solaris_idle_mp_halted)) {
        env->solaris_idle_mp_timeout = SOLARIS_IDLE_MP_WOKEN;
        solaris_idle_mp_kick(cs,
            be32_to_cpu(qatomic_read(env->solaris_idle_nr)) ?
            "timer, work queued" : "timer");
    }
}

/* The CPU runs again: it is no longer halted in the idle loop */
void sparc_solaris_idle_mp_leave(CPUSPARCState *env)
{
    CPUState *cs = env_cpu(env);

    if (!qatomic_read(&env->solaris_idle_mp_halted)) {
        return;
    }
    qatomic_set(&env->solaris_idle_mp_halted, false);
    qatomic_and(&solaris_idle_mp_halted, ~(1u << cs->cpu_index));
    if (env->solaris_idle_timer) {
        timer_del(env->solaris_idle_timer);
    }
    qatomic_set(&env->solaris_idle_kick, false);
}

/*
 * The CPU of env writes %psr, or lowers %pil. Wake the CPUs halted in the
 * idle loop that have work. On sun4u this is without the BQL, which is taken
 * only to wake one.
 */
void sparc_solaris_idle_mp_poke(CPUSPARCState *env)
{
    CPUState *self = env_cpu(env);
    uint32_t halted;
    bool steal;
    CPUState *cs;

    sparc_solaris_idle_mp_leave(env);
    /* Pairs with the barrier in helper_solaris_idle_mp() */
    smp_mb();
    halted = qatomic_read(&solaris_idle_mp_halted);
    if (!halted) {
        return;
    }
    /* More than one thread queued here: one for an idle CPU to take */
    steal = env->solaris_idle_nr &&
            be32_to_cpu(qatomic_read(env->solaris_idle_nr)) > 1;
    CPU_FOREACH(cs) {
        CPUSPARCState *e = cpu_env(cs);

        if (cs == self || !(halted & (1u << cs->cpu_index))) {
            continue;
        }
        if (be32_to_cpu(qatomic_read(e->solaris_idle_nr))) {
            BQL_LOCK_GUARD();
            solaris_idle_mp_kick(cs, "queued");
        } else if (steal) {
            BQL_LOCK_GUARD();
            solaris_idle_mp_kick(cs, "steal");
            steal = false;
        }
    }
}

void sparc_solaris_idle_mp_reset(CPUSPARCState *env)
{
    sparc_solaris_idle_mp_leave(env);
    env->solaris_idle_mp_timeout = SOLARIS_IDLE_MP_NONE;
    env->solaris_idle_nr = NULL;
    env->solaris_idle_va = 0;
}

/* Interrupts are enabled at level 0 and none is pending */
static bool solaris_idle_mp_ready(CPUSPARCState *env)
{
    if (env->psrpil ||
        cpu_test_interrupt(env_cpu(env), CPU_INTERRUPT_HARD)) {
        return false;
    }
#ifdef TARGET_SPARC64
    /* nor an interrupt vector or a soft interrupt */
    return (env->pstate & PS_IE) && !env->tl &&
           !(env->ivec_status & 0x20) && !env->softint && !env->pil_in;
#else
    return env->psret;
#endif
}

/*
 * Solaris is at the call of disp_getwork in the multiprocessor idle loop.
 * Halt until there is work, the next interrupt or the timer, and go on at
 * the call then.
 */
void HELPER(solaris_idle_mp)(CPUSPARCState *env, target_ulong pc,
                             target_ulong nrunnable)
{
    CPUState *cs = env_cpu(env);
    uint32_t *nr;

    sparc_solaris_idle_mp_leave(env);
    if (cs->cpu_index >= 32) {
        return;
    }
    if (!solaris_idle_mp_ready(env)) {
        return;
    }
    nr = sparc_solaris_idle_host(env, nrunnable);
    if (!nr || be32_to_cpu(qatomic_read(nr))) {
        return;
    }
    if (!solaris_idle_mp_polled(env)) {
        return;
    }

    if (!env->solaris_idle_timer) {
        env->solaris_idle_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                               solaris_idle_mp_timer, cs);
    }
    qatomic_set(&env->solaris_idle_kick, false);
    qatomic_set(&env->solaris_idle_mp_halted, true);
    qatomic_or(&solaris_idle_mp_halted, 1u << cs->cpu_index);
    /*
     * Full barrier, pairs with the one in sparc_solaris_idle_mp_poke(): a
     * CPU that queues work from now on sees this one in the mask, or this
     * one sees its disp_nrunnable below.
     */
    smp_mb();
    if (be32_to_cpu(qatomic_read(nr))) {
        sparc_solaris_idle_mp_leave(env);
        return;
    }
    timer_mod(env->solaris_idle_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SOLARIS_IDLE_MP_NS);

    trace_sparc_solaris_idle_mp(cs->cpu_index, pc);
    env->pc = pc;
    env->npc = pc + 4;
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}
