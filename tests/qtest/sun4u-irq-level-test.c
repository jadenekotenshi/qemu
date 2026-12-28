/*
 * QTest: only PSTATE.IE and PIL hold an interrupt back on sun4u
 *
 * The CPU takes interrupt_level_n when PSTATE.IE is set and n is above
 * %pil, whatever the trap level and the type of the last trap are. QEMU
 * also held it back while %tt at this trap level was that of a higher
 * interrupt level. FreeBSD runs its whole kernel at TL 1: after a tick
 * interrupt (level 14) from a process %tt stayed 0x4e there, and lower
 * interrupts waited until the kernel went back to a process.
 *
 * The PROM jumps to a program in RAM with the MMU off. It posts soft
 * interrupt 14; the handler stays at TL 1, sets %pil and turns interrupts
 * on, as FreeBSD does, and posts soft interrupt 5. The handler of level 5
 * stores %tl and %tt of the level it interrupted. A write of
 * %pstate or %pil ends a translation block, and QEMU takes an interrupt
 * between two of them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

#define CODE_PA         0x10000ULL
#define TBA_PA          0x20000ULL      /* 32K aligned */
#define VEC_PA(tt)      (TBA_PA + ((tt) << 5))
#define VEC_TL1_PA(tt)  (VEC_PA(tt) + 0x4000)   /* for a trap at TL > 0 */
#define TT_LEVEL5       0x45
#define TT_LEVEL14      0x4e

/* RAM, reached from %g0: what the program saw */
#define RAM_COUNT       0x800ULL        /* level 5 interrupts taken */
#define RAM_TL          0x808ULL        /* %tl in the last one */
#define RAM_TT          0x810ULL        /* %tt of the trap level below */
#define RAM_PIL_HOLDS   0x818ULL        /* taken at TL 1 with %pil 5 */
#define RAM_IE_HOLDS    0x820ULL        /* ... with %pil 0, IE off */
#define RAM_TAKEN       0x828ULL        /* ... with %pil 0, IE on */
#define RAM_DONE        0x830ULL

static const uint32_t code[] = {
    0x8f902000,     /*        wrpr  %g0, 0, %tl */
    0x03000080,     /*        sethi %hi(0x20000), %g1 */
    0x8b906000,     /*        wrpr  %g1, 0, %tba */
    0x91902000,     /*        wrpr  %g0, 0, %pil */
    0x8d902006,     /*        wrpr  %g0, 6, %pstate    PRIV, IE */
    0x03000010,     /*        sethi %hi(0x4000), %g1 */
    0xa9804000,     /*        wr    %g1, 0, %set_softint   level 14 */
    0x8d902006,     /*        wrpr  %g0, 6, %pstate    the same */
    0x84102001,     /*        mov   1, %g2 */
    0xc4702830,     /*        stx   %g2, [%g0 + 0x830] */
    0x10800000,     /* done:  ba    done */
    0x01000000,     /*         nop */
};

/* Its 16 instructions take the slots of 0x4f and 0x50 too */
static const uint32_t level14[] = {
    0x03000010,     /*        sethi %hi(0x4000), %g1 */
    0xab804000,     /*        wr    %g1, 0, %clear_softint */
    0xa9802020,     /*        wr    %g0, 0x20, %set_softint   level 5 */
    0x91902005,     /*        wrpr  %g0, 5, %pil */
    0x8d902006,     /*        wrpr  %g0, 6, %pstate    PRIV, IE */
    0xc4582800,     /*        ldx   [%g0 + 0x800], %g2 */
    0xc4702818,     /*        stx   %g2, [%g0 + 0x818] */
    0x8d902004,     /*        wrpr  %g0, 4, %pstate    PRIV */
    0x91902000,     /*        wrpr  %g0, 0, %pil */
    0xc4582800,     /*        ldx   [%g0 + 0x800], %g2 */
    0xc4702820,     /*        stx   %g2, [%g0 + 0x820] */
    0x8d902006,     /*        wrpr  %g0, 6, %pstate    PRIV, IE */
    0xc4582800,     /*        ldx   [%g0 + 0x800], %g2 */
    0xc4702828,     /*        stx   %g2, [%g0 + 0x828] */
    0x8d902004,     /*        wrpr  %g0, 4, %pstate    PRIV */
    0x83f00000,     /*        retry */
};

/* Its 12 instructions take the slots of 0x46 too */
static const uint32_t level5[] = {
    0xab802020,     /*        wr    %g0, 0x20, %clear_softint */
    0xc2582800,     /*        ldx   [%g0 + 0x800], %g1 */
    0x82006001,     /*        inc   %g1 */
    0xc2702800,     /*        stx   %g1, [%g0 + 0x800] */
    0x8551c000,     /*        rdpr  %tl, %g2 */
    0xc4702808,     /*        stx   %g2, [%g0 + 0x808] */
    0x8620a001,     /*        sub   %g2, 1, %g3 */
    0x8f90e000,     /*        wrpr  %g3, 0, %tl */
    0x8750c000,     /*        rdpr  %tt, %g3 */
    0xc6702810,     /*        stx   %g3, [%g0 + 0x810] */
    0x8f90a000,     /*        wrpr  %g2, 0, %tl */
    0x83f00000,     /*        retry */
};

/* PROM: at the power-on reset vector (+ 0x20), jump to the program */
static char *write_prom(void)
{
    uint32_t be[16] = { 0 };
    char *path = NULL;
    int fd;

    be[8] = cpu_to_be32(0x03000040);    /* sethi %hi(0x10000), %g1 */
    be[9] = cpu_to_be32(0x81c06000);    /* jmpl  %g1, %g0 */
    be[10] = cpu_to_be32(0x01000000);   /* nop */
    fd = g_file_open_tmp("sun4u-irq-level-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

static void write_code(QTestState *qts, uint64_t pa, const uint32_t *insn,
                       int n)
{
    int i;

    for (i = 0; i < n; i++) {
        qtest_writel(qts, pa + 4 * i, insn[i]);
    }
}

static void test_nested(void)
{
    g_autofree char *prom = write_prom();
    gint64 end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    QTestState *qts = qtest_initf("-machine sun4u -accel tcg -nodefaults "
                                  "-bios %s -S", prom);

    write_code(qts, CODE_PA, code, ARRAY_SIZE(code));
    write_code(qts, VEC_PA(TT_LEVEL14), level14, ARRAY_SIZE(level14));
    write_code(qts, VEC_PA(TT_LEVEL5), level5, ARRAY_SIZE(level5));
    write_code(qts, VEC_TL1_PA(TT_LEVEL5), level5, ARRAY_SIZE(level5));
    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");
    while (!qtest_readq(qts, RAM_DONE) && g_get_monotonic_time() < end) {
        g_usleep(10 * 1000);
    }
    g_assert_cmpuint(qtest_readq(qts, RAM_DONE), ==, 1);

    /* %pil and PSTATE.IE hold it back in the level 14 handler */
    g_assert_cmpuint(qtest_readq(qts, RAM_PIL_HOLDS), ==, 0);
    g_assert_cmpuint(qtest_readq(qts, RAM_IE_HOLDS), ==, 0);
    /* The handler's %tt, 0x4e, does not: taken there, at TL 2 */
    g_assert_cmpuint(qtest_readq(qts, RAM_TAKEN), ==, 1);
    g_assert_cmpuint(qtest_readq(qts, RAM_TL), ==, 2);
    g_assert_cmphex(qtest_readq(qts, RAM_TT), ==, TT_LEVEL14);
    /* and once */
    g_assert_cmpuint(qtest_readq(qts, RAM_COUNT), ==, 1);

    qtest_quit(qts);
    unlink(prom);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        qtest_add_func("sun4u-irq-level/nested", test_nested);
    }

    return g_test_run();
}
