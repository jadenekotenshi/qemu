/*
 * QTest: ROP counts of the SX on the SPARCstation 20's CG14
 *
 * Xsun builds the ROP instruction as 0x90000000 | ((n - 1) << 24), so a count
 * of 32 looks like 16. It uses that in two ways after a load of 32 registers:
 * one ROP that means all 32 (the XOR outline of a window move), and two ROPs
 * of 16, the second for registers 16 to 31 (a PutImage with GXxor). At the end
 * of a row the second ROP is shorter. Each case here XORs 0xff into white
 * 32 bit pixels: every pixel the load covered must change once, no more.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define VRAM            0xfc000000ULL   /* 32 bit X B G R pixels */
#define SX_BASE         0xf80000000ULL
#define SX_WINDOW       0x800000000ULL  /* + the address the insn works on */
#define SX_PLANEMASK    (SX_BASE + 0x10)
#define SX_ROP_CONTROL  (SX_BASE + 0x14)
#define SX_INSTRUCTIONS (SX_BASE + 0x20)
#define SX_QUEUED_R(n)  (SX_BASE + 0x300 + 4 * (n))

#define WHITE           0x00ffffffu
#define ROP_XOR         0x66

/* LONG (32 bit) loads and plane masked stores, as Xsun issues them */
#define SX_LDL(cnt, reg)  (0x80000000u | (((cnt) - 1) << 23) | (0xau << 19) | \
                           (0x1bu << 14) | ((reg) << 7))
#define SX_STL(cnt, reg)  (0x80000000u | (((cnt) - 1) << 23) | (0x1u << 19) | \
                           (0x1bu << 14) | ((reg) << 7))
/* ROP, mask bits per bit (mode 1); cnt 16 and 32 give the same word */
#define SX_ROP(cnt, sa, d, sb) (0x90000000u | ((((cnt) - 1) & 0xf) << 24) | \
                                (1u << 21) | ((sa) << 14) | ((d) << 7) | (sb))

#define SRC  10     /* the source pixels, 0xff */
#define DST  42     /* the screen's pixels, loaded */

static QTestState *sx_start(void)
{
    QTestState *qts = qtest_init("-M SS-20 -vga cg14");
    int i;

    qtest_writel(qts, SX_PLANEMASK, 0xffffffff);
    qtest_writel(qts, SX_ROP_CONTROL, ROP_XOR);
    for (i = 0; i < 32; i++) {
        qtest_writel(qts, SX_QUEUED_R(SRC + i), 0xff);
    }
    for (i = 0; i < 40; i++) {
        qtest_writel(qts, VRAM + 4 * i, WHITE);
    }
    return qts;
}

/* pixels 0 .. n-1 must be white XOR 0xff, the ones after them white */
static void check_pixels(QTestState *qts, unsigned n)
{
    unsigned i;

    for (i = 0; i < 40; i++) {
        uint32_t want = i < n ? (WHITE ^ 0xff) : WHITE;

        g_assert_cmphex(qtest_readl(qts, VRAM + 4 * i), ==, want);
    }
}

/* GXxor PutImage: load 32, two ROPs of 16 into the loaded registers, store */
static void test_two_rops(void)
{
    QTestState *qts = sx_start();

    qtest_writel(qts, SX_WINDOW + VRAM, SX_LDL(32, DST));
    qtest_writel(qts, SX_INSTRUCTIONS, SX_ROP(16, DST, DST, SRC));
    qtest_writel(qts, SX_INSTRUCTIONS, SX_ROP(16, DST + 16, DST + 16,
                                              SRC + 16));
    qtest_writel(qts, SX_WINDOW + VRAM, SX_STL(32, DST));
    check_pixels(qts, 32);
    qtest_quit(qts);
}

/* the XOR outline: load 32, one ROP that says 16 and means 32, store */
static void test_one_rop(void)
{
    QTestState *qts = sx_start();

    qtest_writel(qts, SX_WINDOW + VRAM, SX_LDL(32, DST));
    qtest_writel(qts, SX_INSTRUCTIONS, SX_ROP(32, DST, DST, SRC));
    qtest_writel(qts, SX_WINDOW + VRAM, SX_STL(32, DST));
    check_pixels(qts, 32);
    qtest_quit(qts);
}

/* the end of a row: load 26, ROPs of 16 and 10, store 26 */
static void test_row_end(void)
{
    QTestState *qts = sx_start();

    qtest_writel(qts, SX_WINDOW + VRAM, SX_LDL(26, DST));
    qtest_writel(qts, SX_INSTRUCTIONS, SX_ROP(16, DST, DST, SRC));
    qtest_writel(qts, SX_INSTRUCTIONS, SX_ROP(10, DST + 16, DST + 16,
                                              SRC + 16));
    qtest_writel(qts, SX_WINDOW + VRAM, SX_STL(26, DST));
    check_pixels(qts, 26);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/sun4m/sx/rop/two-of-16", test_two_rops);
    qtest_add_func("/sun4m/sx/rop/one-for-32", test_one_rop);
    qtest_add_func("/sun4m/sx/rop/row-end", test_row_end);
    return g_test_run();
}
