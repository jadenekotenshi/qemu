/*
 * QTest: the cg3's colour map reads back
 *
 * The cg3's Bt458 DAC reads its colour map back through the same address
 * register and red/green/blue counter as the writes. QEMU's cg3 read 0 for
 * the address and the colour map. The Plan 9 2nd Edition kernel reads
 * entry 0 to learn whether 0 is white and drew 8 1/2 with every colour
 * inverted when it got black.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

/* the SS-5's cg3 at 0x50000000, its Bt458 at 0x400000 in it */
#define DAC_ADDR    0x50400000ULL
#define DAC_COLMAP  (DAC_ADDR + 4)

static void set_entry(QTestState *qts, uint8_t i, uint8_t r, uint8_t g,
                      uint8_t b)
{
    qtest_writeb(qts, DAC_ADDR, i);
    qtest_writeb(qts, DAC_COLMAP, r);
    qtest_writeb(qts, DAC_COLMAP, g);
    qtest_writeb(qts, DAC_COLMAP, b);
}

static void test_byte_reads(void)
{
    QTestState *qts = qtest_init("-machine SS-5 -vga cg3");

    set_entry(qts, 0, 0xff, 0xfe, 0xfd);
    set_entry(qts, 1, 0x01, 0x02, 0x03);
    g_assert_cmphex(qtest_readb(qts, DAC_ADDR), ==, 2);

    /* Plan 9's getcolor(): the address, then red, green and blue */
    qtest_writeb(qts, DAC_ADDR, 0);
    g_assert_cmphex(qtest_readb(qts, DAC_COLMAP), ==, 0xff);
    g_assert_cmphex(qtest_readb(qts, DAC_COLMAP), ==, 0xfe);
    g_assert_cmphex(qtest_readb(qts, DAC_COLMAP), ==, 0xfd);
    /* on to the next entry */
    g_assert_cmphex(qtest_readb(qts, DAC_ADDR), ==, 1);
    g_assert_cmphex(qtest_readb(qts, DAC_COLMAP), ==, 0x01);
    g_assert_cmphex(qtest_readb(qts, DAC_COLMAP), ==, 0x02);
    g_assert_cmphex(qtest_readb(qts, DAC_COLMAP), ==, 0x03);

    /* a new address starts at red again */
    qtest_writeb(qts, DAC_ADDR, 1);
    g_assert_cmphex(qtest_readb(qts, DAC_COLMAP), ==, 0x01);
    qtest_writeb(qts, DAC_ADDR, 0);
    g_assert_cmphex(qtest_readb(qts, DAC_COLMAP), ==, 0xff);
    qtest_quit(qts);
}

/* a long word reads four bytes, the first in the top, as a write takes them */
static void test_long_read(void)
{
    QTestState *qts = qtest_init("-machine SS-5 -vga cg3");

    qtest_writeb(qts, DAC_ADDR, 0x10);
    qtest_writel(qts, DAC_COLMAP, 0x11223344);
    qtest_writel(qts, DAC_COLMAP, 0x55667788);
    qtest_writeb(qts, DAC_ADDR, 0x10);
    g_assert_cmphex(qtest_readl(qts, DAC_COLMAP), ==, 0x11223344);
    g_assert_cmphex(qtest_readl(qts, DAC_COLMAP), ==, 0x55667788);
    g_assert_cmphex(qtest_readb(qts, DAC_ADDR), ==, 0x12);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/sun4m/cg3/dac/byte-reads", test_byte_reads);
    qtest_add_func("/sun4m/cg3/dac/long-read", test_long_read);
    return g_test_run();
}
