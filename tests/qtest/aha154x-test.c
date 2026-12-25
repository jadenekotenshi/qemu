/*
 * QTest for the interrupts of the Adaptec AHA-154x
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"

#define CTRL        0x330
#define DATA        0x331
#define INTR        0x332
#define IRQ         11

#define CTRL_IRST   0x20
#define CTRL_SRST   0x40

#define MB          0x10000     /* 2 mailboxes out, then 2 in */
#define CCB1        0x11000
#define CCB2        0x12000

static void put_mailbox(int n, uint32_t ccb)
{
    writeb(MB + n * 4 + 1, ccb >> 16);
    writeb(MB + n * 4 + 2, ccb >> 8);
    writeb(MB + n * 4 + 3, ccb);
    writeb(MB + n * 4, 1);
}

/* Two commands for target 5, which is not there: both end at once */
static void start(const char *args)
{
    int i;

    qtest_start(args);
    qtest_irq_intercept_in(global_qtest, "ioapic");
    outb(CTRL, CTRL_SRST);
    outb(DATA, 0x01);
    outb(DATA, 2);
    outb(DATA, MB >> 16);
    outb(DATA, (MB >> 8) & 0xff);
    outb(DATA, MB & 0xff);
    outb(CTRL, CTRL_IRST);
    g_assert_false(get_irq(IRQ));

    for (i = 0; i < 16; i++) {
        writeb(MB + i, 0);
    }
    qtest_memset(global_qtest, CCB1, 0, 32);
    qtest_memset(global_qtest, CCB2, 0, 32);
    writeb(CCB1 + 1, 5 << 5);
    writeb(CCB2 + 1, 5 << 5);
    writeb(CCB1 + 2, 6);
    writeb(CCB2 + 2, 6);
    put_mailbox(0, CCB1);
    put_mailbox(1, CCB2);
    outb(DATA, 0x02);
}

static void check_mbi(int n)
{
    g_assert_true(get_irq(IRQ));
    g_assert_cmphex(inb(INTR), ==, 0x81);
    g_assert_cmphex(readb(MB + 8 + n * 4), ==, 4);
    if (n == 0) {
        /* One mailbox in at a time */
        g_assert_cmphex(readb(MB + 12), ==, 0);
    }
    outb(CTRL, CTRL_IRST);
}

static void test_no_delay(void)
{
    start("-machine pc -device aha154x");
    check_mbi(0);
    check_mbi(1);
    g_assert_false(get_irq(IRQ));
    qtest_end();
}

static void test_delay(void)
{
    int i;

    start("-machine pc -device aha154x,irq-delay-us=1000");
    for (i = 0; i < 2; i++) {
        g_assert_false(get_irq(IRQ));
        clock_step(900 * 1000);
        g_assert_false(get_irq(IRQ));
        g_assert_cmphex(readb(MB + 8 + i * 4), ==, 0);
        clock_step(200 * 1000);
        check_mbi(i);
    }
    clock_step(2 * 1000 * 1000);
    g_assert_false(get_irq(IRQ));
    qtest_end();
}

/* A reset forgets the mailbox in that waits */
static void test_delay_reset(void)
{
    start("-machine pc -device aha154x,irq-delay-us=1000");
    outb(CTRL, CTRL_SRST);
    clock_step(5 * 1000 * 1000);
    g_assert_cmphex(readb(MB + 8), ==, 0);
    g_assert_cmphex(inb(INTR) & 0x01, ==, 0);
    qtest_end();
}

/* A host command shows in the interrupt register before its IRQ */
static void test_delay_hacc(void)
{
    int i;

    start("-machine pc -device aha154x,irq-delay-us=1000");
    outb(CTRL, CTRL_SRST);
    outb(DATA, 0x04);
    for (i = 0; i < 4; i++) {
        inb(DATA);
    }
    g_assert_cmphex(inb(INTR) & 0x04, ==, 0x04);
    g_assert_false(get_irq(IRQ));
    clock_step(1100 * 1000);
    g_assert_true(get_irq(IRQ));
    outb(CTRL, CTRL_IRST);
    g_assert_false(get_irq(IRQ));
    qtest_end();
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/aha154x/irq/no-delay", test_no_delay);
    qtest_add_func("/aha154x/irq/delay", test_delay);
    qtest_add_func("/aha154x/irq/delay-reset", test_delay_reset);
    qtest_add_func("/aha154x/irq/delay-hacc", test_delay_hacc);
    return g_test_run();
}
