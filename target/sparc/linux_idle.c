/*
 * Linux 2.2 to 2.6 on sun4m: halt the CPU in the idle loop
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen <hc@wsh.no>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * Linux 2.2 never halts a sun4m CPU: it has no driver for the APC power
 * management register (apc_swift_idle() came with 2.4). With one CPU its
 * idle task (pid 0) enters sys_idle() through the idle system call and
 * stays there, at interrupt level 0:
 *
 *   for (;;) {
 *       if (ARCH_SUN4C_SUN4)
 *           ...                              the sun4c fault-rate check
 *       check_pgt_cache();
 *       schedule();                          <- the translator's hook
 *   }
 *
 * schedule() runs the scheduler task queue (tq_scheduler) and the pending
 * bottom halves, then picks a task; with nothing runnable it picks the
 * idle task again and returns. So the loop spins and keeps a host core
 * busy.
 *
 * Linux 2.4 and 2.6 halt through the APC (pm_idle = apc_swift_idle) on a
 * machine that has one. Where pm_idle stays NULL (no APC, as on the
 * SPARCstation LX and the real SPARCstation 10 and 20, or "apc=noidle"),
 * cpu_idle() spins too:
 *
 *   for (;;) {
 *       if (ARCH_SUN4C_SUN4)
 *           ...
 *       while (!need_resched && pm_idle)     2.6.18: while (!need_resched())
 *           (*pm_idle)();                            cpu_relax();  <- hook
 *       schedule();                          <- the translator's hook
 *       check_pgt_cache();
 *   }
 *
 * need_resched is the task's need_resched word in 2.4 and the
 * TIF_NEED_RESCHED bit of the thread_info flags in 2.6; %g6 points to the
 * task (2.2, 2.4) or its thread_info (2.6). 2.4 and 2.6.8 call schedule()
 * again and again, 2.6.18 spins on the flag before it.
 *
 * The translator finds these loops by their words (gen_linux_idle() and
 * gen_linux_idle_spin() in translate.c; the top of the loop is on another
 * page in Red Hat 6.2's kernel):
 *
 * - Linux 2.2: the call of schedule() in sys_idle(), and the addresses of
 *   tq_scheduler, bh_active and bh_mask by the words at the start of
 *   schedule() (sparc_linux_idle_schedule() below). helper_linux_idle()
 *   halts the CPU until the next interrupt when interrupts are enabled at
 *   level 0, none is pending, the idle task's need_resched is 0,
 *   tq_scheduler is empty and no unmasked bottom half is pending: then
 *   schedule() would only pick the idle task again.
 * - Linux 2.4 and 2.6.8: the call of schedule() in cpu_idle() that the
 *   need_resched test before it branches to; helper_linux_idle_resched()
 *   halts when need_resched (the word, or its bit, at %g6 + the test's
 *   offset) is 0 and interrupts are enabled at level 0 with none pending.
 *   These kernels run no task queue or bottom half in schedule(): softirqs
 *   run on the way back from the interrupt that raised them, or in
 *   ksoftirqd, which needs a wake-up like any task.
 * - Linux 2.6.18: the loop "ld [%g6 + off], %r; btst bit, %r; be .-8; nop"
 *   itself, with the same helper and the same test. It only waits for the
 *   bit, so halting it until the next interrupt changes nothing but the
 *   time the host spends in it.
 *
 * On a machine with one CPU only an interrupt handler can change that.
 * Waking a task (wake_up_process() -> reschedule_idle() in 2.2 and 2.4,
 * try_to_wake_up() -> resched_task() in 2.6) sets the idle task's
 * need_resched, as any task is better than the idle task, and nothing
 * clears it before the next schedule(). In 2.2 bottom halves marked by an
 * interrupt run on the way back from it (ret_trap_entry); one marked while
 * they run waits in bh_active for schedule() or the next interrupt, so the
 * helper looks at it. The board turns this on only for one CPU.
 *
 * The CPU goes on at the hooked instruction after the interrupt (the clock
 * ticks at 100 Hz), so schedule() runs, and with it everything the
 * interrupt left.
 *
 * As in sunos_idle.c, the loop spins on for 100 us before the first halt,
 * as a disk request often completes that soon.
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "accel/tcg/cpu-loop.h"
#include "exec/cpu-common.h"
#include "exec/helper-proto.h"
#include "qemu/rcu.h"
#include "system/memory.h"
#include "trace.h"

/*
 * Spin on for this long after the loop first found no work. A round that
 * comes more than LINUX_IDLE_GAP_NS after the one before means that the
 * guest left the loop between them.
 */
#define LINUX_IDLE_POLL_NS  (100 * SCALE_US)
#define LINUX_IDLE_GAP_NS   (20 * SCALE_US)

/*
 * need_resched is the sixth word of Linux 2.2's task_struct (the first
 * words are "hardcoded - don't touch" in <linux/sched.h>; the sparc trap
 * return code loads it at this offset), and %g6 holds the current task.
 */
#define LINUX_NEED_RESCHED  20

static bool linux_idle_polled(CPUSPARCState *env)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now - env->linux_idle_last > LINUX_IDLE_GAP_NS) {
        env->linux_idle_since = now;
    }
    env->linux_idle_last = now;
    return now - env->linux_idle_since >= LINUX_IDLE_POLL_NS;
}

/*
 * Read a 4-byte word of the kernel at addr, an instruction (code) or data;
 * false if it is not in RAM or ROM. A page table walk without side effects:
 * the TLB and the MMU's fault registers are left alone.
 */
static bool linux_idle_ldl(CPUSPARCState *env, target_ulong addr, bool code,
                           uint32_t *val)
{
    CPUState *cs = env_cpu(env);
    MemoryRegion *mr;
    hwaddr pa, xlat, len = 4;

    if (addr & 3) {
        return false;
    }
    if (code || (env->mmuregs[0] & MMU_E)) {
        /*
         * This tries an instruction fetch first, which boot mode takes
         * from the PROM, as the CPU fetches code there
         */
        pa = sparc_cpu_get_phys_addr_debug(cs, addr);
        if (pa == -1) {
            return false;
        }
    } else {
        /* MMU off: data addresses are physical */
        pa = addr;
    }
    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(cs->as, pa, &xlat, &len, false,
                                 MEMTXATTRS_UNSPECIFIED);
    if (!memory_region_is_ram(mr) || memory_region_is_ram_device(mr) ||
        len < 4) {
        return false;
    }
    *val = ldl_be_p(qemu_map_ram_ptr(mr->ram_block, xlat));
    return true;
}

/* An instruction of the kernel, for the translator; false if not in RAM/ROM */
bool sparc_linux_idle_code(CPUSPARCState *env, target_ulong addr,
                           uint32_t *insn)
{
    return linux_idle_ldl(env, addr, true, insn);
}

/*
 * The start of Linux 2.2's schedule() on sparc32, as gcc lays it out in Red
 * Hat 6.2's 2.2.14 kernels (egcs 1.1.2):
 *
 *        save  %sp, -frame, %sp
 *        sethi %hi(tq_scheduler), %a
 *        ld    [%a + lo], %x
 *        cmp   %x, 0                    if (tq_scheduler)
 *        bne   ...                          goto handle_tq_scheduler;
 *        ...                            the in_interrupt() check
 *        sethi %hi(bh_mask), %b
 *        sethi %hi(bh_active), %c
 *        ld    [%b + lo], %y
 *        ld    [%c + lo], %z
 *        andcc %y, %z, %g0              if (bh_mask & bh_active)
 *        bne   ...                          goto handle_bh;
 *
 * Debian's 2.2.19 and 2.2.20 (gcc 2.95, Debian 2.2 and 3.0) start with
 * __sti() after the save, and put one sethi of another register between the
 * load of tq_scheduler and its test:
 *
 *        save  %sp, -frame, %sp
 *        rd    %psr, %p                 __sti()
 *        nop; nop; nop
 *        andn  %p, 0xf00, %p
 *        wr    %p, %psr
 *        nop; nop; nop
 *        sethi %hi(tq_scheduler), %a
 *        ld    [%a + lo], %x
 *        sethi %hi(...), %s             (%s is not %x)
 *        cmp   %x, 0
 *        bne   ...
 *
 * Red Hat 6.0's 2.2.5 (egcs 1.1.2), an earlier schedule(), runs the task
 * queue inline (run_task_queue()) and calls do_bottom_half() inline, so
 * both tests branch past that code with be, and the bottom half test comes
 * after the inlined task queue, at word 46:
 *
 *        save  %sp, -frame, %sp
 *        sethi %hi(tq_scheduler), %a
 *        ld    [%a + lo], %x
 *        cmp   %x, 0                    if (tq_scheduler)
 *        be    ...                          run_task_queue(&tq_scheduler);
 *        ...                            the queue, in_interrupt()
 *        sethi %hi(bh_active), %b
 *        sethi %hi(bh_mask), %c
 *        ld    [%b + lo], %y
 *        ld    [%c + lo], %z
 *        andcc %y, %z, %g0              if (bh_mask & bh_active)
 *        be    ...                          do_bottom_half();
 *
 * Either branch is taken in both tests: the match is on the words that load
 * and test the variables, and it is only tried at the call of schedule() in
 * the idle loop the translator found (gen_linux_idle_22()). The bottom half
 * test comes within the first LINUX_SCHED_WORDS words.
 * Registers, offsets and addresses are left out of the match, the code
 * checks that the words use the registers consistently. Which of the two
 * bottom half words is bh_mask does not matter for the test.
 */
#define LINUX_SCHED_WORDS   64

#define INSN_RD(w)      extract32(w, 25, 5)
#define INSN_RS1(w)     extract32(w, 14, 5)
#define INSN_RS2(w)     extract32(w, 0, 5)
#define INSN_SIMM13(w)  sextract32(w, 0, 13)
#define NOP             0x01000000
/* save %sp, simm13, %sp */
#define IS_SAVE_SP(w)   (((w) & 0xffffe000) == 0x9de3a000)
/* sethi %hi(x), %rd, not a nop */
#define IS_SETHI(w)     (((w) & 0xc1c00000) == 0x01000000 && INSN_RD(w))
/* ld [%rs1 + simm13], %rd */
#define IS_LD_IMM(w)    (((w) & 0xc1f82000) == 0xc0002000)
/* cmp %rs1, 0 */
#define IS_CMP0(w)      (((w) & 0xfff83fff) == 0x80a02000)
/* andcc %rs1, %rs2, %g0 */
#define IS_ANDCC_G0(w)  (((w) & 0xfff83fe0) == 0x80880000)
/* bne disp22 or be disp22 */
#define IS_BNE_BE(w)    (((w) & 0xffc00000) == 0x12800000 || \
                         ((w) & 0xffc00000) == 0x02800000)
/* rd %psr, %rd */
#define IS_RDPSR(w)     (((w) & 0xc1ffffff) == 0x81480000)
/* andn %rs1, 0xf00, %rd */
#define IS_ANDN_PIL(w)  (((w) & 0xc1f83fff) == 0x80282f00)
/* wr %rs1, 0, %psr */
#define IS_WRPSR(w)     (((w) & 0xfff83fff) == 0x81882000)

/* The address that sethi %hi(x), %r and ld [%r + lo] make */
static target_ulong linux_sched_addr(uint32_t sethi, uint32_t ld)
{
    return (extract32(sethi, 0, 22) << 10) + INSN_SIMM13(ld);
}

/*
 * __sti() at w: rd %psr, %p; three nops; andn %p, 0xf00, %p; wr %p, %psr;
 * three nops. Its length in words, or 0.
 */
static int linux_sched_sti(const uint32_t *w)
{
    int p = INSN_RD(w[0]);

    if (!IS_RDPSR(w[0]) || w[1] != NOP || w[2] != NOP || w[3] != NOP ||
        !IS_ANDN_PIL(w[4]) || INSN_RD(w[4]) != p || INSN_RS1(w[4]) != p ||
        !IS_WRPSR(w[5]) || INSN_RS1(w[5]) != p ||
        w[6] != NOP || w[7] != NOP || w[8] != NOP) {
        return 0;
    }
    return 9;
}

/*
 * Recognise the start of schedule() at addr and take the addresses of
 * tq_scheduler and of the two bottom half words from it: vars[0] to [2].
 */
bool sparc_linux_idle_schedule(CPUSPARCState *env, target_ulong addr,
                               target_ulong *vars)
{
    uint32_t w[LINUX_SCHED_WORDS];
    int i, t;

    for (i = 0; i < LINUX_SCHED_WORDS; i++) {
        if (!linux_idle_ldl(env, addr + 4 * i, true, &w[i])) {
            return false;
        }
    }

    /* save; [__sti()]; sethi %hi(tq_scheduler), %a; ld [%a + lo], %x */
    if (!IS_SAVE_SP(w[0])) {
        return false;
    }
    t = 1 + linux_sched_sti(&w[1]);
    if (!IS_SETHI(w[t]) || !IS_LD_IMM(w[t + 1]) ||
        INSN_RS1(w[t + 1]) != INSN_RD(w[t])) {
        return false;
    }
    vars[0] = linux_sched_addr(w[t], w[t + 1]);
    /* [sethi %hi(...), %s;] cmp %x, 0; bne or be */
    i = t + 2;
    if (IS_SETHI(w[i]) && INSN_RD(w[i]) != INSN_RD(w[t + 1])) {
        i++;
    }
    if (!IS_CMP0(w[i]) || INSN_RS1(w[i]) != INSN_RD(w[t + 1]) ||
        !IS_BNE_BE(w[i + 1])) {
        return false;
    }

    /* sethi %b; sethi %c; ld [one], %y; ld [the other], %z; andcc; b(n)e */
    for (i += 2; i + 5 < LINUX_SCHED_WORDS; i++) {
        uint32_t s1 = w[i], s2 = w[i + 1], l1 = w[i + 2], l2 = w[i + 3];
        uint32_t a = w[i + 4];
        int b = INSN_RD(s1), c = INSN_RD(s2);

        if (!IS_SETHI(s1) || !IS_SETHI(s2) || b == c ||
            !IS_LD_IMM(l1) || !IS_LD_IMM(l2) ||
            !IS_ANDCC_G0(a) || !IS_BNE_BE(w[i + 5])) {
            continue;
        }
        /* The loads use one base each, and the andcc tests what they loaded */
        if (!((INSN_RS1(l1) == b && INSN_RS1(l2) == c) ||
              (INSN_RS1(l1) == c && INSN_RS1(l2) == b))) {
            continue;
        }
        if (INSN_RD(l1) == INSN_RD(l2) ||
            !((INSN_RS1(a) == INSN_RD(l1) && INSN_RS2(a) == INSN_RD(l2)) ||
              (INSN_RS1(a) == INSN_RD(l2) && INSN_RS2(a) == INSN_RD(l1)))) {
            continue;
        }
        /* The first load's base must still be what its sethi made */
        if (INSN_RD(l1) == INSN_RS1(l2)) {
            continue;
        }
        vars[1] = linux_sched_addr(INSN_RS1(l1) == b ? s1 : s2, l1);
        vars[2] = linux_sched_addr(INSN_RS1(l2) == b ? s1 : s2, l2);
        return true;
    }
    return false;
}

/* Interrupts are enabled at level 0 and none is pending */
static bool linux_idle_irq_quiet(CPUSPARCState *env)
{
    return env->psret && !env->psrpil &&
           !cpu_test_interrupt(env_cpu(env), CPU_INTERRUPT_HARD);
}

/* Halt until the next interrupt, and go on at pc then */
static G_NORETURN void linux_idle_halt(CPUSPARCState *env, target_ulong pc)
{
    CPUState *cs = env_cpu(env);

    trace_sparc_linux_idle(pc);
    env->pc = pc;
    env->npc = pc + 4;
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
    cpu_loop_exit(cs);
}

/*
 * Linux 2.2 is at the call of schedule() in its idle loop. Halt until the
 * next interrupt when schedule() has nothing to do, and go on at the call
 * then.
 */
void HELPER(linux_idle)(CPUSPARCState *env, target_ulong pc,
                        target_ulong task, target_ulong tq,
                        target_ulong bh1, target_ulong bh2)
{
    uint32_t val, val2;

    if (!linux_idle_irq_quiet(env)) {
        return;
    }
    /* No task woken, no queued task and no bottom half to run */
    if (!linux_idle_ldl(env, task + LINUX_NEED_RESCHED, false, &val) || val ||
        !linux_idle_ldl(env, tq, false, &val) || val ||
        !linux_idle_ldl(env, bh1, false, &val) ||
        !linux_idle_ldl(env, bh2, false, &val2) || (val & val2)) {
        return;
    }
    if (!linux_idle_polled(env)) {
        return;
    }
    linux_idle_halt(env, pc);
}

/*
 * Linux 2.4 or 2.6 is at the call of schedule() in its idle loop, or in the
 * loop that waits for need_resched (2.6.18). Halt until the next interrupt
 * when need_resched (the word at task + off, the bits of mask) is 0, and go
 * on at pc then.
 */
void HELPER(linux_idle_resched)(CPUSPARCState *env, target_ulong pc,
                                target_ulong task, target_ulong off,
                                target_ulong mask)
{
    uint32_t val;

    if (!linux_idle_irq_quiet(env)) {
        return;
    }
    if (!linux_idle_ldl(env, task + off, false, &val) || (val & mask)) {
        return;
    }
    if (!linux_idle_polled(env)) {
        return;
    }
    linux_idle_halt(env, pc);
}
