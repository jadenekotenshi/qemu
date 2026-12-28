/*
 * QTest: halting the CPU in the Linux 2.0 to 2.6 idle loops on sun4m
 *
 * A boot PROM runs a loop laid out as one of the idle loops of Linux on
 * sun4m (see target/sparc/linux_idle.c), with a fake "check_pgt_cache"
 * that counts the rounds in RAM and a fake "schedule". %g6 points to the
 * task.
 *
 * - 2.2.14 (Red Hat 6.2), 2.2.20 (Debian 3.0, gcc 2.95) and 2.2.5 (Red Hat
 *   6.0): sys_idle() calls check_pgt_cache and schedule, whose first words
 *   test tq_scheduler and bh_active & bh_mask as Linux 2.2's do (2.2.20's
 *   after __sti(); 2.2.5's with be past the inlined task queue and bottom
 *   half call, its bottom half test past word 32).
 *   need_resched is at offset 20 of the task. With interrupts enabled at
 *   level 0, none pending, need_resched 0, tq_scheduler empty and no
 *   unmasked bottom half, QEMU halts the CPU at the call of schedule, and
 *   as no device interrupts, the count stops. It must keep going with
 *   linux-idle=off, with need_resched set, a task queued, a bottom half
 *   pending, at interrupt level 15, with two CPUs, and when the loop or
 *   schedule is laid out otherwise. With the CPU's counter-timer
 *   interrupting every millisecond (level 14), each tick must wake the CPU,
 *   its handler must run and the loop must go on, running far fewer rounds
 *   than with linux-idle=off.
 * - 2.0.35 (Red Hat 5.2, gcc 2.7.2): sys_idle() calls schedule alone,
 *   whose first words call allow_interrupts (the fake check_pgt_cache,
 *   which counts), test intr_count and bh_active & bh_mask, exchange
 *   tq_scheduler and clear the global need_resched, here the word at
 *   offset 20 of the task too, as 2.0.35's do. The fake schedule puts the
 *   queue back and never clears need_resched. The cases are 2.2.14's, and
 *   one with another cmp, be and sethi before the queue test, whose be
 *   does not go to a store of %g0: the queue test after it must be found.
 *   The Red Hat 4.x cases leave out schedule's call of allow_interrupts
 *   (2.0.27, 2.0.30), have 2.0.18's sys_idle, which sets the counter to
 *   -100 and makes schedule return to its call through %o7, or both.
 * - 2.4.27 and 2.6.8 (Debian 3.1, gcc 3.3): cpu_idle() tests need_resched
 *   (2.4: the word at offset 20; 2.6: TIF_NEED_RESCHED, 8, in the
 *   thread_info flags at offset 12), then pm_idle (NULL here, as on a
 *   machine without APC), and calls schedule and check_pgt_cache. The count
 *   must stop when need_resched is 0, and keep going when it is set, when
 *   only another flag bit is set (2.6: it must stop), at level 15, with
 *   linux-idle=off, and when the test branches elsewhere.
 * - 2.6.18 (Debian 4.0, gcc 4.1): cpu_idle() waits in
 *   "ld [%g6 + 12], %g1; btst 8, %g1; be .-8; nop". That loop has no side
 *   effect to count, so these cases read QEMU's trace of the halts
 *   (sparc_linux_idle): it must halt there when the bit is 0, again after
 *   each tick, and not with linux-idle=off, at level 15 or with two CPUs;
 *   with the bit set the loop goes on to schedule and counts.
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen <hc@wsh.no>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

/* RAM: the task, the kernel variables and the test's counters */
#define RAM_TASK        0x1000ULL
#define RAM_FLAGS       (RAM_TASK + 12)         /* 2.6: thread_info flags */
#define RAM_TQ          (RAM_TASK + 0x44)       /* tq_scheduler */
#define RAM_BH_ACTIVE   (RAM_TASK + 0x48)
#define RAM_BH_MASK     (RAM_TASK + 0x4c)
#define RAM_PM_IDLE     (RAM_TASK + 0x50)       /* 2.4, 2.6: pm_idle, NULL */
#define RAM_INTR_COUNT  (RAM_TASK + 0x58)       /* 2.0: intr_count, 0 */
#define RAM_ROUNDS      (RAM_TASK + 0x80)
#define RAM_TICKS       (RAM_TASK + 0x84)
#define RAM_TRAP        (RAM_TASK + 0x88)
#define PROM_WORDS      0x420           /* up to past PROM_DECOY */
#define PROM_DECOY      ((RAM_TASK + 20) / 4)   /* need_resched */
#define CODE            0x100           /* word index of the code */
#define TRAP_TICK       0x1e            /* interrupt level 14 */
#define MAX_CODE        128

/* Word indexes in code[]: the set-up, then the layout's loop at TOP */
enum {
    TICK_SETUP = 13,           /* the counter-timer at SS-5's address */
    TOP = 26,
};

#define NOP             0x01000000
#define CALL(from, to)  (0x40000000 | (((to) - (from)) & 0x3fffffff))
#define BR(op, from, to) ((op) | (((to) - (from)) & 0x3fffff))
#define BNE             0x12800000
#define BE              0x02800000
#define BA              0x10800000
#define RETL            0x81c3e008
/* Put the word w at code[n]: w may use n (the address of the word) */
#define EMIT(w)         do { uint32_t w_ = (w); code[n] = w_; n++; } while (0)

typedef enum Layout {
    L2214,              /* Red Hat 6.2's 2.2.14 */
    L2220,              /* Debian's 2.2.20 */
    L225,               /* Red Hat 6.0's 2.2.5 */
    L20,                /* Red Hat 5.2's 2.0.35 */
    L24,                /* Debian's 2.4.27: need_resched word */
    L268,               /* Debian's 2.6.8: TIF_NEED_RESCHED */
    L2618,              /* Debian's 2.6.18: the wait loop */
} Layout;

typedef struct IdleCase {
    const char *name;
    const char *machine;
    Layout layout;
    uint32_t need_resched;
    uint32_t tq;
    uint32_t bh_active;
    uint32_t bh_mask;
    uint32_t psr;
    uint32_t flags;     /* 2.6: the thread_info flags */
    bool tick;          /* a counter-timer interrupt every millisecond */
    bool bad_top;       /* the top of the loop doesn't test sparc_cpu_model */
    bool bad_schedule;  /* schedule doesn't start as Linux 2.0 or 2.2's */
    bool bad_test;      /* 2.4/2.6: need_resched test not to the call */
    bool no_allow_interrupts; /* 2.0: omit the prologue call */
    bool self_return;   /* 2.0: schedule returns straight to its call site */
    bool early_test;    /* 2.0: a test like the queue test before it */
    bool halts;
} IdleCase;

/* The task's need_resched test of 2.4 (the word) or 2.6 (the flag bit) */
static uint32_t ld_resched(const IdleCase *c)
{
    return c->layout == L24 ? 0xc201a014 :  /* ld [%g6 + 20], %g1 */
                              0xc201a00c;   /* ld [%g6 + 12], %g1 */
}

static uint32_t test_resched(const IdleCase *c)
{
    return c->layout == L24 ? 0x80a06000 :  /* cmp %g1, 0 */
                              0x80886008;   /* btst 8, %g1 */
}

/*
 * The layout's loop from code[TOP], then check_pgt_cache and schedule, and
 * the tick handler; the index after the last word. *tick is the handler's.
 */
static int write_loop(const IdleCase *c, uint32_t *code, int *tick)
{
    int n = TOP, top = TOP, idle, test, sched, cpc, schedule, out, no_bh;

    switch (c->layout) {
    case L2214:
    case L2220:
    case L225:
        /*
         * top:   cmp %o0, 1; bne idle; nop; (sun4c)
         * idle:  call check_pgt_cache; nop; call schedule; nop
         *        b top; ld [%l7 + 0x40], %o0
         */
        idle = top + 4;
        cpc = idle + 6;
        schedule = cpc + 6;
        EMIT(c->bad_top ? 0x80a22002 : 0x80a22001);
        EMIT(BR(BNE, n, idle));
        EMIT(NOP);
        EMIT(NOP);
        EMIT(CALL(n, cpc));
        EMIT(NOP);
        EMIT(CALL(n, schedule));            /* <- the hook */
        EMIT(NOP);
        EMIT(BR(BA, n, top));
        EMIT(0xd005e040);                   /*  ld [%l7 + 0x40], %o0 */
        break;
    case L20:
        if (c->self_return) {
            cpc = top + 4;
            schedule = cpc + 6;
            EMIT(c->bad_top ? 0x90103f9d : 0x90103f9c); /* mov -99/-100, %o0 */
            EMIT(0xd025e004);               /* st %o0, [%l7 + 4] */
            EMIT(CALL(n, schedule));        /* <- the hook */
            EMIT(0x9e03fff8);               /*  add %o7, -8, %o7 */
            break;
        }
        /*
         * top:   ld [%l7 + 0x40], %o0; cmp %o0, 1; bne idle; nop
         *        nop                                  (sun4c)
         * idle:  call schedule; nop
         *        b top; sethi %hi(0x1000), %l7
         * check_pgt_cache is schedule's allow_interrupts here.
         */
        idle = top + 5;
        cpc = idle + 4;
        schedule = cpc + 6;
        EMIT(0xd005e040);                   /* ld [%l7 + 0x40], %o0 */
        EMIT(c->bad_top ? 0x80a22002 : 0x80a22001);
        EMIT(BR(BNE, n, idle));
        EMIT(NOP);
        EMIT(NOP);
        EMIT(CALL(n, schedule));            /* <- the hook */
        EMIT(NOP);
        EMIT(BR(BA, n, top));
        EMIT(0x2f000004);                   /*  sethi %hi(0x1000), %l7 */
        break;
    case L24:
    case L268:
        /*
         * top:   cmp %o0, 1; be test; nop
         * test:  ld [%g6 + off], %g1; cmp %g1, 0 or btst 8, %g1
         *        bne sched; nop
         *        sethi %hi(pm_idle), %i1; ld [%i1 + lo], %g1; cmp %g1, 0
         *        be sched; nop; b test; nop      (the pm_idle call)
         * sched: call schedule; nop; call check_pgt_cache; nop
         *        b top; ld [%l7 + 0x40], %o0
         */
        test = top + 3;
        sched = test + 11;
        cpc = sched + 6;
        schedule = cpc + 6;
        EMIT(c->bad_top ? 0x80a22002 : 0x80a22001);
        EMIT(BR(BE, n, test));
        EMIT(NOP);
        EMIT(ld_resched(c));
        EMIT(test_resched(c));
        EMIT(BR(BNE, n, c->bad_test ? sched + 1 : sched));
        EMIT(NOP);
        EMIT(0x33000004);                   /* sethi %hi(0x1000), %i1 */
        EMIT(0xc2066050);                   /* ld [%i1 + 0x50], %g1 */
        EMIT(0x80a06000);                   /* cmp %g1, 0 */
        EMIT(BR(BE, n, sched));
        EMIT(NOP);
        EMIT(BR(BA, n, test));
        EMIT(NOP);
        EMIT(CALL(n, schedule));            /* <- the hook */
        EMIT(NOP);
        EMIT(CALL(n, cpc));
        EMIT(NOP);
        EMIT(BR(BA, n, top));
        EMIT(0xd005e040);                   /*  ld [%l7 + 0x40], %o0 */
        break;
    case L2618:
        /*
         * wait:  ld [%g6 + 12], %g1; btst 8, %g1; be wait; nop   <- the hook
         *        call schedule; nop; call check_pgt_cache; nop
         *        b wait; nop
         */
        cpc = top + 10;
        schedule = cpc + 6;
        EMIT(0xc201a00c);
        EMIT(0x80886008);
        EMIT(BR(BE, n, top));
        EMIT(NOP);
        EMIT(CALL(n, schedule));
        EMIT(NOP);
        EMIT(CALL(n, cpc));
        EMIT(NOP);
        EMIT(BR(BA, n, top));
        EMIT(NOP);
        break;
    default:
        g_assert_not_reached();
    }

    /* check_pgt_cache: count the round */
    g_assert_cmpint(n, ==, cpc);
    EMIT(0x09000004);                       /* sethi %hi(0x1000), %g4 */
    EMIT(0xca012080);                       /* ld [%g4 + 0x80], %g5 */
    EMIT(0x8a016001);                       /* inc %g5 */
    EMIT(0xca212080);                       /* st %g5, [%g4 + 0x80] */
    EMIT(RETL);
    EMIT(NOP);

    g_assert_cmpint(n, ==, schedule);
    switch (c->layout) {
    case L2214:
    case L2220:
    case L225:
        out = schedule + (c->layout == L2220 ? 23 : 13);
        EMIT(0x9de3bf90);                   /* save %sp, -112, %sp */
        if (c->layout == L2220) {
            /* __sti(); another register's sethi before the test */
            EMIT(0x91480000);               /* rd %psr, %o0 */
            EMIT(NOP);
            EMIT(NOP);
            EMIT(NOP);
            EMIT(c->bad_schedule ?
                        0x902a2e00 :            /* andn %o0, 0xe00, %o0 */
                        0x902a2f00);        /* andn %o0, 0xf00, %o0 */
            EMIT(0x818a2000);               /* wr %o0, %psr */
            EMIT(NOP);
            EMIT(NOP);
            EMIT(NOP);
            EMIT(0x13000004);               /* sethi %hi(0x1000), %o1 */
            EMIT(0xd0026044);               /* ld [%o1 + 0x44], %o0 */
            EMIT(0x23000004);               /* sethi %hi(0x1000), %l1 */
            EMIT(0x80a22000);               /* cmp %o0, 0  tq_scheduler */
            EMIT(BR(BNE, n, out));
        } else if (c->layout == L225) {
            /*
             * be past the inlined run_task_queue() (nops here) to the
             * bottom half test at word 46, which be skips past the
             * inlined do_bottom_half() call (a nop)
             */
            int bh = schedule + 46;

            out = bh + 8;
            EMIT(0x13000004);               /* sethi %hi(0x1000), %o1 */
            EMIT(0xd0026044);               /* ld [%o1 + 0x44], %o0 */
            /* cmp %o0, 0 (tq_scheduler); cmp %o0, 1: not that test */
            EMIT(c->bad_schedule ? 0x80a22001 : 0x80a22000);
            EMIT(BR(BE, n, bh));
            EMIT(NOP);
            while (n < bh) {
                EMIT(NOP);
            }
            EMIT(0x13000004);               /* sethi %hi(0x1000), %o1 */
            EMIT(0x15000004);               /* sethi %hi(0x1000), %o2 */
            EMIT(0xd6026048);               /* ld [%o1 + 0x48], %o3  active */
            EMIT(0xd002a04c);               /* ld [%o2 + 0x4c], %o0  mask */
            EMIT(0x808ac008);               /* andcc %o3, %o0, %g0 */
            EMIT(BR(BE, n, out));
            EMIT(NOP);
            EMIT(NOP);                      /* call do_bottom_half; nop */
            g_assert_cmpint(n, ==, out);
            EMIT(0x81c7e008);               /* ret */
            EMIT(0x81e80000);               /*  restore */
            break;
        } else {
            EMIT(0x13000004);               /* sethi %hi(0x1000), %o1 */
            EMIT(0xd0026044);               /* ld [%o1 + 0x44], %o0 */
            /* cmp %o0, 0 (tq_scheduler); cmp %o0, 1: not that test */
            EMIT(c->bad_schedule ? 0x80a22001 : 0x80a22000);
            EMIT(BR(BNE, n, out));
        }
        EMIT(NOP);
        EMIT(0x13000004);                   /* sethi %hi(0x1000), %o1 */
        EMIT(0x15000004);                   /* sethi %hi(0x1000), %o2 */
        EMIT(0xd602604c);                   /* ld [%o1 + 0x4c], %o3  mask */
        EMIT(0xd002a048);                   /* ld [%o2 + 0x48], %o0  active */
        EMIT(0x808ac008);                   /* andcc %o3, %o0, %g0 */
        EMIT(BR(BNE, n, out));
        EMIT(NOP);
        g_assert_cmpint(n, ==, out);
        EMIT(0x81c7e008);                   /* ret */
        EMIT(0x81e80000);                   /*  restore */
        break;
    case L20:
        /*
         * The intr_count test, the bottom half test with be past the
         * do_bottom_half() call (nops), the exchange of tq_scheduler (that
         * puts it back) and the queue test with need_resched's sethi in
         * the delay slot. The queue test is of a register set to 1: it
         * never goes on to clear need_resched.
         */
        no_bh = schedule + 17 - c->no_allow_interrupts;
        out = no_bh + 12 + (c->early_test ? 4 : 0);
        EMIT(0x9de3bf78);                   /* save %sp, -136, %sp */
        if (!c->no_allow_interrupts) {
            EMIT(CALL(n, cpc));             /* call allow_interrupts */
        }
        EMIT(0x21000004);                   /*  sethi %hi(0x1000), %l0 */
        EMIT(0xd0042058);                   /* ld [%l0 + 0x58], %o0 */
        /* cmp %o0, 0 (intr_count); cmp %o0, 1: not that test */
        EMIT(c->bad_schedule ? 0x80a22001 : 0x80a22000);
        EMIT(BR(BNE, n, out));
        EMIT(0xa2102000);                   /*  mov 0, %l1 */
        EMIT(0x11000004);                   /* sethi %hi(0x1000), %o0 */
        EMIT(0xd2022048);                   /* ld [%o0 + 0x48], %o1  active */
        EMIT(0x11000004);                   /* sethi %hi(0x1000), %o0 */
        EMIT(0xd002204c);                   /* ld [%o0 + 0x4c], %o0  mask */
        EMIT(0x808a4008);                   /* andcc %o1, %o0, %g0 */
        EMIT(BR(BE, n, no_bh));
        EMIT(0x90102001);                   /*  mov 1, %o0 */
        EMIT(NOP);                          /* call do_bottom_half */
        EMIT(NOP);
        EMIT(NOP);
        g_assert_cmpint(n, ==, no_bh);
        EMIT(0xa4102000);                   /* mov 0, %l2 */
        EMIT(0x19000004);                   /* sethi %hi(0x1000), %o4 */
        EMIT(0x98132044);                   /* or %o4, 0x44, %o4 */
        EMIT(0xc4030000);                   /* ld [%o4 + %g0], %g2 */
        EMIT(0xc4230000);                   /* st %g2, [%o4 + %g0] */
        if (c->early_test) {
            /* cmp, be and sethi, but the be goes to no store of %g0 */
            EMIT(0x80a0a000);               /* cmp %g2, 0 */
            EMIT(BR(BE, n, n + 3));
            EMIT(0x13000004);               /*  sethi %hi(0x1000), %o1 */
            EMIT(NOP);
        }
        EMIT(0x9a102001);                   /* mov 1, %o5 */
        EMIT(0x80a36000);                   /* cmp %o5, 0 */
        EMIT(BR(BE, n, out - 1));
        EMIT(0x11000004);                   /*  sethi %hi(0x1000), %o0 */
        EMIT(BR(BA, n, out));
        EMIT(NOP);
        g_assert_cmpint(n, ==, out - 1);
        EMIT(0xc0222014);                   /* st %g0, [%o0 + 0x14] */
        g_assert_cmpint(n, ==, out);
        if (c->no_allow_interrupts) {
            EMIT(CALL(n, cpc));             /* count the round */
            EMIT(NOP);
        }
        EMIT(0x81c7e008);                   /* ret */
        EMIT(0x81e80000);                   /*  restore */
        break;
    default:
        /* 2.4 and 2.6 run nothing in schedule() for the idle task */
        EMIT(RETL);
        EMIT(NOP);
        break;
    }

    /* The tick: count it, read the limit to clear the interrupt, return */
    *tick = n;
    EMIT(0x27000004);                       /* sethi %hi(0x1000), %l3 */
    EMIT(0xe804e084);                       /* ld [%l3 + 0x84], %l4 */
    EMIT(0xa8052001);                       /* inc %l4 */
    EMIT(0xe824e084);                       /* st %l4, [%l3 + 0x84] */
    EMIT(0x2b1c7400);                       /* sethi %hi(0x71d00000), %l5 */
    EMIT(0xc0056000);                       /* ld [%l5], %g0 */
    EMIT(0x81c44000);                       /* jmp %l1 */
    EMIT(0x81cc8000);                       /*  rett %l2 */
    g_assert_cmpint(n, <=, MAX_CODE);
    return n;
}

/*
 * The PROM: a trap table whose entries store their trap type at RAM_TRAP
 * and stop, but for the tick, and at 0x400 the loop. It runs from reset:
 * MMU off, so instructions come from the PROM and data from RAM.
 */
static char *write_prom(const IdleCase *c)
{
    uint32_t code[MAX_CODE] = {
        0x0d000004,             /*        sethi %hi(0x1000), %g6   the task */
        0x31000004,             /*        sethi %hi(0x1000), %i0 */
        0x82102000 | c->need_resched, /*  mov   need_resched, %g1 */
        0xc221a014,             /*        st    %g1, [%g6 + 20] */
        0x82102000 | c->tq,     /*        mov   tq, %g1 */
        0xc2262044,             /*        st    %g1, [%i0 + 0x44] */
        0x82102000 | c->bh_active, /*     mov   bh_active, %g1 */
        0xc2262048,             /*        st    %g1, [%i0 + 0x48] */
        0x82102000 | c->bh_mask, /*       mov   bh_mask, %g1 */
        0xc226204c,             /*        st    %g1, [%i0 + 0x4c] */
        0x82102000 | c->flags,  /*        mov   flags, %g1 */
        0xc221a00c,             /*        st    %g1, [%g6 + 12] */
        0x81902000,             /*        wr    %g0, 0, %wim */
        /* TICK_SETUP: the tick's 7 words, or nops */
        0x051c7840,             /*        sethi %hi(0x71e10000), %g2 */
        0x03200000,             /*        sethi %hi(0x80000000), %g1 */
        0xc220a008,             /*        st    %g1, [%g2 + 8]  enable */
        0x051c7400,             /*        sethi %hi(0x71d00000), %g2 */
        0x030003e8,             /*        sethi %hi(0xfa000), %g1 */
        0x82106200,             /*        or    %g1, 0x200, %g1  1 ms */
        0xc220a000,             /*        st    %g1, [%g2]  CPU 0 limit */
        0x81882000 | c->psr,    /*        wr    %g0, psr, %psr */
        NOP,
        NOP,
        NOP,
        0x2f000004,             /*        sethi %hi(0x1000), %l7 */
        0xd005e040,             /*        ld    [%l7 + 0x40], %o0 */
        /* TOP: the layout's loop */
    };
    uint32_t be[PROM_WORDS] = { 0 };
    char *path = NULL;
    int fd, i, n, tick;

    n = write_loop(c, code, &tick);

    /* Reset (trap 0): b 0x400 */
    be[0] = cpu_to_be32(BA | CODE);
    be[1] = cpu_to_be32(NOP);
    for (i = 1; i < CODE / 4; i++) {
        be[4 * i] = cpu_to_be32(0x03000004);     /* sethi %hi(0x1000), %g1 */
        be[4 * i + 1] = cpu_to_be32(0x84102000 | i);    /* mov i, %g2 */
        be[4 * i + 2] = cpu_to_be32(0xc4206088); /* st %g2, [%g1 + 0x88] */
        be[4 * i + 3] = cpu_to_be32(BA);         /* b . */
    }
    be[4 * TRAP_TICK] = cpu_to_be32(BR(BA, 4 * TRAP_TICK, CODE + tick));
    be[4 * TRAP_TICK + 1] = cpu_to_be32(NOP);
    for (i = 0; i < n; i++) {
        be[CODE + i] = cpu_to_be32(code[i]);
    }
    if (!c->tick) {
        for (i = TICK_SETUP; i < TICK_SETUP + 7; i++) {
            be[CODE + i] = cpu_to_be32(NOP);
        }
    }
    /*
     * The PROM word at the RAM address of need_resched says 1. With the
     * MMU off in boot mode an instruction fetch from there reads it, a data
     * load reads RAM: the idle helper must read RAM, like the kernel. (And
     * schedule's words are in the PROM only: it must read code from there.)
     */
    be[PROM_DECOY] = cpu_to_be32(1);
    fd = g_file_open_tmp("sun4m-linux-idle-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

/*
 * The loop's rounds and the ticks in 300 ms, once it has started; with
 * halts, the halts QEMU traced (sparc_linux_idle) in the whole run. Without
 * a round to wait for (2.6.18's loop when it waits), 300 ms from the start.
 */
static void run(const IdleCase *c, const char *machine, uint32_t *rounds,
                uint32_t *ticks, int *halts)
{
    g_autofree char *prom = write_prom(c);
    g_autofree char *log = NULL;
    g_autofree char *trace = NULL;
    gint64 end = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;
    QTestState *qts;
    uint32_t r0, k0;
    int fd;

    if (halts) {
        fd = g_file_open_tmp("sun4m-linux-idle-trace-XXXXXX", &log, NULL);
        g_assert_cmpint(fd, >=, 0);
        close(fd);
        qts = qtest_initf("-machine %s -accel tcg -bios %s "
                          "-trace sparc_linux_idle -D %s", machine, prom, log);
    } else {
        qts = qtest_initf("-machine %s -accel tcg -bios %s", machine, prom);
    }

    if (c->layout != L2618 || c->flags) {
        while (qtest_readl(qts, RAM_ROUNDS) == 0) {
            g_assert_cmpint(g_get_monotonic_time(), <, end);
            g_usleep(1000);
        }
    }
    g_usleep(300 * 1000);
    r0 = qtest_readl(qts, RAM_ROUNDS);
    k0 = qtest_readl(qts, RAM_TICKS);
    g_usleep(300 * 1000);
    *rounds = qtest_readl(qts, RAM_ROUNDS) - r0;
    *ticks = qtest_readl(qts, RAM_TICKS) - k0;
    g_assert_cmphex(qtest_readl(qts, RAM_TRAP), ==, 0);
    qtest_quit(qts);
    unlink(prom);
    if (halts) {
        const char *p;

        g_assert_true(g_file_get_contents(log, &trace, NULL, NULL));
        unlink(log);
        *halts = 0;
        for (p = trace; (p = strstr(p, "idle loop halt")); p++) {
            (*halts)++;
        }
    }
    if (halts) {
        g_test_message("%s: %" PRIu32 " rounds, %" PRIu32 " ticks in 300 ms, "
                       "%d halts", machine, *rounds, *ticks, *halts);
    } else {
        g_test_message("%s: %" PRIu32 " rounds, %" PRIu32 " ticks in 300 ms",
                       machine, *rounds, *ticks);
    }
}

static void test_idle(const void *data)
{
    const IdleCase *c = data;
    uint32_t rounds, ticks, spin, spin_ticks;
    int halts;

    if (c->layout == L2618) {
        /*
         * The wait loop changes nothing the test could count: the trace
         * says whether QEMU halted in it. With the bit set the loop goes on
         * to schedule and check_pgt_cache, which count.
         */
        run(c, c->machine, &rounds, &ticks, &halts);
        if (c->tick) {
            /* each tick wakes the CPU, the loop halts again after 100 us */
            g_assert_cmpuint(ticks, >, 50);
            g_assert_cmpint(halts, >, 50);
            g_assert_cmpuint(rounds, ==, 0);
        } else if (c->halts) {
            g_assert_cmpint(halts, >, 0);
            g_assert_cmpuint(rounds, ==, 0);
        } else {
            g_assert_cmpint(halts, ==, 0);
            if (c->flags) {
                g_assert_cmpuint(rounds, >, 0);
            }
        }
        return;
    }
    run(c, c->machine, &rounds, &ticks, NULL);
    if (c->tick) {
        /*
         * ~300 ticks in 300 ms: each wakes the CPU, its handler runs and
         * the loop goes on, spinning 100 us before it halts again. Spinning
         * all the time, as with linux-idle=off, it runs many more rounds.
         */
        g_autofree char *off = g_strdup_printf("%s,linux-idle=off",
                                               c->machine);

        run(c, off, &spin, &spin_ticks, NULL);
        g_assert_cmpuint(ticks, >, 50);
        g_assert_cmpuint(spin_ticks, >, 50);
        g_assert_cmpuint(rounds, >, 0);
        g_assert_cmpuint(rounds * 3, <, spin);
    } else if (c->halts) {
        g_assert_cmpuint(rounds, ==, 0);
    } else {
        g_assert_cmpuint(rounds, >, 0);
    }
}

#define PSR_S_ET        0xa0
#define PSR_S_ET_PIL15  0xfa0

int main(int argc, char **argv)
{
    static const IdleCase cases[] = {
        /* Linux 2.2.14 (Red Hat 6.2) */
        { "idle", "SS-5", L2214, .psr = PSR_S_ET, .halts = true },
        { "idle-ss20", "SS-20", L2214, .psr = PSR_S_ET, .halts = true },
        /* a bottom half pending but masked: nothing to run */
        { "bh-masked", "SS-5", L2214, .bh_active = 1, .psr = PSR_S_ET,
          .halts = true },
        { "off", "SS-5,linux-idle=off", L2214, .psr = PSR_S_ET },
        { "need-resched", "SS-5", L2214, .need_resched = 1,
          .psr = PSR_S_ET },
        { "tq-scheduler", "SS-5", L2214, .tq = 0x800, .psr = PSR_S_ET },
        { "bh", "SS-5", L2214, .bh_active = 1, .bh_mask = 1,
          .psr = PSR_S_ET },
        { "pil15", "SS-5", L2214, .psr = PSR_S_ET_PIL15 },
        { "smp2", "SS-20 -smp 2", L2214, .psr = PSR_S_ET },
        { "other-top", "SS-5", L2214, .psr = PSR_S_ET, .bad_top = true },
        { "other-schedule", "SS-5", L2214, .psr = PSR_S_ET,
          .bad_schedule = true },
        { "tick", "SS-5", L2214, .psr = PSR_S_ET, .tick = true },
        /* Linux 2.2.20 (Debian 3.0): __sti() first in schedule() */
        { "2.2.20/idle", "SS-20", L2220, .psr = PSR_S_ET, .halts = true },
        { "2.2.20/need-resched", "SS-20", L2220, .need_resched = 1,
          .psr = PSR_S_ET },
        { "2.2.20/tq-scheduler", "SS-20", L2220, .tq = 0x800,
          .psr = PSR_S_ET },
        { "2.2.20/bh", "SS-20", L2220, .bh_active = 1, .bh_mask = 1,
          .psr = PSR_S_ET },
        /* andn 0xe00: not __sti() */
        { "2.2.20/other-sti", "SS-20", L2220, .psr = PSR_S_ET,
          .bad_schedule = true },
        { "2.2.20/tick", "SS-5", L2220, .psr = PSR_S_ET, .tick = true },
        /* Linux 2.2.5 (Red Hat 6.0): be, the bottom half test at word 46 */
        { "2.2.5/idle", "SS-5", L225, .psr = PSR_S_ET, .halts = true },
        { "2.2.5/need-resched", "SS-5", L225, .need_resched = 1,
          .psr = PSR_S_ET },
        { "2.2.5/tq-scheduler", "SS-5", L225, .tq = 0x800, .psr = PSR_S_ET },
        { "2.2.5/bh", "SS-5", L225, .bh_active = 1, .bh_mask = 1,
          .psr = PSR_S_ET },
        { "2.2.5/bh-masked", "SS-5", L225, .bh_active = 1, .psr = PSR_S_ET,
          .halts = true },
        { "2.2.5/other-schedule", "SS-5", L225, .psr = PSR_S_ET,
          .bad_schedule = true },
        { "2.2.5/tick", "SS-5", L225, .psr = PSR_S_ET, .tick = true },
        /* Linux 2.0.35 (Red Hat 5.2): the global need_resched */
        { "2.0/idle", "SS-5", L20, .psr = PSR_S_ET, .halts = true },
        { "2.0/idle-ss20", "SS-20", L20, .psr = PSR_S_ET, .halts = true },
        { "2.0/off", "SS-5,linux-idle=off", L20, .psr = PSR_S_ET },
        { "2.0/need-resched", "SS-5", L20, .need_resched = 1,
          .psr = PSR_S_ET },
        { "2.0/tq-scheduler", "SS-5", L20, .tq = 0x800, .psr = PSR_S_ET },
        { "2.0/bh", "SS-5", L20, .bh_active = 1, .bh_mask = 1,
          .psr = PSR_S_ET },
        { "2.0/bh-masked", "SS-5", L20, .bh_active = 1, .psr = PSR_S_ET,
          .halts = true },
        { "2.0/pil15", "SS-5", L20, .psr = PSR_S_ET_PIL15 },
        { "2.0/smp2", "SS-20 -smp 2", L20, .psr = PSR_S_ET },
        { "2.0/other-top", "SS-5", L20, .psr = PSR_S_ET, .bad_top = true },
        { "2.0/other-schedule", "SS-5", L20, .psr = PSR_S_ET,
          .bad_schedule = true },
        { "2.0/tick", "SS-5", L20, .psr = PSR_S_ET, .tick = true },
        { "2.0/second-test", "SS-5", L20, .psr = PSR_S_ET,
          .early_test = true, .halts = true },
        { "2.0/no-allow-interrupts", "SS-5", L20, .psr = PSR_S_ET,
          .no_allow_interrupts = true, .halts = true },
        { "2.0/self-return", "SS-5", L20, .psr = PSR_S_ET,
          .self_return = true, .halts = true },
        { "2.0/early-idle", "SS-5", L20, .psr = PSR_S_ET,
          .no_allow_interrupts = true, .self_return = true, .halts = true },
        { "2.0/early-need-resched", "SS-5", L20, .psr = PSR_S_ET,
          .no_allow_interrupts = true, .self_return = true, .need_resched = 1 },
        { "2.0/other-counter", "SS-5", L20, .psr = PSR_S_ET,
          .self_return = true, .bad_top = true },
        { "2.0/self-return-other-schedule", "SS-5", L20, .psr = PSR_S_ET,
          .self_return = true, .bad_schedule = true },
        /* Linux 2.4.27 (Debian 3.1): the need_resched word */
        { "2.4/idle", "SS-20", L24, .psr = PSR_S_ET, .halts = true },
        { "2.4/idle-ss10", "SS-10", L24, .psr = PSR_S_ET, .halts = true },
        { "2.4/off", "SS-20,linux-idle=off", L24, .psr = PSR_S_ET },
        { "2.4/need-resched", "SS-20", L24, .need_resched = 1,
          .psr = PSR_S_ET },
        { "2.4/pil15", "SS-20", L24, .psr = PSR_S_ET_PIL15 },
        { "2.4/smp2", "SS-20 -smp 2", L24, .psr = PSR_S_ET },
        { "2.4/other-top", "SS-20", L24, .psr = PSR_S_ET, .bad_top = true },
        { "2.4/other-test", "SS-20", L24, .psr = PSR_S_ET, .bad_test = true },
        { "2.4/tick", "SS-5", L24, .psr = PSR_S_ET, .tick = true },
        /* Linux 2.6.8 (Debian 3.1): TIF_NEED_RESCHED */
        { "2.6.8/idle", "SS-20", L268, .psr = PSR_S_ET, .halts = true },
        { "2.6.8/need-resched", "SS-20", L268, .flags = 8,
          .psr = PSR_S_ET },
        /* another flag: still nothing to schedule */
        { "2.6.8/other-flag", "SS-20", L268, .flags = 4, .psr = PSR_S_ET,
          .halts = true },
        { "2.6.8/tick", "SS-5", L268, .psr = PSR_S_ET, .tick = true },
        /* Linux 2.6.18 (Debian 4.0): the wait loop */
        { "2.6.18/idle", "SS-20", L2618, .psr = PSR_S_ET, .halts = true },
        { "2.6.18/need-resched", "SS-20", L2618, .flags = 8,
          .psr = PSR_S_ET },
        { "2.6.18/off", "SS-20,linux-idle=off", L2618, .psr = PSR_S_ET },
        { "2.6.18/pil15", "SS-20", L2618, .psr = PSR_S_ET_PIL15 },
        { "2.6.18/smp2", "SS-20 -smp 2", L2618, .psr = PSR_S_ET },
        { "2.6.18/tick", "SS-5", L2618, .psr = PSR_S_ET, .tick = true },
    };
    int i;

    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        for (i = 0; i < ARRAY_SIZE(cases); i++) {
            g_autofree char *name =
                g_strdup_printf("sun4m-linux-idle/%s", cases[i].name);

#ifndef CONFIG_TRACE_LOG
            /* The 2.6.18 cases read the trace */
            if (cases[i].layout == L2618) {
                continue;
            }
#endif
            qtest_add_data_func(name, &cases[i], test_idle);
        }
    }

    return g_test_run();
}
