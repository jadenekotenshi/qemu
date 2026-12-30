/*
 * QTest: %pil keeps 4 bits on sun4u
 *
 * PIL is a 4-bit register: a write takes the low 4 bits of the value.
 * Solaris's boot loader writes 0x100 and means 0. With the whole value
 * kept, %pil read back 0x100 and no interrupt level was above it: a soft
 * interrupt that was posted then waited until the next write of %pil.
 *
 * The PROM jumps to a program in RAM with the MMU off. It writes %pil,
 * reads it back, and posts soft interrupt 5. The handler of level 5 counts
 * and clears it. A write of %pstate ends a translation block, and
 * QEMU takes an interrupt between two of them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

#define CODE_PA         0x10000ULL
#define TBA_PA          0x20000ULL      /* 32K aligned */
#define VEC_PA(tt)      (TBA_PA + ((tt) << 5))
#define TT_LEVEL5       0x45

/* RAM, reached from %g0: what the program saw */
#define RAM_COUNT       0x800ULL        /* level 5 interrupts taken */
#define RAM_PIL_0       0x808ULL        /* %pil after a write of 0x100 */
#define RAM_COUNT_0     0x810ULL        /* taken at that %pil */
#define RAM_PIL_5       0x818ULL        /* %pil after a write of 0x105 */
#define RAM_COUNT_5     0x820ULL        /* taken at that %pil */
#define RAM_COUNT_4     0x828ULL        /* taken after a write of 0x104 */
#define RAM_DONE        0x830ULL

static const uint32_t code[] = {
    0x8f902000,     /*        wrpr  %g0, 0, %tl */
    0x03000080,     /*        sethi %hi(0x20000), %g1 */
    0x8b906000,     /*        wrpr  %g1, 0, %tba */
    0x91902100,     /*        wrpr  %g0, 0x100, %pil */
    0x8d902006,     /*        wrpr  %g0, 6, %pstate    PRIV, IE */
    0x85520000,     /*        rdpr  %pil, %g2 */
    0xc4702808,     /*        stx   %g2, [%g0 + 0x808] */
    0xa9802020,     /*        wr    %g0, 0x20, %set_softint */
    0x8d902006,     /*        wrpr  %g0, 6, %pstate    the same */
    0xc4582800,     /*        ldx   [%g0 + 0x800], %g2 */
    0xc4702810,     /*        stx   %g2, [%g0 + 0x810] */
    0x91902105,     /*        wrpr  %g0, 0x105, %pil */
    0x85520000,     /*        rdpr  %pil, %g2 */
    0xc4702818,     /*        stx   %g2, [%g0 + 0x818] */
    0xa9802020,     /*        wr    %g0, 0x20, %set_softint */
    0x8d902006,     /*        wrpr  %g0, 6, %pstate    the same */
    0xc4582800,     /*        ldx   [%g0 + 0x800], %g2 */
    0xc4702820,     /*        stx   %g2, [%g0 + 0x820] */
    0x91902104,     /*        wrpr  %g0, 0x104, %pil */
    0x8d902006,     /*        wrpr  %g0, 6, %pstate    the same */
    0xc4582800,     /*        ldx   [%g0 + 0x800], %g2 */
    0xc4702828,     /*        stx   %g2, [%g0 + 0x828] */
    0x84102001,     /*        mov   1, %g2 */
    0xc4702830,     /*        stx   %g2, [%g0 + 0x830] */
    0x10800000,     /* done:  ba    done */
    0x01000000,     /*         nop */
};

static const uint32_t level5[] = {
    0xc2582800,     /*        ldx   [%g0 + 0x800], %g1 */
    0x82006001,     /*        inc   %g1 */
    0xc2702800,     /*        stx   %g1, [%g0 + 0x800] */
    0xab802020,     /*        wr    %g0, 0x20, %clear_softint */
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
    fd = g_file_open_tmp("sun4u-pil-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

static void test_four_bits(void)
{
    g_autofree char *prom = write_prom();
    gint64 end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    QTestState *qts = qtest_initf("-machine sun4u -accel tcg -nodefaults "
                                  "-bios %s -S", prom);
    int i;

    for (i = 0; i < ARRAY_SIZE(code); i++) {
        qtest_writel(qts, CODE_PA + 4 * i, code[i]);
    }
    for (i = 0; i < ARRAY_SIZE(level5); i++) {
        qtest_writel(qts, VEC_PA(TT_LEVEL5) + 4 * i, level5[i]);
    }
    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");
    while (!qtest_readq(qts, RAM_DONE) && g_get_monotonic_time() < end) {
        g_usleep(10 * 1000);
    }
    g_assert_cmpuint(qtest_readq(qts, RAM_DONE), ==, 1);

    /* 0x100 is 0: level 5 is taken at once */
    g_assert_cmphex(qtest_readq(qts, RAM_PIL_0), ==, 0);
    g_assert_cmpuint(qtest_readq(qts, RAM_COUNT_0), ==, 1);
    /* 0x105 is 5: level 5 waits, until 0x104 makes it 4 */
    g_assert_cmphex(qtest_readq(qts, RAM_PIL_5), ==, 5);
    g_assert_cmpuint(qtest_readq(qts, RAM_COUNT_5), ==, 1);
    g_assert_cmpuint(qtest_readq(qts, RAM_COUNT_4), ==, 2);

    qtest_quit(qts);
    unlink(prom);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        qtest_add_func("sun4u-pil/four-bits", test_four_bits);
    }

    return g_test_run();
}
