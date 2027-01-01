/*
 * QTest: the power switch, the bus reset and the display of the Sony NEWS
 * NWS-5000X and NWS-4000, and the floppy of the NWS-4000
 *
 * What the DSC-32's engine draws, and what the card does with the CPU's writes
 * to its memory. And what the Power 9100 of the NWS-4000 draws for the X server
 * of NEWS-OS 6. Nothing runs on the CPU: the test drives the registers itself
 * and needs no ROM.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define POWER           0x1f4c0000ULL
#define BUS_RESET       0x1f4c0004ULL
#define SONIC3_RX_RAM   0x1e50000cULL

#define VRAM            0x10000000ULL
#define STRIDE          2048
#define REGS            0x14900000ULL
#define REG_LINE        0x1000
#define  LINE_NOT_LAST  0x10000
#define  LINE_DASHED    0x20000
#define  LINE_LENGTH(n) (((n) - 1) << 8)
#define REG_DASHES      0x1004
#define REG_MODE        0x1008
#define  MODE_UP        0x0100
#define  MODE_LEFT      0x0200
#define  MODE_COPY      0x0000
#define  MODE_EXPAND    0x1000          /* plus the plane */
#define  MODE_FILL      0x2000
#define  MODE_CPU       0x3000
#define REG_FUNC        0x100c
#define  FUNC_COPY      3
#define  FUNC_XOR       6
#define REG_CTRL        0x1010
#define  CTRL_ORIGIN    0x0001
#define  CTRL_CLIP      0x0002
#define  CTRL_TRANSP    0x0008
#define REG_ORIGIN      0x1014
#define REG_PLANE_MASK  0x101c
#define REG_FG          0x1020
#define REG_BG          0x1024
#define REG_SEG_START   0x1028
#define REG_SEG_END     0x102c
#define REG_POINT       0x1030
#define REG_SRC         0x1038
#define REG_DST         0x1040
#define REG_SIZE        0x1044
#define REG_CLIP        0x1048
#define REG_CLIP_SIZE   0x104c
#define REG_DATA        0x1050

#define XY(x, y)        ((uint32_t)(x) << 16 | (uint16_t)(y))

static void reg_write(QTestState *qts, unsigned reg, uint32_t val)
{
    qtest_writel(qts, REGS + reg, val);
}

static void draw(QTestState *qts, uint32_t mode, uint32_t src, uint32_t dst,
                 uint32_t size)
{
    reg_write(qts, REG_MODE, mode);
    reg_write(qts, REG_SRC, src);
    reg_write(qts, REG_DST, dst);
    reg_write(qts, REG_SIZE, size);
}

static void put_pixels(QTestState *qts, int x, int y, const char *pixels)
{
    qtest_memwrite(qts, VRAM + y * STRIDE + x, pixels, strlen(pixels));
}

static void check_pixels(QTestState *qts, int x, int y, const char *want)
{
    g_autofree char *got = g_strdup(want);

    qtest_memread(qts, VRAM + y * STRIDE + x, got, strlen(want));
    g_assert_cmpstr(got, ==, want);
}

static QTestState *start(void)
{
    QTestState *qts = qtest_init("-machine nws5000x");
    int y;

    reg_write(qts, REG_FUNC, FUNC_COPY);
    reg_write(qts, REG_PLANE_MASK, 0xffffffff);
    for (y = 0; y < 8; y++) {
        put_pixels(qts, 0, y, "................");
    }
    return qts;
}

static void test_fill(void)
{
    QTestState *qts = start();

    reg_write(qts, REG_FG, 0x61616161);
    draw(qts, MODE_FILL, 0, XY(2, 1), XY(3, 2));
    check_pixels(qts, 0, 0, "........");
    check_pixels(qts, 0, 1, "..aaa...");
    check_pixels(qts, 0, 2, "..aaa...");
    check_pixels(qts, 0, 3, "........");

    /* only some planes, with a function */
    reg_write(qts, REG_PLANE_MASK, 0x0f0f0f0f);
    reg_write(qts, REG_FUNC, FUNC_XOR);
    reg_write(qts, REG_FG, 0xf3f3f3f3);
    draw(qts, MODE_FILL, 0, XY(3, 1), XY(3, 1));
    check_pixels(qts, 0, 1, "..abb-..");

    /* inside of the rectangle only, and from the origin */
    reg_write(qts, REG_PLANE_MASK, 0xffffffff);
    reg_write(qts, REG_FUNC, FUNC_COPY);
    reg_write(qts, REG_FG, 0x78787878);
    reg_write(qts, REG_CTRL, CTRL_ORIGIN | CTRL_CLIP);
    reg_write(qts, REG_ORIGIN, XY(4, 4));
    reg_write(qts, REG_CLIP, XY(5, 4));
    reg_write(qts, REG_CLIP_SIZE, XY(4, 2));
    draw(qts, MODE_FILL, 0, XY(-2, -2), XY(100, 100));
    check_pixels(qts, 0, 3, "............");
    check_pixels(qts, 0, 4, ".....xxxx...");
    check_pixels(qts, 0, 5, ".....xxxx...");
    check_pixels(qts, 0, 6, "............");
    qtest_quit(qts);
}

/* The function, the planes and the rectangle count for the CPU too */
static void test_cpu(void)
{
    QTestState *qts = start();
    int i;

    reg_write(qts, REG_CTRL, CTRL_CLIP);
    reg_write(qts, REG_CLIP, XY(1, 0));
    reg_write(qts, REG_CLIP_SIZE, XY(5, 1));
    qtest_writel(qts, VRAM, 0x61626364);
    qtest_writel(qts, VRAM + 4, 0x65666768);
    qtest_writel(qts, VRAM + STRIDE, 0x61626364);
    check_pixels(qts, 0, 0, ".bcdef..");
    check_pixels(qts, 0, 1, "........");

    reg_write(qts, REG_CTRL, 0);
    reg_write(qts, REG_PLANE_MASK, 0x0f0f0f0f);
    reg_write(qts, REG_FUNC, FUNC_XOR);
    qtest_writel(qts, VRAM, 0xf3f3f3f3);
    check_pixels(qts, 0, 0, "-a`gef..");

    /* the way back to the plain memory, after some accesses */
    reg_write(qts, REG_PLANE_MASK, 0xffffffff);
    reg_write(qts, REG_FUNC, FUNC_COPY);
    for (i = 0; i < 1000; i++) {
        qtest_writel(qts, VRAM + 2 * STRIDE, 0x30303030 + i);
        g_assert_cmphex(qtest_readl(qts, VRAM + 2 * STRIDE), ==,
                        0x30303030 + i);
    }
    reg_write(qts, REG_CTRL, CTRL_CLIP);
    qtest_writel(qts, VRAM + 2 * STRIDE, 0);
    g_assert_cmphex(qtest_readl(qts, VRAM + 2 * STRIDE), ==, 0x30303030 + 999);
    qtest_quit(qts);
}

/* The four directions, for areas that overlap */
static void test_copy(void)
{
    QTestState *qts = start();

    put_pixels(qts, 0, 0, "abcdef..");
    draw(qts, MODE_COPY | MODE_LEFT, XY(5, 0), XY(7, 0), XY(6, 1));
    check_pixels(qts, 0, 0, "ababcdef");
    draw(qts, MODE_COPY, XY(2, 0), XY(0, 0), XY(6, 1));
    check_pixels(qts, 0, 0, "abcdefef");

    put_pixels(qts, 0, 1, "1");
    put_pixels(qts, 0, 2, "2");
    put_pixels(qts, 0, 3, "3");
    draw(qts, MODE_COPY | MODE_UP, XY(0, 3), XY(0, 4), XY(1, 3));
    check_pixels(qts, 0, 1, "1");
    check_pixels(qts, 0, 2, "1");
    check_pixels(qts, 0, 3, "2");
    check_pixels(qts, 0, 4, "3");
    draw(qts, MODE_COPY | MODE_UP | MODE_LEFT, XY(7, 0), XY(15, 7), XY(8, 1));
    check_pixels(qts, 7, 7, ".abcdefef");
    qtest_quit(qts);
}

static void test_expand(void)
{
    QTestState *qts = start();

    /* bits of plane 1: 0 1 1 0 1 */
    put_pixels(qts, 0, 0, "abcde");
    put_pixels(qts, 4, 0, "f");
    reg_write(qts, REG_FG, 0x23232323);
    reg_write(qts, REG_BG, 0x2d2d2d2d);
    draw(qts, MODE_EXPAND | 1, XY(0, 0), XY(1, 1), XY(5, 1));
    check_pixels(qts, 0, 1, ".-##-#..");
    reg_write(qts, REG_CTRL, CTRL_TRANSP);
    draw(qts, MODE_EXPAND | 1, XY(0, 0), XY(1, 2), XY(5, 1));
    check_pixels(qts, 0, 2, "..##.#..");

    /* bits from the CPU: a word for each line, the first two skipped */
    reg_write(qts, REG_CTRL, 0);
    draw(qts, MODE_CPU, XY(2, 0), XY(1, 3), XY(4, 2));
    reg_write(qts, REG_DATA, 0xe8000000);
    reg_write(qts, REG_DATA, 0x14000000);
    check_pixels(qts, 0, 3, ".#-#-...");
    check_pixels(qts, 0, 4, ".-#-#...");

    /* into one plane only, as the X server stores its fonts */
    reg_write(qts, REG_PLANE_MASK, 0x40404040);
    reg_write(qts, REG_FG, 0xffffffff);
    reg_write(qts, REG_BG, 0);
    draw(qts, MODE_CPU, 0, XY(0, 5), XY(32, 1));
    reg_write(qts, REG_DATA, 0xa0000000);
    check_pixels(qts, 0, 5, "n.n.....");
    qtest_quit(qts);
}

static void test_line(void)
{
    QTestState *qts = start();

    reg_write(qts, REG_FG, 0x23232323);
    reg_write(qts, REG_BG, 0x2d2d2d2d);
    reg_write(qts, REG_LINE, 0);
    reg_write(qts, REG_SEG_START, XY(1, 0));
    reg_write(qts, REG_SEG_END, XY(4, 0));
    check_pixels(qts, 0, 0, ".####...");
    reg_write(qts, REG_LINE, LINE_NOT_LAST);
    reg_write(qts, REG_SEG_START, XY(4, 1));
    reg_write(qts, REG_SEG_END, XY(1, 1));
    check_pixels(qts, 0, 1, "..###...");

    /* a corner, dashes that go on behind it */
    reg_write(qts, REG_DASHES, 0x6);
    reg_write(qts, REG_LINE, LINE_NOT_LAST | LINE_DASHED | LINE_LENGTH(3));
    reg_write(qts, REG_POINT, XY(0, 2));
    reg_write(qts, REG_POINT, XY(5, 2));
    reg_write(qts, REG_POINT, XY(5, 5));
    check_pixels(qts, 0, 2, "##-##-..");
    check_pixels(qts, 0, 3, ".....#..");
    check_pixels(qts, 0, 4, ".....#..");
    check_pixels(qts, 0, 5, "........");
    reg_write(qts, REG_CTRL, CTRL_TRANSP);
    reg_write(qts, REG_LINE, LINE_NOT_LAST | LINE_DASHED | LINE_LENGTH(3));
    reg_write(qts, REG_POINT, XY(0, 6));
    reg_write(qts, REG_POINT, XY(6, 6));
    check_pixels(qts, 0, 6, "##.##...");
    qtest_quit(qts);
}

/* The monitor resets what is on the APbus when it starts, not the memory */
static void test_bus_reset(void)
{
    QTestState *qts = qtest_init("-machine nws5000x");

    qtest_writel(qts, 0x1000, 0x12345678);
    qtest_writel(qts, SONIC3_RX_RAM, 0x5678);
    qtest_writel(qts, BUS_RESET, 1);
    g_assert_cmphex(qtest_readl(qts, SONIC3_RX_RAM), ==, 0x5678);
    qtest_writel(qts, BUS_RESET, 0);
    qtest_writel(qts, BUS_RESET, 1);
    g_assert_cmphex(qtest_readl(qts, SONIC3_RX_RAM), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x1000), ==, 0x12345678);
    qtest_quit(qts);
}

/* ---- the Power 9100 of the NWS-4000 ------------------------------------- */

#define P9100_REGS      0x1a000000ULL
#define P9100_VRAM      0x1b800000ULL
#define P_SYSCONFIG     0x0004
#define  SYSCONFIG_8    0x08680000      /* 1280 bytes in a line */
#define  SYSCONFIG_24   0x5d6b0000      /* 3840 */
#define P_VRTBR         0x0128
#define P_VRTBF         0x012c
#define P_QUAD          0x2008
#define P_NEXT_PIXELS   0x2014
#define P_PIXEL1(n)     (0x2080 + ((n) - 1) * 4)
#define P_COLOR0        0x2200
#define P_COLOR1        0x2204
#define P_PMASK         0x2208
#define P_RASTER        0x2218
#define  RASTER_FILL    0x000f0
#define  RASTER_LINES   0x100f0
#define  RASTER_TEXT    0x080cc
#define P_W_MIN         0x2220
#define P_W_MAX         0x2224
#define P_B_W_MIN       0x22a0
#define P_B_W_MAX       0x22a4
#define P_X2            0x3088
#define P_Y2            0x3090
#define P_Y3            0x30d0
#define P_LINE          0x3258
#define P_RECT          0x3318

#define QUEUE           0x15000200ULL
#define QUEUE_BASE      0x108

static void p_write(QTestState *qts, unsigned reg, uint32_t val)
{
    qtest_writel(qts, P9100_REGS + reg, val);
}

static void check_p9100(QTestState *qts, int x, int y, const char *want)
{
    g_autofree char *got = g_strdup(want);

    qtest_memread(qts, P9100_VRAM + y * 1280 + x, got, strlen(want));
    g_assert_cmpstr(got, ==, want);
}

static QTestState *p9100_start(uint32_t sysconfig)
{
    QTestState *qts = qtest_init("-machine nws4000");

    p_write(qts, P_SYSCONFIG, sysconfig);
    p_write(qts, P_VRTBR, 41);
    p_write(qts, P_VRTBF, 41 + 1024);
    p_write(qts, P_PMASK, 0xffffffff);
    p_write(qts, P_W_MIN, 0);
    p_write(qts, P_W_MAX, XY(0x1fff, 0x1fff));
    p_write(qts, P_B_W_MIN, 0);
    p_write(qts, P_B_W_MAX, XY(0x1fff, 0x1fff));
    qtest_memset(qts, P9100_VRAM, '.', 8 * 1280);
    return qts;
}

/* A polyline gives one more point for each line. */
static void test_p9100_polyline(void)
{
    QTestState *qts = p9100_start(SYSCONFIG_8);

    p_write(qts, P_COLOR0, 0x61616161);
    p_write(qts, P_RASTER, RASTER_LINES);
    p_write(qts, P_LINE, XY(1, 0));
    p_write(qts, P_LINE, XY(4, 0));
    qtest_readl(qts, P9100_REGS + P_QUAD);
    p_write(qts, P_LINE, XY(4, 3));
    qtest_readl(qts, P9100_REGS + P_QUAD);
    check_p9100(qts, 0, 0, ".aaaa...");
    check_p9100(qts, 0, 1, "....a...");
    check_p9100(qts, 0, 2, "....a...");
    check_p9100(qts, 0, 3, "....a...");
    check_p9100(qts, 0, 4, "........");

    /* after three points a rectangle begins at its other corner */
    p_write(qts, P_RASTER, RASTER_FILL);
    p_write(qts, P_RECT, XY(6, 1));
    p_write(qts, P_RECT, XY(8, 3));
    qtest_readl(qts, P9100_REGS + P_QUAD);
    check_p9100(qts, 0, 0, ".aaaa......");
    check_p9100(qts, 0, 1, "....a.aa...");
    check_p9100(qts, 0, 2, "....a.aa...");
    check_p9100(qts, 0, 3, "....a......");
    qtest_quit(qts);
}

/* Letters: each goes to the right of the last one, on a line of its own. */
static void test_p9100_text(void)
{
    QTestState *qts = p9100_start(SYSCONFIG_8);

    p_write(qts, P_COLOR1, 0x62626262);
    p_write(qts, P_RASTER, RASTER_TEXT);
    p_write(qts, P_X2, 1);
    p_write(qts, P_Y3, 1);
    p_write(qts, P_Y2, 1);
    p_write(qts, P_NEXT_PIXELS, 4);
    p_write(qts, P_PIXEL1(4), 0xa0000000);
    p_write(qts, P_PIXEL1(4), 0x50000000);
    p_write(qts, P_Y2, 2);
    p_write(qts, P_NEXT_PIXELS, 3);
    p_write(qts, P_PIXEL1(3), 0xe0000000);
    check_p9100(qts, 0, 0, "............");
    check_p9100(qts, 0, 1, ".b.b........");
    check_p9100(qts, 0, 2, "..b.bbbb....");
    check_p9100(qts, 0, 3, "............");
    qtest_quit(qts);
}

/* The board's queue reads the register that starts to draw. */
static void test_p9100_queue(void)
{
    QTestState *qts = p9100_start(SYSCONFIG_8);

    p_write(qts, P_COLOR0, 0x63636363);
    p_write(qts, P_RASTER, RASTER_FILL);
    p_write(qts, P_RECT, XY(2, 0));
    p_write(qts, P_RECT, XY(5, 1));
    check_p9100(qts, 0, 0, "........");
    qtest_writel(qts, QUEUE + QUEUE_BASE, 0xba000000 + (P_QUAD & ~0xff));
    qtest_writel(qts, QUEUE + (P_QUAD & 0xff), 0x80000000);
    check_p9100(qts, 0, 0, "..ccc...");
    qtest_quit(qts);
}

/* The top byte of a colour is the first byte of a pixel. */
static void test_p9100_24bit(void)
{
    QTestState *qts = p9100_start(SYSCONFIG_24);

    p_write(qts, P_COLOR0, 0x52474252);
    p_write(qts, P_RASTER, RASTER_FILL);
    p_write(qts, P_RECT, XY(1, 0));
    p_write(qts, P_RECT, XY(3, 1));
    qtest_readl(qts, P9100_REGS + P_QUAD);
    check_p9100(qts, 0, 0, "...RGBRGB...");
    qtest_quit(qts);
}

/* ---- the floppy of the NWS-4000 ----------------------------------------- */

#define PASTEL          0x16000000ULL
#define PASTEL_ENABLE   0x10
#define PASTEL_STATUS   0x30
#define  STATUS_LR4710  0x400
#define PASTEL_MAP_BASE 0xa4

#define LR4710          0x1ed00000ULL
#define LR_INT_ENABLE   0xa00c
#define LR_INT_STATUS   0xa010
#define  INT_FLOPPY     0x00004
#define  INT_DMA        0x40000
#define LR_CONTROL      0x28008
#define  CONTROL_ON     0x001
#define  CONTROL_TO_MEM 0x010
#define  CONTROL_END    0x200
#define LR_ADDRESS      0x28010
#define LR_COUNT        0x28014

/* The 82077, a register per word */
#define FDC             0x1ed20000ULL
#define FDC_SRA         (FDC + 0 * 4)
#define  SRA_NO_DISK    0x40
#define FDC_DOR         (FDC + 2 * 4)
#define FDC_MSR         (FDC + 4 * 4)
#define FDC_DATA        (FDC + 5 * 4)
#define FDC_KIND        (FDC + 0x200)

#define DMA_MAP         0x00100000
#define DMA_PAGE        0x2000
#define BUFFER          0x00200000

static void fdc_command(QTestState *qts, const uint8_t *cmd, int len)
{
    int i;

    for (i = 0; i < len; i++) {
        g_assert_cmphex(qtest_readl(qts, FDC_MSR) & 0xc0, ==, 0x80);
        qtest_writel(qts, FDC_DATA, cmd[i]);
    }
}

static int fdc_result(QTestState *qts, uint8_t *result)
{
    int n = 0;

    while ((qtest_readl(qts, FDC_MSR) & 0xc0) == 0xc0) {
        g_assert_cmpint(n, <, 7);
        result[n++] = qtest_readl(qts, FDC_DATA);
    }
    return n;
}

static void test_floppy(void)
{
    /* cylinder 0, head 0, sector 3 of 512 bytes and no more */
    static const uint8_t read[] = { 0xe6, 0, 0, 0, 3, 2, 3, 0x1b, 0xff };
    static const uint8_t sense[] = { 0x08 };
    g_autofree char *image = NULL;
    g_autofree uint8_t *data = g_malloc(1440 * KiB);
    uint8_t buf[512], result[7];
    QTestState *qts;
    int fd, i;

    for (i = 0; i < 1440 * KiB; i++) {
        data[i] = i / 512 + i;
    }
    fd = g_file_open_tmp("news-r4k-test.XXXXXX", &image, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    g_assert_true(g_file_set_contents(image, (char *)data, 1440 * KiB, NULL));

    qts = qtest_initf("-machine nws4000 "
                      "-drive if=floppy,format=raw,file=%s", image);

    /* a 2 MB disk is in */
    g_assert_cmphex(qtest_readl(qts, FDC_SRA) & SRA_NO_DISK, ==, 0);
    g_assert_cmphex(qtest_readl(qts, FDC_KIND), ==, 2);

    /* page 1 of the map is the buffer */
    qtest_writel(qts, PASTEL + PASTEL_MAP_BASE, DMA_MAP);
    qtest_writel(qts, DMA_MAP + 4, (BUFFER >> 12) << 6 | 2);
    qtest_writel(qts, PASTEL + PASTEL_ENABLE, STATUS_LR4710);

    qtest_writel(qts, FDC_DOR, 0x08);
    qtest_writel(qts, FDC_DOR, 0x1c);
    for (i = 0; i < 4; i++) {
        fdc_command(qts, sense, sizeof(sense));
        fdc_result(qts, result);
    }
    qtest_writel(qts, LR4710 + LR_INT_ENABLE, INT_FLOPPY | INT_DMA);
    g_assert_cmphex(qtest_readl(qts, LR4710 + LR_INT_STATUS), ==, 0);
    g_assert_cmphex(qtest_readl(qts, PASTEL + PASTEL_STATUS), ==, 0);

    qtest_writel(qts, LR4710 + LR_ADDRESS, DMA_PAGE + 0x100);
    qtest_writel(qts, LR4710 + LR_COUNT, 512);
    qtest_writel(qts, LR4710 + LR_CONTROL, CONTROL_TO_MEM | CONTROL_ON);
    fdc_command(qts, read, sizeof(read));
    for (i = 0; i < 1000 &&
         !(qtest_readl(qts, LR4710 + LR_INT_STATUS) & INT_FLOPPY); i++) {
        qtest_clock_step(qts, 1000000);
    }
    g_assert_cmphex(qtest_readl(qts, LR4710 + LR_INT_STATUS), ==,
                    INT_FLOPPY | INT_DMA);
    g_assert_cmphex(qtest_readl(qts, PASTEL + PASTEL_STATUS), ==,
                    STATUS_LR4710);
    g_assert_cmpint(qtest_readl(qts, LR4710 + LR_COUNT), ==, 0);
    qtest_memread(qts, BUFFER + 0x100, buf, sizeof(buf));
    g_assert_cmpmem(buf, sizeof(buf), data + 2 * 512, 512);

    /* reading the result and writing the end bit take the interrupts back */
    g_assert_cmpint(fdc_result(qts, result), ==, 7);
    g_assert_cmphex(result[0] & 0xc0, ==, 0);
    g_assert_cmphex(qtest_readl(qts, LR4710 + LR_INT_STATUS), ==, INT_DMA);
    qtest_writel(qts, LR4710 + LR_CONTROL, CONTROL_END);
    g_assert_cmphex(qtest_readl(qts, LR4710 + LR_INT_STATUS), ==, 0);
    g_assert_cmphex(qtest_readl(qts, PASTEL + PASTEL_STATUS), ==, 0);

    /* the driver's way to eject */
    qtest_writel(qts, FDC_DOR, 0x9c);
    qtest_writel(qts, FDC_DOR, 0x1c);
    g_assert_cmphex(qtest_readl(qts, FDC_SRA) & SRA_NO_DISK, ==, SRA_NO_DISK);
    g_assert_cmphex(qtest_readl(qts, FDC_KIND), ==, 0);

    qtest_quit(qts);
    unlink(image);
}

/* ---- both ---------------------------------------------------------------- */

static void test_power_off(const void *machine)
{
    g_autofree char *args = g_strdup_printf("-machine %s -no-shutdown",
                                            (const char *)machine);
    QTestState *qts = qtest_init(args);
    QDict *event;

    qtest_writel(qts, POWER, 1);
    qtest_writel(qts, POWER, 0);
    event = qtest_qmp_eventwait_ref(qts, "SHUTDOWN");
    g_assert_true(qdict_get_bool(qdict_get_qdict(event, "data"), "guest"));
    qobject_unref(event);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_data_func("/news-r4k/nws5000x/power-off", "nws5000x",
                        test_power_off);
    qtest_add_data_func("/news-r4k/nws4000/power-off", "nws4000",
                        test_power_off);
    qtest_add_func("/news-r4k/nws5000x/bus-reset", test_bus_reset);
    qtest_add_func("/news-r4k/dsc32/fill", test_fill);
    qtest_add_func("/news-r4k/dsc32/cpu", test_cpu);
    qtest_add_func("/news-r4k/dsc32/copy", test_copy);
    qtest_add_func("/news-r4k/dsc32/expand", test_expand);
    qtest_add_func("/news-r4k/dsc32/line", test_line);
    qtest_add_func("/news-r4k/p9100/polyline", test_p9100_polyline);
    qtest_add_func("/news-r4k/p9100/text", test_p9100_text);
    qtest_add_func("/news-r4k/p9100/queue", test_p9100_queue);
    qtest_add_func("/news-r4k/p9100/24bit", test_p9100_24bit);
    qtest_add_func("/news-r4k/nws4000/floppy", test_floppy);
    return g_test_run();
}
