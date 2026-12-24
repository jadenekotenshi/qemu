/*
 * QTest for LEMU's NuBus video card (nubus-lemufb) on the Quadra 800
 *
 * The machine starts without its ROM, with no monitor on the built-in
 * video, so the card is in slot C. The test makes the driver's calls
 * through the card's registers, with parameter blocks in RAM: a call from
 * 24-bit mode gives pointers with flags in their top byte, which the card
 * must strip, or it reads and writes the wrong memory. The Display
 * Manager's calls list the resolutions and switch between them. With
 * resize=on, the card makes a window mode of the size it is given, as the
 * guest's LEMU Resize program asks it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define LFB_BASE        0xfc000000u
#define LFB_REGS        (LFB_BASE + 0xf00000)
#define R_ID            (LFB_REGS + 0x00)
#define R_PB            (LFB_REGS + 0x04)
#define R_CALL          (LFB_REGS + 0x08)
#define R_RESULT        (LFB_REGS + 0x0c)
#define R_MODE          (LFB_REGS + 0x18)
#define R_SIZE          (LFB_REGS + 0x1c)
#define R_WANT          (LFB_REGS + 0x20)
#define R_INPLACE       (LFB_REGS + 0x24)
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

#define cscLemuResize   0x4c52      /* 'LR' */
#define RESIZE          0x10400     /* LemuResizeRec, at csParam */

#define FIND_FIRST      0xfffffffeu
#define NO_MORE         0xfffffffdu
#define paramErr        (-50)
#define statusErr       (-18)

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
 * The standard list, as Monitors lists it: the narrowest first. Each size
 * is a video sResource: 128 is the start size, the others follow in the
 * order of the card's list, the sizes added later last. The biggest have
 * fewer depths.
 */
static void test_resolutions(void)
{
    static const uint32_t want[][4] = {
        { 512, 342, 138, 0x85 }, { 512, 384, 139, 0x85 },
        { 640, 480, 128, 0x85 }, { 640, 870, 140, 0x85 },
        { 800, 600, 129, 0x85 }, { 832, 624, 130, 0x85 },
        { 1024, 768, 131, 0x85 }, { 1152, 864, 141, 0x85 },
        { 1152, 870, 132, 0x85 }, { 1280, 720, 142, 0x85 },
        { 1280, 800, 143, 0x85 }, { 1280, 960, 133, 0x85 },
        { 1280, 1024, 134, 0x85 }, { 1360, 768, 144, 0x85 },
        { 1440, 900, 145, 0x85 }, { 1600, 900, 146, 0x85 },
        { 1600, 1200, 135, 0x85 }, { 1680, 1050, 147, 0x85 },
        { 1920, 1080, 136, 0x85 }, { 1920, 1200, 148, 0x85 },
        { 2048, 1152, 149, 0x85 }, { 2560, 1080, 150, 0x85 },
        { 2560, 1440, 137, 0x85 }, { 2560, 1600, 151, 0x84 },
        { 3440, 1440, 152, 0x84 }, { 3840, 2160, 153, 0x83 },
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
        g_assert_cmphex(max, ==, want[i][3]);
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
    g_assert_cmpint(n, ==, 1 + 26);
    g_assert_cmpint(last, ==, 153);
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

/* The target of the entry with this id in an sResource list in the ROM */
static uint32_t rom_entry(QTestState *qts, uint32_t list, int id)
{
    uint32_t e;

    for (e = qtest_readl(qts, list); e >> 24 != 0xff;
         list += 4, e = qtest_readl(qts, list)) {
        if (e >> 24 == id) {
            return list + ((int32_t)(e << 8) >> 8);
        }
    }
    g_assert_not_reached();
}

/*
 * The list id, in the last word of the PrimaryInit and of the driver: they
 * keep it in the PRAM with the sResource id of the size chosen
 */
static uint16_t lfb_list_id(QTestState *qts)
{
    uint32_t hdr = LFB_ROM_TOP - 19;
    uint32_t dir = rom_entry(qts, hdr, 0);
    uint32_t pinit = rom_entry(qts, rom_entry(qts, dir, 1), 34);
    uint32_t drvr = rom_entry(qts, rom_entry(qts, rom_entry(qts, dir, 128),
                                             4), 2);
    uint16_t id = qtest_readw(qts, pinit + qtest_readl(qts, pinit) - 2);

    g_assert_cmphex(qtest_readw(qts, drvr + qtest_readl(qts, drvr) - 2), ==,
                    id);
    return id;
}

/*
 * A size saved in the PRAM with the first list (ten sizes, before the
 * others came) still comes back: its list id and its sResource are the
 * same. The ids are those of that list, with these start sizes.
 */
static void test_list_id_kept(void)
{
    static const struct {
        const char *dev;
        uint16_t id;
    } lists[] = {
        { "width=640,height=480", 0xf7 },
        { "width=1920,height=1080", 0x5f },
        { "width=1600,height=1200", 0xaf },
    };
    QTestState *qts;
    uint16_t a, b;
    int i;

    for (i = 0; i < G_N_ELEMENTS(lists); i++) {
        qts = lfb_init_args(lists[i].dev);
        g_assert_cmphex(lfb_list_id(qts), ==, lists[i].id);
        qtest_quit(qts);
    }

    /* 2560x1440 was the last of the first list: 137 with 1920x1080 */
    qts = lfb_init_args("width=1920,height=1080");
    g_assert_cmpint(lfb_switch(qts, 0x85, 137), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 2560 << 16 | 1440);
    qtest_quit(qts);

    /* A list from modes is all in its id */
    qts = lfb_init_args("width=640,height=480,modes=800x600");
    a = lfb_list_id(qts);
    qtest_quit(qts);
    qts = lfb_init_args("width=640,height=480,modes=800x600:1024x768");
    b = lfb_list_id(qts);
    qtest_quit(qts);
    g_assert_cmphex(a, !=, b);
}

/* The sizes added later switch too, with the depths that fit */
static void test_switch_new_sizes(void)
{
    QTestState *qts = lfb_init();

    g_assert_cmpint(lfb_switch(qts, 0x85, 145), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 1440 << 16 | 900);
    g_assert_cmpint(lfb_switch(qts, 0x80, 138), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 512 << 16 | 342);
    g_assert_cmpint(lfb_switch(qts, 0x84, 153), ==, paramErr);
    g_assert_cmpint(lfb_switch(qts, 0x83, 153), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 3840 << 16 | 2160);
    g_assert_cmpint(lfb_switch(qts, 0x85, 151), ==, paramErr);
    g_assert_cmpint(lfb_switch(qts, 0x84, 151), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 2560 << 16 | 1600);

    /* The timing of a size with a Display Manager timing, and one without */
    qtest_writel(qts, PARAM, 140);              /* 640x870 */
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetModeTiming, PB, PARAM),
                    ==, 0);
    g_assert_cmpuint(qtest_readl(qts, PARAM + 12), ==, 160);
    qtest_writel(qts, PARAM, 145);              /* 1440x900 */
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetModeTiming, PB, PARAM),
                    ==, 0);
    g_assert_cmpuint(qtest_readl(qts, PARAM + 12), ==, 0);
    qtest_quit(qts);
}

/* The checksum of the declaration ROM, as the Slot Manager checks it */
static void check_rom_crc(QTestState *qts)
{
    uint32_t hdr = LFB_ROM_TOP - 19;
    uint32_t len = qtest_readl(qts, hdr + 4);
    uint32_t start = LFB_ROM_TOP + 1 - len, crc = 0, i;
    g_autofree uint8_t *rom = g_malloc(len);

    qtest_memread(qts, start, rom, len);
    for (i = 0; i < len; i++) {
        crc = (crc << 1) | (crc >> 31);
        if (start + i < hdr + 8 || start + i >= hdr + 12) {
            crc += rom[i];
        }
    }
    g_assert_cmphex(qtest_readl(qts, hdr + 8), ==, crc);
}

/* The host window has this size now */
static void set_window(QTestState *qts, const char *size)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'qom-set', 'arguments': "
                           "{'path': '/machine/peripheral/lfb', "
                           "'property': 'window', 'value': %s}}", size);

    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
}

/* The guest program's question: returns the mode to switch to, or 0 */
static uint32_t lfb_resize(QTestState *qts, uint32_t *depth, uint32_t *w,
                           uint32_t *h)
{
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscLemuResize, PB, RESIZE),
                    ==, 0);
    *depth = qtest_readl(qts, RESIZE + 8);
    *w = qtest_readw(qts, RESIZE + 12);
    *h = qtest_readw(qts, RESIZE + 14);
    return qtest_readl(qts, RESIZE + 4);
}

/* Without resize=on the card does not answer the program */
static void test_resize_off(void)
{
    QTestState *qts = lfb_init();

    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscLemuResize, PB, RESIZE),
                    ==, statusErr);
    qtest_quit(qts);
}

/*
 * resize=on: two more video sResources, the window modes, which Monitors
 * lists only while one is in use or offered. A new window size makes the
 * one not in use that size, in a ROM made again with a good checksum.
 */
static void test_resize(void)
{
    QTestState *qts = lfb_init_args("width=640,height=480,resize=on,id=lfb");
    uint32_t id, w, h, depth;
    uint16_t max;

    check_rom_crc(qts);
    qtest_writel(qts, R_PB, PB);
    qtest_writel(qts, R_CALL, CALL_OPEN | 128 << 16);
    g_assert_cmpint(qtest_readl(qts, R_RESULT), ==, 0);

    /* The window has the screen's size: nothing to do */
    g_assert_cmpuint(lfb_resize(qts, &depth, &w, &h), ==, 0);
    g_assert_cmpuint(w, ==, 640);
    g_assert_cmpuint(h, ==, 480);

    /* Not listed yet: the list ends with 3840x2160 */
    for (id = FIND_FIRST; (id = lfb_next_res(qts, id, &w, &h, &max)) != 153;) {
        g_assert_cmpuint(id, <, 154);
    }
    g_assert_cmphex(lfb_next_res(qts, id, &w, &h, &max), ==, NO_MORE);

    /* A window 1001x700: the screen 1000x700, the first window mode */
    set_window(qts, "1001x700");
    g_assert_cmpuint(lfb_resize(qts, &depth, &w, &h), ==, 154);
    g_assert_cmphex(depth, ==, 0x80);
    g_assert_cmpuint(w, ==, 1000);
    g_assert_cmpuint(h, ==, 700);
    g_assert_cmpuint(qtest_readl(qts, RESIZE), ==, 1);    /* seq */
    check_rom_crc(qts);
    g_assert_cmphex(lfb_next_res(qts, 153, &w, &h, &max), ==, 154);
    g_assert_cmpuint(w, ==, 1000);
    g_assert_cmpuint(h, ==, 700);

    /* The switch: the card says it is the one in use */
    g_assert_cmpint(lfb_switch(qts, 0x80, 154), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 1000 << 16 | 700);
    g_assert_cmpuint(lfb_resize(qts, &depth, &w, &h), ==, 0);
    g_assert_cmpint(lfb_call(qts, CALL_STATUS, cscGetPref, PB, PARAM), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, PARAM + 2), ==, 154);

    /* The next size goes to the other window mode, in 32 bits */
    g_assert_cmpint(lfb_switch(qts, 0x85, 154), ==, 0);
    set_window(qts, "800x600");
    g_assert_cmpuint(lfb_resize(qts, &depth, &w, &h), ==, 155);
    g_assert_cmphex(depth, ==, 0x85);
    g_assert_cmpint(lfb_switch(qts, 0x85, 155), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 800 << 16 | 600);
    check_rom_crc(qts);

    /*
     * Too large for 32 bits: the depth stays, and the screen is the
     * largest of the window's shape that fits
     */
    set_window(qts, "4096x2304");
    g_assert_cmpuint(lfb_resize(qts, &depth, &w, &h), ==, 154);
    g_assert_cmphex(depth, ==, 0x85);
    g_assert_cmpuint(w % 8, ==, 0);
    g_assert_cmpuint(w * h * 4, <=, 0xf00000);
    g_assert_cmpuint(w, >, 2500);
    g_assert_cmpuint(h * 16 / 9, >=, w - 16);
    g_assert_cmpuint(h * 16 / 9, <=, w + 16);

    /* The Display Manager did not switch: after 3 offers, no more */
    g_assert_cmpuint(lfb_resize(qts, &depth, &w, &h), ==, 154);
    g_assert_cmpuint(lfb_resize(qts, &depth, &w, &h), ==, 154);
    g_assert_cmpuint(lfb_resize(qts, &depth, &w, &h), ==, 0);

    /* A size chosen in Monitors stays: the window follows it */
    g_assert_cmpint(lfb_switch(qts, 0x85, 131), ==, 0);
    g_assert_cmpuint(lfb_resize(qts, &depth, &w, &h), ==, 0);
    g_assert_cmpuint(w, ==, 1024);
    g_assert_cmpuint(h, ==, 768);
    qtest_quit(qts);
}

/* The size cscGetNextResolution gives for this sResource */
static void lfb_res_size(QTestState *qts, uint32_t want, uint32_t *w,
                         uint32_t *h, uint16_t *max_depth)
{
    uint32_t id = FIND_FIRST;

    do {
        id = lfb_next_res(qts, id, w, h, max_depth);
        g_assert_cmphex(id, !=, NO_MORE);
    } while (id != want);
}

/* The board's name, which Monitors shows, with the size in use */
static void check_board_name(QTestState *qts, const char *want)
{
    uint32_t dir = rom_entry(qts, LFB_ROM_TOP - 19, 0);
    uint32_t name = rom_entry(qts, rom_entry(qts, dir, 1), 2);
    char buf[64];
    int i;

    for (i = 0; i < sizeof(buf) - 1; i++) {
        buf[i] = qtest_readb(qts, name + i);
        if (!buf[i]) {
            break;
        }
    }
    buf[i] = 0;
    g_assert_cmpstr(buf, ==, want);
}

/* cscSetMode: the depth (0x80 + its index) */
static void lfb_set_depth(QTestState *qts, int mode)
{
    qtest_writew(qts, PARAM, mode);
    qtest_writel(qts, PARAM + 2, 0);
    qtest_writew(qts, PARAM + 6, 0);
    g_assert_cmpint(lfb_call(qts, CALL_CONTROL, cscSetMode, PB, PARAM), ==, 0);
}

/*
 * Without the Display Manager (A/UX): the program reads the size the screen
 * should have, and the mode in use takes it in place, in the ROM too. It
 * keeps the depth in use, and has the depths that fit its size; reset gives
 * it back its size.
 */
static void test_resize_inplace(void)
{
    QTestState *qts = lfb_init();
    uint32_t w, h, want;
    uint16_t max;

    g_assert_cmphex(qtest_readl(qts, R_WANT), ==, 0);   /* resize=off */
    qtest_quit(qts);

    qts = lfb_init_args("width=640,height=480,resize=on,id=lfb");
    qtest_writel(qts, R_PB, PB);
    qtest_writel(qts, R_CALL, CALL_OPEN | 128 << 16);
    g_assert_cmpint(qtest_readl(qts, R_RESULT), ==, 0);
    g_assert_cmphex(qtest_readl(qts, R_WANT), ==, 640 << 16 | 480);
    check_board_name(qts, "LEMU Frame Buffer 640x480");

    set_window(qts, "1001x700");
    g_assert_cmphex(qtest_readl(qts, R_WANT), ==, 1000 << 16 | 700);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 640 << 16 | 480);
    qtest_writel(qts, R_INPLACE, 1);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 1000 << 16 | 700);
    check_rom_crc(qts);
    check_board_name(qts, "LEMU Frame Buffer 1000x700");
    lfb_res_size(qts, 128, &w, &h, &max);
    g_assert_cmpuint(w, ==, 1000);
    g_assert_cmpuint(h, ==, 700);
    g_assert_cmphex(max, ==, 0x85);

    /* 4K at 256 colours: the deeper modes go */
    lfb_set_depth(qts, 0x83);
    set_window(qts, "3840x2160");
    g_assert_cmphex(qtest_readl(qts, R_WANT), ==, 3840 << 16 | 2160);
    qtest_writel(qts, R_INPLACE, 1);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 3840 << 16 | 2160);
    check_rom_crc(qts);
    check_board_name(qts, "LEMU Frame Buffer 3840x2160");
    lfb_res_size(qts, 128, &w, &h, &max);
    g_assert_cmpuint(w, ==, 3840);
    g_assert_cmphex(max, ==, 0x83);
    g_assert_cmphex(qtest_readl(qts, R_MODE), ==, 0x83);

    /* Too large for the depth in use: the largest of its shape that fits */
    set_window(qts, "4096x4096");
    want = qtest_readl(qts, R_WANT);
    w = want >> 16;
    h = want & 0xffff;
    g_assert_cmpuint(w % 8, ==, 0);
    g_assert_cmpuint(w, ==, h & ~7);
    g_assert_cmpuint(w * h, <=, 0xf00000);
    g_assert_cmpuint(w, >, 3500);
    qtest_writel(qts, R_INPLACE, 1);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, want);
    check_rom_crc(qts);

    /* Smaller again: the deeper modes come back */
    set_window(qts, "1000x700");
    qtest_writel(qts, R_INPLACE, 1);
    lfb_res_size(qts, 128, &w, &h, &max);
    g_assert_cmphex(max, ==, 0x85);

    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, R_SIZE), ==, 640 << 16 | 480);
    check_rom_crc(qts);
    check_board_name(qts, "LEMU Frame Buffer 640x480");
    lfb_res_size(qts, 128, &w, &h, &max);
    g_assert_cmpuint(w, ==, 640);
    g_assert_cmpuint(h, ==, 480);
    g_assert_cmphex(max, ==, 0x85);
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
    qtest_add_func("/q800-lemufb/list-id-kept", test_list_id_kept);
    qtest_add_func("/q800-lemufb/switch-new-sizes", test_switch_new_sizes);
    qtest_add_func("/q800-lemufb/resize-off", test_resize_off);
    qtest_add_func("/q800-lemufb/resize", test_resize);
    qtest_add_func("/q800-lemufb/resize-inplace", test_resize_inplace);

    return g_test_run();
}
