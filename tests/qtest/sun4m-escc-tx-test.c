/*
 * QTest: the paced Tx interrupt of a sun4m serial port (escc tx-pace-ns)
 *
 * Linux 2.0's zs driver writes one character per Tx interrupt and returns
 * from the interrupt with traps on before its rett. When the next Tx
 * interrupt is back at once, it nests there for every character until the
 * kernel stack runs out. With -global escc.tx-pace-ns=N the Tx buffer stays
 * full for N ns after a write: RR0's Tx Buffer Empty and the interrupt come
 * then. A channel reset empties the buffer and drops the interrupt to come.
 * Every byte the guest writes reaches the backend at once, also one written
 * while the buffer is still full. The default (0) empties the buffer and
 * interrupts at once, as before. A reset of the Tx interrupt then leaves the
 * one of a character written after the guest last read RR3.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

/* SPARCstation 5: ttya is channel A of the second chip, a register every 2 */
#define ESCC            0x71100000ULL
#define TTYA_CTRL       (ESCC + 4)
#define TTYA_DATA       (ESCC + 6)

#define INTCTL_PENDING  0x71e10000ULL
#define SERIAL_IRQ      (1 << 15)

#define WR0_RES_TXINT   0x28
#define WR1_TXINT       0x02
#define WR5_TX8_TXEN    0x68
#define WR9_MIE         0x08
#define WR9_RESET_A     0x80

#define RR0_TXEMPTY     0x04
#define RR1_ALLSENT     0x01
#define RR3_TXINTA      0x10

#define PACE_NS         100000
#define PACED           "-global escc.tx-pace-ns=100000"

static uint8_t rreg(QTestState *qts, uint8_t reg)
{
    qtest_writeb(qts, TTYA_CTRL, reg);
    return qtest_readb(qts, TTYA_CTRL);
}

static void wreg(QTestState *qts, uint8_t reg, uint8_t val)
{
    qtest_writeb(qts, TTYA_CTRL, reg);
    qtest_writeb(qts, TTYA_CTRL, val);
}

static bool irq(QTestState *qts)
{
    return qtest_readl(qts, INTCTL_PENDING) & SERIAL_IRQ;
}

static QTestState *start(const char *extra)
{
    QTestState *qts = qtest_initf("-machine SS-5 -display none %s", extra);

    wreg(qts, 5, WR5_TX8_TXEN);
    wreg(qts, 1, WR1_TXINT);
    wreg(qts, 9, WR9_MIE);
    g_assert_true(rreg(qts, 0) & RR0_TXEMPTY);
    g_assert_false(irq(qts));
    return qts;
}

static void test_paced(void)
{
    QTestState *qts = start(PACED);
    int i;

    for (i = 0; i < 2; i++) {
        qtest_writeb(qts, TTYA_DATA, 'a' + i);

        /* the character is still in the Tx buffer */
        g_assert_false(rreg(qts, 0) & RR0_TXEMPTY);
        g_assert_false(rreg(qts, 1) & RR1_ALLSENT);
        g_assert_false(irq(qts));
        qtest_clock_step(qts, PACE_NS - 1);
        g_assert_false(rreg(qts, 0) & RR0_TXEMPTY);
        g_assert_false(irq(qts));

        /* it has left: the buffer is empty and asks for the next */
        qtest_clock_step(qts, 1);
        g_assert_true(rreg(qts, 0) & RR0_TXEMPTY);
        g_assert_true(rreg(qts, 1) & RR1_ALLSENT);
        g_assert_cmphex(rreg(qts, 3), ==, RR3_TXINTA);
        g_assert_true(irq(qts));

        qtest_writeb(qts, TTYA_CTRL, WR0_RES_TXINT);
        g_assert_false(irq(qts));
    }
    qtest_quit(qts);
}

static void test_write_while_busy(void)
{
    g_autofree char *path = NULL;
    g_autofree char *extra = NULL;
    g_autofree char *out = NULL;
    const char *text = "write while busy\r\n";
    QTestState *qts;
    size_t len;
    int fd, i;

    fd = g_file_open_tmp("sun4m-escc-tx-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    extra = g_strdup_printf(PACED " -chardev file,id=ttya,path=%s "
                            "-serial chardev:ttya", path);
    qts = start(extra);

    /*
     * A guest that gives up waiting for Tx Buffer Empty and writes anyway
     * (Linux's sunzilog_putchar after its polling loop): every byte goes
     * out, and one Tx interrupt comes tx-pace-ns after the last write.
     */
    for (i = 0; text[i]; i++) {
        qtest_writeb(qts, TTYA_DATA, text[i]);
        g_assert_false(rreg(qts, 0) & RR0_TXEMPTY);
    }
    g_assert_false(irq(qts));
    qtest_clock_step(qts, PACE_NS);
    g_assert_true(rreg(qts, 0) & RR0_TXEMPTY);
    g_assert_true(irq(qts));
    qtest_quit(qts);

    g_assert_true(g_file_get_contents(path, &out, &len, NULL));
    g_assert_cmpstr(out, ==, text);
    unlink(path);
}

static void test_reset_while_busy(void)
{
    QTestState *qts = start(PACED);

    qtest_writeb(qts, TTYA_DATA, 'x');
    g_assert_false(rreg(qts, 0) & RR0_TXEMPTY);

    /* the reset empties the buffer; no interrupt comes for the character */
    wreg(qts, 9, WR9_RESET_A);
    g_assert_true(rreg(qts, 0) & RR0_TXEMPTY);
    wreg(qts, 1, WR1_TXINT);
    wreg(qts, 9, WR9_MIE);
    qtest_clock_step(qts, 2 * PACE_NS);
    g_assert_false(irq(qts));
    g_assert_cmphex(rreg(qts, 3), ==, 0);

    qtest_quit(qts);
}

static void test_unpaced(void)
{
    /* the default: the buffer empties and interrupts at once */
    QTestState *qts = start("");

    qtest_writeb(qts, TTYA_DATA, 'y');
    g_assert_true(rreg(qts, 0) & RR0_TXEMPTY);
    g_assert_true(irq(qts));

    qtest_quit(qts);
}

/*
 * FreeBSD with two CPUs: one reads RR3 for the last character's interrupt, the
 * other writes the next character, then the first resets the interrupt.
 */
static void test_reset_after_write(void)
{
    QTestState *qts = start("");

    qtest_writeb(qts, TTYA_DATA, 'a');
    g_assert_cmphex(rreg(qts, 3), ==, RR3_TXINTA);
    qtest_writeb(qts, TTYA_DATA, 'b');
    qtest_writeb(qts, TTYA_CTRL, WR0_RES_TXINT);
    g_assert_true(irq(qts));

    /* this one it has read */
    g_assert_cmphex(rreg(qts, 3), ==, RR3_TXINTA);
    qtest_writeb(qts, TTYA_CTRL, WR0_RES_TXINT);
    g_assert_false(irq(qts));
    g_assert_cmphex(rreg(qts, 3), ==, 0);

    /* so it has when it waited for the buffer to empty, or never read RR3 */
    qtest_writeb(qts, TTYA_DATA, 'c');
    g_assert_cmphex(rreg(qts, 3), ==, RR3_TXINTA);
    qtest_writeb(qts, TTYA_DATA, 'd');
    g_assert_true(rreg(qts, 0) & RR0_TXEMPTY);
    qtest_writeb(qts, TTYA_CTRL, WR0_RES_TXINT);
    g_assert_false(irq(qts));
    qtest_writeb(qts, TTYA_DATA, 'e');
    qtest_writeb(qts, TTYA_CTRL, WR0_RES_TXINT);
    g_assert_false(irq(qts));
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/sun4m/escc-tx/paced", test_paced);
    qtest_add_func("/sun4m/escc-tx/write-while-busy", test_write_while_busy);
    qtest_add_func("/sun4m/escc-tx/reset-while-busy", test_reset_while_busy);
    qtest_add_func("/sun4m/escc-tx/unpaced", test_unpaced);
    qtest_add_func("/sun4m/escc-tx/reset-after-write", test_reset_after_write);

    return g_test_run();
}
