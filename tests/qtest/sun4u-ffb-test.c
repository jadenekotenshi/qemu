/*
 * QTest: the Creator3D (FFB) in sun4u's UPA graphics slot, -vga ffb
 *
 * The DAC's indirect registers (device ID, auto-increment, the window
 * lookup transfer), the board's strapping bits, the FBC's FIFO status and
 * its operations (rectangle fill and invert, VSCROLL, the FONT register,
 * also as Linux's fbcon drives it),
 * the views (dfb8 byte lanes, dfb24 by bytes too, dfb32) and alpha
 * blending through sfb32, read back through dfb32; what Solaris's Xsun
 * draws with: FASTFILL, the area pattern, lines, dots and polygons, the
 * PPC and FBC fields a write leaves alone, the window ID planes; what
 * Sun's OpenGL (its Creator pipeline) draws with: Gouraud shaded triangle
 * strips and fans with the Z test in buffer C, buffer B, read back through
 * sfb32's read buffer, and shown by a window lookup entry (the swap of a
 * double-buffered window); the video modes: the start mode as the PROM
 * leaves it (PLL, pixel format, timing generator, FBCFG0), the screen's
 * size following the timing generator, and the high resolution modes'
 * physical and extended buffer layouts; the vertical retrace interrupt (kernel
 * register 0x900, the Sabre's graphics ino 0x33) at the mode's refresh,
 * and across a migration; what is drawn into buffers A, B and C while a
 * migration runs.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define FFB         0x1fc00000000ULL    /* UPA port 0x1e */
#define EXP         (FFB + 0x200000)
#define DAC         (FFB + 0x400000)
#define FBC         (FFB + 0x600000)
#define DFB8R       (FFB + 0x1000000)
#define DFB8X       (FFB + 0x1c00000)
#define DFB24       (FFB + 0x2000000)
#define DFB32       (FFB + 0x3000000)
#define SFB8X       (FFB + 0x4c00000)
#define SFB32       (FFB + 0x5000000)
#define SFB64       (FFB + 0x6000000)

#define DAC_TYPE    0x0
#define DAC_VALUE   0x4
#define DAC_TYPE2   0x8
#define DAC_VALUE2  0xc

#define FBC_ALPHA   0x00c
#define FBC_RED     0x010
#define FBC_GREEN   0x014
#define FBC_BLUE    0x018
#define FBC_Z       0x01c
#define FBC_Y       0x020
#define FBC_X       0x024
#define FBC_RYF     0x030
#define FBC_RXF     0x034
#define FBC_DMYF    0x040
#define FBC_DMXF    0x044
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
#define FBC_CONSTY  0x210
#define FBC_CONSTZ  0x214
#define FBC_DCSS    0x21c
#define FBC_DCSF    0x230
#define FBC_DCSB    0x234
#define FBC_DCZF    0x238
#define FBC_DCZB    0x23c
#define FBC_BLENDC  0x244
#define FBC_BLENDC1 0x248
#define FBC_BLENDC2 0x24c
#define FBC_FBC     0x254
#define FBC_ROP     0x258
#define FBC_CMP     0x25c
#define FBC_MAGNC   0x26c
#define FBC_PMASK   0x290
#define FBC_XPMASK  0x294
#define FBC_YPMASK  0x298
#define FBC_ZPMASK  0x29c
#define FBC_RAWSTENCILCTL 0x2cc
#define FBC_DRAWOP  0x300
#define FBC_FONTXY  0x314
#define FBC_FONTW   0x318
#define FBC_FONTINC 0x31c
#define FBC_FONT    0x320
#define FBC_STENCIL 0x338
#define FBC_STENCILCTL 0x33c
#define FBC_DCSS1   0x350
#define FBC_WIDPMASK 0x35c
#define FBC_DCS2    0x360
#define FBC_DCD2    0x370
#define FBC_PATTERN 0x380
#define FBC_UCSR    0x900

/* constant colour, opaque, no clip, no blend, X from the WID */
#define PPC_2D      0x00041a07
#define PPC_BLEND   0x0004d207
#define FBC_RGB     0x2000707f      /* buffer A, X off, RGB on */

/* colour and Z variable (interpolated), no clip, blend or depth cue */
#define PPC_3D      0x00069082
#define ONE         0x40000000u     /* 1.0 of a colour or Z */
#define FBC_AC_Z    0xa0000a6a      /* buffers A and C: RGB on, Z on, X off */
#define CMP_Z_LT    0x80878080      /* pass when the new Z is less */
#define FBC_AC_STENCIL (FBC_AC_Z | 0x300)
#define RB_B        0x00008000
#define RB_C        0x0000c000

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

/* The strapping bits (a Creator3D), the FBC's ID and a FIFO with room */
static void test_status(void)
{
    QTestState *qts = start();
    uint32_t ucsr;

    g_assert_cmphex(qtest_readb(qts, EXP), ==, 0x33);
    g_assert_cmphex(qtest_readl(qts, FBC + 0x800), ==, 0x3241906d);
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

/*
 * fbcon's text as Linux's ffb driver draws it: ffb_switch_from_graph's
 * state (PPC with the alpha clip field left as it was, ROP 0x83, FONTINC
 * one line down), FG and BG in one 64-bit store, then ffb_imageblit's
 * FONTW, FONTXY and a FONT word per line of an 8x8 glyph. Opaque: each
 * cell becomes FG on BG whatever was under it. The ROP holds for FONT as
 * for fills: an invert left in ROP turns the cell into the inverse of
 * what was there, the glyph lost (what a console left behind once did
 * to Linux's text, a white cell for each character on black).
 */
static void test_font_linux(void)
{
    static const uint8_t glyph[8] = {       /* font_8x8's 'A' */
        0x38, 0x6c, 0xc6, 0xfe, 0xc6, 0xc6, 0xc6, 0x00
    };
    QTestState *qts = start();
    int i, x, y;

    /* what the PROM's console left: its PPC, a white screen */
    fbc(qts, FBC_PPC, 0x00041a03);
    fbc(qts, FBC_FBC, FBC_RGB);
    fbc(qts, FBC_PMASK, 0xffffffff);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x00ffffff);
    rect(qts, 8, 96, 60, 24, 8);

    /* ffb_switch_from_graph */
    fbc(qts, FBC_PPC, 0x00001a03);  /* VCE off, TBE opaque, APE off, CS const */
    fbc(qts, FBC_FBC, 0x2000707f);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_PMASK, 0xffffffff);
    fbc(qts, FBC_FONTINC, 0x10000);
    fbc(qts, FBC_FG, 0);
    fbc(qts, FBC_BG, 0);

    /* ffb_imageblit: upa_writeq((fg << 32) | bg, &fbc->fg) */
    qtest_writeq(qts, FBC + FBC_FG, (uint64_t)0x00aaaaaa << 32);
    g_assert_cmphex(qtest_readl(qts, FBC + FBC_FG), ==, 0x00aaaaaa);
    g_assert_cmphex(qtest_readl(qts, FBC + FBC_BG), ==, 0);
    fbc(qts, FBC_FONTW, 8);
    fbc(qts, FBC_FONTXY, (60 << 16) | 96);
    for (i = 0; i < 8; i++) {
        fbc(qts, FBC_FONT, (uint32_t)glyph[i] << 24);
    }
    for (y = 0; y < 8; y++) {
        for (x = 0; x < 8; x++) {
            uint32_t want = (glyph[y] & (0x80 >> x)) ? 0x00aaaaaa : 0;

            g_assert_cmphex(pix(qts, 96 + x, 60 + y) & 0xffffff, ==, want);
        }
    }
    g_assert_cmphex(pix(qts, 104, 60), ==, 0x00ffffff);
    g_assert_cmphex(qtest_readl(qts, FBC + FBC_FONTXY), ==, (68 << 16) | 96);

    /* the next cell with an invert left in ROP: ~dst, the glyph lost */
    fbc(qts, FBC_ROP, 0x8a);
    fbc(qts, FBC_FONTXY, (60 << 16) | 104);
    for (i = 0; i < 8; i++) {
        fbc(qts, FBC_FONT, (uint32_t)glyph[i] << 24);
    }
    for (y = 0; y < 8; y++) {
        for (x = 0; x < 8; x++) {
            g_assert_cmphex(pix(qts, 104 + x, 60 + y) & 0xffffff, ==, 0);
        }
    }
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

/*
 * dfb24 a byte and a halfword at a time, as Linux's write() on /dev/fb0
 * goes through it: each reaches only its own bytes, never the X byte
 */
static void test_dfb24_bytes(void)
{
    QTestState *qts = start();
    uint64_t a = DFB24 + (5 * 2048 + 9) * 4;

    set_pix(qts, 9, 5, 0x5a000000);
    qtest_writeb(qts, a + 1, 0x11);
    qtest_writeb(qts, a + 3, 0x33);
    g_assert_cmphex(pix(qts, 9, 5), ==, 0x5a110033);
    qtest_writeb(qts, a + 2, 0x22);
    qtest_writeb(qts, a, 0xff);
    g_assert_cmphex(pix(qts, 9, 5), ==, 0x5a112233);
    qtest_writew(qts, a, 0xffab);
    g_assert_cmphex(pix(qts, 9, 5), ==, 0x5aab2233);
    qtest_writew(qts, a + 2, 0xcdef);
    g_assert_cmphex(pix(qts, 9, 5), ==, 0x5aabcdef);
    g_assert_cmphex(qtest_readb(qts, a), ==, 0);
    g_assert_cmphex(qtest_readb(qts, a + 1), ==, 0xab);
    g_assert_cmphex(qtest_readb(qts, a + 3), ==, 0xef);
    g_assert_cmphex(qtest_readw(qts, a + 2), ==, 0xcdef);
    g_assert_cmphex(qtest_readl(qts, a), ==, 0x00abcdef);
    /* the next pixel is untouched */
    g_assert_cmphex(pix(qts, 10, 5), ==, 0);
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
 * sfb64 has a pixel in each 64 bit word: Sun OpenGL's Nordic Candle writes
 * the pixel at (x, y) to y * 16384 + x * 8, the colour in the low half
 * and 0 in the high half. A 4 byte write of the high half changes nothing.
 */
static void test_sfb64(void)
{
    QTestState *qts = start();
    uint64_t at = SFB64 + (300 * 2048 + 200) * 8;

    setup_2d(qts);
    fbc(qts, FBC_PPC, 0x00000002);              /* colour from the data */
    fbc(qts, FBC_ROP, 0x83);
    set_pix(qts, 400, 600, 0x00123456);
    set_pix(qts, 401, 600, 0x00654321);
    qtest_writeq(qts, at, 0x00000000ff00ff80ULL);
    g_assert_cmphex(pix(qts, 200, 300), ==, 0x0000ff80);
    g_assert_cmphex(pix(qts, 201, 300), ==, 0);
    g_assert_cmphex(pix(qts, 400, 600), ==, 0x00123456);
    g_assert_cmphex(pix(qts, 401, 600), ==, 0x00654321);
    g_assert_cmphex(qtest_readq(qts, at), ==, 0x0000ff80);

    qtest_writel(qts, at + 8 + 4, 0x00102030);  /* the low half: x 201 */
    qtest_writel(qts, at + 16, 0x00405060);     /* a high half: nothing */
    g_assert_cmphex(pix(qts, 201, 300), ==, 0x00102030);
    g_assert_cmphex(pix(qts, 202, 300), ==, 0);
    g_assert_cmphex(qtest_readl(qts, at + 8), ==, 0);
    g_assert_cmphex(qtest_readl(qts, at + 8 + 4), ==, 0x00102030);
    qtest_quit(qts);
}

/*
 * FASTFILL: COLOR_BLK (BY 3) draws nothing, BLOCK (BY 2) fills from (DX, DY)
 * to the exclusive limit measured from the aligned block origin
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
    fbc(qts, FBC_BH, 7);                    /* 5 + (10 & 3) */
    fbc(qts, FBC_BX, 44);                   /* 40 + (20 & 7) */
    g_assert_cmphex(pix(qts, 20, 10), ==, 0x00123456);
    g_assert_cmphex(pix(qts, 59, 14), ==, 0x00123456);
    g_assert_cmphex(pix(qts, 60, 14), ==, 0);
    g_assert_cmphex(pix(qts, 59, 15), ==, 0);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0);
    qtest_quit(qts);
}

/* The right margin of the Solaris 9 greeter, including its overlay. */
static void test_fastfill_edges(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_PPC, 0x0c);                /* X from FG */
    fbc(qts, FBC_FBC, 0x201c75aa);
    fbc(qts, FBC_XPMASK, 0xff);
    fbc(qts, FBC_ROP, 0x8383);
    fbc(qts, FBC_FG, 0x01020304);
    fbc(qts, FBC_DRAWOP, 9);
    fbc(qts, FBC_BY, 2);
    fbc(qts, FBC_DY, 477);
    fbc(qts, FBC_DX, 1479);
    fbc(qts, FBC_BH, 246);
    fbc(qts, FBC_BX, 22);
    g_assert_cmphex(pix(qts, 1478, 477), ==, 0);
    g_assert_cmphex(pix(qts, 1479, 476), ==, 0);
    g_assert_cmphex(pix(qts, 1479, 477), ==, 0x00020304);
    g_assert_cmphex(pix(qts, 1493, 721), ==, 0x00020304);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (477 * 2048 + 1479) * 4), ==,
                    0x01020304);
    g_assert_cmphex(pix(qts, 1494, 721), ==, 0);
    g_assert_cmphex(pix(qts, 1493, 722), ==, 0);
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

/* Xsun clips Motif bevels and text to VCLIP plus four auxiliary boxes. */
static void test_auxclip(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_PPC, 0x000c2000);
    fbc(qts, 0x220, (10 << 16) | 2);
    fbc(qts, 0x224, (12 << 16) | 4);
    for (int i = 0; i < 4; i++) {
        fbc(qts, 0x2a0 + 8 * i, (10 << 16) | (6 + i * 4));
        fbc(qts, 0x2a4 + 8 * i, (12 << 16) | (8 + i * 4));
    }

    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x42);
    rect(qts, 2, 0, 10, 24, 10);               /* BRLINECAP */
    fbc(qts, FBC_FONTXY, 11 << 16);
    fbc(qts, FBC_FONTW, 24);
    fbc(qts, FBC_FONT, 0xffffffff);
    rect(qts, 8, 0, 12, 24, 2);
    for (int y = 10; y <= 13; y++) {
        for (int x = 0; x < 24; x++) {
            bool visible = y < 13 && x >= 2 && x <= 20 && x % 4 != 1;

            g_assert_cmphex(pix(qts, x, y), ==, visible ? 0x42 : 0);
        }
    }

    /* Overlap, then disable ACE without changing VCLIP. */
    fbc(qts, 0x2a0, (10 << 16) | 4);
    fbc(qts, FBC_ROP, 0x8a);
    rect(qts, 8, 2, 10, 7, 1);
    g_assert_cmphex(pix(qts, 4, 10), ==, 0xffffbd);
    g_assert_cmphex(pix(qts, 6, 10), ==, 0xffffbd);
    fbc(qts, FBC_PPC, 0x00040000);
    rect(qts, 8, 2, 10, 7, 1);
    g_assert_cmphex(pix(qts, 4, 10), ==, 0x42);
    g_assert_cmphex(pix(qts, 6, 10), ==, 0xffffbd);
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

/*
 * Window IDs through sfb8's X lane as Solaris 10's X server repaints them
 * after a window moves: XE 11, the X plane mask 0 and two passes of the
 * WID plane mask (0xc0, then 0x3f). A frame that had been under an OpenGL
 * window (ID 3) kept its ID, showing the OpenGL window's buffer.
 */
static void test_sfb8_wid(void)
{
    QTestState *qts = start();
    int x;

    for (x = 120; x < 128; x++) {
        set_pix(qts, x, 128, 0x03000002);
    }
    fbc(qts, FBC_PPC, 0x00869808);
    fbc(qts, FBC_ROP, 0x8300);
    fbc(qts, FBC_PMASK, 0xffffffff);
    fbc(qts, FBC_XPMASK, 0);
    fbc(qts, FBC_FBC, 0x403cb0d5);              /* B, XE 11 */
    fbc(qts, FBC_WIDPMASK, 0xc0);
    qtest_writel(qts, SFB8X + 128 * 2048 + 120, 0x01010101);
    qtest_writel(qts, SFB8X + 128 * 2048 + 124, 0x01010303);
    fbc(qts, FBC_WIDPMASK, 0x3f);
    qtest_writel(qts, SFB8X + 128 * 2048 + 120, 0x01010101);
    qtest_writel(qts, SFB8X + 128 * 2048 + 124, 0x01010303);
    g_assert_cmphex(pix(qts, 120, 128), ==, 0x01000002);
    g_assert_cmphex(pix(qts, 123, 128), ==, 0x01000002);
    g_assert_cmphex(pix(qts, 125, 128), ==, 0x01000002);
    g_assert_cmphex(pix(qts, 126, 128), ==, 0x03000002);

    /* the WID plane mask 0 still holds them back */
    fbc(qts, FBC_WIDPMASK, 0);
    qtest_writel(qts, SFB8X + 128 * 2048 + 120, 0x05050505);
    g_assert_cmphex(pix(qts, 121, 128), ==, 0x01000002);
    qtest_quit(qts);
}

/* The smart writes used by Java on Solaris 10, then mixed RGB enables. */
static void test_rgb_mask(void)
{
    QTestState *qts = start();

    set_pix(qts, 0, 0, 0x03eeeeee);
    fbc(qts, FBC_PMASK, 0);
    fbc(qts, FBC_ROP, 0x00838383);
    fbc(qts, FBC_FBC, 0x2000756a);
    fbc(qts, FBC_PPC, 0x00069bf6);
    qtest_writel(qts, SFB32, 0xff998a7a);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0x03998a7a);

    /* All three channels masked, first with PMASK still zero. */
    fbc(qts, FBC_FBC, 0x0000003f);
    qtest_writel(qts, SFB32, 0);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0x03998a7a);
    fbc(qts, FBC_PMASK, 0xff0f00);
    qtest_writel(qts, SFB32, 0x00334567);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0x0333857a);

    /* Blue off, green masked, red on. */
    fbc(qts, FBC_FBC, 0x0000001e);
    qtest_writel(qts, SFB32, 0x00abcdef);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0x03338def);
    qtest_quit(qts);
}

/* A vertex: its colour and Z, then Y and X (whole pixels here) */
static void vertex(QTestState *qts, int yreg, int y, int x, uint32_t r,
                   uint32_t g, uint32_t b, uint32_t z)
{
    fbc(qts, FBC_RED, r);
    fbc(qts, FBC_GREEN, g);
    fbc(qts, FBC_BLUE, b);
    fbc(qts, FBC_Z, z);
    fbc(qts, yreg, y << 16);
    fbc(qts, yreg + 4, x << 16);
}

/* One flat triangle in a colour (1.0 per channel set in rgb) at depth z */
static void triangle(QTestState *qts, int x0, int y0, int x1, int y1,
                     int x2, int y2, int rgb, uint32_t z)
{
    uint32_t r = (rgb & 1) ? ONE : 0, g = (rgb & 2) ? ONE : 0;
    uint32_t b = (rgb & 4) ? ONE : 0;

    fbc(qts, FBC_DRAWOP, 0x06);
    vertex(qts, FBC_RYF, y0, x0, r, g, b, z);
    vertex(qts, FBC_Y, y1, x1, r, g, b, z);
    vertex(qts, FBC_Y, y2, x2, r, g, b, z);
}

/* Buffer C (Z) cleared to far through a rectangle with constant Z */
static void clear_z(QTestState *qts)
{
    fbc(qts, FBC_PPC, PPC_2D | 0xc0);       /* Z source constant */
    fbc(qts, FBC_FBC, 0x80000815);          /* buffer C, Z on, RGB off */
    fbc(qts, FBC_ZPMASK, 0x0fffffff);
    fbc(qts, FBC_CMP, 0x80808080);
    fbc(qts, FBC_CONSTZ, 0x0fffffff);
    fbc(qts, FBC_ROP, 0x83);
    rect(qts, 8, 0, 0, 128, 128);
}

static void setup_3d(QTestState *qts)
{
    clear_z(qts);
    fbc(qts, FBC_PPC, PPC_3D);
    fbc(qts, FBC_FBC, FBC_AC_Z);
    fbc(qts, FBC_PMASK, 0xffffffff);
    fbc(qts, FBC_MAGNC, 0x0fffffff);
    fbc(qts, FBC_CMP, CMP_Z_LT);
}

/*
 * Source alpha interpolates across the triangle. A and B blend against
 * their own destination colours.
 */
static void test_triangle_blend(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FBC, 0x4000707f);          /* B */
    fbc(qts, FBC_FG, 0x00004000);           /* green */
    rect(qts, 8, 10, 10, 8, 8);

    setup_3d(qts);
    set_pix(qts, 10, 11, 0x00400000);
    set_pix(qts, 14, 11, 0x00400000);
    fbc(qts, FBC_FBC, 0xe0000a6a);          /* A, B and C */
    fbc(qts, FBC_PPC, 0x0000c008);          /* alpha blend, variable alpha */
    fbc(qts, FBC_BLENDC, 0x1b);             /* src alpha, one minus src alpha */
    fbc(qts, FBC_DRAWOP, 6);
    fbc(qts, FBC_ALPHA, 0);
    vertex(qts, FBC_RYF, 10, 10, ONE, 0, 0, ONE / 4);
    fbc(qts, FBC_ALPHA, ONE);
    vertex(qts, FBC_Y, 10, 18, ONE, 0, 0, ONE / 4);
    fbc(qts, FBC_ALPHA, 0);
    vertex(qts, FBC_Y, 18, 10, ONE, 0, 0, ONE / 4);

    g_assert_cmphex(pix(qts, 10, 11), ==, 0x00400000);
    g_assert_cmphex(pix(qts, 14, 11), ==, 0x00200080);
    fbc(qts, FBC_FBC, RB_B);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (11 * 2048 + 14) * 4), ==,
                    0x00002080);
    qtest_quit(qts);
}

static void test_triangle_depth_cue(void)
{
    static const struct {
        uint32_t z;
        uint32_t pixel;
    } sample[] = {
        { 0x01000000, 0x000000ff }, /* before the front bound */
        { 0x04000000, 0x001800df }, /* midway through the first interval */
        { 0x06000000, 0x003000bf }, /* at the end of the first interval */
        { 0x07000000, 0x00600080 },
        { 0x09000000, 0x009c0030 },
        { 0x0b000000, 0x00b40010 },
        { 0x0d000000, 0x00c00000 }, /* beyond the back bound */
    };
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_FBC, 0x4000707f);          /* B */
    fbc(qts, FBC_FG, 0x00004000);
    rect(qts, 8, 10, 20, 4, 4);

    setup_3d(qts);
    /* Four intervals with scales 256, 192, 64, 32 and 0. */
    fbc(qts, FBC_DCZF, 0x02000000);
    fbc(qts, FBC_DCZB, 0x06000000);
    fbc(qts, FBC_DCD2, 0x08000000);
    fbc(qts, FBC_DCD2 + 4, 0x0a000000);
    fbc(qts, FBC_DCD2 + 8, 0x0c000000);
    fbc(qts, FBC_DCSF, 256);
    fbc(qts, FBC_DCSB, 192);
    fbc(qts, FBC_DCS2, 64);
    fbc(qts, FBC_DCS2 + 4, 32);
    fbc(qts, FBC_DCSS, 0x40000000);
    fbc(qts, FBC_DCSS1, 0x40000002);
    fbc(qts, FBC_DCSS1 + 4, 0x40000000);
    fbc(qts, FBC_DCSS1 + 8, 0x40000000);
    fbc(qts, FBC_BLENDC1, 0x05000000);     /* blue -192, signed 1:8 */
    fbc(qts, FBC_BLENDC2, 0x03000000);     /* blue +192 */
    fbc(qts, FBC_PPC, 0x00030000);         /* depth cue enable */

    for (int i = 0; i < ARRAY_SIZE(sample); i++) {
        int x = 20 + 5 * i;

        triangle(qts, x, 10, x + 4, 10, x, 14, 1, sample[i].z << 2);
        g_assert_cmphex(pix(qts, x + 1, 11), ==, sample[i].pixel);
    }

    fbc(qts, FBC_DRAWOP, 6);
    vertex(qts, FBC_RYF, 30, 10, ONE, 0, 0, 0x08000000);
    vertex(qts, FBC_Y, 30, 26, ONE, 0, 0, 0x18000000);
    vertex(qts, FBC_Y, 45, 10, ONE, 0, 0, 0x08000000);
    g_assert_cmphex(pix(qts, 18, 31), ==, 0x001800df);

    /* The fogged colour feeds blending against each destination after Z. */
    set_pix(qts, 11, 21, 0x00400000);
    fbc(qts, FBC_FBC, 0xe0000a6a);         /* A, B and C */
    fbc(qts, FBC_PPC, 0x0000c008);         /* alpha blend, variable alpha */
    fbc(qts, FBC_BLENDC, 0x1b);
    fbc(qts, FBC_ALPHA, ONE / 2);
    triangle(qts, 10, 20, 14, 20, 10, 24, 1, 0x1c000000);
    triangle(qts, 10, 20, 14, 20, 10, 24, 2, 0x38000000);
    g_assert_cmphex(pix(qts, 11, 21), ==, 0x00500040);
    fbc(qts, FBC_FBC, RB_B);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (21 * 2048 + 11) * 4), ==,
                    0x00302040);
    qtest_quit(qts);
}

static uint64_t smart_pixel(int x, int y)
{
    return SFB32 + ((uint64_t)y * 2048 + x) * 4;
}

static uint32_t pixel_c(QTestState *qts, int x, int y)
{
    fbc(qts, FBC_FBC, RB_C);
    return qtest_readl(qts, smart_pixel(x, y));
}

static void seed_stencil(QTestState *qts, int x, unsigned y)
{
    fbc(qts, FBC_PPC, 0xf0);               /* constant Y and Z */
    fbc(qts, FBC_CMP, 0x80808080);
    fbc(qts, FBC_FBC, 0x80000a55);         /* C, Y and Z on, X and RGB off */
    fbc(qts, FBC_YPMASK, 0xf);
    fbc(qts, FBC_CONSTY, y);
    fbc(qts, FBC_CONSTZ, 0x04000000);
    qtest_writel(qts, smart_pixel(x, 11), 0);
    fbc(qts, FBC_PPC, PPC_3D | 0x30);
    fbc(qts, FBC_CMP, CMP_Z_LT);
}

static void load_stencil_control(QTestState *qts, uint32_t control)
{
    fbc(qts, FBC_STENCILCTL, control);
    fbc(qts, FBC_FBC, 0x80000000);
    fbc(qts, FBC_RAWSTENCILCTL, control | (1u << 19));
    fbc(qts, FBC_FBC, FBC_AC_STENCIL);
}

static void test_stencil_compare(void)
{
    static const bool pass[] = { true, false, false, false,
                                 false, true, true, true };
    QTestState *qts = start();

    setup_3d(qts);
    fbc(qts, FBC_STENCIL, 0x00700000);       /* compare only low three bits */
    for (int func = 0; func < ARRAY_SIZE(pass); func++) {
        int x = 11 + 5 * func;

        seed_stencil(qts, x, 5);
        fbc(qts, FBC_CONSTY, 12);           /* ref 4 < stored 5 after masking */
        load_stencil_control(qts, 0x11100000 | (func << 16));
        /* The regular write does not transfer to C on an FFB2+. */
        fbc(qts, FBC_STENCILCTL, 0x11140000);
        /* The raw request is also ignored if C is not selected. */
        fbc(qts, FBC_FBC, 0x20000000);
        fbc(qts, FBC_RAWSTENCILCTL, 0x111c0000);
        triangle(qts, x - 1, 10, x + 3, 10, x - 1, 14, 1, ONE / 8);
        g_assert_cmphex(pix(qts, x, 11), ==, pass[func] ? 0xff : 0);
        g_assert_cmphex(pixel_c(qts, x, 11), ==, 0x54000000);
    }
    seed_stencil(qts, 61, 5);
    fbc(qts, FBC_CONSTY, 13);               /* equal after masking */
    load_stencil_control(qts, 0x11120000);
    triangle(qts, 60, 10, 64, 10, 60, 14, 1, ONE / 8);
    g_assert_cmphex(pix(qts, 61, 11), ==, 0xff);
    g_assert_cmphex(pixel_c(qts, 61, 11), ==, 0x52000000);
    qtest_quit(qts);
}

static void test_stencil_ops(void)
{
    static const struct {
        uint32_t control;
        unsigned old, ref, mask, result;
        bool nearer, drawn;
    } samples[] = {
        { 0x34540000,  5, 10, 15, 10, true,  false }, /* fail: replace */
        { 0x32100000,  5, 10, 15, 10, false, false }, /* depth fail: invert */
        { 0x32400000,  5, 10, 15,  6, true,  true  }, /* pass: increment */
        { 0x11400000, 15,  0, 15, 15, true,  true  },
        { 0x11500000,  0,  0, 15,  0, true,  true  },
        { 0x11500000,  8,  0, 15,  7, true,  true  },
        { 0x11000000,  9,  0, 15,  0, true,  true  },
        { 0x11100000,  6,  0, 15,  6, true,  true  },
        { 0x11300000, 10,  5,  3,  9, true,  true  }, /* partial plane mask */
    };
    QTestState *qts = start();

    setup_3d(qts);
    fbc(qts, FBC_STENCIL, 0x00f00000);
    for (int i = 0; i < ARRAY_SIZE(samples); i++) {
        int x = 11 + 5 * i;

        seed_stencil(qts, x, samples[i].old);
        set_pix(qts, x, 11, 0x00123456);
        fbc(qts, FBC_CONSTY, samples[i].ref);
        fbc(qts, FBC_YPMASK, samples[i].mask);
        load_stencil_control(qts, samples[i].control);
        triangle(qts, x - 1, 10, x + 3, 10, x - 1, 14, 1,
                 samples[i].nearer ? ONE / 8 : ONE / 2);
        g_assert_cmphex(pix(qts, x, 11), ==,
                        samples[i].drawn ? 0xff : 0x00123456);
        g_assert_cmphex(pixel_c(qts, x, 11), ==,
                        (samples[i].result << 28) |
                        (samples[i].drawn ? 0x02000000 : 0x04000000));
    }
    qtest_quit(qts);
}

static void test_stencil_aperture(void)
{
    QTestState *qts = start();

    setup_3d(qts);
    seed_stencil(qts, 11, 5);
    load_stencil_control(qts, 0x11140000);  /* reject only in stencil mode */
    fbc(qts, FBC_FBC, 0x80000655);         /* C, Y on, Z and RGB off */
    fbc(qts, FBC_PPC, 0xe0);               /* variable Y, constant Z */
    fbc(qts, FBC_CMP, 0x80808080);
    fbc(qts, FBC_YPMASK, 0xc);
    qtest_writel(qts, smart_pixel(11, 11), 0xaabcdef0);
    g_assert_cmphex(pixel_c(qts, 11, 11), ==, 0x94000000);
    g_assert_cmphex(pix(qts, 11, 11), ==, 0);
    qtest_quit(qts);
}

/*
 * TRIANGLE with the Z test: a red triangle, a nearer green one over part
 * of it, a farther blue one hidden behind both. Z goes to buffer C as 28
 * bits (the vertex's 30 bits of fraction, shifted), read back through
 * sfb32 with C as the read buffer. The top and left edges are drawn, the
 * others not.
 */
static void test_triangle_z(void)
{
    QTestState *qts = start();

    setup_3d(qts);
    triangle(qts, 10, 10, 50, 10, 10, 50, 1, ONE / 2);
    g_assert_cmphex(pix(qts, 10, 10), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 20, 20), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 9, 20), ==, 0);
    g_assert_cmphex(pix(qts, 20, 9), ==, 0);
    g_assert_cmphex(pix(qts, 40, 40), ==, 0);
    g_assert_cmphex(pix(qts, 30, 20), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 30, 30), ==, 0);    /* the diagonal */
    fbc(qts, FBC_FBC, RB_C);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (20 * 2048 + 20) * 4) &
                    0x0fffffff, ==, (ONE / 2) >> 2);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (60 * 2048 + 60) * 4) &
                    0x0fffffff, ==, 0x0fffffff);
    fbc(qts, FBC_FBC, FBC_AC_Z);

    triangle(qts, 20, 20, 60, 20, 20, 60, 2, ONE / 4);
    g_assert_cmphex(pix(qts, 25, 25), ==, 0x0000ff00);
    g_assert_cmphex(pix(qts, 15, 15), ==, 0x000000ff);
    triangle(qts, 0, 0, 100, 0, 0, 100, 4, ONE * 3 / 4);
    g_assert_cmphex(pix(qts, 25, 25), ==, 0x0000ff00);
    g_assert_cmphex(pix(qts, 15, 15), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 5, 5), ==, 0x00ff0000);
    qtest_quit(qts);
}

/*
 * Adjacent triangles with opposite winding share an edge inside the clip
 * box. A nearer triangle overwrites part of both and a farther one fails Z.
 * Check every pixel inside and around the clip rectangle.
 */
static void test_triangle_clip_z(void)
{
    QTestState *qts = start();
    int x, y;

    setup_3d(qts);
    /* View clipping enabled, constant RGB and Z. */
    fbc(qts, FBC_PPC, (PPC_3D & ~0x3000) | 0x2000 | 0xc3);
    fbc(qts, 0x220, (9 << 16) | 10);  /* VCLIPMIN */
    fbc(qts, 0x224, (14 << 16) | 13); /* VCLIPMAX */
    fbc(qts, FBC_CONSTZ, 200);
    fbc(qts, FBC_FG, 0x000000ff);
    triangle(qts, 8, 8, 16, 8, 8, 16, 0, 0);
    fbc(qts, FBC_FG, 0x0000ff00);
    triangle(qts, 16, 8, 8, 16, 16, 16, 0, 0);
    fbc(qts, FBC_CONSTZ, 100);
    fbc(qts, FBC_FG, 0x00ff0000);
    triangle(qts, 10, 10, 16, 10, 10, 16, 0, 0);
    fbc(qts, FBC_CONSTZ, 300);
    fbc(qts, FBC_FG, 0x00ffffff);
    triangle(qts, 0, 0, 64, 0, 0, 64, 0, 0);

    for (y = 8; y <= 15; y++) {
        for (x = 9; x <= 14; x++) {
            uint32_t expected = 0;

            if (x >= 10 && x <= 13 && y >= 9 && y <= 14) {
                if (y >= 10 && x + y < 26) {
                    expected = 0x00ff0000;
                } else if (x + y < 24) {
                    expected = 0x000000ff;
                } else {
                    expected = 0x0000ff00;
                }
            }
            g_assert_cmphex(pix(qts, x, y), ==, expected);
        }
    }
    qtest_quit(qts);
}

/* The bounding box optimisation must preserve gaps between clips. */
static void test_triangle_auxclip(void)
{
    QTestState *qts = start();

    setup_3d(qts);
    fbc(qts, FBC_PPC, 0xc20c3);
    fbc(qts, 0x220, (10 << 16) | 10);
    fbc(qts, 0x224, (10 << 16) | 12);
    fbc(qts, 0x2a0, (10 << 16) | 14);
    fbc(qts, 0x2a4, (10 << 16) | 16);
    fbc(qts, FBC_CONSTZ, 100);
    fbc(qts, FBC_FG, 0xff);
    triangle(qts, 8, 8, 18, 8, 8, 18, 0, 0);
    g_assert_cmphex(pix(qts, 12, 10), ==, 0xff);
    g_assert_cmphex(pix(qts, 13, 10), ==, 0);
    g_assert_cmphex(pix(qts, 14, 10), ==, 0xff);
    /* Inside the second clip, past the sloping triangle edge. */
    g_assert_cmphex(pix(qts, 16, 10), ==, 0);
    qtest_quit(qts);
}

/*
 * Gouraud shading: the colours interpolated linearly across the triangle,
 * at the sample point (x, y + 1/8); 1.0 is 255.
 */
static void test_gouraud(void)
{
    QTestState *qts = start();
    uint32_t p;

    setup_3d(qts);
    fbc(qts, FBC_DRAWOP, 0x06);
    vertex(qts, FBC_RYF, 0, 0, ONE, 0, 0, 0);
    vertex(qts, FBC_Y, 0, 64, 0, ONE, 0, 0);
    vertex(qts, FBC_Y, 64, 0, 0, 0, ONE, 0);
    g_assert_cmphex(pix(qts, 0, 0), ==, 0x000000ff);
    /* (32, 0.125): red 1/2 - 1/512, green 1/2, blue 1/512 */
    g_assert_cmphex(pix(qts, 32, 0), ==, 0x0000807f);
    /* (0, 32.125): red 1/2 - 1/512, blue 1/2 + 1/512 */
    g_assert_cmphex(pix(qts, 0, 32), ==, 0x0080007f);
    p = pix(qts, 16, 16);
    g_assert_cmphex(p & 0xff, ==, 0x7f);           /* 1/2 - 1/512 */
    g_assert_cmphex((p >> 8) & 0xff, ==, 0x40);
    g_assert_cmphex((p >> 16) & 0xff, ==, 0x40);
    qtest_quit(qts);
}

/*
 * Strips and fans: RYF, RXF starts with one vertex; Y, X replaces the
 * oldest of three (a strip), DMYF, DMXF the middle one (a fan, the fourth
 * vertex of a quadrilateral); each from the third draws.
 */
static void test_strip_fan(void)
{
    QTestState *qts = start();

    setup_3d(qts);
    fbc(qts, FBC_CMP, 0x80808080);
    fbc(qts, FBC_DRAWOP, 0x06);
    /* a quadrilateral: (10,10) (30,10) (30,30), then (10,30) as a fan */
    vertex(qts, FBC_RYF, 10, 10, ONE, 0, 0, 0);
    vertex(qts, FBC_Y, 10, 30, ONE, 0, 0, 0);
    g_assert_cmphex(pix(qts, 25, 12), ==, 0);
    vertex(qts, FBC_Y, 30, 30, ONE, 0, 0, 0);
    g_assert_cmphex(pix(qts, 25, 12), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 12, 25), ==, 0);
    vertex(qts, FBC_DMYF, 30, 10, 0, ONE, 0, 0);
    g_assert_cmphex(pix(qts, 12, 25) & 0x00ff00, !=, 0);
    /* a strip: (40,10) (40,30) (60,10) (60,30) */
    vertex(qts, FBC_RYF, 10, 40, 0, 0, ONE, 0);
    vertex(qts, FBC_Y, 30, 40, 0, 0, ONE, 0);
    vertex(qts, FBC_Y, 10, 60, 0, 0, ONE, 0);
    g_assert_cmphex(pix(qts, 42, 12), ==, 0x00ff0000);
    g_assert_cmphex(pix(qts, 58, 28), ==, 0);
    vertex(qts, FBC_Y, 30, 60, 0, 0, ONE, 0);
    g_assert_cmphex(pix(qts, 58, 28), ==, 0x00ff0000);
    /* the first strip triangle is still there: the oldest vertex went */
    g_assert_cmphex(pix(qts, 42, 12), ==, 0x00ff0000);
    qtest_quit(qts);
}

static uint32_t dac_read(QTestState *qts, uint32_t reg)
{
    qtest_writel(qts, DAC + DAC_TYPE, reg);
    return qtest_readl(qts, DAC + DAC_VALUE);
}

static void dac_write(QTestState *qts, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, DAC + DAC_TYPE, reg);
    qtest_writel(qts, DAC + DAC_VALUE, val);
}

/*
 * The colour of a pixel of the screen, from a screendump (PPM); the
 * screen's size into w and h when they are not NULL (x and y then may be
 * -1: no pixel)
 */
static uint32_t screen_dump(QTestState *qts, int x, int y, int *pw, int *ph)
{
    g_autofree char *path = NULL, *data = NULL;
    QDict *resp;
    gsize len;
    int w, h, max, n = 0;
    const uint8_t *p;
    int fd = g_file_open_tmp("ffb-screen-XXXXXX.ppm", &path, NULL);

    g_assert(fd >= 0);
    close(fd);
    resp = qtest_qmp(qts, "{'execute': 'screendump', "
                     "'arguments': {'filename': %s}}", path);
    g_assert(qdict_haskey(resp, "return"));
    qobject_unref(resp);
    g_assert(g_file_get_contents(path, &data, &len, NULL));
    unlink(path);
    g_assert(sscanf(data, "P6 %d %d %d%n", &w, &h, &max, &n) == 3);
    if (pw) {
        *pw = w;
        *ph = h;
    }
    if (x < 0) {
        return 0;
    }
    g_assert(x < w && y < h);
    p = (const uint8_t *)data + n + 1 + (y * w + x) * 3;
    return p[0] | (p[1] << 8) | (p[2] << 16);
}

static uint32_t screen_pixel(QTestState *qts, int x, int y)
{
    return screen_dump(qts, x, y, NULL, NULL);
}

static void cursor_write(QTestState *qts, unsigned reg, uint32_t value)
{
    qtest_writel(qts, DAC + DAC_TYPE2, reg);
    qtest_writel(qts, DAC + DAC_VALUE2, value);
}

static void check_cursor(QTestState *qts, int x, int y)
{
    /* Two words per row per plane, most significant bit first. */
    cursor_write(qts, 0x000, 0xc0000001);
    cursor_write(qts, 0x081, 0x80000000);
    cursor_write(qts, 0x07f, 1);
    cursor_write(qts, 0x0ff, 1);
    cursor_write(qts, 0x101, 0xff);
    cursor_write(qts, 0x102, 0xff00);
    cursor_write(qts, 0x103, 0xff0000);
    cursor_write(qts, 0x104, (y << 16) | x);
    cursor_write(qts, 0x100, 0);
    g_assert_cmphex(screen_pixel(qts, x, y), ==, 0xff);
    g_assert_cmphex(screen_pixel(qts, x + 1, y), ==, 0xff);
    g_assert_cmphex(screen_pixel(qts, x + 31, y), ==, 0xff);
    g_assert_cmphex(screen_pixel(qts, x + 32, y), ==, 0xff00);
    g_assert_cmphex(screen_pixel(qts, x + 63, y), ==, 0);
    g_assert_cmphex(screen_pixel(qts, x + 63, y + 63), ==, 0xff0000);

    /* Moving off the top left clears the old image and clips both axes. */
    cursor_write(qts, 0x104, 0x80028001);
    g_assert_cmphex(screen_pixel(qts, x, y), ==, 0);
    g_assert_cmphex(screen_pixel(qts, 62, 61), ==, 0xff0000);
    qtest_quit(qts);
}

static void test_cursor(void)
{
    check_cursor(start(), 576, 450);
    check_cursor(qtest_init("-M sun4u -vga ffb -global sun-ffb.width=1920 "
                            "-global sun-ffb.height=1200 "
                            "-global sun-ffb.refresh=75 "
                            "-global sun-ffb.hires-3d=on"), 1856, 1136);
}

/*
 * The DAC's asynchronous blank (user control, bit 1) blanks the picture and
 * leaves the buffer alone. The timing generator's vertical counter is the
 * line the picture is at, for a driver that waits for the vertical blank
 * without the interrupt.
 */
static void test_blank_line(void)
{
    QTestState *qts = start();
    uint32_t uctrl, total, a, b;

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x000000ff);
    rect(qts, 8, 0, 0, 4, 4);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0xff);
    uctrl = dac_read(qts, 0x1001) & 0xff;
    dac_write(qts, 0x1001, uctrl | 2);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0);
    g_assert_cmphex(pix(qts, 1, 1) & 0xffffff, ==, 0xff);
    dac_write(qts, 0x1001, uctrl);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0xff);

    /* 1152x900 at 66 Hz: a frame is a little over 15 ms */
    total = dac_read(qts, 0x6004) + 1;
    a = dac_read(qts, 0x600f);
    qtest_clock_step(qts, 5 * 1000 * 1000);
    b = dac_read(qts, 0x600f);
    g_assert_cmpuint(a, <, total);
    g_assert_cmpuint(b, <, total);
    g_assert_cmpuint((b + total - a) % total, >, total / 4);
    g_assert_cmpuint((b + total - a) % total, <, total / 2);
    qtest_quit(qts);
}

/*
 * Buffer B: written with WB B (the X byte, shared, goes to A's), read back
 * with RB B; the screen shows it where the pixel's window lookup entry has
 * the buffer bit, after the transfer (a double-buffered window's swap).
 */
static void test_buffers(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x000000ff);
    rect(qts, 8, 0, 0, 4, 4);                   /* A red */
    fbc(qts, FBC_FBC, 0x4000707f);              /* B green */
    fbc(qts, FBC_FG, 0x0000ff00);
    rect(qts, 8, 0, 0, 4, 4);
    g_assert_cmphex(pix(qts, 1, 1), ==, 0x000000ff);
    fbc(qts, FBC_FBC, RB_B);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (1 * 2048 + 1) * 4), ==,
                    0x0000ff00);
    fbc(qts, FBC_FBC, 0x00004000);              /* RB A */
    g_assert_cmphex(qtest_readl(qts, SFB32 + (1 * 2048 + 1) * 4), ==,
                    0x000000ff);

    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x0000ff);
    dac_write(qts, 0x3200, 0xc000);             /* WID 0: true colour, B */
    dac_write(qts, 0x3150, 2);
    g_assert_cmphex(dac_read(qts, 0x3240), ==, 0xc000);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x00ff00);
    dac_write(qts, 0x3200, 0x4000);             /* and back to A */
    dac_write(qts, 0x3150, 2);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x0000ff);
    qtest_quit(qts);
}

/* Drawing into the buffer the screen shows updates the screen, also B alone */
static void test_buffers_shown(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0);
    fbc(qts, FBC_FG, 0x000000ff);
    rect(qts, 8, 0, 0, 4, 4);                   /* A red */
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x0000ff);
    fbc(qts, FBC_FBC, 0x4000707f);              /* B green */
    fbc(qts, FBC_FG, 0x0000ff00);
    rect(qts, 8, 0, 0, 4, 4);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x0000ff);
    dac_write(qts, 0x3200, 0xc000);             /* WID 0: true colour, B */
    dac_write(qts, 0x3150, 2);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x00ff00);
    fbc(qts, FBC_FG, 0x00ff0000);
    rect(qts, 8, 0, 0, 4, 4);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0xff0000);
    fbc(qts, FBC_FG, 0x00808080);
    qtest_writel(qts, SFB32 + (1 * 2048 + 1) * 4, 0);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x808080);
    /* and the window IDs, which are in A */
    dac_write(qts, 0x3201, 0x4000);             /* WID 1: true colour, A */
    dac_write(qts, 0x3150, 2);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x808080);
    qtest_writeb(qts, DFB8X + 1 * 2048 + 1, 1);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x0000ff);
    qtest_quit(qts);
}

/*
 * A window that moves, as Solaris's X server does it: the window IDs through
 * sfb8's X lane, then the colours. The screen keeps the old picture until
 * the colours are there, or for 100 ms if none come. A window ID through
 * the dumb view shows at once.
 */
static void test_window_moved(void)
{
    QTestState *qts = start();
    const uint32_t ids = 0x403cb5d5;

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x000000ff);
    rect(qts, 8, 0, 0, 16, 4);                  /* red */
    dac_write(qts, 0x3201, 0x1000);             /* WID 1: table 0, by R */
    dac_write(qts, 0x3150, 2);
    dac_write(qts, 0x20ff, 0xffff00);
    dac_write(qts, 0x2005, 0x808080);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x0000ff);

    fbc(qts, FBC_FBC, ids);
    fbc(qts, FBC_WIDPMASK, 0x3f);
    qtest_writel(qts, SFB8X + 2048, 0x01010101);
    g_assert_cmphex(qtest_readl(qts, DFB8X + 2048), ==, 0x01010101);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x0000ff);
    fbc(qts, FBC_FBC, 0x2000707f);
    fbc(qts, FBC_FG, 5);
    rect(qts, 8, 0, 0, 4, 4);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x808080);
    g_assert_cmphex(screen_pixel(qts, 5, 1), ==, 0x0000ff);

    /* window IDs alone */
    fbc(qts, FBC_FBC, ids);
    qtest_writel(qts, SFB8X + 2048 + 4, 0x01010101);
    g_assert_cmphex(screen_pixel(qts, 5, 1), ==, 0x0000ff);
    qtest_clock_step(qts, 100 * 1000 * 1000);
    g_assert_cmphex(screen_pixel(qts, 5, 1), ==, 0xffff00);

    qtest_writeb(qts, DFB8X + 2048 + 9, 1);
    g_assert_cmphex(screen_pixel(qts, 9, 1), ==, 0xffff00);
    qtest_quit(qts);
}

/*
 * The overlay, as Solaris's X server has it for its overlay visuals: with
 * window mode separate the X planes of buffer A are its pixels, those of
 * buffer B the window IDs, whose top two bits choose the overlay's lookup:
 * none, opaque or with a transparent pixel. The registers are Solaris 10's.
 */
static void test_overlay(void)
{
    QTestState *qts = start();
    const uint32_t ids = 0x403cb5d5, ovl = 0x201c75d5;
    int i;

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x8383);
    fbc(qts, FBC_FG, 0x000000ff);
    rect(qts, 8, 0, 0, 16, 4);                  /* red under it all */

    dac_write(qts, 0x3153, 0x33f);              /* window address mask */
    dac_write(qts, 0x3151, 0xff);               /* transparent: 0xff */
    dac_write(qts, 0x3152, 0xff);
    dac_write(qts, 0x3101, 0x900);              /* 0x40: opaque, table 0 */
    dac_write(qts, 0x3102, 0x510);              /* 0x80: 0xff transparent */
    dac_write(qts, 0x3150, 2);
    dac_write(qts, 0x2005, 0x00ff00);
    dac_write(qts, 0x20ff, 0x808080);
    dac_write(qts, 0x2105, 0xff0000);

    fbc(qts, FBC_PPC, 0x0000000c);              /* X from FG */
    fbc(qts, FBC_FBC, ids);
    fbc(qts, FBC_WIDPMASK, 0xff);
    for (i = 0; i < 3; i++) {
        fbc(qts, FBC_FG, i << 30);              /* 0, 0x40, 0x80 */
        rect(qts, 8, i * 4, 0, 4, 4);
    }

    /* 5 and 0xff in each window; the WID plane mask is not for them */
    fbc(qts, FBC_FBC, ovl);
    fbc(qts, FBC_WIDPMASK, 0xc0);
    fbc(qts, FBC_XPMASK, 0xff);
    for (i = 0; i < 3; i++) {
        fbc(qts, FBC_FG, 0x05000000);
        rect(qts, 8, i * 4, 0, 2, 4);
        fbc(qts, FBC_FG, 0xff000000);
        rect(qts, 8, i * 4 + 2, 0, 2, 4);
    }
    g_assert_cmphex(pix(qts, 0, 1), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 4, 1), ==, 0x400000ff);
    g_assert_cmphex(pix(qts, 10, 1), ==, 0x800000ff);
    g_assert_cmphex(screen_pixel(qts, 0, 1), ==, 0x0000ff);
    g_assert_cmphex(screen_pixel(qts, 2, 1), ==, 0x0000ff);
    g_assert_cmphex(screen_pixel(qts, 4, 1), ==, 0x00ff00);
    g_assert_cmphex(screen_pixel(qts, 6, 1), ==, 0x808080);
    g_assert_cmphex(screen_pixel(qts, 8, 1), ==, 0xff0000);
    g_assert_cmphex(screen_pixel(qts, 10, 1), ==, 0x0000ff);

    /* the read buffer says which X planes are read */
    g_assert_cmphex(qtest_readl(qts, SFB8X + 2048 + 8), ==, 0x0505ffff);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (2048 + 8) * 4), ==, 0x050000ff);
    fbc(qts, FBC_FBC, ids);
    g_assert_cmphex(qtest_readl(qts, SFB8X + 2048 + 8), ==, 0x80808080);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (2048 + 8) * 4) >> 24, ==, 0x80);

    /* and the write buffer, through sfb8 */
    fbc(qts, FBC_FBC, ovl);
    qtest_writeb(qts, SFB8X + 2048 + 10, 5);
    g_assert_cmphex(pix(qts, 10, 1), ==, 0x800000ff);
    g_assert_cmphex(screen_pixel(qts, 10, 1), ==, 0xff0000);

    /* a copy takes the overlay along */
    fbc(qts, FBC_DRAWOP, 0x0b);
    fbc(qts, FBC_BY, 0);
    fbc(qts, FBC_BX, 10);
    fbc(qts, FBC_DY, 2);
    fbc(qts, FBC_DX, 10);
    fbc(qts, FBC_BH, 2);
    fbc(qts, FBC_BW, 1);
    g_assert_cmphex(screen_pixel(qts, 10, 2), ==, 0x0000ff);
    g_assert_cmphex(screen_pixel(qts, 10, 3), ==, 0xff0000);

    /* no overlay in window mode combined */
    dac_write(qts, 0x1001, 0x0c);
    g_assert_cmphex(screen_pixel(qts, 4, 1), ==, 0x0000ff);
    qtest_quit(qts);
}

/*
 * DDLINE: RYF, RXF starts a line, Y, X draws it (from vertex to vertex, the
 * last pixel out), and Y, X again goes on from there; colour interpolated,
 * the Z test as for triangles.
 */
static void test_ddline(void)
{
    QTestState *qts = start();

    setup_3d(qts);
    fbc(qts, FBC_DRAWOP, 0x04);
    /* (10,20) to (20,20): red to green, Z near */
    vertex(qts, FBC_RYF, 20, 10, ONE, 0, 0, ONE / 4);
    g_assert_cmphex(pix(qts, 10, 20), ==, 0);
    vertex(qts, FBC_Y, 20, 20, 0, ONE, 0, ONE / 4);
    g_assert_cmphex(pix(qts, 10, 20), ==, 0x000000ff);
    g_assert_cmphex(pix(qts, 15, 20), ==, 0x00008080);
    g_assert_cmphex(pix(qts, 19, 20), ==, 0x0000e619);
    g_assert_cmphex(pix(qts, 20, 20), ==, 0);
    g_assert_cmphex(pix(qts, 15, 19) | pix(qts, 15, 21), ==, 0);
    /* on to (20,30), steep: one pixel a row */
    vertex(qts, FBC_Y, 30, 20, 0, 0, ONE, ONE / 4);
    /* sampled 1/8 below the vertex: nearly all green */
    g_assert_cmphex(pix(qts, 20, 20), ==, 0x0003fc00);
    g_assert_cmphex(pix(qts, 20, 29), ==, 0x00e91600);
    g_assert_cmphex(pix(qts, 20, 30), ==, 0);
    g_assert_cmphex(pix(qts, 21, 25) | pix(qts, 19, 25), ==, 0);
    /* a farther white line across the first: behind it, so not drawn there */
    vertex(qts, FBC_RYF, 20, 15, ONE, ONE, ONE, ONE / 2);
    vertex(qts, FBC_Y, 20, 5, ONE, ONE, ONE, ONE / 2);
    g_assert_cmphex(pix(qts, 15, 20), ==, 0x00008080);
    g_assert_cmphex(pix(qts, 8, 20), ==, 0x00ffffff);
    qtest_quit(qts);
}

static void test_aaline(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_FBC, 0x4000707f);          /* B */
    fbc(qts, FBC_FG, 0x00004000);
    rect(qts, 8, 10, 20, 11, 3);

    setup_3d(qts);
    fbc(qts, FBC_FBC, 0xe0000a6a);          /* A, B and C */
    set_pix(qts, 15, 20, 0x00400000);
    set_pix(qts, 15, 21, 0x00400000);
    fbc(qts, FBC_DRAWOP, 5);
    fbc(qts, FBC_RED, ONE);
    fbc(qts, FBC_Z, ONE / 4);
    fbc(qts, FBC_RYF, (20 << 16) + 0xa000);
    fbc(qts, FBC_RXF, 10 << 16);
    fbc(qts, FBC_Y, (20 << 16) + 0xa000);
    fbc(qts, FBC_X, 20 << 16);

    /* The line is halfway between two sample rows. */
    g_assert_cmphex(pix(qts, 15, 20), ==, 0x00200080);
    g_assert_cmphex(pix(qts, 15, 21), ==, 0x00200080);
    g_assert_cmphex(pix(qts, 15, 22) | pix(qts, 20, 20), ==, 0);
    fbc(qts, FBC_FBC, RB_B);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (20 * 2048 + 15) * 4), ==,
                    0x00002080);

    /* A farther line crosses both covered rows and fails their Z tests. */
    vertex(qts, FBC_RYF, 17, 15, 0, ONE, 0, ONE / 2);
    vertex(qts, FBC_Y, 25, 15, 0, ONE, 0, ONE / 2);
    g_assert_cmphex(pix(qts, 15, 20), ==, 0x00200080);
    g_assert_cmphex(pix(qts, 15, 21), ==, 0x00200080);
    g_assert_cmphex(pix(qts, 15, 22), ==, 0x0000ff00);
    qtest_quit(qts);
}

static void test_aadot(void)
{
    QTestState *qts = start();

    setup_3d(qts);
    fbc(qts, FBC_PPC, 3);                   /* constant RGB, variable Z */
    fbc(qts, FBC_FG, 0x000000ff);
    fbc(qts, FBC_DRAWOP, 1);
    for (int y = 30; y < 32; y++) {
        set_pix(qts, 20, y, 0x00800000);
        set_pix(qts, 21, y, 0x00800000);
    }
    fbc(qts, FBC_Z, ONE / 4);
    fbc(qts, FBC_Y, (30 << 16) + 0xa000);
    fbc(qts, FBC_X, (20 << 16) + 0x8000);

    /* One quarter of the dot lands at each of the four sample points. */
    for (int y = 30; y < 32; y++) {
        g_assert_cmphex(pix(qts, 20, y), ==, 0x00600040);
        g_assert_cmphex(pix(qts, 21, y), ==, 0x00600040);
    }
    g_assert_cmphex(pix(qts, 22, 30) | pix(qts, 20, 32), ==, 0);
    qtest_quit(qts);
}

/*
 * FASTFILL BLOCK also starts with BW. As with BX, the extents count from
 * the 8 by 4 aligned origin: Sun's OpenGL clears the left edge of a window
 * at (180, 600) up to a page fill at x = 240 with BW = 64, and the right
 * edge of one at (720, 570), 70 by 60 pixels, with BW = 70 and BH = 62.
 */
static void test_fastfill_bw(void)
{
    QTestState *qts = start();

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x00654321);
    fbc(qts, FBC_DRAWOP, 0x09);
    fbc(qts, FBC_BY, 2);
    fbc(qts, FBC_DY, 600);
    fbc(qts, FBC_DX, 180);
    fbc(qts, FBC_BH, 60);
    fbc(qts, FBC_BW, 64);
    g_assert_cmphex(pix(qts, 180, 600), ==, 0x00654321);
    g_assert_cmphex(pix(qts, 239, 659), ==, 0x00654321);
    g_assert_cmphex(pix(qts, 240, 600), ==, 0);
    g_assert_cmphex(pix(qts, 180, 660), ==, 0);

    fbc(qts, FBC_DY, 570);
    fbc(qts, FBC_DX, 720);
    fbc(qts, FBC_BH, 62);
    fbc(qts, FBC_BW, 70);
    g_assert_cmphex(pix(qts, 720, 570), ==, 0x00654321);
    g_assert_cmphex(pix(qts, 789, 629), ==, 0x00654321);
    g_assert_cmphex(pix(qts, 790, 629), ==, 0);
    /* below the window: its frame */
    g_assert_cmphex(pix(qts, 720, 630), ==, 0);
    g_assert_cmphex(pix(qts, 789, 631), ==, 0);
    qtest_quit(qts);
}

/* ---- video modes ---------------------------------------------------------- */

#define DAC_PLL     0x0000
#define DAC_PFC     0x1000
#define DAC_UCTRL   0x1001
#define DAC_TGC     0x6000
#define DAC_VBE     0x6001
#define DAC_VBS     0x6002
#define DAC_VSS     0x6004
#define DAC_HBE     0x6006
#define DAC_HBS     0x6007
#define DAC_HSS     0x6009
#define FBC_FBCFG0  0x270
#define KREG_FBCFG0 (0x10000 + 0x270)

static void assert_screen(QTestState *qts, int w, int h)
{
    int sw, sh;

    screen_dump(qts, -1, -1, &sw, &sh);
    g_assert_cmpint(sw, ==, w);
    g_assert_cmpint(sh, ==, h);
}

/* The refresh the PLL and the timing generator give, in tenths of a Hz */
static unsigned refresh_dhz(QTestState *qts)
{
    static const unsigned post[8] = { 1, 2, 4, 1, 8, 1, 1, 1 };
    uint32_t pll = dac_read(qts, DAC_PLL);
    uint64_t hz = 13500000ull * (pll & 0x7f) / ((pll >> 7) & 0xf) /
                  post[(pll >> 11) & 7];
    unsigned x = (dac_read(qts, DAC_PFC) & 3) == 3 ? 4 : 2;
    uint64_t htotal = (dac_read(qts, DAC_HSS) + 1) * x;
    uint64_t vtotal = dac_read(qts, DAC_VSS) + 1;

    return hz * 10 / (htotal * vtotal);
}

/*
 * The default mode, 1152x900 at 66 Hz, as the PROM leaves it: a standard
 * resolution (FBCFG0 0x20) with pixel format 4/2:1 and double buffering in
 * the DAC; the picture (HBS - HBE) clocks of 2 pixels wide, VBS - VBE high
 */
static void test_mode_default(void)
{
    QTestState *qts = start();

    g_assert_cmphex(qtest_readl(qts, FBC + FBC_FBCFG0), ==, 0x20);
    g_assert_cmphex(qtest_readl(qts, FBC + KREG_FBCFG0), ==, 0x20);
    g_assert_cmphex(dac_read(qts, DAC_PFC), ==, 0x02);
    g_assert_cmphex(dac_read(qts, DAC_UCTRL) & 0xff, ==, 0x2c);
    g_assert_cmphex(dac_read(qts, DAC_TGC) & 3, ==, 3);
    g_assert_cmpint(dac_read(qts, DAC_HBS) - dac_read(qts, DAC_HBE), ==, 576);
    g_assert_cmpint(dac_read(qts, DAC_VBS) - dac_read(qts, DAC_VBE), ==, 900);
    g_assert_cmpuint(refresh_dhz(qts), >=, 655);
    g_assert_cmpuint(refresh_dhz(qts), <=, 664);
    assert_screen(qts, 1152, 900);
    qtest_quit(qts);
}

/*
 * The FCode in the card's PROM sets up the console and the node's width and
 * height for the mode the card starts in: the image carries placeholders
 * (b(lit) 0x5a5a5a01 and 0x5a5a5a02) that the device fills in, and its
 * header's checksum is the sum of the bytes after the header
 */
static void check_prom_size(const char *args, uint32_t width, uint32_t height)
{
    QTestState *qts = qtest_initf("-M sun4u -vga ffb %s", args);
    uint8_t prom[4096];
    uint8_t lit[5] = { 0x10 };
    uint32_t len;
    uint16_t sum = 0;

    qtest_memread(qts, FFB, prom, sizeof(prom));
    /* the FCode header: start byte, format, checksum, length */
    g_assert_cmphex(prom[0], ==, 0xf1);
    len = ldl_be_p(prom + 4);
    g_assert_cmpuint(len, >, 8);
    g_assert_cmpuint(len, <=, sizeof(prom));
    for (uint32_t i = 8; i < len; i++) {
        sum += prom[i];
    }
    g_assert_cmphex(lduw_be_p(prom + 2), ==, sum);
    stl_be_p(lit + 1, width);
    g_assert_nonnull(memmem(prom, len, lit, sizeof(lit)));
    stl_be_p(lit + 1, height);
    g_assert_nonnull(memmem(prom, len, lit, sizeof(lit)));
    g_assert_null(memmem(prom, len, "\x10\x5a\x5a\x5a", 4));
    qtest_quit(qts);
}

static void test_prom_size(void)
{
    check_prom_size("", 1152, 900);
    check_prom_size("-g 1280x1024", 1280, 1024);
    check_prom_size("-global sun-ffb.width=1920 -global sun-ffb.height=1200",
                    1920, 1200);
}

/*
 * The top mode, 1920x1200 at 75 Hz: high resolution (FBCFG0 0x30), pixel
 * format 8/2:1 (clocks of 4 pixels), no double buffering in the DAC
 */
static void test_mode_max(void)
{
    QTestState *qts = qtest_init("-M sun4u -vga ffb -global sun-ffb.width=1920 "
                                 "-global sun-ffb.height=1200 "
                                 "-global sun-ffb.refresh=75");

    g_assert_cmphex(qtest_readl(qts, FBC + FBC_FBCFG0), ==, 0x30);
    g_assert_cmphex(dac_read(qts, DAC_PFC), ==, 0x03);
    g_assert_cmphex(dac_read(qts, DAC_UCTRL) & 0xff, ==, 0x08);
    g_assert_cmpint(dac_read(qts, DAC_HBS) - dac_read(qts, DAC_HBE), ==, 480);
    g_assert_cmpint(dac_read(qts, DAC_VBS) - dac_read(qts, DAC_VBE), ==, 1200);
    g_assert_cmpuint(refresh_dhz(qts), >=, 745);
    g_assert_cmpuint(refresh_dhz(qts), <=, 764);
    assert_screen(qts, 1920, 1200);
    qtest_quit(qts);
}

/* A size without a refresh takes its highest rate: 1280x1024 at 85 Hz */
static void test_mode_size_only(void)
{
    QTestState *qts = qtest_init("-M sun4u -vga ffb -global sun-ffb.width=1280 "
                                 "-global sun-ffb.height=1024");

    g_assert_cmphex(qtest_readl(qts, FBC + FBC_FBCFG0), ==, 0x20);
    g_assert_cmpuint(refresh_dhz(qts), >=, 845);
    g_assert_cmpuint(refresh_dhz(qts), <=, 854);
    assert_screen(qts, 1280, 1024);
    qtest_quit(qts);
}

/* A mode the card doesn't have is refused */
static void test_mode_refused(void)
{
    g_autofree char *out = NULL, *err = NULL;
    const char *argv[] = { qtest_qemu_binary(NULL), "-M", "sun4u", "-vga", "ffb",
                           "-global", "sun-ffb.width=1920",
                           "-global", "sun-ffb.height=1200",
                           "-global", "sun-ffb.refresh=85",
                           "-display", "none", "-S", NULL };
    int status = 0;

    g_assert(g_spawn_sync(NULL, (char **)argv, NULL, 0, NULL,
                          NULL, &out, &err, &status, NULL));
    g_assert_cmpint(status, !=, 0);
    g_assert(strstr(err, "no video mode 1920x1200 at 85 Hz"));
    g_assert(strstr(err, "1920x1200x75"));
}

/*
 * The screen follows the timing generator: NetBSD's way of setting a mode
 * (the generator off, the timings, FBCFG0, the generator on), first
 * 1280x1024 at standard resolution, then 1600x1200 at high resolution
 */
static void set_timing(QTestState *qts, int pfc, int w, int hblank, int h,
                       int vblank, uint32_t fbcfg0)
{
    int x = pfc == 3 ? 4 : 2;

    dac_write(qts, DAC_TGC, 0);
    dac_write(qts, DAC_PFC, pfc);
    qtest_writel(qts, DAC + DAC_TYPE, DAC_VBE);
    qtest_writel(qts, DAC + DAC_VALUE, vblank);           /* VBE */
    qtest_writel(qts, DAC + DAC_VALUE, vblank + h);       /* VBS */
    qtest_writel(qts, DAC + DAC_VALUE, 2);                /* VSE */
    qtest_writel(qts, DAC + DAC_VALUE, vblank + h + 3);   /* VSS */
    qtest_writel(qts, DAC + DAC_VALUE, 0);                /* HRE */
    qtest_writel(qts, DAC + DAC_VALUE, hblank / x - 1);   /* HBE */
    qtest_writel(qts, DAC + DAC_VALUE, (hblank + w) / x - 1);   /* HBS */
    qtest_writel(qts, DAC + DAC_VALUE, 0);                /* HSE */
    qtest_writel(qts, DAC + DAC_VALUE, (hblank + w + 64) / x - 1);  /* HSS */
    fbc(qts, FBC_FBCFG0, fbcfg0);
    dac_write(qts, DAC_TGC, 0x23);
}

static void test_mode_follow(void)
{
    QTestState *qts = start();

    set_timing(qts, 2, 1280, 352, 1024, 40, 0x20);
    assert_screen(qts, 1280, 1024);
    set_timing(qts, 3, 1600, 496, 1200, 48, 0x30);
    assert_screen(qts, 1600, 1200);
    g_assert_cmphex(qtest_readl(qts, FBC + KREG_FBCFG0), ==, 0x30);
    /* while the generator is off the size stays */
    dac_write(qts, DAC_TGC, 0);
    dac_write(qts, 0x6007, 10);
    assert_screen(qts, 1600, 1200);
    qtest_quit(qts);
}

/*
 * High resolution: A and B are one buffer and there is no buffer C, so a
 * write to B lands in A, the Z test (which fails at standard resolution
 * here) is not made, buffer C reads 0 and the window lookup's buffer B bit
 * shows A
 */
static void test_res_high(void)
{
    QTestState *qts = qtest_init("-M sun4u -vga ffb -global sun-ffb.width=1600 "
                                 "-global sun-ffb.height=1200 "
                                 "-global sun-ffb.hires-3d=off");

    setup_2d(qts);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FBC, 0x4000707f);              /* B */
    fbc(qts, FBC_FG, 0x0000ff00);
    rect(qts, 8, 0, 0, 4, 4);
    g_assert_cmphex(pix(qts, 1, 1), ==, 0x0000ff00);
    fbc(qts, FBC_FBC, RB_B);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (1 * 2048 + 1) * 4), ==,
                    0x0000ff00);

    /* A and C, pass when the new Z is less: C holds 0, the new Z is not */
    fbc(qts, FBC_PPC, PPC_2D);
    fbc(qts, FBC_FBC, FBC_AC_Z);
    fbc(qts, FBC_ZPMASK, 0x0fffffff);
    fbc(qts, FBC_MAGNC, 0x0fffffff);
    fbc(qts, FBC_CMP, CMP_Z_LT);
    fbc(qts, FBC_CONSTZ, 0x1000);
    fbc(qts, FBC_FG, 0x00ff0000);
    rect(qts, 8, 10, 0, 4, 4);
    g_assert_cmphex(pix(qts, 11, 1), ==, 0x00ff0000);
    fbc(qts, FBC_FBC, RB_C);
    g_assert_cmphex(qtest_readl(qts, SFB32 + (1 * 2048 + 11) * 4), ==, 0);

    dac_write(qts, 0x3200, 0xc000);             /* WID 0: true colour, B */
    dac_write(qts, 0x3150, 2);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0x00ff00);

    /*
     * window IDs as Solaris's X server writes them here: XE 11 with the
     * WID plane mask 0, through the X plane mask alone
     */
    fbc(qts, FBC_PPC, 0x0000000c);              /* X from FG */
    fbc(qts, FBC_ROP, 0x8300);                  /* X only */
    fbc(qts, FBC_XPMASK, 0xff);
    fbc(qts, FBC_WIDPMASK, 0);
    fbc(qts, FBC_FG, 0xe1000000);
    fbc(qts, FBC_FBC, 0x600000d5);              /* A and B, XE 11 */
    rect(qts, 8, 20, 0, 4, 4);
    g_assert_cmphex(pix(qts, 21, 1) >> 24, ==, 0xe1);
    qtest_quit(qts);

    /* the same at standard resolution: the Z test holds the write back */
    qts = start();
    setup_2d(qts);
    fbc(qts, FBC_FBC, FBC_AC_Z);
    fbc(qts, FBC_ZPMASK, 0x0fffffff);
    fbc(qts, FBC_MAGNC, 0x0fffffff);
    fbc(qts, FBC_CMP, CMP_Z_LT);
    fbc(qts, FBC_CONSTZ, 0x1000);
    fbc(qts, FBC_ROP, 0x83);
    fbc(qts, FBC_FG, 0x00ff0000);
    rect(qts, 8, 10, 0, 4, 4);
    g_assert_cmphex(pix(qts, 11, 1), ==, 0);

    /* and the WID plane mask 0 holds the window IDs back */
    fbc(qts, FBC_CMP, 0);
    fbc(qts, FBC_PPC, 0x0000000c);
    fbc(qts, FBC_ROP, 0x8300);
    fbc(qts, FBC_XPMASK, 0xff);
    fbc(qts, FBC_WIDPMASK, 0);
    fbc(qts, FBC_FG, 0xe1000000);
    fbc(qts, FBC_FBC, 0x600000d5);
    rect(qts, 8, 20, 0, 4, 4);
    g_assert_cmphex(pix(qts, 21, 1) >> 24, ==, 0);
    qtest_quit(qts);
}

/*
 * Exercise all three buffers at a pixel beyond the standard resolution.
 * The rear fragment must lose the depth test and neither draw nor change C.
 */
static void test_hires_3d(void)
{
    QTestState *qts = qtest_init("-M sun4u -vga ffb -global sun-ffb.width=1920 "
                                 "-global sun-ffb.height=1200 "
                                 "-global sun-ffb.hires-3d=on");
    const int x = 1917, y = 1197;
    const uint64_t pixel = SFB32 + (y * 2048 + x) * 4;

    g_assert_cmphex(qtest_readb(qts, EXP), ==, 0x33);
    g_assert_cmphex(qtest_readl(qts, FBC + FBC_FBCFG0), ==, 0x20);
    g_assert_cmphex(qtest_readl(qts, FBC + KREG_FBCFG0), ==, 0x20);
    qtest_writel(qts, FBC + KREG_FBCFG0, 0x130);
    g_assert_cmphex(qtest_readl(qts, FBC + FBC_FBCFG0), ==, 0x120);
    qtest_writel(qts, FBC + FBC_FBCFG0, 0x30);
    g_assert_cmphex(qtest_readl(qts, FBC + KREG_FBCFG0), ==, 0x20);
    g_assert_cmphex(dac_read(qts, DAC_PFC), ==, 0x03);
    g_assert_cmphex(dac_read(qts, DAC_UCTRL) & 0xff, ==, 0x0c);

    setup_2d(qts);
    set_pix(qts, x, y, 0x000000ff);          /* A red */
    fbc(qts, FBC_FBC, 0xc0000a6a);          /* B and C, RGB and Z */
    fbc(qts, FBC_ZPMASK, 0x0fffffff);
    fbc(qts, FBC_MAGNC, 0x0fffffff);
    fbc(qts, FBC_CONSTZ, 0x1000);
    fbc(qts, FBC_FG, 0x0000ff00);           /* B green */
    rect(qts, 8, x, y, 1, 1);

    fbc(qts, FBC_CMP, CMP_Z_LT);
    fbc(qts, FBC_CONSTZ, 0x2000);
    fbc(qts, FBC_FG, 0x00ff0000);           /* farther blue */
    rect(qts, 8, x, y, 1, 1);

    fbc(qts, FBC_FBC, RB_B);
    g_assert_cmphex(qtest_readl(qts, pixel), ==, 0x0000ff00);
    fbc(qts, FBC_FBC, RB_C);
    g_assert_cmphex(qtest_readl(qts, pixel), ==, 0x1000);
    g_assert_cmphex(pix(qts, x, y), ==, 0x000000ff);
    g_assert_cmphex(screen_pixel(qts, x, y), ==, 0x0000ff);
    dac_write(qts, 0x3200, 0xc000);          /* WID 0: show B */
    dac_write(qts, 0x3150, 2);
    g_assert_cmphex(screen_pixel(qts, x, y), ==, 0x00ff00);
    dac_write(qts, 0x3200, 0x4000);          /* WID 0: show A */
    dac_write(qts, 0x3150, 2);
    g_assert_cmphex(screen_pixel(qts, x, y), ==, 0x0000ff);
    qtest_quit(qts);
}

/*
 * The window address mask: the X byte's bits that pick the window lookup
 * entry. Reset as the PROM leaves it (0x3f); Solaris's X server sets 0x1f
 * at high resolution, where the X byte's top bits are the overlay's.
 */
static void test_wamask(void)
{
    QTestState *qts = start();

    g_assert_cmphex(dac_read(qts, 0x3153), ==, 0x3f);
    dac_write(qts, 0x2002, 0x00ffffff);         /* palette 0, colour 2 */
    dac_write(qts, 0x321e, 0x1100);             /* WID 30: R through it */
    dac_write(qts, 0x3150, 2);
    set_pix(qts, 1, 1, 0xfe000002);             /* overlay bits, WID 30 */
    g_assert_cmphex(screen_pixel(qts, 1, 1), !=, 0xffffff);
    dac_write(qts, 0x3153, 0x1f);
    g_assert_cmphex(screen_pixel(qts, 1, 1), ==, 0xffffff);
    qtest_quit(qts);
}

/* ---- the vertical retrace interrupt ---------------------------------- */

#define SABRE_CONFIG    0x1fe00000000ULL    /* sabre registers (big-endian) */
#define IMR_ENABLED     0x80000000
#define INO_GFX         0x33                /* the UPA64S graphics ino */
#define IMR_GFX         (SABRE_CONFIG + 0x1000 + (INO_GFX - 0x20) * 8 + 4)
#define KREG_VINT       (FBC + 0x10000 + 0x900)
#define VINT_SEEN       0x4
#define VINT_ENABLE     0x8

static const char *find_sabre(QTestState *qts)
{
    static char path[64];
    int i;

    for (i = 0; i < 64; i++) {
        QDict *rsp;
        bool found;

        snprintf(path, sizeof(path), "/machine/unattached/device[%d]", i);
        rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': "
                        "{ 'path': %s, 'property': 'type' } }", path);
        found = qdict_haskey(rsp, "return") &&
                !strcmp(qdict_get_str(rsp, "return"), "sabre");
        qobject_unref(rsp);
        if (found) {
            return path;
        }
    }
    g_assert_not_reached();
}

/* A frame's time in ns, from the PLL and the timing generator */
static int64_t frame_ns(QTestState *qts)
{
    static const unsigned post[8] = { 1, 2, 4, 1, 8, 1, 1, 1 };
    uint32_t pll = dac_read(qts, DAC_PLL);
    uint64_t hz = 13500000ull * (pll & 0x7f) / ((pll >> 7) & 0xf) /
                  post[(pll >> 11) & 7];
    unsigned x = (dac_read(qts, DAC_PFC) & 3) == 3 ? 4 : 2;
    uint64_t htotal = (dac_read(qts, DAC_HSS) + 1) * x;
    uint64_t vtotal = dac_read(qts, DAC_VSS) + 1;

    return htotal * vtotal * 1000000000ull / hz;
}

/* The CPU took the vector on its way */
static void taken(QTestState *qts, const char *sabre)
{
    qtest_set_irq_in(qts, sabre, "ivec-taken", 0, 1);
    qtest_set_irq_in(qts, sabre, "ivec-taken", 0, 0);
}

/*
 * Kernel register 0x900 as Solaris's driver uses it: enabled (bit 3) with
 * the status cleared (bit 2 written 1), a retrace sets the status and the
 * Sabre's graphics ino (0x33, its mapping register at 0x1098) sends its
 * vector once. Taken, the ino is idle again without a clear: an edge, and
 * no other while the status stays set. Cleared, the next retrace sends
 * the next one; disabled, none.
 */
static void test_vblank(void)
{
    QTestState *qts = start();
    const char *sabre = find_sabre(qts);
    int64_t frame = frame_ns(qts);

    qtest_irq_intercept_out_named(qts, sabre, "ivec-irq");
    qtest_writel(qts, IMR_GFX, IMR_ENABLED | 0x7f3);    /* as Solaris 9 */
    g_assert_cmphex(qtest_readl(qts, IMR_GFX) & IMR_ENABLED, ==, IMR_ENABLED);

    /* nothing until it is enabled */
    qtest_clock_step(qts, 3 * frame);
    g_assert_cmphex(qtest_readl(qts, KREG_VINT) & VINT_SEEN, ==, 0);
    g_assert_false(qtest_get_irq(qts, INO_GFX));

    qtest_writel(qts, KREG_VINT, VINT_ENABLE | VINT_SEEN | 1);
    g_assert_cmphex(qtest_readl(qts, KREG_VINT) & VINT_SEEN, ==, 0);
    qtest_clock_step(qts, frame + 1000);
    g_assert_cmphex(qtest_readl(qts, KREG_VINT) & VINT_SEEN, ==, VINT_SEEN);
    g_assert_true(qtest_get_irq(qts, INO_GFX));

    taken(qts, sabre);
    g_assert_false(qtest_get_irq(qts, INO_GFX));
    qtest_clock_step(qts, 3 * frame);
    g_assert_false(qtest_get_irq(qts, INO_GFX));

    qtest_writel(qts, KREG_VINT, VINT_ENABLE | VINT_SEEN | 1);
    g_assert_cmphex(qtest_readl(qts, KREG_VINT) & VINT_SEEN, ==, 0);
    qtest_clock_step(qts, frame + 1000);
    g_assert_true(qtest_get_irq(qts, INO_GFX));
    taken(qts, sabre);

    /* Disable while a frame is pending. */
    qtest_writel(qts, KREG_VINT, VINT_ENABLE | VINT_SEEN | 1);
    qtest_writel(qts, KREG_VINT, 1);
    qtest_clock_step(qts, 3 * frame);
    g_assert_cmphex(qtest_readl(qts, KREG_VINT) & VINT_SEEN, ==, 0);
    g_assert_false(qtest_get_irq(qts, INO_GFX));
    qtest_quit(qts);
}

/*
 * The retraces come at the mode's refresh: at 1920x1200 at 75 Hz a frame
 * is 13.3 ms (66 Hz's 15.2 ms at the default mode). The status is set at
 * the frame's end, not before.
 */
static void test_vblank_rate(void)
{
    QTestState *qts = qtest_init("-M sun4u -vga ffb -global sun-ffb.width=1920 "
                                 "-global sun-ffb.height=1200 "
                                 "-global sun-ffb.refresh=75");
    int64_t frame = frame_ns(qts);
    int64_t now, next;

    g_assert_cmpint(frame, >, 1000000000 / 76);
    g_assert_cmpint(frame, <, 1000000000 / 75);
    now = qtest_clock_step(qts, 1);
    qtest_writel(qts, KREG_VINT, VINT_ENABLE | VINT_SEEN);
    next = now - now % frame + frame;
    qtest_clock_step(qts, next - now - 1000);
    g_assert_cmphex(qtest_readl(qts, KREG_VINT) & VINT_SEEN, ==, 0);
    qtest_clock_step(qts, 2000);
    g_assert_cmphex(qtest_readl(qts, KREG_VINT) & VINT_SEEN, ==, VINT_SEEN);

    /* and the next a frame later */
    qtest_writel(qts, KREG_VINT, VINT_ENABLE | VINT_SEEN);
    qtest_clock_step(qts, frame - 2000);
    g_assert_cmphex(qtest_readl(qts, KREG_VINT) & VINT_SEEN, ==, 0);
    qtest_clock_step(qts, 2000);
    g_assert_cmphex(qtest_readl(qts, KREG_VINT) & VINT_SEEN, ==, VINT_SEEN);
    qtest_quit(qts);
}

static void migrate_to_file(QTestState *qts, const char *uri)
{
    QDict *rsp;
    const char *status;
    int i;

    qtest_qmp_assert_success(qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    for (i = 0; i < 3000; i++) {
        rsp = qtest_qmp_assert_success_ref(qts,
                                           "{'execute': 'query-migrate'}");
        status = qdict_haskey(rsp, "status") ? qdict_get_str(rsp, "status")
                                             : "";
        if (!strcmp(status, "completed")) {
            qobject_unref(rsp);
            return;
        }
        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

/* The destination resumes before our QMP client connects: poll */
static void wait_running(QTestState *qts)
{
    QDict *rsp;
    bool running;
    int i;

    for (i = 0; i < 1000; i++) {
        rsp = qtest_qmp_assert_success_ref(qts,
                                           "{'execute': 'query-status'}");
        running = !strcmp(qdict_get_str(rsp, "status"), "running");
        qobject_unref(rsp);
        if (running) {
            return;
        }
        g_usleep(10 * 1000);
    }
    g_error("destination not running 10 s after -incoming");
}

/*
 * Across a migration the retrace interrupt stays enabled and its timer
 * runs on: on the other side the next retrace comes within a frame.
 */
static void test_vblank_migrate(void)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    QTestState *src = qtest_init("-M sun4u -vga ffb"), *dst;
    int64_t frame = frame_ns(src);
    int64_t now, remaining;
    int fd;

    qtest_writel(src, KREG_VINT, VINT_ENABLE);
    qtest_clock_step(src, frame + 1000);
    g_assert_cmphex(qtest_readl(src, KREG_VINT) & VINT_SEEN, ==, VINT_SEEN);
    qtest_writel(src, KREG_VINT, VINT_ENABLE | VINT_SEEN);
    now = qtest_clock_step(src, frame / 2);
    remaining = frame - now % frame;

    fd = g_file_open_tmp("sun4u-ffb-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    migrate_to_file(src, uri);
    qtest_quit(src);
    dst = qtest_initf("-M sun4u -vga ffb -incoming %s", uri);
    wait_running(dst);
    unlink(path);

    g_assert_cmphex(qtest_readl(dst, KREG_VINT) & (VINT_ENABLE | VINT_SEEN),
                    ==, VINT_ENABLE);
    /* The qtest accelerator's clock is separate from migrated VM time. */
    qtest_clock_set(dst, now);
    qtest_clock_step(dst, remaining - 1000);
    g_assert_cmphex(qtest_readl(dst, KREG_VINT) & VINT_SEEN, ==, 0);
    qtest_clock_step(dst, 2000);
    g_assert_cmphex(qtest_readl(dst, KREG_VINT) & VINT_SEEN, ==, VINT_SEEN);
    qtest_quit(dst);
}

/* What draws while the migration runs, each with its own eight lines */
#define MIG_LINES       8
#define MIG_WIDTH       64
#define MIG_COPY_FROM   1000
#define FBC_ALL         0xe0000a6a      /* A, B and C: RGB, Z and Y on */

static const char *const mig_paths[] = {
    "rectangle", "fastfill", "dot", "line", "polygon", "triangle", "ddline",
    "aaline", "aadot", "font", "sfb32", "sfb64", "sfb32-blend",
    /* these reach only one buffer */
    "stencil-fail", "vscroll", "dfb8", "dfb24", "dfb32", "sfb8",
};

#define MIG_PP_PATHS    13

static void mig_draw(QTestState *qts, int path, uint32_t bufs, int y)
{
    fbc(qts, FBC_PPC, PPC_2D | 0xf0);           /* constant Y and Z too */
    fbc(qts, FBC_FBC, bufs | (FBC_ALL & 0x1fffffff));
    fbc(qts, FBC_FG, 0x00a0b0c0 + path);
    fbc(qts, FBC_CONSTZ, 0x0abcde0 + path);
    fbc(qts, FBC_CONSTY, 5);
    switch (path) {
    case 0:
        rect(qts, 8, 3, y, 9, 3);
        break;
    case 1:
        fbc(qts, FBC_DRAWOP, 9);
        fbc(qts, FBC_BY, 1);
        fbc(qts, FBC_DY, y);
        fbc(qts, FBC_DX, 0);
        fbc(qts, FBC_BH, 4);
        fbc(qts, FBC_BX, 32);
        break;
    case 2:
        fbc(qts, FBC_DRAWOP, 0);
        fbc(qts, FBC_BH, y);
        fbc(qts, FBC_BW, 5);
        break;
    case 3:
        rect(qts, 2, 3, y, 12, y + 4);
        break;
    case 4:
        fbc(qts, FBC_DRAWOP, 7);
        fbc(qts, FBC_BY, y);
        fbc(qts, FBC_BX, 2);
        fbc(qts, FBC_BH, y);
        fbc(qts, FBC_BW, 12);
        fbc(qts, FBC_EBY, y + 5);
        fbc(qts, FBC_EBX, 2);
        break;
    case 5:
        triangle(qts, 2, y, 12, y, 2, y + 5, 1, ONE / 4);
        break;
    case 6:
    case 7:
        fbc(qts, FBC_DRAWOP, path == 6 ? 4 : 5);
        vertex(qts, FBC_RYF, y + 1, 2, ONE, 0, 0, ONE / 4);
        vertex(qts, FBC_Y, y + 4, 12, ONE, 0, 0, ONE / 4);
        break;
    case 8:
        fbc(qts, FBC_DRAWOP, 1);
        fbc(qts, FBC_Y, (y << 16) + 0xa000);
        fbc(qts, FBC_X, (5 << 16) + 0x8000);
        break;
    case 9:
        fbc(qts, FBC_BG, 0x00010203);
        fbc(qts, FBC_FONTW, 16);
        fbc(qts, FBC_FONTINC, 0x10000);
        fbc(qts, FBC_FONTXY, (y << 16) | 3);
        fbc(qts, FBC_FONT, 0xa5a50000);
        fbc(qts, FBC_FONT, 0x5a5a0000);
        break;
    case 12:
        fbc(qts, FBC_PPC, PPC_BLEND);
        /* fall through */
    case 10:
        qtest_writel(qts, smart_pixel(4, y), 0x80112233);
        break;
    case 11:
        qtest_writeq(qts, SFB64 + ((uint64_t)y * 2048 + 4) * 8, 0x00112233);
        break;
    case 13:
        fbc(qts, FBC_FBC, 0x80000b55);          /* C: Z and stencil on */
        fbc(qts, FBC_RAWSTENCILCTL, 0x345c0000);   /* never; fail: replace */
        rect(qts, 8, 3, y, 9, 3);
        break;
    case 14:
        fbc(qts, FBC_FBC, FBC_RGB);
        fbc(qts, FBC_DRAWOP, 0x0b);
        fbc(qts, FBC_BY, MIG_COPY_FROM);
        fbc(qts, FBC_BX, 0);
        fbc(qts, FBC_DY, y);
        fbc(qts, FBC_DX, 0);
        fbc(qts, FBC_BH, 2);
        fbc(qts, FBC_BW, 8);
        break;
    case 15:
        qtest_writeb(qts, DFB8R + y * 2048 + 4, 0x77);
        break;
    case 16:
        qtest_writel(qts, DFB24 + (y * 2048 + 4) * 4, 0x00332211);
        break;
    case 17:
        set_pix(qts, 4, y, 0x00332211);
        break;
    case 18:
        qtest_writeb(qts, SFB8X + y * 2048 + 4, 0x77);
        break;
    }
}

/* The left MIG_WIDTH pixels of the first n lines of buffers A, B and C */
static uint32_t *mig_read(QTestState *qts, int n)
{
    uint32_t *all = g_new(uint32_t, 3 * n * MIG_WIDTH);

    for (int buf = 0; buf < 3; buf++) {
        fbc(qts, FBC_FBC, (buf + 1) << 14);
        for (int y = 0; y < n; y++) {
            uint32_t *line = all + (buf * n + y) * MIG_WIDTH;

            qtest_memread(qts, smart_pixel(0, y), line, MIG_WIDTH * 4);
            for (int x = 0; x < MIG_WIDTH; x++) {
                /* B's X bytes are A's */
                line[x] = ldl_be_p(&line[x]) &
                          (buf == 1 ? 0x00ffffff : 0xffffffff);
            }
        }
    }
    return all;
}

static bool mig_same(const uint32_t *a, const uint32_t *b, int n, int buf,
                     int slot)
{
    size_t off = (buf * n + slot * MIG_LINES) * MIG_WIDTH;

    return !memcmp(a + off, b + off, MIG_LINES * MIG_WIDTH * 4);
}

static void wait_migration(QTestState *qts, const char *wanted)
{
    for (int i = 0; i < 6000; i++) {
        QDict *rsp = qtest_qmp_assert_success_ref(qts,
                                             "{'execute': 'query-migrate'}");
        const char *status = qdict_get_try_str(rsp, "status");
        bool done = status && !strcmp(status, wanted);

        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_usleep(10 * 1000);
    }
    g_error("migration not %s after 60 s", wanted);
}

/*
 * Every way to draw, into each buffer and into all three, after the
 * migration has sent all memory once: what was drawn must be sent again.
 * pause-before-switchover holds the migration at that point.
 */
static void test_migrate_buffers(void)
{
    static const uint32_t bufs[] = { 0x20000000, 0x40000000, 0x80000000,
                                     0xe0000000 };
    const int slots = MIG_PP_PATHS * ARRAY_SIZE(bufs) +
                      ARRAY_SIZE(mig_paths) - MIG_PP_PATHS;
    const int n = slots * MIG_LINES;
    g_autofree char *path = NULL, *uri = NULL;
    g_autofree uint32_t *before = NULL, *sent = NULL, *got = NULL;
    g_autoptr(GString) lost = g_string_new(NULL);
    QTestState *src = start(), *dst;
    int fd, slot;

    /* something else everywhere first */
    setup_2d(src);
    fbc(src, FBC_PPC, PPC_2D | 0xf0);
    fbc(src, FBC_CMP, 0x80808080);
    fbc(src, FBC_ZPMASK, 0x0fffffff);
    fbc(src, FBC_YPMASK, 0xf);
    fbc(src, FBC_ROP, 0x00838383);
    fbc(src, FBC_FBC, FBC_ALL);
    fbc(src, FBC_FG, 0x00203040);
    fbc(src, FBC_CONSTZ, 0x01020304);
    rect(src, 8, 0, 0, MIG_WIDTH, n);
    fbc(src, FBC_FG, 0x00506070);
    rect(src, 8, 0, MIG_COPY_FROM, MIG_WIDTH, 2);
    before = mig_read(src, n);

    fd = g_file_open_tmp("sun4u-ffb-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    qtest_qmp_assert_success(src, "{'execute': 'migrate-set-capabilities',"
                             " 'arguments': {'capabilities': [{"
                             " 'capability': 'pause-before-switchover',"
                             " 'state': true}]}}");
    qtest_qmp_assert_success(src, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    wait_migration(src, "pre-switchover");

    for (slot = 0; slot < slots; slot++) {
        bool pp = slot < MIG_PP_PATHS * ARRAY_SIZE(bufs);

        mig_draw(src, pp ? slot / ARRAY_SIZE(bufs) :
                           slot - MIG_PP_PATHS * (ARRAY_SIZE(bufs) - 1),
                 pp ? bufs[slot % ARRAY_SIZE(bufs)] : 0x20000000,
                 slot * MIG_LINES);
    }
    sent = mig_read(src, n);
    qtest_qmp_assert_success(src, "{'execute': 'migrate-continue',"
                             " 'arguments': {'state': 'pre-switchover'}}");
    wait_migration(src, "completed");
    qtest_quit(src);

    dst = qtest_initf("-M sun4u -vga ffb -incoming %s", uri);
    wait_running(dst);
    unlink(path);
    got = mig_read(dst, n);
    qtest_quit(dst);

    for (slot = 0; slot < slots; slot++) {
        bool pp = slot < MIG_PP_PATHS * ARRAY_SIZE(bufs);
        int p = pp ? slot / ARRAY_SIZE(bufs) :
                     slot - MIG_PP_PATHS * (ARRAY_SIZE(bufs) - 1);
        uint32_t wb = pp ? bufs[slot % ARRAY_SIZE(bufs)] :
                      p == MIG_PP_PATHS ? 0x80000000 : 0x20000000;

        for (int buf = 0; buf < 3; buf++) {
            /* it drew where it should, and only there */
            if (mig_same(before, sent, n, buf, slot) ==
                !!(wb & (0x20000000u << buf))) {
                g_error("%s to buffers 0x%x: buffer %c is wrong here",
                        mig_paths[p], wb, 'A' + buf);
            }
            if (!mig_same(sent, got, n, buf, slot)) {
                g_string_append_printf(lost, " %s:%c%s", mig_paths[p],
                                       'A' + buf,
                                       wb == 0xe0000000 ? "(ABC)" : "");
            }
        }
    }
    g_assert_cmpstr(lost->str, ==, "");
}

/*
 * A second card in a machine (property card=1) has RAM blocks of its own
 * names, so two cards can be saved with the machine. No machine here has
 * two: this is the one card, told it is the second.
 */
static void test_card(void)
{
    QTestState *qts = qtest_init("-M sun4u -vga ffb");
    char *info = qtest_hmp(qts, "info ramblock");

    g_assert_nonnull(strstr(info, "ffb.vram"));
    g_assert_nonnull(strstr(info, "ffb.vram-b"));
    g_assert_nonnull(strstr(info, "ffb.vram-c"));
    g_assert_null(strstr(info, "ffb1.vram"));
    g_free(info);
    qtest_quit(qts);

    qts = qtest_init("-M sun4u -vga ffb -global sun-ffb.card=1");
    info = qtest_hmp(qts, "info ramblock");
    g_assert_nonnull(strstr(info, "ffb1.vram"));
    g_assert_nonnull(strstr(info, "ffb1.vram-b"));
    g_assert_nonnull(strstr(info, "ffb1.vram-c"));
    g_assert_null(strstr(info, "ffb.vram"));
    g_free(info);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/sun4u/ffb/dac", test_dac);
    qtest_add_func("/sun4u/ffb/card", test_card);
    qtest_add_func("/sun4u/ffb/cursor", test_cursor);
    qtest_add_func("/sun4u/ffb/status", test_status);
    qtest_add_func("/sun4u/ffb/fill", test_fill);
    qtest_add_func("/sun4u/ffb/vscroll", test_vscroll);
    qtest_add_func("/sun4u/ffb/font", test_font);
    qtest_add_func("/sun4u/ffb/font-linux", test_font_linux);
    qtest_add_func("/sun4u/ffb/dfb24-bytes", test_dfb24_bytes);
    qtest_add_func("/sun4u/ffb/views", test_views);
    qtest_add_func("/sun4u/ffb/blend", test_blend);
    qtest_add_func("/sun4u/ffb/sfb64", test_sfb64);
    qtest_add_func("/sun4u/ffb/fastfill", test_fastfill);
    qtest_add_func("/sun4u/ffb/fastfill-edges", test_fastfill_edges);
    qtest_add_func("/sun4u/ffb/pattern", test_pattern);
    qtest_add_func("/sun4u/ffb/lines", test_lines);
    qtest_add_func("/sun4u/ffb/auxclip", test_auxclip);
    qtest_add_func("/sun4u/ffb/triangle-auxclip", test_triangle_auxclip);
    qtest_add_func("/sun4u/ffb/polygon", test_polygon);
    qtest_add_func("/sun4u/ffb/fields", test_fields);
    qtest_add_func("/sun4u/ffb/sfb8-wid", test_sfb8_wid);
    qtest_add_func("/sun4u/ffb/blank-line", test_blank_line);
    qtest_add_func("/sun4u/ffb/rgb-mask", test_rgb_mask);
    qtest_add_func("/sun4u/ffb/triangle-z", test_triangle_z);
    qtest_add_func("/sun4u/ffb/triangle-blend", test_triangle_blend);
    qtest_add_func("/sun4u/ffb/triangle-depth-cue", test_triangle_depth_cue);
    qtest_add_func("/sun4u/ffb/triangle-clip-z", test_triangle_clip_z);
    qtest_add_func("/sun4u/ffb/stencil-compare", test_stencil_compare);
    qtest_add_func("/sun4u/ffb/stencil-ops", test_stencil_ops);
    qtest_add_func("/sun4u/ffb/stencil-aperture", test_stencil_aperture);
    qtest_add_func("/sun4u/ffb/gouraud", test_gouraud);
    qtest_add_func("/sun4u/ffb/strip-fan", test_strip_fan);
    qtest_add_func("/sun4u/ffb/buffers", test_buffers);
    qtest_add_func("/sun4u/ffb/buffers-shown", test_buffers_shown);
    qtest_add_func("/sun4u/ffb/window-moved", test_window_moved);
    qtest_add_func("/sun4u/ffb/overlay", test_overlay);
    qtest_add_func("/sun4u/ffb/fastfill-bw", test_fastfill_bw);
    qtest_add_func("/sun4u/ffb/ddline", test_ddline);
    qtest_add_func("/sun4u/ffb/aaline", test_aaline);
    qtest_add_func("/sun4u/ffb/aadot", test_aadot);
    qtest_add_func("/sun4u/ffb/mode-default", test_mode_default);
    qtest_add_func("/sun4u/ffb/prom-size", test_prom_size);
    qtest_add_func("/sun4u/ffb/mode-max", test_mode_max);
    qtest_add_func("/sun4u/ffb/mode-size-only", test_mode_size_only);
    qtest_add_func("/sun4u/ffb/mode-refused", test_mode_refused);
    qtest_add_func("/sun4u/ffb/mode-follow", test_mode_follow);
    qtest_add_func("/sun4u/ffb/res-high", test_res_high);
    qtest_add_func("/sun4u/ffb/hires-3d", test_hires_3d);
    qtest_add_func("/sun4u/ffb/wamask", test_wamask);
    qtest_add_func("/sun4u/ffb/vblank", test_vblank);
    qtest_add_func("/sun4u/ffb/vblank-rate", test_vblank_rate);
    qtest_add_func("/sun4u/ffb/vblank-migrate", test_vblank_migrate);
    qtest_add_func("/sun4u/ffb/migrate-buffers", test_migrate_buffers);
    return g_test_run();
}
