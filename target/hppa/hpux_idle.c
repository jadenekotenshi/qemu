/*
 * HP-UX 9.05, 10.20, 11.00 and 11.11 on PA-RISC 1.1, and the 64-bit 11.11,
 * 11.23 and 11.31 on PA-RISC 2.0: halt idle vCPUs
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * An idle HP-UX spins in the scheduler's idle loop with interrupts enabled,
 * so every idle vCPU keeps a host core busy. This halts the vCPU instead,
 * until an interrupt comes or, with 10.20 on several CPUs, another vCPU
 * gives it work, which HP-UX does without an interrupt. The kernel of 9.05
 * has one CPU and its idle loop is simple, see helper_hpux9_idle(); 11.00
 * and 11.11 work like 10.20, see helper_hpux1100_idle() and
 * helper_hpux11_idle(). The 64-bit kernels have one simple helper for all,
 * helper_hpux64_idle(). The rest of this comment is about 10.20.
 *
 * The translator finds the loop by its instructions (gen_hpux_idle() in
 * translate.c; the B2352B kernel of 9 June 1996 is the only one known) and
 * calls helper_hpux_idle() in every round, after the tests of the stop and
 * interrupt-disable state. With r3 the per-processor structure (%cr24), r4
 * the processor number and dp the kernel's data pointer (%r27), a round
 * looks at:
 *
 *   dp[0x3070]            threads on the global queue
 *   r3[0x520], r3[0x524]  number of threads on the run queues of this
 *                         processor: the scheduler adds one with a plain
 *                         store when it queues a thread, with no interrupt.
 *                         The loop takes a thread when these counts allow
 *                         it; otherwise, every 20 us while they are not 0,
 *                         it locks the queues and looks. In a loop of fork
 *                         and exec most threads were found the second way.
 *   r3[0x9c]              a request for this processor
 *   dp[-0x1800 + 0x68]    the stop protocol
 *   dp[-0x1800 + 0x594]   starts the round again
 *   dp[-0x1800 + 0x598]   the owner: the number of the one idle processor
 *                         that scans the others (-1: nobody; the first one
 *                         to finish a round takes it, and any processor that
 *                         takes a thread frees it). It takes a thread from
 *                         the queue of a processor that runs another one:
 *                         r[j][0x520] > 0 and r[j][0x10c] != -1.
 *
 * The helper halts the vCPU only when none of these has work for it, and
 * only the owner looks at the other queues. A halted vCPU does not poll, so
 * it has to be woken when that changes, or it sees the work at its next
 * clock tick, 10 ms later (a loop of 800 runs of /usr/bin/true took 8 s
 * instead of 1.4 s): the translator finds the two stores of the scheduler
 * that queue a thread (gen_hpux_idle() again) and calls helper_hpux_bell()
 * after them, which wakes the vCPU that waits for that queue and, if there
 * is none, the owner. The wake-up is a flag that hppa_cpu_has_work() reads.
 *
 * Waking a host thread takes longer than a gap in the work often lasts, so
 * the vCPU first spins on for some rounds, as KVM's halt polling does. With
 * none, that loop of 800 runs took 1.6 s. Between 16 and 64 rounds made no
 * difference to it. A spin that adapts to the wake-ups was no faster and kept
 * the idle guest busy. With 32 rounds an idle guest with four CPUs uses about
 * 3% of one host core, where it used 400% before.
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "accel/tcg/probe.h"
#include "exec/helper-proto.h"
#include "exec/icount.h"
#include "exec/tlb-flags.h"
#include "trace.h"

/*
 * Rounds of the idle loop in which the vCPU only looks, before it halts. An
 * interrupt or any other exception starts the count again. It counts rounds,
 * not time, so that a host that deschedules the vCPU thread for a while does
 * not keep it spinning.
 */
#define HPUX_IDLE_SPIN_ROUNDS   32

/* The per-processor structure (r3, %cr24) and what is in it */
#define PCPU_WORK_FLAG      0x09c
#define PCPU_THREAD         0x10c   /* -1 when no thread runs on it */
#define PCPU_RUNQ           0x518   /* r11 in the loop */
#define RUNQ_LEN_1          0x008   /* number of threads on the queues */
#define RUNQ_LEN_2          0x00c
#define PCPU_STRIDE         0x2ad8

/* The kernel's globals, relative to its data pointer (dp, r27) */
#define DP_GLOBAL_QUEUE     0x3070
#define DP_NCPU             (-0x2000 + 0x6e0)
#define DP_STOP_FLAG        (-0x1800 + 0x068)
#define DP_AGAIN_FLAG       (-0x1800 + 0x594)
#define DP_OWNER            (-0x1800 + 0x598)
#define DP_STEAL_FLAG       (-0x1800 + 0x5a0)
#define DP_PCPU_ARRAY       (-0x1800 + 0x6d4)

/*
 * Read a word of the kernel's data as the idle loop would, without raising
 * an exception: all these words are in RAM that the loop has just read.
 */
static bool hpux_idle_ld(CPUHPPAState *env, uint32_t off, uint32_t *val)
{
    vaddr gva = hppa_form_gva(env, env->sr[4 + (off >> 30)], off);
    void *host = NULL;
    int flags;

    if (off & 3) {
        return false;
    }
    flags = probe_access_flags(env, gva, 4, MMU_DATA_LOAD,
                               cpu_mmu_index(env_cpu(env), false), true,
                               &host, 0);
    if (!host || (flags & (TLB_INVALID_MASK | TLB_MMIO))) {
        return false;
    }
    *val = ldl_be_p(host);
    return true;
}

/*
 * Is the loop idle: nothing it would take within a few rounds, no interrupt
 * due, and every word readable? Anything unexpected counts as not idle.
 */
static bool hpux_idle_nothing_to_do(CPUHPPAState *env)
{
    CPUState *cs = env_cpu(env);
    uint32_t pcpu = env->gr[3];
    uint32_t id = env->gr[4];
    uint32_t dp = env->gr[27];
    uint32_t runq = pcpu + PCPU_RUNQ;
    uint32_t len1, len2, flag, owner;

    /*
     * HP-UX leaves a bit pending in EIRR for as long as a second, masked in
     * EIEM, and eval_interrupt() keeps CPU_INTERRUPT_HARD set meanwhile. Such
     * a bit cannot wake a halted vCPU: only the guest can unmask it. So look
     * at the bits that are pending and enabled, not at that flag.
     */
    if (icount_enabled() || !(env->psw & PSW_I) ||
        (qatomic_read(&env->cr[CR_EIRR]) & env->cr[CR_EIEM]) ||
        cpu_test_interrupt(cs, CPU_INTERRUPT_NMI) ||
        env->gr[11] != runq) {
        return false;
    }

    /*
     * Threads on the queues of this processor. One that the counts in the
     * loop do not give away is found by its look at the queues every 20 us,
     * while they are not empty.
     */
    if (!hpux_idle_ld(env, runq + RUNQ_LEN_1, &len1) ||
        !hpux_idle_ld(env, runq + RUNQ_LEN_2, &len2) || len1 || len2) {
        return false;
    }

    /* The flags, and the global queue */
    if (!hpux_idle_ld(env, pcpu + PCPU_WORK_FLAG, &flag) || flag ||
        !hpux_idle_ld(env, dp + DP_STOP_FLAG, &flag) || flag ||
        !hpux_idle_ld(env, dp + DP_AGAIN_FLAG, &flag) || flag ||
        !hpux_idle_ld(env, dp + DP_GLOBAL_QUEUE, &flag) || flag) {
        return false;
    }

    /*
     * The owner of the scan of the others (or the one that is about to be)
     * takes a thread from the queue of a processor that runs another one.
     */
    if (!hpux_idle_ld(env, dp + DP_OWNER, &owner)) {
        return false;
    }
    if (owner == id || owner == -1) {
        uint32_t n, base, steal;

        if (!hpux_idle_ld(env, dp + DP_NCPU, &n) ||
            !hpux_idle_ld(env, dp + DP_PCPU_ARRAY, &base) ||
            !hpux_idle_ld(env, dp + DP_STEAL_FLAG, &steal) || n > 64) {
            return false;
        }
        for (uint32_t j = 0; j < n; j++) {
            uint32_t other = base + j * PCPU_STRIDE;
            uint32_t len, thread;

            if (j == id) {
                continue;
            }
            if (!hpux_idle_ld(env, other + PCPU_RUNQ + RUNQ_LEN_1, &len) ||
                !hpux_idle_ld(env, other + PCPU_THREAD, &thread) ||
                ((int32_t)len > 0 && (thread != -1 || steal))) {
                return false;
            }
        }
    }
    return true;
}

/*
 * Halt the vCPU of an idle loop that @nothing_to_do has found idle in more
 * than HPUX_IDLE_SPIN_ROUNDS rounds in a row, until the next interrupt or
 * bell. A bell names the processor structure @pcpu, and @id is the number
 * that the owner of the scan of the others' queues has.
 */
static void hpux_idle_halt(CPUHPPAState *env,
                           bool (*nothing_to_do)(CPUHPPAState *),
                           uint32_t pcpu, uint32_t id)
{
    HPPACPU *cpu = env_archcpu(env);
    CPUState *cs = env_cpu(env);

    if (!cpu->hpux_idle) {
        return;
    }

    /* The vCPU runs, so there is nobody to wake */
    if (qatomic_read(&cpu->hpux_idle_pcpu)) {
        qatomic_set(&cpu->hpux_idle_pcpu, 0);
        qatomic_set(&cpu->hpux_idle_wake, false);
    }

    if (cpu->hpux_idle_ints != cpu->hpux_idle_seen) {
        cpu->hpux_idle_seen = cpu->hpux_idle_ints;
        cpu->hpux_idle_rounds = 0;
    }
    if (!nothing_to_do(env)) {
        cpu->hpux_idle_rounds = 0;
        return;
    }
    if (++cpu->hpux_idle_rounds <= HPUX_IDLE_SPIN_ROUNDS) {
        return;
    }

    /*
     * Tell the vCPUs that queue threads which processor this one waits for,
     * then look once more. A thread queued from now on is either seen by the
     * look or wakes the vCPU: the other side stores the queue length first
     * and looks here second, this side the other way round, with a barrier
     * in between (qatomic_xchg() is one).
     */
    qatomic_set(&cpu->hpux_idle_id, id);
    qatomic_set(&cpu->hpux_idle_pcpu, pcpu);
    if (qatomic_xchg(&cpu->hpux_idle_wake, false) || !nothing_to_do(env)) {
        qatomic_set(&cpu->hpux_idle_pcpu, 0);
        return;
    }

    trace_hppa_hpux_idle(cs->cpu_index, env->iaoq_f);
    cs->halted = 1;
    HELPER(excp)(env, EXCP_HALTED);
}

/*
 * The idle loop of 10.20 has come to the check of its run queue. Halt the
 * vCPU until the next interrupt or bell, if there is nothing to do.
 */
void HELPER(hpux_idle)(CPUHPPAState *env)
{
    hpux_idle_halt(env, hpux_idle_nothing_to_do, env->gr[3], env->gr[4]);
}

/*
 * The idle loop of the HP-UX 9.05 kernel (loop_till_process_found_to_run()):
 * with interrupts on, it adds up the four run queue counts of mpproc_info
 * (r4 to r7 point at it, the counts are at @runq, @runq + 4, + 8 and + 12:
 * 0x10c in the kernel of the CD, 0x194 in a kernel built with the patches of
 * July 1997), calls check_watchdog() and starts again until the sum is not
 * 0. The one
 * thing check_watchdog() does is to look at EIRR bit 28, one of the bits that
 * the idle loop keeps masked in EIEM (it is 0x8 in the register): it
 * runs a soft interrupt that is posted there. Nothing else gives the loop work
 * but an interrupt, as there is one CPU: a handler queues the process.
 */
#define HPUX9_EIRR_POLLED   0x00000008

static bool hpux9_idle_nothing_to_do(CPUHPPAState *env, uint32_t runq)
{
    CPUState *cs = env_cpu(env);
    uint32_t count;

    /* An interrupt it could take, or the soft interrupt that it polls for */
    if (icount_enabled() || !(env->psw & PSW_I) ||
        (qatomic_read(&env->cr[CR_EIRR]) &
         (env->cr[CR_EIEM] | HPUX9_EIRR_POLLED)) ||
        cpu_test_interrupt(cs, CPU_INTERRUPT_NMI)) {
        return false;
    }

    for (int i = 0; i < 4; i++) {
        if (!hpux_idle_ld(env, (uint32_t)env->gr[4 + i] + runq + 4 * i,
                          &count) || count) {
            return false;
        }
    }
    return true;
}

/*
 * The idle loop has come to the sum of the run queue counts. Halt the vCPU
 * until the next interrupt, if there is nothing to do.
 */
void HELPER(hpux9_idle)(CPUHPPAState *env, uint32_t runq)
{
    HPPACPU *cpu = env_archcpu(env);
    CPUState *cs = env_cpu(env);

    if (!cpu->hpux_idle) {
        return;
    }

    /* The vCPU runs, it does not wait: see hppa_cpu_has_work() */
    qatomic_set(&cpu->hpux_idle_pcpu, 0);

    if (cpu->hpux_idle_ints != cpu->hpux_idle_seen) {
        cpu->hpux_idle_seen = cpu->hpux_idle_ints;
        cpu->hpux_idle_rounds = 0;
    }
    if (!hpux9_idle_nothing_to_do(env, runq)) {
        cpu->hpux_idle_rounds = 0;
        return;
    }
    if (++cpu->hpux_idle_rounds <= HPUX_IDLE_SPIN_ROUNDS) {
        return;
    }

    /*
     * Say that the vCPU waits (any value but 0, and no processor structure of
     * 10.20 has the address 1), so that it wakes only for an interrupt it can
     * take, and look once more: an interrupt that came in between has set
     * CPU_INTERRUPT_HARD, which counts from now on.
     */
    qatomic_set(&cpu->hpux_idle_pcpu, 1);
    smp_mb();
    if (!hpux9_idle_nothing_to_do(env, runq)) {
        qatomic_set(&cpu->hpux_idle_pcpu, 0);
        return;
    }

    trace_hppa_hpux_idle(cs->cpu_index, env->iaoq_f);
    cs->halted = 1;
    HELPER(excp)(env, EXCP_HALTED);
}

/*
 * The idle loop of the HP-UX 11.11 kernel (pset_idle_loop(); the kernel of
 * LEMU's 11i v1 kit, whose scheduler files come from the patches PHKL_30033
 * and PHKL_30037 of December 2003; see hpux11_idle_loop[] in translate.c).
 * With interrupts on, a round looks at the real-time queues of the processor
 * set and of the kernel daemons, at two requests and at the run queue of this
 * processor, and the owner of the scan at the run queues of the others. With
 * r3 the number of the processor, r5 its run queue (%tr0 + 0x674), r7 the
 * second half of its per-processor structure (%tr0 + 0x2000) and dp the
 * kernel's data pointer:
 *
 *   r5[0x8] to r5[0x14]   threads on the run queue of this processor
 *   r7[0xa6c]             the processor set; set[0x24] is its real-time queue
 *   dp[0x34b6c]           the real-time queue of the kernel daemons
 *   q[0x20]               threads on the real-time queue q
 *   r7[0xa70]             not 0 while the processor is in the set
 *   r7[0xaa4]             1 while the loop goes on
 *   r7[0xaa8], r7[0xaac]  requests
 *   set[0xa0]             the owner of the scan: the number of the one idle
 *                         processor of the set that looks at the others (-1:
 *                         nobody; the first one to get there takes it). It
 *                         takes a thread from the queue of one that runs
 *                         another: [%tr0 + 0x67c] > 0, [%tr0 + 0x10c] != -1.
 *
 * As on 10.20, a processor gets work from another without an interrupt
 * (send_interrupt() only stops and syncs them): _setrq() adds one to a count
 * of the processor's run queue, or to the count of a real-time queue. The
 * translator finds these three stores and calls helper_hpux11_bell() after
 * each. The words below must have the values they have in the idle loop, or
 * the vCPU spins on.
 */
#define HPUX11_RUNQ         0x674   /* in the per-processor structure */
#define HPUX11_RUNQ_COUNTS  0x008   /* in the run queue: four counts */
#define HPUX11_THREAD       0x10c   /* -1 when the processor runs no thread */
#define HPUX11_HI           0x2000  /* the second half (r7) */
#define HPUX11_ACTIVE       0xa10   /* in it: 1 when the owner may look */
#define HPUX11_PSET         0xa6c   /* the processor set */
#define HPUX11_IN_PSET      0xa70
#define HPUX11_LOOP_ON      0xaa4
#define HPUX11_REQUEST_1    0xaa8
#define HPUX11_REQUEST_2    0xaac
#define HPUX11_STRIDE       0x2ad0  /* from one processor to the next */
#define HPUX11_PSET_OWNER   0x0a0   /* in a processor set */
#define HPUX11_PSET_RTQ     0x024
#define HPUX11_RTQ_COUNT    0x020   /* in a real-time queue */
#define HPUX11_DP_KD_RTQ    0x34b6c             /* kerndaemon_rtsched_infop */
#define HPUX11_DP_PCPU      (-0x3800 + 0x128)   /* mpproc_info */
#define HPUX11_DP_NCPU      (-0x3800 + 0x12c)   /* nmpinfo */
#define HPUX11_DP_NO_SCAN   (-0x2000 + 0x180)   /* no_other_runqs */
#define HPUX11_DP_RUN_AS_UP (-0x2000 + 0x18c)   /* run_as_up */

static bool hpux11_idle_nothing_to_do(CPUHPPAState *env)
{
    CPUState *cs = env_cpu(env);
    uint32_t id = env->gr[3];
    uint32_t runq = env->gr[5];
    uint32_t hi = env->gr[7];
    uint32_t dp = env->gr[27];
    uint32_t pset, q, val, owner, n, base, up;

    if (icount_enabled() || !(env->psw & PSW_I) ||
        (qatomic_read(&env->cr[CR_EIRR]) & env->cr[CR_EIEM]) ||
        cpu_test_interrupt(cs, CPU_INTERRUPT_NMI)) {
        return false;
    }

    /* Threads on the run queue of this processor */
    for (int i = 0; i < 4; i++) {
        if (!hpux_idle_ld(env, runq + HPUX11_RUNQ_COUNTS + 4 * i, &val) ||
            val) {
            return false;
        }
    }

    /* The loop goes on, no request, nothing on the real-time queues */
    if (!hpux_idle_ld(env, hi + HPUX11_IN_PSET, &val) || !val ||
        !hpux_idle_ld(env, hi + HPUX11_LOOP_ON, &val) || val != 1 ||
        !hpux_idle_ld(env, hi + HPUX11_REQUEST_1, &val) || val ||
        !hpux_idle_ld(env, hi + HPUX11_REQUEST_2, &val) || val ||
        !hpux_idle_ld(env, hi + HPUX11_PSET, &pset) ||
        !hpux_idle_ld(env, pset + HPUX11_PSET_RTQ, &q) ||
        !hpux_idle_ld(env, q + HPUX11_RTQ_COUNT, &val) || val ||
        !hpux_idle_ld(env, dp + HPUX11_DP_KD_RTQ, &q) ||
        !hpux_idle_ld(env, q + HPUX11_RTQ_COUNT, &val) || val) {
        return false;
    }

    /*
     * The owner of the scan (or the one that is about to be) takes a thread
     * from the queue of a processor of the set that runs another one.
     */
    if (!hpux_idle_ld(env, pset + HPUX11_PSET_OWNER, &owner) ||
        !hpux_idle_ld(env, dp + HPUX11_DP_NO_SCAN, &val)) {
        return false;
    }
    if ((owner != id && owner != -1) || val) {
        return true;
    }
    if (!hpux_idle_ld(env, dp + HPUX11_DP_NCPU, &n) ||
        !hpux_idle_ld(env, dp + HPUX11_DP_PCPU, &base) ||
        !hpux_idle_ld(env, dp + HPUX11_DP_RUN_AS_UP, &up) || n > 64) {
        return false;
    }
    for (uint32_t j = 0; j < n; j++) {
        uint32_t other = base + j * HPUX11_STRIDE;
        uint32_t len, thread;

        if (j == id) {
            continue;
        }
        if (!hpux_idle_ld(env, other, &val)) {
            return false;
        }
        if (!val) {
            continue;
        }
        if (!hpux_idle_ld(env, other + HPUX11_HI + HPUX11_PSET, &val) ||
            val != pset ||
            !hpux_idle_ld(env, other + HPUX11_HI + HPUX11_LOOP_ON, &val) ||
            val != 1 ||
            !hpux_idle_ld(env, other + HPUX11_HI + HPUX11_ACTIVE, &val) ||
            val != 1) {
            continue;
        }
        if (!hpux_idle_ld(env, other + HPUX11_RUNQ + HPUX11_RUNQ_COUNTS,
                          &len) ||
            !hpux_idle_ld(env, other + HPUX11_THREAD, &thread) ||
            ((int32_t)len > 0 && (thread != -1 || up))) {
            return false;
        }
    }
    return true;
}

/* The idle loop of 11.11 is at the top of a round: halt the vCPU there */
void HELPER(hpux11_idle)(CPUHPPAState *env)
{
    hpux_idle_halt(env, hpux11_idle_nothing_to_do,
                   env->gr[7] - HPUX11_HI, env->gr[3]);
}

/*
 * The idle loop of the HP-UX 11.00 kernel (idle() in the kernel of LEMU's
 * 11.00 kit: B.11.00 with the Quality Pack of March 2004; see
 * hpux1100_idle_loop[] in translate.c) works like the one of 10.20. With
 * interrupts on, a round looks at a request to stop this processor, at the
 * real-time queue, at the run queue of this processor and at some flags, and
 * the owner of the scan at the run queues of the others. With r4 the number
 * of the processor, r7 its run queue (%cr24 + 0x65c) and dp the kernel's data
 * pointer:
 *
 *   r7[0x8], r7[0x10]     threads on the run queue: not bound to this
 *                         processor, and bound to it
 *   r7[0xc], r7[0x14]     how many of these have thread[0xdc] set. When they
 *                         are all there is, the loop looks at the queue only
 *                         every asema_my_wait ticks of %cr16.
 *   %cr24[0x29f8]         2: a request to stop this processor
 *   %cr24[0xd8]           with ivt_intercept_allocated (dp[-0xd88]): a call
 *                         to make
 *   dp[0x2a2c0]           threads on the real-time queue (rtsched_info)
 *   dp[-0x2000 + 0x4f8]   system_in_reboot
 *   dp[-0x2000 + 0xec]    run_as_up: the other processors wait for the
 *                         first one, which takes threads from all queues
 *   dp[-0x2000 + 0xd8]    no_other_runqs: no scan of the others
 *   dp[-0x2000 + 0xf4]    candidate_idle_spu, the owner of the scan: the
 *                         number of the one idle processor that looks at the
 *                         others (-1: nobody; the first one to get there
 *                         takes it). It takes a thread from the queue of one
 *                         that runs another: r7[0x8] > 0 and %cr24[0x10c]
 *                         != -1 there (mpproc_info + 0x2a40 * its number).
 *
 * As on 10.20, a processor gets work from another without an interrupt:
 * _setrq() adds one to a count of the processor's run queue, or to the count
 * of the real-time queue. The translator finds these four stores and calls
 * helper_hpux1100_bell() after each.
 */
#define HPUX1100_RUNQ         0x65c   /* in the per-processor structure */
#define HPUX1100_RUNQ_COUNTS  0x008   /* in the run queue: four counts */
#define HPUX1100_CALL         0x0d8
#define HPUX1100_THREAD       0x10c   /* -1 when it runs no thread */
#define HPUX1100_STOP         0x29f8  /* 2: a request to stop */
#define HPUX1100_STRIDE       0x2a40  /* from one processor to the next */
#define HPUX1100_DP_RTQ       0x2a2c0           /* rtsched_info */
#define HPUX1100_DP_INTERCEPT (-0xd88)          /* ivt_intercept_allocated */
#define HPUX1100_DP_NO_SCAN   (-0x2000 + 0x0d8) /* no_other_runqs */
#define HPUX1100_DP_RUN_AS_UP (-0x2000 + 0x0ec) /* run_as_up */
#define HPUX1100_DP_OWNER     (-0x2000 + 0x0f4) /* candidate_idle_spu */
#define HPUX1100_DP_PCPU      (-0x2000 + 0x38c) /* mpproc_info */
#define HPUX1100_DP_NCPU      (-0x2000 + 0x394) /* runningprocs */
#define HPUX1100_DP_REBOOT    (-0x2000 + 0x4f8) /* system_in_reboot */

static bool hpux1100_idle_nothing_to_do(CPUHPPAState *env)
{
    CPUState *cs = env_cpu(env);
    uint32_t id = env->gr[4];
    uint32_t runq = env->gr[7];
    uint32_t pcpu = runq - HPUX1100_RUNQ;
    uint32_t dp = env->gr[27];
    uint32_t val, call, up, owner, n, base;

    if (icount_enabled() || !(env->psw & PSW_I) ||
        (qatomic_read(&env->cr[CR_EIRR]) & env->cr[CR_EIEM]) ||
        cpu_test_interrupt(cs, CPU_INTERRUPT_NMI)) {
        return false;
    }

    /* Threads on the run queue of this processor */
    for (int i = 0; i < 4; i++) {
        if (!hpux_idle_ld(env, runq + HPUX1100_RUNQ_COUNTS + 4 * i, &val) ||
            val) {
            return false;
        }
    }

    /*
     * No request, no call to make, nothing on the real-time queue, no reboot,
     * and no wait for the first processor
     */
    if (!hpux_idle_ld(env, pcpu + HPUX1100_STOP, &val) || val == 2 ||
        !hpux_idle_ld(env, pcpu + HPUX1100_CALL, &call) ||
        !hpux_idle_ld(env, dp + HPUX1100_DP_INTERCEPT, &val) ||
        (call && val) ||
        !hpux_idle_ld(env, dp + HPUX1100_DP_RTQ, &val) || val ||
        !hpux_idle_ld(env, dp + HPUX1100_DP_REBOOT, &val) || val ||
        !hpux_idle_ld(env, dp + HPUX1100_DP_RUN_AS_UP, &up) || (id && up)) {
        return false;
    }

    /*
     * The owner of the scan (or the one that is about to be) takes a thread
     * from the queue of a processor that runs another one.
     */
    if (!hpux_idle_ld(env, dp + HPUX1100_DP_OWNER, &owner) ||
        !hpux_idle_ld(env, dp + HPUX1100_DP_NO_SCAN, &val)) {
        return false;
    }
    if ((owner != id && owner != -1) || val) {
        return true;
    }
    if (!hpux_idle_ld(env, dp + HPUX1100_DP_NCPU, &n) ||
        !hpux_idle_ld(env, dp + HPUX1100_DP_PCPU, &base) || n > 64) {
        return false;
    }
    for (uint32_t j = 0; j < n; j++) {
        uint32_t other = base + j * HPUX1100_STRIDE;
        uint32_t len, thread;

        if (j == id) {
            continue;
        }
        if (!hpux_idle_ld(env, other + HPUX1100_RUNQ + HPUX1100_RUNQ_COUNTS,
                          &len) ||
            !hpux_idle_ld(env, other + HPUX1100_THREAD, &thread) ||
            ((int32_t)len > 0 && (thread != -1 || up))) {
            return false;
        }
    }
    return true;
}

/* The idle loop of 11.00 is at the top of a round: halt the vCPU there */
void HELPER(hpux1100_idle)(CPUHPPAState *env)
{
    hpux_idle_halt(env, hpux1100_idle_nothing_to_do,
                   env->gr[7] - HPUX1100_RUNQ, env->gr[4]);
}

/*
 * The idle loops of the 64-bit kernels of HP-UX 11.11, 11.23 and 11.31 (see
 * hpux64_idle_1111 and the others in translate.c) run with interrupts on,
 * and the translator calls this once in each round. On one CPU nothing but
 * an interrupt gives such a loop work: a handler queues the thread. So the
 * vCPU halts after HPUX_IDLE_SPIN_ROUNDS rounds without an interrupt, until
 * the next one. The loops of 11.23 and 11.31 also look at the interval
 * timer, to do some work after a while: they do it when the vCPU wakes, at
 * the next clock tick at the latest. With several CPUs, a thread that one
 * CPU queues for another that halts here waits up to a clock tick (10 ms):
 * there is no bell for these kernels yet.
 */
static bool hpux64_idle_nothing_to_do(CPUHPPAState *env)
{
    CPUState *cs = env_cpu(env);

    return !icount_enabled() && (env->psw & PSW_I) &&
           !(qatomic_read(&env->cr[CR_EIRR]) & env->cr[CR_EIEM]) &&
           !cpu_test_interrupt(cs, CPU_INTERRUPT_NMI);
}

/*
 * The idle loop of a 64-bit kernel is at the top of a round. Halt the vCPU
 * until the next interrupt, if there is nothing to do. It waits for no
 * processor structure: 1 is none, as in helper_hpux9_idle().
 */
void HELPER(hpux64_idle)(CPUHPPAState *env)
{
    hpux_idle_halt(env, hpux64_idle_nothing_to_do, 1, -1);
}

/* Wake the vCPU @cs, if it waits for work and nobody has woken it yet */
static bool hpux_idle_kick(CPUState *me, CPUState *cs)
{
    HPPACPU *cpu = HPPA_CPU(cs);
    uint32_t waits = qatomic_read(&cpu->hpux_idle_pcpu);

    if (!waits || qatomic_cmpxchg(&cpu->hpux_idle_pcpu, waits, 0) != waits) {
        return false;
    }

    /* The flag and the signal go together, as for any wake-up of a vCPU */
    BQL_LOCK_GUARD();

    trace_hppa_hpux_bell(me->cpu_index, cs->cpu_index, waits);
    qatomic_set(&cpu->hpux_idle_wake, true);
    qemu_cpu_kick(cs);
    return true;
}

/*
 * Wake the vCPU that waits for work for the processor structure @pcpu or,
 * with @all, every vCPU that waits. Return whether one woke.
 */
static bool hpux_bell_waiters(CPUState *me, uint32_t pcpu, bool all)
{
    CPUState *cs;
    bool woke = false;

    CPU_FOREACH(cs) {
        if (cs != me &&
            (all || qatomic_read(&HPPA_CPU(cs)->hpux_idle_pcpu) == pcpu)) {
            woke |= hpux_idle_kick(me, cs);
        }
    }
    return woke;
}

/*
 * Wake the vCPU of the idle processor number @owner, the owner of the scan
 * of the others' queues, or any idle one if there is no owner (-1).
 */
static void hpux_bell_owner(CPUState *me, uint32_t owner)
{
    CPUState *cs;

    CPU_FOREACH(cs) {
        if (cs != me &&
            (owner == -1 ||
             qatomic_read(&HPPA_CPU(cs)->hpux_idle_id) == owner) &&
            hpux_idle_kick(me, cs)) {
            return;
        }
    }
}

/*
 * The scheduler has just queued a thread on a run queue of the processor
 * structure r24 - 0x518, which is how it gives work to an idle processor:
 * there is no interrupt. Wake the vCPU that waits for that processor. If
 * there is none, the processor runs another thread, and the idle processor
 * that owns the scan of the others' queues has to take the new thread: wake
 * that one.
 */
void HELPER(hpux_bell)(CPUHPPAState *env, target_ulong r24)
{
    uint32_t pcpu = (uint32_t)r24 - PCPU_RUNQ;
    CPUState *me = env_cpu(env);
    uint32_t owner;

    /*
     * The store of the queue length comes before this, the loads of the
     * waiting vCPUs' state after it. This pairs with the store of
     * hpux_idle_pcpu followed by qatomic_xchg() in helper_hpux_idle(), which
     * comes before the idle loop's load of the queue length.
     */
    smp_mb();

    if (hpux_bell_waiters(me, pcpu, false) ||
        !hpux_idle_ld(env, (uint32_t)env->gr[27] + DP_OWNER, &owner)) {
        return;
    }
    hpux_bell_owner(me, owner);
}

/*
 * _setrq() of HP-UX 11.11 has just queued a thread: on the run queue @q of a
 * processor (its structure + 0x674) or, with @rt, on the real-time queue @q
 * of a processor set. Wake the vCPU that waits for that processor. If there
 * is none, the processor runs another thread, and the owner of the scan of
 * its set has to take the new one: wake that one. Any processor of the set
 * takes a thread from its real-time queue: wake them all.
 */
void HELPER(hpux11_bell)(CPUHPPAState *env, target_ulong q, uint32_t rt)
{
    uint32_t pcpu = (uint32_t)q - HPUX11_RUNQ;
    CPUState *me = env_cpu(env);
    uint32_t pset, owner;

    /* The order of the stores and loads: see helper_hpux_bell() */
    smp_mb();

    if (hpux_bell_waiters(me, pcpu, rt) || rt ||
        !hpux_idle_ld(env, pcpu + HPUX11_HI + HPUX11_PSET, &pset) ||
        !hpux_idle_ld(env, pset + HPUX11_PSET_OWNER, &owner)) {
        return;
    }
    hpux_bell_owner(me, owner);
}

/*
 * _setrq() of HP-UX 11.00 has just queued a thread: on the run queue @q of a
 * processor (its structure + 0x65c) or, with @rt, on the real-time queue.
 * Wake the vCPU that waits for that processor. If there is none, the
 * processor runs another thread, and the owner of the scan has to take the
 * new one: wake that one. Any processor takes a thread from the real-time
 * queue: wake them all.
 */
void HELPER(hpux1100_bell)(CPUHPPAState *env, target_ulong q, uint32_t rt)
{
    uint32_t pcpu = (uint32_t)q - HPUX1100_RUNQ;
    CPUState *me = env_cpu(env);
    uint32_t owner;

    /* The order of the stores and loads: see helper_hpux_bell() */
    smp_mb();

    if (hpux_bell_waiters(me, pcpu, rt) || rt ||
        !hpux_idle_ld(env, (uint32_t)env->gr[27] + HPUX1100_DP_OWNER,
                      &owner)) {
        return;
    }
    hpux_bell_owner(me, owner);
}

/*
 * Called at the start of each round of the counting loop in calibrate_cr16()
 * of the X server, see hpux_x11_calibrate[] in translate.c. The server wants
 * to see at least a millisecond go by in the round; a real CPU of that time
 * needs 6, ours less than 1. Wait a while: the timer of the guest keeps going
 * and, being whole milliseconds, the round then measures about the time it
 * took, so the server learns the frequency of the timer to within a few
 * percent. The 6 rounds add up to 0.12 seconds of waiting, once per start of
 * the server.
 */
#define HPUX_X11_PACE_US 20000

void HELPER(hpux_x11_pace)(CPUHPPAState *env)
{
    CPUState *cs = env_cpu(env);

    trace_hppa_hpux_pace(cs->cpu_index);
    g_usleep(HPUX_X11_PACE_US);
}
