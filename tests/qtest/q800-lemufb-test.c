/*
 * QTest for LEMU's NuBus video card (nubus-lemufb) on the Quadra 800
 *
 * The machine starts without its ROM, with no monitor on the built-in
 * video, so the card is in slot C. The test makes the driver's calls
 * through the card's registers, with parameter blocks in RAM: a call from
 * 24-bit mode gives pointers with flags in their top byte, which the card
 * must strip, or it reads and writes the wrong memory. The Display
 * Manager's calls list the resolutions and switch between them.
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
#define R_SIZE          (LFB_REGS + 0x1c)
#define LFB_ROM_TOP     (LFB_BASE + 0xffffff)

#define CALL_OPEN       1
#define CALL_CONTROL    2
#define CALL_STATUS     3
#define CALL_24BIT      0x100

#define PB              0x10000     /* CntrlParam: csCode 26, csParam 28 */
#define PARAM           0x10100     /* VDPageInfo or VDSetEntryRecord */
#define TABLE           0x10200     /* ColorSpec table */
#define VPBLOCK         0x10300

#define cscSetMode      2
#define cscGetMode      2
#define cscGetEntries   3
#define cscGetGamma     8
#define cscSwitchMode   10
#define cscGetCurMode   10
#define cscGetModeTiming 13
#define cscSavePref     16
#define cscGetPref      16
#define cscGetNextResolution 17
#define cscGetVideoParameters 18

#define FIND_FIRST      0xfffffffeu
#define NO_MORE         0xfffffffdu
#define paramErr        (-50)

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

static QTestState *lfb_init_args(const char *dev)
{
    QTestState *qts = qtest_initf("-M q800,builtin-video=off "
                                  "-device nubus-lemufb,%s", dev);

    g_assert_cmphex(qtest_readl(qts, R_ID), ==, 0x4c4d4642);
    return qts;
}

static QTestState *lfb_init(void)
{
    return lfb_init_args("width=640,height=480");
}

/* cscGetNextResolution after prev; returns the next id */
static uint32_t lfb_next_res(QTestState *qts, uint32_t prev, uint32_t *w,
                             uint32_t *h, uint16_t *max_depth)
{
    qtest_writel(qts, PARAM, prev);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetNextResolution, PB,
                             PARAM), ==, 0);
    *w = qtest_readl(qts, PARAM + 8);
    *h = qtest_readl(qts, PARAM + 12);
    *max_depth = qtest_readw(qts, PARAM + 20);
    return qtest_readl(qts, PARAM + 4);
}

/* cscSwitchMode (VDSwitchInfoRec: csMode, csData, csPage, csBaseAddr) */
static int32_t lfb_switch(QTestState *qts, int mode, uint32_t id)
{
    qtest_writew(qts, PARAM, mode);
    qtest_writel(qts, PARAM + 2, id);
    qtest_writew(qts, PARAM + 6, 0);
    return lfb_call(qts, CALL_CONTROL, cscSwitchMode, PB, PARAM);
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

/*
 * The standard list, the start size first: Monitors lists them in this
 * order, the smallest first. Each is a video sResource: 128 is the start
 * size, the others follow.
 */
static void test_resolutions(void)
{
    static const uint32_t want[][3] = {
        { 640, 480, 128 }, { 800, 600, 129 }, { 832, 624, 130 },
        { 1024, 768, 131 }, { 1152, 870, 132 }, { 1280, 960, 133 },
        { 1280, 1024, 134 }, { 1600, 1200, 135 }, { 1920, 1080, 136 },
        { 2560, 1440, 137 },
    };
    QTestState *qts = lfb_init();
    uint32_t id = FIND_FIRST, w, h;
    uint16_t max;
    int i;

    for (i = 0; i < G_N_ELEMENTS(want); i++) {
        id = lfb_next_res(qts, id, &w, &h, &max);
        g_assert_cmpuint(w, ==, want[i][0]);
        g_assert_cmpuint(h, ==, want[i][1]);
        g_assert_cmpuint(id, ==, want[i][2]);
        g_assert_cmphex(max, ==, 0x85);
    }
    qtest_writel(qts, PARAM, id);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetNextResolution, PB,
                             PARAM), ==, 0);
    g_assert_cmphex(qtest_readl(qts, PARAM + 4), ==, NO_MORE);

    /* An id the card does not have */
    qtest_writel(qts, PARAM, 200);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetNextResolution, PB,
                             PARAM), ==, paramErr);
    qtest_quit(qts);
}

/* The declaration ROM has the board sResource and one for each size */
static void test_rom_directory(void)
{
    QTestState *qts = lfb_init();
    uint32_t hdr = LFB_ROM_TOP - 19, dir, e;
    int32_t ofs;
    int n = 0, last = 0;

    g_assert_cmphex(qtest_readl(qts, hdr + 14), ==, 0x5a932bc7);
    ofs = qtest_readl(qts, hdr) & 0xffffff;
    dir = hdr + (ofs << 8 >> 8);
    for (e = qtest_readl(qts, dir); e >> 24 != 0xff;
         dir += 4, e = qtest_readl(qts, dir)) {
        g_assert_cmpint(e >> 24, >, last);      /* in order of id */
        last = e >> 24;
        n++;
    }
    g_assert_cmpint(n, ==, 1 + 10);
    g_assert_cmpint(last, ==, 137);
    qtest_quit(qts);
}

/* cscSwitchMode: a new size and depth, which the other calls then report */
static void test_switch_mode(void)
{
    QTestState *qts = lfb_init();

    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 640 << 16 | 480);
    g_assert_cmpint(lfb_switch(qts, 0x85, 131), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 1024 << 16 | 768);
    g_assert_cmphex(qtest_readl(qts, R_MODE), ==, 0x85);
    g_assert_cmphex(qtest_readl(qts, PARAM + 8), ==, LFB_BASE);

    qtest_writel(qts, PARAM + 2, 0);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetCurMode, PB, PARAM),
                    ==, 0);
    g_assert_cmphex(qtest_readw(qts, PARAM), ==, 0x85);
    g_assert_cmpuint(qtest_readl(qts, PARAM + 2), ==, 131);

    /* No such size or depth: nothing changes */
    g_assert_cmpint(lfb_switch(qts, 0x85, 200), ==, paramErr);
    g_assert_cmpint(lfb_switch(qts, 0x86, 128), ==, paramErr);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 1024 << 16 | 768);

    /* Back to the start size in 1 bit */
    g_assert_cmpint(lfb_switch(qts, 0x80, 128), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 640 << 16 | 480);
    g_assert_cmphex(qtest_readl(qts, R_MODE), ==, 0x80);
    qtest_quit(qts);
}

/* cscGetVideoParameters: the VPBlock of any size and depth */
static void test_video_params(void)
{
    QTestState *qts = lfb_init();

    qtest_writel(qts, PARAM, 135);              /* 1600x1200 */
    qtest_writew(qts, PARAM + 4, 0x85);         /* 32 bits */
    qtest_writel(qts, PARAM + 6, VPBLOCK);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetVideoParameters, PB,
                             PARAM), ==, 0);
    g_assert_cmpuint(qtest_readw(qts, VPBLOCK + 4), ==, 6400); /* rowBytes */
    g_assert_cmpuint(qtest_readw(qts, VPBLOCK + 10), ==, 1200);
    g_assert_cmpuint(qtest_readw(qts, VPBLOCK + 12), ==, 1600);
    g_assert_cmpuint(qtest_readw(qts, VPBLOCK + 32), ==, 32); /* pixelSize */
    g_assert_cmpuint(qtest_readl(qts, PARAM + 10), ==, 1);    /* pages */
    g_assert_cmpuint(qtest_readl(qts, PARAM + 14), ==, 2);    /* direct */

    qtest_writew(qts, PARAM + 4, 0x81);         /* 2 bits */
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetVideoParameters, PB,
                             PARAM), ==, 0);
    g_assert_cmpuint(qtest_readw(qts, VPBLOCK + 4), ==, 400);
    g_assert_cmpuint(qtest_readl(qts, PARAM + 14), ==, 0);    /* clut */

    qtest_writew(qts, PARAM + 4, 0x86);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetVideoParameters, PB,
                             PARAM), ==, paramErr);
    qtest_quit(qts);
}

/*
 * Open names the video sResource that PrimaryInit left: the card starts in
 * that size. The preferred one is the one saved for the next start.
 */
static void test_open_and_preferred(void)
{
    QTestState *qts = lfb_init();

    qtest_writel(qts, R_PB, PB);
    qtest_writel(qts, R_CALL, CALL_OPEN | 132 << 16);
    g_assert_cmpint(qtest_readl(qts, R_RESULT), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 1152 << 16 | 870);

    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetPref, PB, PARAM), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, PARAM + 2), ==, 132);

    qtest_writew(qts, PARAM, 0x83);
    qtest_writel(qts, PARAM + 2, 137);
    g_assert_cmpint(lfb_call(qts, CALL_CONTROL, cscSavePref, PB, PARAM),
                    ==, 0);
    qtest_writel(qts, PARAM + 2, 0);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetPref, PB, PARAM), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, PARAM + 2), ==, 137);

    /* The preferred size's timing is the default one */
    qtest_writel(qts, PARAM, 137);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetModeTiming, PB, PARAM),
                    ==, 0);
    g_assert_cmphex(qtest_readl(qts, PARAM + 8), ==, 0x6465636c); /* decl */
    g_assert_cmphex(qtest_readl(qts, PARAM + 16), ==, 7);
    qtest_writel(qts, PARAM, 131);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetModeTiming, PB, PARAM),
                    ==, 0);
    g_assert_cmphex(qtest_readl(qts, PARAM + 16), ==, 3);
    qtest_quit(qts);
}

/*
 * modes= gives the list. A size whose 16 and 32 bits do not fit the VRAM
 * still comes, with fewer depths.
 */
static void test_modes_property(void)
{
    QTestState *qts = lfb_init_args("width=1000,height=700,"
                                    "modes=800x600:3840x2160");
    uint32_t id, w, h;
    uint16_t max;

    id = lfb_next_res(qts, FIND_FIRST, &w, &h, &max);
    g_assert_cmpuint(w, ==, 800);
    g_assert_cmpuint(id, ==, 129);
    id = lfb_next_res(qts, id, &w, &h, &max);
    g_assert_cmpuint(w, ==, 1000);
    g_assert_cmpuint(h, ==, 700);
    g_assert_cmpuint(id, ==, 128);
    id = lfb_next_res(qts, id, &w, &h, &max);
    g_assert_cmpuint(w, ==, 3840);
    g_assert_cmpuint(id, ==, 130);
    g_assert_cmphex(max, ==, 0x83);
    id = lfb_next_res(qts, id, &w, &h, &max);
    g_assert_cmphex(id, ==, NO_MORE);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 1000 << 16 | 700);
    g_assert_cmpint(lfb_switch(qts, 0x84, 130), ==, paramErr);
    g_assert_cmpint(lfb_switch(qts, 0x83, 130), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 3840 << 16 | 2160);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/q800-lemufb/call-24bit", test_call_24bit);
    qtest_add_func("/q800-lemufb/call-32bit", test_call_32bit);
    qtest_add_func("/q800-lemufb/no-gamma-in-slot-space",
                   test_no_gamma_in_slot_space);
    qtest_add_func("/q800-lemufb/resolutions", test_resolutions);
    qtest_add_func("/q800-lemufb/rom-directory", test_rom_directory);
    qtest_add_func("/q800-lemufb/switch-mode", test_switch_mode);
    qtest_add_func("/q800-lemufb/video-params", test_video_params);
    qtest_add_func("/q800-lemufb/open-and-preferred",
                   test_open_and_preferred);
    qtest_add_func("/q800-lemufb/modes-property", test_modes_property);

    return g_test_run();
}
