/*
 * QTest: the power switch and the display card of the Sony NEWS NWS-5000X
 *
 * What the DSC-32's engine draws, and what the card does with the CPU's writes
 * to its memory. Nothing runs on the CPU: the test drives the registers itself
 * and needs no ROM.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define POWER           0x1f4c0000ULL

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

static void test_power_off(void)
{
    QTestState *qts = qtest_init("-machine nws5000x -no-shutdown");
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
    qtest_add_func("/news-r4k/power-off", test_power_off);
    qtest_add_func("/news-r4k/dsc32/fill", test_fill);
    qtest_add_func("/news-r4k/dsc32/cpu", test_cpu);
    qtest_add_func("/news-r4k/dsc32/copy", test_copy);
    qtest_add_func("/news-r4k/dsc32/expand", test_expand);
    qtest_add_func("/news-r4k/dsc32/line", test_line);
    return g_test_run();
}
