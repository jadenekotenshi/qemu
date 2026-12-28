/*
 * QTest: the Creator3D (FFB) in sun4u's UPA graphics slot, -vga ffb
 *
 * The DAC's indirect registers (device ID, auto-increment, the window
 * lookup transfer), the board's strapping bits, the FBC's FIFO status and
 * its operations (rectangle fill and invert, VSCROLL, the FONT register),
 * the frame buffer views (dfb8 byte lanes, dfb24, dfb32) and alpha
 * blending through sfb32, read back through dfb32; what Solaris's Xsun
 * draws with: FASTFILL, the area pattern, lines, dots and polygons, the
 * PPC and FBC fields a write leaves alone, the window ID planes.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define FFB         0x1fc00000000ULL    /* UPA port 0x1e */
#define EXP         (FFB + 0x200000)
#define DAC         (FFB + 0x400000)
#define FBC         (FFB + 0x600000)
#define DFB8R       (FFB + 0x1000000)
#define DFB8X       (FFB + 0x1c00000)
#define DFB24       (FFB + 0x2000000)
#define DFB32       (FFB + 0x3000000)
#define SFB32       (FFB + 0x5000000)

#define DAC_TYPE    0x0
#define DAC_VALUE   0x4

#define FBC_EBY     0x050
#define FBC_EBX     0x054
#define FBC_BY      0x060
#define FBC_BX      0x064
#define FBC_DY      0x068
#define FBC_DX      0x06c
#define FBC_BH      0x070
#define FBC_BW      0x074
#define FBC_PPC     0x200
#define FBC_FG      0x208
#define FBC_BG      0x20c
#define FBC_BLENDC  0x244
#define FBC_FBC     0x254
#define FBC_ROP     0x258
#define FBC_PMASK   0x290
#define FBC_XPMASK  0x294
#define FBC_DRAWOP  0x300
#define FBC_FONTXY  0x314
#define FBC_FONTW   0x318
#define FBC_FONTINC 0x31c
#define FBC_FONT    0x320
#define FBC_WIDPMASK 0x35c
#define FBC_PATTERN 0x380
#define FBC_UCSR    0x900

/* constant colour, opaque, no clip, no blend, X from the WID */
#define PPC_2D      0x00041a07
#define PPC_BLEND   0x0004d207
#define FBC_RGB     0x2000707f      /* buffer A, X off, RGB on */

static QTestState *start(void)
{
    return qtest_init("-M sun4u -vga ffb");
}

static uint32_t pix(QTestState *qts, int x, int y)
{
    return qtest_readl(qts, DFB32 + ((uint64_t)y * 2048 + x) * 4);
}

static void set_pix(QTestState *qts, int x, int y, uint32_t val)
{
    qtest_writel(qts, DFB32 + ((uint64_t)y * 2048 + x) * 4, val);
}

static void fbc(QTestState *qts, int reg, uint32_t val)
{
    qtest_writel(qts, FBC + reg, val);
}

static void setup_2d(QTestState *qts)
{
    fbc(qts, FBC_PPC, PPC_2D);
    fbc(qts, FBC_FBC, FBC_RGB);
    fbc(qts, FBC_PMASK, 0xffffffff);
}

static void rect(QTestState *qts, int op, int x, int y, int w, int h)
{
    fbc(qts, FBC_DRAWOP, op);
    fbc(qts, FBC_BY, y);
    fbc(qts, FBC_BX, x);
    fbc(qts, FBC_BH, h);
    fbc(qts, FBC_BW, w);
}

/* The Pacifica 2 DAC: its ID, and the colour tables by auto-increment */
static void test_dac(void)
{
    QTestState *qts = start();
    int i;

    qtest_writel(qts, DAC + DAC_TYPE, 0x8000);
    g_assert_cmphex(qtest_readl(qts, DAC + DAC_VALUE), ==, 0xa236e1ad);

    qtest_writel(qts, DAC + DAC_TYPE, 0x2000);
    for (i = 0; i < 4; i++) {
        qtest_writel(qts, DAC + DAC_VALUE, 0x10203 * (i + 1));
    }
    g_assert_cmphex(qtest_readl(qts, DAC + DAC_TYPE), ==, 0x2004);
    qtest_writel(qts, DAC + DAC_TYPE, 0x2000);
    for (i = 0; i < 4; i++) {
        g_assert_cmphex(qtest_readl(qts, DAC + DAC_VALUE), ==,
                        0x10203 * (i + 1));
    }

    /* a shadow window lookup becomes active with the transfer command */
    qtest_writel(qts, DAC + DAC_TYPE, 0x3205);
    qtest_writel(qts, DAC + DAC_VALUE, 0x1010);
    qtest_writel(qts, DAC + DAC_TYPE, 0x3245);
    g_assert_cmphex(qtest_readl(qts, DAC + DAC_VALUE), ==, 0x4000);
    qtest_writel(qts, DAC + DAC_TYPE, 0x3150);
    qtest_writel(qts, DAC + DAC_VALUE, 2);
    qtest_writel(qts, DAC + DAC_TYPE, 0x3150);
    g_assert_cmphex(qtest_readl(qts, DAC + DAC_VALUE) & 3, ==, 0);
    qtest_writel(qts, DAC + DAC_TYPE, 0x3245);
    g_assert_cmphex(qtest_readl(qts, DAC + DAC_VALUE), ==, 0x1010);
    qtest_quit(qts);
}

/* The strapping bits (a Creator3D) and a FIFO that always has room */
static void test_status(void)
{
    QTestState *qts = start();
    uint32_t ucsr;

    g_assert_cmphex(qtest_readb(qts, EXP), ==, 0x33);
    ucsr = qtest_readl(qts, FBC + FBC_UCSR);
    g_assert_cmphex(ucsr & 0xfff, >, 8);
    g_assert_cmphex(ucsr & 0x03000000, ==, 0);
    qtest_quit(qts);
}

/* A fill, then an invert of part of it; the X byte stays */
static void test_fill(void)
{
    QTestState *qts = start();

    set_pix(qts, 10, 20, 0x05000000);
    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x00123456);
    rect(qts, 8, 10, 20, 4, 3);
    g_assert_cmphex(pix(qts, 10, 20), ==, 0x05123456);
    g_assert_cmphex(pix(qts, 13, 22), ==, 0x00123456);
    g_assert_cmphex(pix(qts, 14, 22), ==, 0);
    g_assert_cmphex(pix(qts, 13, 23), ==, 0);

    fbc(qts, FBC_ROP, 0x8a);
    rect(qts, 8, 12, 20, 1, 1);
    g_assert_cmphex(pix(qts, 12, 20), ==, 0x00edcba9);
    g_assert_cmphex(pix(qts, 11, 20), ==, 0x00123456);
    qtest_quit(qts);
}

/* VSCROLL copies whatever the raster op (drivers set OLD), overlapping */
static void test_vscroll(void)
{
    QTestState *qts = start();
    int y;

    for (y = 0; y < 4; y++) {
        set_pix(qts, 5, 100 + y, 0x100 + y);
    }
    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x85 | (0x85 << 8));
    fbc(qts, FBC_DRAWOP, 0x0b);
    fbc(qts, FBC_BY, 100);
    fbc(qts, FBC_BX, 5);
    fbc(qts, FBC_DY, 101);
    fbc(qts, FBC_DX, 5);
    fbc(qts, FBC_BH, 3);
    fbc(qts, FBC_BW, 1);
    g_assert_cmphex(pix(qts, 5, 100), ==, 0x100);
    g_assert_cmphex(pix(qts, 5, 101), ==, 0x100);
    g_assert_cmphex(pix(qts, 5, 102), ==, 0x101);
    g_assert_cmphex(pix(qts, 5, 103), ==, 0x102);
    qtest_quit(qts);
}

/* A glyph line: FONTW pixels from the top of the word, then FONTINC */
static void test_font(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x000000ff);
    fbc(qts, FBC_BG, 0x00ffffff);
    fbc(qts, FBC_FONTINC, 0x10000);
    fbc(qts, FBC_FONTXY, (50 << 16) | 40);
    fbc(qts, FBC_FONTW, 4);
    fbc(qts, FBC_FONT, 0xa0000000);         /* 1010 */
    fbc(qts, FBC_FONT, 0x50000000);         /* 0101 */
    g_assert_cmphex(pix(qts, 40, 50), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 41, 50), ==, 0x00ffffff);
    g_assert_cmphex(pix(qts, 42, 50), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 44, 50), ==, 0);
    g_assert_cmphex(pix(qts, 40, 51), ==, 0x00ffffff);
    g_assert_cmphex(pix(qts, 41, 51), ==, 0x000000ff);
    g_assert_cmphex(qtest_readl(qts, FBC + FBC_FONTXY), ==, (52 << 16) | 40);

    /* transparent: the zeros leave the pixels as they are */
    fbc(qts, FBC_PPC, PPC_2D | 0x300);
    fbc(qts, FBC_FONTXY, (50 << 16) | 40);
    fbc(qts, FBC_FG, 0x00001100);
    fbc(qts, FBC_FONT, 0x40000000);         /* 0100 */
    g_assert_cmphex(pix(qts, 40, 50), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 41, 50), ==, 0x00001100);
    qtest_quit(qts);
}

/* The byte views: dfb8r is the red byte, dfb8x the X byte; dfb24 keeps X */
static void test_views(void)
{
    QTestState *qts = start();

    set_pix(qts, 3, 7, 0x11223344);
    g_assert_cmphex(qtest_readb(qts, DFB8R + 7 * 2048 + 3), ==, 0x44);
    g_assert_cmphex(qtest_readb(qts, DFB8X + 7 * 2048 + 3), ==, 0x11);
    qtest_writeb(qts, DFB8R + 7 * 2048 + 3, 0xaa);
    g_assert_cmphex(pix(qts, 3, 7), ==, 0x112233aa);
    /* a word through dfb8r is four pixels */
    qtest_writel(qts, DFB8R + 7 * 2048 + 4, 0x01020304);
    g_assert_cmphex(pix(qts, 4, 7), ==, 0x01);
    g_assert_cmphex(pix(qts, 7, 7), ==, 0x04);
    qtest_writel(qts, DFB24 + (7 * 2048 + 3) * 4, 0xffabcdef);
    g_assert_cmphex(pix(qts, 3, 7), ==, 0x11abcdef);
    qtest_quit(qts);
}

/* sfb32 with blending and a constant colour: the word's top byte is alpha */
static void test_blend(void)
{
    QTestState *qts = start();

    set_pix(qts, 0, 0, 0x00000000);
    set_pix(qts, 1, 0, 0x00000000);
    set_pix(qts, 2, 0, 0x000000ff);
    fbc(qts, FBC_PPC, PPC_BLEND);
    fbc(qts, FBC_FBC, FBC_RGB);
    fbc(qts, FBC_PMASK, 0xffffffff);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x00ff00ff);
    fbc(qts, FBC_BLENDC, 0x1b);
    qtest_writel(qts, SFB32 + 0, 0xff000000);
    qtest_writel(qts, SFB32 + 4, 0x00000000);
    qtest_writel(qts, SFB32 + 8, 0x80000000);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0x00ff00ff);
    g_assert_cmphex(pix(qts, 1, 0), ==, 0x00000000);
    g_assert_cmphex(pix(qts, 2, 0), ==, 0x008000ff);
    qtest_quit(qts);
}

/*
 * FASTFILL: COLOR_BLK (BY 3) draws nothing, BLOCK (BY 2) fills BH lines of
 * BX pixels at (DX, DY) when BX is written
 */
static void test_fastfill(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x00123456);
    fbc(qts, FBC_DRAWOP, 0x09);
    fbc(qts, FBC_BY, 3);
    fbc(qts, FBC_DY, 0);
    fbc(qts, FBC_DX, 0);
    fbc(qts, FBC_BH, 4);
    fbc(qts, FBC_BW, 32);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0);
    fbc(qts, FBC_BY, 2);
    fbc(qts, FBC_DY, 10);
    fbc(qts, FBC_DX, 20);
    fbc(qts, FBC_BH, 5);
    fbc(qts, FBC_BX, 40);
    g_assert_cmphex(pix(qts, 20, 10), ==, 0x00123456);
    g_assert_cmphex(pix(qts, 59, 14), ==, 0x00123456);
    g_assert_cmphex(pix(qts, 60, 14), ==, 0);
    g_assert_cmphex(pix(qts, 59, 15), ==, 0);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0);
    qtest_quit(qts);
}

/* The area pattern: set bits are FG, clear ones BG or, transparent, kept */
static void test_pattern(void)
{
    QTestState *qts = start();
    int i;

    for (i = 0; i < 32; i++) {
        fbc(qts, FBC_PATTERN + i * 4, i == 0 ? 0xaaaaaaaa : 0);
    }
    set_pix(qts, 1, 0, 0x00000077);
    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x000000ff);
    fbc(qts, FBC_BG, 0x0000ff00);
    fbc(qts, FBC_PPC, 0x0c00 | 0x0300);     /* pattern, transparent */
    rect(qts, 8, 0, 0, 4, 2);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 1, 0), ==, 0x00000077);
    g_assert_cmphex(pix(qts, 2, 0), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 0, 1), ==, 0);
    fbc(qts, FBC_PPC, 0x0200);              /* opaque, the pattern kept */
    rect(qts, 8, 32, 0, 2, 2);
    g_assert_cmphex(pix(qts, 32, 0), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 33, 0), ==, 0x0000ff00);
    g_assert_cmphex(pix(qts, 32, 1), ==, 0x0000ff00);
    qtest_quit(qts);
}

/*
 * BRLINEOPEN leaves the last pixel out and the next line starts where it
 * ended; BRLINECAP draws it; DOT one pixel at (BW, BH)
 */
static void test_lines(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x00abcdef);
    fbc(qts, FBC_DRAWOP, 0x03);
    fbc(qts, FBC_BY, 10);
    fbc(qts, FBC_BX, 10);
    fbc(qts, FBC_BH, 10);
    fbc(qts, FBC_BW, 20);
    g_assert_cmphex(pix(qts, 10, 10), ==, 0x00abcdef);
    g_assert_cmphex(pix(qts, 19, 10), ==, 0x00abcdef);
    g_assert_cmphex(pix(qts, 20, 10), ==, 0);
    fbc(qts, FBC_BH, 15);
    fbc(qts, FBC_BW, 20);
    g_assert_cmphex(pix(qts, 20, 10), ==, 0x00abcdef);
    g_assert_cmphex(pix(qts, 20, 14), ==, 0x00abcdef);
    g_assert_cmphex(pix(qts, 20, 15), ==, 0);

    /* a diagonal with its end */
    fbc(qts, FBC_DRAWOP, 0x02);
    fbc(qts, FBC_BY, 30);
    fbc(qts, FBC_BX, 0);
    fbc(qts, FBC_BH, 33);
    fbc(qts, FBC_BW, 3);
    g_assert_cmphex(pix(qts, 0, 30), ==, 0x00abcdef);
    g_assert_cmphex(pix(qts, 2, 32), ==, 0x00abcdef);
    g_assert_cmphex(pix(qts, 3, 33), ==, 0x00abcdef);
    g_assert_cmphex(pix(qts, 1, 30), ==, 0);

    fbc(qts, FBC_DRAWOP, 0x00);
    fbc(qts, FBC_BH, 40);
    fbc(qts, FBC_BW, 7);
    g_assert_cmphex(pix(qts, 7, 40), ==, 0x00abcdef);
    g_assert_cmphex(pix(qts, 8, 40), ==, 0);
    qtest_quit(qts);
}

/*
 * POLYGON: a vertex for each X written (BX, BW, EBX, with BY, BH, EBY),
 * drawn at EBX; pixels whose centres are inside, left and top included
 */
static void test_polygon(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x00010203);
    fbc(qts, FBC_DRAWOP, 0x07);
    fbc(qts, FBC_BY, 10);
    fbc(qts, FBC_BX, 10);
    fbc(qts, FBC_BH, 10);
    fbc(qts, FBC_BW, 20);
    fbc(qts, FBC_BY, 20);
    fbc(qts, FBC_BX, 20);
    g_assert_cmphex(pix(qts, 15, 15), ==, 0);
    fbc(qts, FBC_EBY, 20);
    fbc(qts, FBC_EBX, 10);
    g_assert_cmphex(pix(qts, 10, 10), ==, 0x00010203);
    g_assert_cmphex(pix(qts, 19, 19), ==, 0x00010203);
    g_assert_cmphex(pix(qts, 20, 15), ==, 0);
    g_assert_cmphex(pix(qts, 15, 20), ==, 0);
    g_assert_cmphex(pix(qts, 9, 15), ==, 0);

    /* a triangle: the half below the diagonal from (30,10) to (40,20) */
    fbc(qts, FBC_BY, 10);
    fbc(qts, FBC_BX, 30);
    fbc(qts, FBC_BH, 20);
    fbc(qts, FBC_BW, 40);
    fbc(qts, FBC_EBY, 20);
    fbc(qts, FBC_EBX, 30);
    g_assert_cmphex(pix(qts, 30, 18), ==, 0x00010203);
    g_assert_cmphex(pix(qts, 38, 18), ==, 0);
    g_assert_cmphex(pix(qts, 38, 19), ==, 0x00010203);
    qtest_quit(qts);
}

/*
 * A 00 field of PPC or FBC leaves it as it was. A write to buffer B alone
 * changes only the X byte (the window IDs), with XE 11 through the WID
 * plane mask.
 */
static void test_fields(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_PPC, 0x00000003);
    g_assert_cmphex(qtest_readl(qts, FBC + FBC_PPC), ==, PPC_2D);
    fbc(qts, FBC_FBC, 0x00000080);           /* XE on, the rest kept */
    g_assert_cmphex(qtest_readl(qts, FBC + FBC_FBC), ==,
                    (FBC_RGB & ~0xc0) | 0x80);

    set_pix(qts, 0, 0, 0x33445566);
    fbc(qts, FBC_PPC, 0x0000000c);           /* X from FG */
    fbc(qts, FBC_ROP, 0x8383);
    fbc(qts, FBC_XPMASK, 0xff);
    fbc(qts, FBC_FG, 0x5affffff);
    fbc(qts, FBC_FBC, 0x40000000);           /* buffer B */
    rect(qts, 8, 0, 0, 1, 1);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0x5a445566);

    fbc(qts, FBC_FBC, 0x000000c0);           /* X through the WID mask */
    fbc(qts, FBC_WIDPMASK, 0x0f);
    fbc(qts, FBC_FG, 0x01000000);
    rect(qts, 8, 0, 0, 1, 1);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0x51445566);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/sun4u/ffb/dac", test_dac);
    qtest_add_func("/sun4u/ffb/status", test_status);
    qtest_add_func("/sun4u/ffb/fill", test_fill);
    qtest_add_func("/sun4u/ffb/vscroll", test_vscroll);
    qtest_add_func("/sun4u/ffb/font", test_font);
    qtest_add_func("/sun4u/ffb/views", test_views);
    qtest_add_func("/sun4u/ffb/blend", test_blend);
    qtest_add_func("/sun4u/ffb/fastfill", test_fastfill);
    qtest_add_func("/sun4u/ffb/pattern", test_pattern);
    qtest_add_func("/sun4u/ffb/lines", test_lines);
    qtest_add_func("/sun4u/ffb/polygon", test_polygon);
    qtest_add_func("/sun4u/ffb/fields", test_fields);
    return g_test_run();
}
