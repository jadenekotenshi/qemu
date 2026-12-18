/*
 * QTest for LEMU's NuBus video card (nubus-lemufb) on the Quadra 800
 *
 * The machine starts without its ROM, with no monitor on the built-in
 * video, so the card is in slot C. The test makes the driver's calls
 * through the card's registers, with parameter blocks in RAM: a call from
 * 24-bit mode gives pointers with flags in their top byte, which the card
 * must strip, or it reads and writes the wrong memory.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define LFB_BASE        0xfc000000u
#define LFB_REGS        (LFB_BASE + 0xf00000)
#define R_ID            (LFB_REGS + 0x00)
#define R_PB            (LFB_REGS + 0x04)
#define R_CALL          (LFB_REGS + 0x08)
#define R_RESULT        (LFB_REGS + 0x0c)
#define R_MODE          (LFB_REGS + 0x18)

#define CALL_CONTROL    2
#define CALL_STATUS     3
#define CALL_24BIT      0x100

#define PB              0x10000     /* CntrlParam: csCode 26, csParam 28 */
#define PARAM           0x10100     /* VDPageInfo or VDSetEntryRecord */
#define TABLE           0x10200     /* ColorSpec table */

#define cscSetMode      2
#define cscGetMode      2
#define cscGetEntries   3
#define cscGetGamma     8

/* A call to the card, as the driver makes it; returns the result */
static int32_t lfb_call(QTestState *qts, int call, int code, uint32_t pb,
                        uint32_t param)
{
    qtest_writew(qts, PB + 26, code);
    qtest_writel(qts, PB + 28, param);
    qtest_writel(qts, R_PB, pb);
    qtest_writel(qts, R_CALL, call);
    return qtest_readl(qts, R_RESULT);
}

static QTestState *lfb_init(void)
{
    QTestState *qts = qtest_init("-M q800,builtin-video=off "
                                 "-device nubus-lemufb,width=640,height=480");

    g_assert_cmphex(qtest_readl(qts, R_ID), ==, 0x4c4d4642);
    return qts;
}

/* From 24-bit mode: the flags in the pointers' top byte are not address */
static void test_call_24bit(void)
{
    QTestState *qts = lfb_init();

    /* cscSetMode to 8 bits, with the pointers of a locked handle */
    qtest_writew(qts, PARAM, 0x83);
    qtest_writew(qts, PARAM + 6, 0);
    g_assert_cmpint(lfb_call(qts, CALL_CONTROL | CALL_24BIT, cscSetMode,
                             0x80000000 | PB, 0xc0000000 | PARAM), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_MODE), ==, 0x83);
    g_assert_cmphex(qtest_readl(qts, PARAM + 8), ==, LFB_BASE);

    /* cscGetEntries writes the colours to the caller's table */
    qtest_writel(qts, PARAM, 0x20000000 | TABLE);
    qtest_writew(qts, PARAM + 4, 0);
    qtest_writew(qts, PARAM + 6, 1);
    qtest_writel(qts, TABLE, 0xffffffff);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS | CALL_24BIT, cscGetEntries,
                             0x80000000 | PB, 0x80000000 | PARAM), ==, 0);
    g_assert_cmphex(qtest_readw(qts, TABLE), ==, 0);
    g_assert_cmphex(qtest_readw(qts, TABLE + 2), ==, 0xffff);
    g_assert_cmphex(qtest_readw(qts, TABLE + 8), ==, 1);
    qtest_quit(qts);
}

/* From 32-bit mode the pointers are used as they are */
static void test_call_32bit(void)
{
    QTestState *qts = lfb_init();

    qtest_writel(qts, PARAM, 0xffffffff);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetMode, PB, PARAM), ==, 0);
    g_assert_cmphex(qtest_readw(qts, PARAM), ==, 0x80);
    g_assert_cmphex(qtest_readl(qts, PARAM + 8), ==, LFB_BASE);
    qtest_quit(qts);
}

/*
 * GetGamma is the driver's: its table is in RAM, where a caller in 24-bit
 * mode can read it. The card has no table in slot space for it.
 */
static void test_no_gamma_in_slot_space(void)
{
    QTestState *qts = lfb_init();

    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetGamma, PB, PARAM), ==,
                    -18);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/q800-lemufb/call-24bit", test_call_24bit);
    qtest_add_func("/q800-lemufb/call-32bit", test_call_32bit);
    qtest_add_func("/q800-lemufb/no-gamma-in-slot-space",
                   test_no_gamma_in_slot_space);

    return g_test_run();
}
