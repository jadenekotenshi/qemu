/*
 * QTest: the drawing engine of the cg6
 *
 * A write to the font register draws one row, from X0 to X1, and then
 * moves on by INCX and INCY. NetBSD and Solaris 8 write images that way,
 * four 8-bit pixels at a time, with X1 set once for each line: both ends of
 * the row must move. With only X0 moving, the row had no pixels left after
 * the first write.
 *
 * Vertices only load a shape: a read of the draw register draws it, clipped,
 * and says what became of it. Solaris 8's X server loads a rectangle once,
 * and for every clip rectangle of the window sets the clip and reads the
 * register, so not at all for a window that can't be seen.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

/* the SS-5's cg6 in SBus slot 2 */
#define CG6         0x50000000ULL
#define FBC         (CG6 + 0x700000)
#define VRAM        (CG6 + 0x800000)
#define WIDTH       1152

#define FBC_MODE    0x004
#define FBC_X0      0x080
#define FBC_Y0      0x084
#define FBC_X1      0x090
#define FBC_OFFX    0x0c0
#define FBC_OFFY    0x0c4
#define FBC_INCX    0x0d0
#define FBC_INCY    0x0d4
#define FBC_CLIPMINX 0x0e0
#define FBC_CLIPMINY 0x0e4
#define FBC_CLIPMAXX 0x0f0
#define FBC_CLIPMAXY 0x0f4
#define FBC_FG      0x100
#define FBC_BG      0x104
#define FBC_ALU     0x108
#define FBC_PM      0x10c
#define FBC_FONT    0x01c
#define FBC_DRAW    0x014
#define FBC_PATALIGN 0x11c
#define FBC_PATTERN(n) (0x120 + 4 * (n))
#define FBC_APOINTX 0x800
#define FBC_APOINTY 0x804
#define FBC_ALINEX  0x840
#define FBC_ALINEY  0x844
#define FBC_ARECTX  0x900
#define FBC_ARECTY  0x904

#define DRAW_HARDWARE   0x10
#define DRAW_HIDDEN     0x04
#define DRAW_INTERSECT  0x02
#define DRAW_VISIBLE    0x01

#define MODE_COLOR8 0x00220000
#define MODE_COLOR1 0x00240000

#define ROP_SRC     0x0000cccc  /* the source's bits, all planes from PM */
#define ROP_FG_BG   0x0000fc30  /* foreground for 1, background for 0 */
#define ROP_FG      0x0000ff00  /* the foreground */
#define ALU_PATTERN 0x0c000000  /* 1 and 0 come from the pattern */

static void fbc(QTestState *qts, int reg, uint32_t val)
{
    qtest_writel(qts, FBC + reg, val);
}

static uint8_t pixel(QTestState *qts, int x, int y)
{
    return qtest_readb(qts, VRAM + y * WIDTH + x);
}

static void clip(QTestState *qts, int x0, int y0, int x1, int y1)
{
    fbc(qts, FBC_CLIPMINX, x0);
    fbc(qts, FBC_CLIPMINY, y0);
    fbc(qts, FBC_CLIPMAXX, x1);
    fbc(qts, FBC_CLIPMAXY, y1);
}

static QTestState *start(void)
{
    QTestState *qts = qtest_init("-machine SS-5 -vga cg6 -g 1152x900");

    fbc(qts, FBC_OFFX, 0);
    fbc(qts, FBC_OFFY, 0);
    fbc(qts, FBC_PM, 0xff);
    clip(qts, 0, 0, WIDTH - 1, 899);
    return qts;
}

/* Two lines of an 8-bit image, as NetBSD's console draws one */
static void test_font_color8(void)
{
    QTestState *qts = start();
    int x, y;

    fbc(qts, FBC_MODE, MODE_COLOR8);
    fbc(qts, FBC_ALU, ROP_SRC);
    fbc(qts, FBC_INCX, 4);
    fbc(qts, FBC_INCY, 0);
    for (y = 0; y < 2; y++) {
        fbc(qts, FBC_X0, 100);
        fbc(qts, FBC_X1, 103);
        fbc(qts, FBC_Y0, 50 + y);
        for (x = 0; x < 12; x += 4) {
            uint32_t p = (y << 4) + x + 1;

            fbc(qts, FBC_FONT, p << 24 | (p + 1) << 16 | (p + 2) << 8 |
                               (p + 3));
        }
    }
    for (y = 0; y < 2; y++) {
        g_assert_cmphex(pixel(qts, 99, 50 + y), ==, 0);
        for (x = 0; x < 12; x++) {
            g_assert_cmphex(pixel(qts, 100 + x, 50 + y), ==,
                            (y << 4) + x + 1);
        }
        g_assert_cmphex(pixel(qts, 112, 50 + y), ==, 0);
    }
    qtest_quit(qts);
}

/* A row of a glyph wider than 32 pixels, one bit a pixel */
static void test_font_color1(void)
{
    QTestState *qts = start();
    int x;

    fbc(qts, FBC_MODE, MODE_COLOR1);
    fbc(qts, FBC_ALU, ROP_FG_BG);
    fbc(qts, FBC_FG, 0x55);
    fbc(qts, FBC_BG, 0x22);
    fbc(qts, FBC_INCX, 32);
    fbc(qts, FBC_INCY, 0);
    fbc(qts, FBC_X0, 8);
    fbc(qts, FBC_X1, 39);
    fbc(qts, FBC_Y0, 10);
    fbc(qts, FBC_FONT, 0xffff0000);
    fbc(qts, FBC_FONT, 0x0000ffff);
    for (x = 0; x < 64; x++) {
        g_assert_cmphex(pixel(qts, 8 + x, 10), ==,
                        x < 16 || x >= 48 ? 0x55 : 0x22);
    }
    g_assert_cmphex(pixel(qts, 72, 10), ==, 0);
    qtest_quit(qts);
}

static uint32_t draw(QTestState *qts)
{
    return qtest_readl(qts, FBC + FBC_DRAW);
}

static void rect(QTestState *qts, int x0, int y0, int x1, int y1)
{
    fbc(qts, FBC_ARECTY, y0);
    fbc(qts, FBC_ARECTX, x0);
    fbc(qts, FBC_ARECTY, y1);
    fbc(qts, FBC_ARECTX, x1);
}

static QTestState *start_fg(uint8_t fg)
{
    QTestState *qts = start();

    fbc(qts, FBC_MODE, MODE_COLOR8);
    fbc(qts, FBC_ALU, ROP_FG);
    fbc(qts, FBC_FG, fg);
    return qts;
}

/* One rectangle, as Linux and NetBSD fill, and what the clip does to it */
static void test_rect_clip(void)
{
    QTestState *qts = start_fg(0x11);
    int x, y;

    rect(qts, 10, 10, 19, 19);
    g_assert_cmphex(draw(qts), ==, DRAW_HARDWARE | DRAW_VISIBLE);
    for (y = 9; y <= 20; y++) {
        for (x = 9; x <= 20; x++) {
            bool in = x >= 10 && x <= 19 && y >= 10 && y <= 19;

            g_assert_cmphex(pixel(qts, x, y), ==, in ? 0x11 : 0);
        }
    }

    /* across the edge of the clip rectangle: what is inside is drawn */
    clip(qts, 100, 100, 199, 199);
    rect(qts, 95, 95, 104, 104);
    g_assert_cmphex(draw(qts), ==, DRAW_HARDWARE | DRAW_INTERSECT);
    g_assert_cmphex(pixel(qts, 100, 100), ==, 0x11);
    g_assert_cmphex(pixel(qts, 104, 104), ==, 0x11);
    g_assert_cmphex(pixel(qts, 99, 100), ==, 0);
    g_assert_cmphex(pixel(qts, 100, 99), ==, 0);

    /* outside: nothing */
    rect(qts, 50, 50, 59, 59);
    g_assert_cmphex(draw(qts), ==, DRAW_HARDWARE | DRAW_HIDDEN);
    g_assert_cmphex(pixel(qts, 55, 55), ==, 0);
    qtest_quit(qts);
}

/* Loaded once, drawn in each clip rectangle, and in no other */
static void test_clip_list(void)
{
    QTestState *qts = start_fg(0x22);

    clip(qts, 300, 300, 309, 309);
    rect(qts, 0, 0, 99, 99);
    clip(qts, 10, 10, 19, 19);
    g_assert_cmphex(draw(qts), ==, DRAW_HARDWARE | DRAW_INTERSECT);
    clip(qts, 50, 50, 59, 59);
    g_assert_cmphex(draw(qts), ==, DRAW_HARDWARE | DRAW_INTERSECT);
    g_assert_cmphex(pixel(qts, 10, 10), ==, 0x22);
    g_assert_cmphex(pixel(qts, 19, 19), ==, 0x22);
    g_assert_cmphex(pixel(qts, 50, 50), ==, 0x22);
    g_assert_cmphex(pixel(qts, 59, 59), ==, 0x22);
    g_assert_cmphex(pixel(qts, 20, 20), ==, 0);
    g_assert_cmphex(pixel(qts, 49, 50), ==, 0);
    g_assert_cmphex(pixel(qts, 60, 59), ==, 0);
    qtest_quit(qts);
}

/* A shape of a window that can't be seen is loaded and never drawn */
static void test_not_read(void)
{
    QTestState *qts = start_fg(0x33);

    rect(qts, 10, 10, 19, 19);
    fbc(qts, FBC_ALINEY, 30);
    fbc(qts, FBC_ALINEX, 10);
    fbc(qts, FBC_ALINEY, 30);
    fbc(qts, FBC_ALINEX, 19);
    fbc(qts, FBC_FG, 0x34);
    g_assert_cmphex(pixel(qts, 15, 15), ==, 0);
    g_assert_cmphex(pixel(qts, 15, 30), ==, 0);
    qtest_quit(qts);
}

/* Lines: connected after a point, else two vertices each */
static void test_lines(void)
{
    QTestState *qts = start_fg(0x44);
    int y;

    /* a point and two vertices: down and to the right */
    fbc(qts, FBC_APOINTY, 10);
    fbc(qts, FBC_APOINTX, 10);
    fbc(qts, FBC_ALINEY, 20);
    fbc(qts, FBC_ALINEX, 10);
    fbc(qts, FBC_ALINEY, 20);
    fbc(qts, FBC_ALINEX, 20);
    draw(qts);
    g_assert_cmphex(pixel(qts, 10, 15), ==, 0x44);
    g_assert_cmphex(pixel(qts, 15, 20), ==, 0x44);

    /*
     * Another write ends the run. Then two lines of two vertices each:
     * nothing joins them.
     */
    fbc(qts, FBC_FG, 0x44);
    for (y = 40; y <= 60; y += 20) {
        fbc(qts, FBC_ALINEY, y);
        fbc(qts, FBC_ALINEX, 10);
        fbc(qts, FBC_ALINEY, y);
        fbc(qts, FBC_ALINEX, 20);
        draw(qts);
    }
    g_assert_cmphex(pixel(qts, 15, 40), ==, 0x44);
    g_assert_cmphex(pixel(qts, 15, 60), ==, 0x44);
    g_assert_cmphex(pixel(qts, 15, 50), ==, 0);
    qtest_quit(qts);
}

/* A point and the X of a rectangle's corner: one line of pixels */
static void test_span(void)
{
    QTestState *qts = start_fg(0x55);

    fbc(qts, FBC_APOINTY, 40);
    fbc(qts, FBC_APOINTX, 10);
    fbc(qts, FBC_ARECTX, 13);
    draw(qts);
    g_assert_cmphex(pixel(qts, 9, 40), ==, 0);
    g_assert_cmphex(pixel(qts, 10, 40), ==, 0x55);
    g_assert_cmphex(pixel(qts, 13, 40), ==, 0x55);
    g_assert_cmphex(pixel(qts, 14, 40), ==, 0);
    g_assert_cmphex(pixel(qts, 10, 39), ==, 0);
    g_assert_cmphex(pixel(qts, 10, 41), ==, 0);
    qtest_quit(qts);
}

/* The pattern, 16 lines of 16 pixels, is the source of a shape's pixels */
static void test_pattern(void)
{
    QTestState *qts = start_fg(0x66);
    int i, x, y;

    fbc(qts, FBC_BG, 0x77);
    fbc(qts, FBC_ALU, ROP_FG_BG | ALU_PATTERN);
    for (i = 0; i < 8; i++) {
        fbc(qts, FBC_PATTERN(i), 0xaaaa5555);
    }
    fbc(qts, FBC_PATALIGN, 0);
    rect(qts, 0, 0, 31, 31);
    draw(qts);
    for (y = 0; y < 32; y++) {
        for (x = 0; x < 32; x++) {
            g_assert_cmphex(pixel(qts, x, y), ==,
                            (x + y) & 1 ? 0x77 : 0x66);
        }
    }
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/sun4m/cg6/font-color8", test_font_color8);
    qtest_add_func("/sun4m/cg6/font-color1", test_font_color1);
    qtest_add_func("/sun4m/cg6/rect-clip", test_rect_clip);
    qtest_add_func("/sun4m/cg6/clip-list", test_clip_list);
    qtest_add_func("/sun4m/cg6/not-read", test_not_read);
    qtest_add_func("/sun4m/cg6/lines", test_lines);
    qtest_add_func("/sun4m/cg6/span", test_span);
    qtest_add_func("/sun4m/cg6/pattern", test_pattern);
    return g_test_run();
}
