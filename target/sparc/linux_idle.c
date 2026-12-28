/*
 * Linux 2.0 to 2.6 on sun4m: halt the CPU in the idle loop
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
 * Linux 2.0 has neither: sys_idle() loops on schedule() alone, and
 * need_resched is a global variable, not a word of the task:
 *
 *   for (;;) {
 *       if (sparc_cpu_model == sun4c)
 *           ...                              the sun4c fault-rate check
 *       schedule();                          <- the translator's hook
 *   }
 *
 * Its schedule() runs the pending bottom halves and the scheduler task
 * queue first, as 2.2's does, then clears need_resched and picks a task.
 *
 * The translator finds these loops by their words (gen_linux_idle() and
 * gen_linux_idle_spin() in translate.c; the top of the loop is on another
 * page in Red Hat 6.2's kernel):
 *
 * - Linux 2.0: the call of schedule() in sys_idle(), and the addresses of
 *   bh_active, bh_mask, tq_scheduler and need_resched by the words of
 *   schedule() that test and clear them (sparc_linux_idle_schedule_20()
 *   below). helper_linux_idle_20() halts as helper_linux_idle() does, with
 *   need_resched read at its own address.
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
 * clears it before the next schedule(). In 2.0 wake_up_process() ->
 * add_to_runqueue() sets the global need_resched when the task's counter
 * is more than 3 above the current task's, and sys_idle() sets the idle
 * task's to -100 (a task's counter is never negative). In 2.0 and 2.2
 * bottom halves marked by an interrupt run on the way back from it
 * (ret_trap_entry); one marked while they run waits in bh_active for
 * schedule() or the next interrupt, so the helper looks at it. The board
 * turns this on only for one CPU.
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

/*
 * The start of Linux 2.0's schedule() on sparc32, as gcc 2.7.2 lays it out
 * in Red Hat 5.2's 2.0.35 kernel (Red Hat 5.1's 2.0.33 has the sethis of
 * the bottom half words on two registers, and one more instruction between
 * the sethi and the or of tq_scheduler):
 *
 *        save  %sp, -frame, %sp
 *        call  allow_interrupts
 *         sethi %hi(intr_count), %a
 *        ld    [%a + lo], %x
 *        cmp   %x, 0                    if (intr_count)
 *        bne   ...                          goto scheduling_in_interrupt;
 *         ...
 *        sethi %hi(bh_active), %o0
 *        ld    [%o0 + lo], %o1
 *        sethi %hi(bh_mask), %o0
 *        ld    [%o0 + lo], %o0
 *        andcc %o1, %o0, %g0            if (bh_active & bh_mask)
 *        be    ...                          do_bottom_half();
 *        ...
 *        sethi %hi(tq_scheduler), %o4   run_task_queue(&tq_scheduler):
 *        or    %o4, lo, %o4
 *        ...                            p = xchg(&tq_scheduler, NULL),
 *        ld    [%o4], %g2               with interrupts off
 *        st    %l2, [%o4]
 *        ...
 *        cmp   %l2, 0                   while (p) ...
 *        be    done
 *         sethi %hi(need_resched), %o0
 *        ...                            the queue's routines
 *  done: st    %g0, [%o0 + lo]          need_resched = 0;
 *
 * The bottom half words are found by what the andcc tests: each register's
 * last write before it must be a load whose base's last write is a sethi,
 * in the straight code after the intr_count test. tq_scheduler's address is
 * the sethi and or before the exchange's load and store, need_resched's the
 * store of %g0 that the be after the queue test branches to, with the
 * sethi in its delay slot. Registers are left out of the match.
 */
#define LINUX20_BH_WORDS    12  /* from the intr_count test to the andcc */
#define LINUX20_TQ_WORDS    12  /* from the bottom half test to the sethi */
#define LINUX20_XCHG_WORDS  16  /* from the or to the exchange's load */
#define LINUX20_DONE_WORDS  24  /* from the load to the queue test */

/* or %rs1, simm13, %rd */
#define IS_OR_IMM(w)    (((w) & 0xc1f82000) == 0x80102000)
/* ld [%rs1 + %g0], %rd and st %rd, [%rs1 + %g0] */
#define IS_LD_G0(w)     (((w) & 0xc1f83fff) == 0xc0000000)
#define IS_ST_G0(w)     (((w) & 0xc1f83fff) == 0xc0200000)
/* st %g0, [%rs1 + simm13] */
#define IS_ST_ZERO(w)   (((w) & 0xfff82000) == 0xc0202000)
/* be disp22, not annulled */
#define IS_BE(w)        (((w) & 0xffc00000) == 0x02800000)

/*
 * The register an instruction writes: 0 for none (or %g0), -1 if it isn't
 * straight code (a branch, call, jump, trap, save or restore) or is
 * unknown.
 */
static int linux20_dest(uint32_t w)
{
    int op3 = extract32(w, 19, 6);

    switch (extract32(w, 30, 2)) {
    case 0:
        /* sethi (and nop); branches end the straight code */
        return extract32(w, 22, 3) == 4 ? INSN_RD(w) : -1;
    case 2:
        if (op3 >= 0x30 && op3 <= 0x33) {
            return 0;               /* wr %y, %psr, %wim, %tbr */
        }
        if (op3 >= 0x38) {
            return -1;              /* jmpl, rett, ticc, flush, save, ... */
        }
        return INSN_RD(w);
    case 3:
        if ((op3 & 0x0c) == 0x04 && op3 != 0x0d && op3 != 0x0f) {
            return 0;               /* stores (ldstub and swap load) */
        }
        return INSN_RD(w);
    default:
        return -1;                  /* call */
    }
}

/*
 * The last instruction of w[from] to w[to - 1] that writes reg; -1 if
 * none, or if one of them isn't straight code.
 */
static int linux20_def(const uint32_t *w, int from, int to, int reg)
{
    int i, d;

    for (i = to - 1; i >= from; i--) {
        d = linux20_dest(w[i]);
        if (d < 0) {
            return -1;
        }
        if (d && d == reg) {
            return i;
        }
    }
    return -1;
}

/*
 * The address in reg at w[to]: the load "ld [%b + lo], reg" whose base is
 * "sethi %hi(x), %b", both the last writes of their registers since
 * w[from]. 0 if not.
 */
static target_ulong linux20_loaded(const uint32_t *w, int from, int to,
                                   int reg)
{
    int l = linux20_def(w, from, to, reg), s;

    if (l < 0 || !IS_LD_IMM(w[l])) {
        return 0;
    }
    s = linux20_def(w, from, l, INSN_RS1(w[l]));
    if (s < 0 || !IS_SETHI(w[s])) {
        return 0;
    }
    return linux_sched_addr(w[s], w[l]);
}

/*
 * Recognise the start of Linux 2.0's schedule() at addr and take the
 * addresses of tq_scheduler, the two bottom half words and need_resched
 * from it: vars[0] to [3].
 */
bool sparc_linux_idle_schedule_20(CPUSPARCState *env, target_ulong addr,
                                  target_ulong *vars)
{
    uint32_t w[LINUX_SCHED_WORDS];
    int i, j, k, t, start, bh, x = 0, done;

    for (i = 0; i < LINUX_SCHED_WORDS; i++) {
        if (!linux_idle_ldl(env, addr + 4 * i, true, &w[i])) {
            return false;
        }
    }

    /*
     * save; [call allow_interrupts]; sethi %hi(intr_count), %a;
     * ld [%a + lo], %x; cmp %x, 0; bne
     * Red Hat 4.0 to 4.2's kernels (2.0.18 to 2.0.30) have no call.
     */
    i = extract32(w[1], 30, 2) == 1 ? 2 : 1;
    if (!IS_SAVE_SP(w[0]) || !IS_SETHI(w[i]) || !IS_LD_IMM(w[i + 1]) ||
        INSN_RS1(w[i + 1]) != INSN_RD(w[i]) ||
        !IS_CMP0(w[i + 2]) || INSN_RS1(w[i + 2]) != INSN_RD(w[i + 1]) ||
        (w[i + 3] & 0xffc00000) != 0x12800000) {
        return false;
    }

    /* andcc %y, %z, %g0; be or bne: y and z loaded from their sethis */
    start = i + 5;
    for (bh = start; bh < start + LINUX20_BH_WORDS; bh++) {
        if (IS_ANDCC_G0(w[bh]) && IS_BNE_BE(w[bh + 1])) {
            break;
        }
    }
    if (bh == start + LINUX20_BH_WORDS || INSN_RS1(w[bh]) == INSN_RS2(w[bh])) {
        return false;
    }
    vars[1] = linux20_loaded(w, start, bh, INSN_RS1(w[bh]));
    vars[2] = linux20_loaded(w, start, bh, INSN_RS2(w[bh]));
    if (!vars[1] || !vars[2] || vars[1] == vars[2]) {
        return false;
    }

    /*
     * sethi %hi(tq_scheduler), %t; or %t, lo, %t (up to 2 words apart);
     * then ld [%t], %p and st %q, [%t], %t unchanged
     */
    for (i = bh + 2; i < bh + 2 + LINUX20_TQ_WORDS; i++) {
        if (!IS_OR_IMM(w[i]) || INSN_RS1(w[i]) != INSN_RD(w[i])) {
            continue;
        }
        t = INSN_RD(w[i]);
        k = linux20_def(w, i - 3 > bh + 2 ? i - 3 : bh + 2, i, t);
        if (k < 0 || !IS_SETHI(w[k])) {
            continue;
        }
        for (x = i + 1; x < i + 1 + LINUX20_XCHG_WORDS; x++) {
            if (IS_LD_G0(w[x]) && INSN_RS1(w[x]) == t) {
                break;
            }
            /* a write of %t before the load (branches write nothing) */
            if (linux20_dest(w[x]) == t) {
                x = i + 1 + LINUX20_XCHG_WORDS;
                break;
            }
        }
        if (x < i + 1 + LINUX20_XCHG_WORDS &&
            ((IS_ST_G0(w[x + 1]) && INSN_RS1(w[x + 1]) == t) ||
             (IS_ST_G0(w[x + 2]) && INSN_RS1(w[x + 2]) == t))) {
            vars[0] = (extract32(w[k], 0, 22) << 10) + INSN_SIMM13(w[i]);
            break;
        }
    }
    if (i == bh + 2 + LINUX20_TQ_WORDS) {
        return false;
    }

    /*
     * cmp %p, 0; be done; sethi %hi(need_resched), %n ... done:
     * st %g0, [%n + lo]
     */
    for (j = x + 2; j + 2 < x + 2 + LINUX20_DONE_WORDS &&
                    j + 2 < LINUX_SCHED_WORDS; j++) {
        if (!IS_CMP0(w[j]) || !IS_BE(w[j + 1]) || !IS_SETHI(w[j + 2])) {
            continue;
        }
        done = j + 1 + sextract32(w[j + 1], 0, 22);
        /* another test that looks like it: the queue test may come later */
        if (done <= j + 2 || done >= LINUX_SCHED_WORDS ||
            !IS_ST_ZERO(w[done]) || INSN_RS1(w[done]) != INSN_RD(w[j + 2])) {
            continue;
        }
        vars[3] = linux_sched_addr(w[j + 2], w[done]);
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
 * Linux 2.0 or 2.2 is at the call of schedule() in its idle loop, with
 * need_resched at resched. Halt until the next interrupt when schedule()
 * has nothing to do, and go on at the call then.
 */
static void linux_idle_schedule(CPUSPARCState *env, target_ulong pc,
                                target_ulong resched, target_ulong tq,
                                target_ulong bh1, target_ulong bh2)
{
    uint32_t val, val2;

    if (!linux_idle_irq_quiet(env)) {
        return;
    }
    /* No task woken, no queued task and no bottom half to run */
    if (!linux_idle_ldl(env, resched, false, &val) || val ||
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

/* Linux 2.2: need_resched is a word of the task */
void HELPER(linux_idle)(CPUSPARCState *env, target_ulong pc,
                        target_ulong task, target_ulong tq,
                        target_ulong bh1, target_ulong bh2)
{
    linux_idle_schedule(env, pc, task + LINUX_NEED_RESCHED, tq, bh1, bh2);
}

/* Linux 2.0: need_resched is a global variable */
void HELPER(linux_idle_20)(CPUSPARCState *env, target_ulong pc,
                           target_ulong resched, target_ulong tq,
                           target_ulong bh1, target_ulong bh2)
{
    linux_idle_schedule(env, pc, resched, tq, bh1, bh2);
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
