/*
 * QTest testcase for the Western Digital WD8003E and WD8003EB
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define BASE    0x280

/* The station address PROM, whose eight bytes add up to 0xff */
static void check_prom(QTestState *qts, uint8_t id)
{
    uint8_t sum = 0;

    for (int i = 0; i < 8; i++) {
        sum += qtest_inb(qts, BASE + 8 + i);
    }
    g_assert_cmphex(sum, ==, 0xff);
    g_assert_cmphex(qtest_inb(qts, BASE + 8 + 6), ==, id);
}

static void test_8003e(void)
{
    QTestState *qts = qtest_init("-M pc -device wd8003");

    check_prom(qts, 0x03);
    qtest_quit(qts);
}

/* A driver reads the IRQ and the memory address from the 83C583 */
static void test_8003eb(void)
{
    QTestState *qts = qtest_init("-M pc -device "
                                 "wd8003,model=8003eb,irq=5,membase=0xd4000");
    unsigned ir;

    check_prom(qts, 0x25);
    ir = (qtest_inb(qts, BASE + 4) >> 5 & 3) | (qtest_inb(qts, BASE + 1) & 4);
    g_assert_cmpuint(ir, ==, 2);
    g_assert_cmphex(0x80000 | (qtest_inb(qts, BASE) & 0x3f) << 13, ==, 0xd4000);
    g_assert_cmphex(qtest_inb(qts, BASE + 2), ==, BASE >> 5);

    /* the shared memory answers there once MENB is on */
    qtest_outb(qts, BASE, qtest_inb(qts, BASE) | 0x40);
    qtest_writel(qts, 0xd4100, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, 0xd4100), ==, 0x12345678);
    qtest_outb(qts, BASE, qtest_inb(qts, BASE) & ~0x40);
    g_assert_cmphex(qtest_readl(qts, 0xd4100), !=, 0x12345678);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/wd8003/8003e", test_8003e);
    qtest_add_func("/wd8003/8003eb", test_8003eb);
    return g_test_run();
}
