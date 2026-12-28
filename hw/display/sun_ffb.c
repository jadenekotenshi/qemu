/*
 * QEMU Sun FFB (Creator, Creator3D) UPA framebuffer
 *
 * A 24 bit UPA graphics card: the Brooktree "Pacifica 2" DAC (window
 * lookup tables, colour tables, 64x64 cursor), the FBC rendering engine and
 * one buffer of 2048x2048 32 bit pixels (X, blue, green, red) seen through
 * the dumb (direct) and smart (through the pixel processor) frame buffer
 * views, with the card's FCode PROM at the start of its UPA space.
 *
 * Only what the OpenBoot console (drawn by the FCode), the NetBSD, OpenBSD
 * and Linux consoles and Solaris's driver and X server use is modelled: the
 * FBC fills and inverts rectangles (also through the area pattern and with
 * FASTFILL), scrolls (VSCROLL, done as a general copy), draws lines, dots,
 * polygons and glyphs (the FONT register) and blends through the smart 32
 * bit view with alpha; line patterns, triangles, anti-aliasing, the Z and Y
 * buffers and the second buffer of a double-buffered card are not (writes
 * to the other buffers change only the window IDs). A pixel's X byte holds
 * its window ID, which picks the active window lookup table entry: true
 * colour, or pseudo colour through one of the four colour tables from one of
 * the bytes. At reset every entry is true colour.
 *
 * The register layout is the one the open drivers use: NetBSD's ffbreg.h,
 * OpenBSD's creatorreg.h, Linux's ffb.c and XFree86's sunffb.
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_SUN_FFB "sun-ffb"
OBJECT_DECLARE_SIMPLE_TYPE(FFBState, SUN_FFB)

#define FFB_ROM_FILE        "QEMU,ffb.bin"

/* The card's UPA space: offsets of its parts */
#define FFB_SLOT_SIZE       0x10000000ULL
#define FFB_PROM            0x00000000
#define FFB_PROM_SIZE       0x00200000
#define FFB_EXP             0x00200000      /* board strapping bits */
#define FFB_DAC             0x00400000
#define FFB_FBC             0x00600000      /* user registers */
#define FFB_KREG            0x00610000      /* kernel registers */
#define FFB_REGS_SIZE       0x2000
#define FFB_DFB8            0x01000000      /* dfb8r, g, b, x */
#define FFB_DFB24           0x02000000
#define FFB_DFB32           0x03000000
#define FFB_SFB8            0x04000000      /* sfb8r, g, b, x */
#define FFB_SFB32           0x05000000
#define FFB_SFB64           0x06000000
#define FFB_SFB64_SIZE      0x02000000
#define FFB_VIEW_SIZE       0x01000000
#define FFB_LANE_SIZE       0x00400000      /* one byte lane of an 8 bit view */

/* Every view has lines of 2048 pixels; the buffer has 2048 of them */
#define FFB_STRIDE          2048
#define FFB_LINES           2048
#define FFB_VRAM_SIZE       (FFB_STRIDE * FFB_LINES * 4)

/* Pixels, as stored (big endian words, so dfb32 can be plain RAM) */
#define PIX_R(p)            ((p) & 0xff)
#define PIX_G(p)            (((p) >> 8) & 0xff)
#define PIX_B(p)            (((p) >> 16) & 0xff)
#define PIX_X(p)            ((p) >> 24)

/* Strapping: FFB2+ vertical, double buffered, Z buffer (a Creator3D) */
#define FFB_STRAP_CREATOR3D 0x33

/* DAC: indirect registers through an address and a data port, twice */
#define DAC_TYPE            0x0
#define DAC_VALUE           0x4
#define DAC_TYPE2           0x8
#define DAC_VALUE2          0xc

#define DAC_PPLL            0x0000
#define DAC_GPLL            0x0001
#define DAC_PFCTRL          0x1000
#define DAC_UCTRL           0x1001
#define DAC_CLUT            0x2000          /* 4 tables of 256 */
#define DAC_CLUT_END        0x2400
#define DAC_SOVWLUT         0x3100          /* 4 shadow overlay lookups */
#define DAC_WTCTRL          0x3150
#define DAC_TMCTRL          0x3151
#define DAC_TCOLORKEY       0x3152
#define DAC_WAMASK          0x3153
#define DAC_SPWLUT          0x3200          /* 64 shadow window lookups */
#define DAC_AOVWLUT         0x3210          /* 4 active overlay lookups */
#define DAC_APWLUT          0x3240          /* 64 active window lookups */
#define DAC_SANAL           0x5000
#define DAC_DACCTRL         0x5001
#define DAC_TGEN            0x6000          /* to 0x6010, timing */
#define DAC_TIMING_END      0x6011
#define DAC_DID             0x8000
#define DAC_MPDATA          0x8001
#define DAC_MPSENSE         0x8002

#define DAC_DID_PAC2        0xa236e1ad      /* rev 10, part 0x236e, Brooktree */
#define DAC_UCTRL_MANREV    0x00000300      /* manufacturing revision 3 */
#define DAC_WTCTRL_TCMD     0x2
#define DAC_TGEN_VIDE       0x1
#define DAC_TGEN_TGE        0x2

#define WLUT_PTBL(e)        (((e) >> 4) & 3)
#define WLUT_PCS(e)         (((e) >> 12) & 3)
#define WLUT_TRUECOLOR      0x4000

/* The cursor's registers, through the second port */
#define DAC_CUR_BITS        0x000           /* 2 planes of 64x64, 0x80 each */
#define DAC_CUR_CTRL        0x100           /* a set bit hides that plane */
#define DAC_CUR_COLOR       0x101           /* colours 1 to 3 */
#define DAC_CUR_POS         0x104
#define CUR_SIZE            64

/* FBC registers (byte offsets) */
#define FBC_EBY             0x050
#define FBC_EBX             0x054
#define FBC_BY              0x060
#define FBC_BX              0x064
#define FBC_DY              0x068
#define FBC_DX              0x06c
#define FBC_BH              0x070
#define FBC_BW              0x074
#define FBC_PPC             0x200
#define FBC_WID             0x204
#define FBC_FG              0x208
#define FBC_BG              0x20c
#define FBC_VCLIPMIN        0x220
#define FBC_VCLIPMAX        0x224
#define FBC_BLENDC          0x244
#define FBC_FBC             0x254
#define FBC_ROP             0x258
#define FBC_FBCFG0          0x270
#define FBC_PMASK           0x290
#define FBC_XPMASK          0x294
#define FBC_FBRAMID         0x2fc
#define FBC_DRAWOP          0x300
#define FBC_LPAT            0x30c
#define FBC_FONTXY          0x314
#define FBC_FONTW           0x318
#define FBC_FONTINC         0x31c
#define FBC_FONT            0x320
#define FBC_WIDPMASK        0x35c
#define FBC_PATTERN         0x380           /* 32 lines of 32 bits */
#define FBC_DEVID           0x800
#define FBC_UCSR            0x900
#define FBC_AFB_FEM         0x1540
#define FBC_NREGS           (FFB_REGS_SIZE / 4)

#define PPC_VCE_MASK        0x003000
#define PPC_VCE_DIS         0x001000
#define PPC_ABE_MASK        0x00c000
#define PPC_ABE_ENA         0x00c000
#define PPC_APE_MASK        0x000c00
#define PPC_APE_ENA         0x000c00
#define PPC_TBE_MASK        0x000300
#define PPC_TBE_TRANSPARENT 0x000300
#define PPC_XS_MASK         0x00000c
#define PPC_XS_WID          0x000004
#define PPC_XS_CONST        0x00000c
#define PPC_CS_MASK         0x000003
#define PPC_CS_CONST        0x000003

#define FBCR_WB_MASK        0xe0000000
#define FBCR_WB_A           0x20000000
#define FBCR_XE_MASK        0x000000c0
#define FBCR_XE_OFF         0x00000040
#define FBCR_XE_WIDPMASK    0x000000c0

#define ROP_EDIT            0x80

#define DRAWOP_DOT          0x00
#define DRAWOP_BRLINECAP    0x02
#define DRAWOP_BRLINEOPEN   0x03
#define DRAWOP_POLYGON      0x07
#define DRAWOP_RECTANGLE    0x08
#define DRAWOP_FASTFILL     0x09
#define DRAWOP_BCOPY        0x0a
#define DRAWOP_VSCROLL      0x0b

/* FASTFILL's operations, in BY */
#define FASTFILL_PAGE       0x01
#define FASTFILL_BLOCK      0x02
#define FASTFILL_COLOR_BLK  0x03
#define FASTFILL_BLOCK_X    0x04

#define UCSR_FIFO_FREE      0x00000100      /* always room, never busy */
#define UCSR_ERRORS         0xc0000000

#define FBCFG0_RES_STD      0x00000020

/* The most vertices one POLYGON takes here */
#define FFB_POLY_MAX        32

struct FFBState {
    SysBusDevice parent_obj;

    QemuConsole *con;
    MemoryRegion slot;
    MemoryRegion unimp;
    MemoryRegion prom, exp, dac, fbc, kreg;
    MemoryRegion dfb8, dfb24, dfb32, sfb8, sfb32, sfb64;
    MemoryRegion vram;
    uint8_t *v;                 /* the pixels */
    uint8_t *rom;
    uint32_t rom_len;

    uint16_t width, height;

    /* DAC */
    uint32_t dac_addr, dac_addr2;
    uint32_t dac_ppll, dac_gpll, dac_pfctrl, dac_uctrl;
    uint32_t dac_clut[4 * 256];
    uint32_t dac_sovwlut[4], dac_aovwlut[4];
    uint32_t dac_spwlut[64], dac_apwlut[64];
    uint32_t dac_wtctrl, dac_tmctrl, dac_tcolorkey, dac_wamask;
    uint32_t dac_sanal, dac_dacctrl, dac_mpdata;
    uint32_t dac_timing[DAC_TIMING_END - DAC_TGEN];
    uint32_t cur_bits[2][128];
    uint32_t cur_ctrl;
    uint32_t cur_color[3];
    uint32_t cur_pos;

    /* FBC */
    uint32_t fbc_regs[FBC_NREGS];
    uint32_t kregs[FBC_NREGS];
    int16_t poly_x[FFB_POLY_MAX], poly_y[FFB_POLY_MAX];
    uint32_t poly_n;

    /* display */
    bool truecolor;             /* every active window lookup is true colour */
    bool redraw;
    int cur_y_drawn;            /* top line of the cursor last drawn */
};

/* ---- pixels ------------------------------------------------------------ */

static inline uint32_t *ffb_pix(FFBState *s, uint32_t idx)
{
    return (uint32_t *)(s->v + (idx & (FFB_STRIDE * FFB_LINES - 1)) * 4);
}

static inline uint32_t ffb_get(FFBState *s, uint32_t idx)
{
    return ldl_be_p(ffb_pix(s, idx));
}

static inline void ffb_put(FFBState *s, uint32_t idx, uint32_t val)
{
    stl_be_p(ffb_pix(s, idx), val);
}

/* Pixels the device changed: for the display and for migration */
static void ffb_dirty(FFBState *s, uint32_t idx, uint32_t n)
{
    idx &= FFB_STRIDE * FFB_LINES - 1;
    n = MIN(n, FFB_STRIDE * FFB_LINES - idx);
    memory_region_set_dirty(&s->vram, (hwaddr)idx * 4, (hwaddr)n * 4);
}

static void ffb_dirty_lines(FFBState *s, int y, int h)
{
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (h > 0 && y < FFB_LINES) {
        ffb_dirty(s, y * FFB_STRIDE, MIN(h, FFB_LINES - y) * FFB_STRIDE);
    }
}

/* An X11 style raster operation of 4 bits, per bit */
static inline uint32_t ffb_rop4(unsigned rop, uint32_t src, uint32_t dst)
{
    switch (rop & 0xf) {
    case 0x0: return 0;
    case 0x1: return src & dst;
    case 0x2: return src & ~dst;
    case 0x3: return src;
    case 0x4: return ~src & dst;
    case 0x5: return dst;
    case 0x6: return src ^ dst;
    case 0x7: return src | dst;
    case 0x8: return ~(src | dst);
    case 0x9: return ~(src ^ dst);
    case 0xa: return ~dst;
    case 0xb: return src | ~dst;
    case 0xc: return ~src;
    case 0xd: return ~src | dst;
    case 0xe: return ~(src & dst);
    default:  return ~0;
    }
}

/*
 * The bits of a pixel the pixel processor may change: two bits per channel
 * in the FBC register, where 01 turns writing it off, then the plane masks.
 * With 11 the X channel (the window ID) also goes through the WID plane
 * mask. Only one buffer is modelled, the one on screen (A): a write to the
 * other buffers alone changes only the X channel, whose window IDs the
 * buffers share.
 */
static inline uint32_t ffb_write_mask(FFBState *s)
{
    uint32_t fbc = s->fbc_regs[FBC_FBC / 4];
    uint32_t m = 0, xm;

    if ((fbc & 0x03) != 0x01) {
        m |= 0x000000ff;
    }
    if (((fbc >> 2) & 0x03) != 0x01) {
        m |= 0x0000ff00;
    }
    if (((fbc >> 4) & 0x03) != 0x01) {
        m |= 0x00ff0000;
    }
    if ((fbc & FBCR_WB_MASK) && !(fbc & FBCR_WB_A)) {
        m = 0;
    }
    m &= s->fbc_regs[FBC_PMASK / 4] & 0x00ffffff;
    if ((fbc & FBCR_XE_MASK) && (fbc & FBCR_XE_MASK) != FBCR_XE_OFF) {
        xm = s->fbc_regs[FBC_XPMASK / 4] & 0xff;
        if ((fbc & FBCR_XE_MASK) == FBCR_XE_WIDPMASK) {
            xm &= s->fbc_regs[FBC_WIDPMASK / 4];
        }
        m |= xm << 24;
    }
    return m;
}

/*
 * One pixel through the pixel processor: the raster operations (the X byte
 * has its own), the plane masks and the enabled channels.
 */
static void ffb_pp_write(FFBState *s, uint32_t idx, uint32_t src)
{
    uint32_t rop = s->fbc_regs[FBC_ROP / 4];
    uint32_t ppc = s->fbc_regs[FBC_PPC / 4];
    uint32_t old = ffb_get(s, idx);
    uint32_t mask = ffb_write_mask(s);
    uint32_t res = old;

    if ((ppc & PPC_XS_MASK) == PPC_XS_WID) {
        src = (src & 0x00ffffff) | (s->fbc_regs[FBC_WID / 4] << 24);
    } else if ((ppc & PPC_XS_MASK) == PPC_XS_CONST) {
        src = (src & 0x00ffffff) | (s->fbc_regs[FBC_FG / 4] & 0xff000000);
    }
    if (rop & ROP_EDIT) {
        res = (res & 0xff000000) |
              (ffb_rop4(rop, src, old) & 0x00ffffff);
    }
    if ((rop >> 8) & ROP_EDIT) {
        res = (res & 0x00ffffff) |
              (ffb_rop4(rop >> 8, src, old) & 0xff000000);
    }
    res = (old & ~mask) | (res & mask);
    if (res != old) {
        ffb_put(s, idx, res);
    }
}

static bool ffb_clipped(FFBState *s, int x, int y)
{
    uint32_t lo, hi;

    if (x < 0 || y < 0 || x >= FFB_STRIDE || y >= FFB_LINES) {
        return true;
    }
    if ((s->fbc_regs[FBC_PPC / 4] & PPC_VCE_MASK) == PPC_VCE_DIS ||
        !(s->fbc_regs[FBC_PPC / 4] & PPC_VCE_MASK)) {
        return false;
    }
    lo = s->fbc_regs[FBC_VCLIPMIN / 4];
    hi = s->fbc_regs[FBC_VCLIPMAX / 4];
    return x < (int)(lo & 0xfff) || y < (int)((lo >> 16) & 0xfff) ||
           x > (int)(hi & 0xfff) || y > (int)((hi >> 16) & 0xfff);
}

/* ---- FBC operations ---------------------------------------------------- */

/*
 * A rectangle in the foreground colour; with the area pattern on, the
 * pattern's set bits (32x32, from the screen's origin) are the foreground
 * and its clear ones the background, or left alone when transparent.
 */
static void ffb_fill_rect(FFBState *s, int x0, int y0, int w, int h)
{
    uint32_t ppc = s->fbc_regs[FBC_PPC / 4];
    uint32_t fg = s->fbc_regs[FBC_FG / 4];
    uint32_t bg = s->fbc_regs[FBC_BG / 4];
    bool pattern = (ppc & PPC_APE_MASK) == PPC_APE_ENA;
    bool opaque = (ppc & PPC_TBE_MASK) != PPC_TBE_TRANSPARENT;
    int x, y;

    for (y = y0; y < y0 + h; y++) {
        uint32_t bits = s->fbc_regs[FBC_PATTERN / 4 + (y & 31)];

        for (x = x0; x < x0 + w; x++) {
            bool on = !pattern || (bits & (0x80000000u >> (x & 31)));

            if ((on || opaque) && !ffb_clipped(s, x, y)) {
                ffb_pp_write(s, y * FFB_STRIDE + x, on ? fg : bg);
            }
        }
    }
    ffb_dirty_lines(s, y0, h);
}

static void ffb_fill(FFBState *s)
{
    ffb_fill_rect(s, (int16_t)s->fbc_regs[FBC_BX / 4],
                  (int16_t)s->fbc_regs[FBC_BY / 4],
                  s->fbc_regs[FBC_BW / 4] & 0xfff,
                  s->fbc_regs[FBC_BH / 4] & 0xfff);
}

/*
 * FASTFILL: the operation is in BY. COLOR_BLK loads the foreground into the
 * 3D-RAM's block fill colour (a 4x32 block, BH and BW) and draws nothing;
 * PAGE, BLOCK and BLOCK_X fill the rectangle at (DX, DY), BH high and BX
 * wide, the write of BX starting them. Each fills whole pages or blocks on
 * the card; the drivers give them aligned rectangles, so all three are
 * done as one fill here.
 */
static void ffb_fastfill(FFBState *s)
{
    switch (s->fbc_regs[FBC_BY / 4]) {
    case FASTFILL_PAGE:
    case FASTFILL_BLOCK:
    case FASTFILL_BLOCK_X:
        ffb_fill_rect(s, (int16_t)s->fbc_regs[FBC_DX / 4],
                      (int16_t)s->fbc_regs[FBC_DY / 4],
                      s->fbc_regs[FBC_BX / 4] & 0xfff,
                      s->fbc_regs[FBC_BH / 4] & 0xfff);
        break;
    default:
        break;
    }
}

/*
 * The source is (BX, BY), the destination (DX, DY); they may overlap. The
 * pixels are copied as they are (drivers set the raster op to OLD for it),
 * through the plane masks and the enabled channels.
 */
static void ffb_copy(FFBState *s)
{
    int sy = (int16_t)s->fbc_regs[FBC_BY / 4];
    int sx = (int16_t)s->fbc_regs[FBC_BX / 4];
    int dy = (int16_t)s->fbc_regs[FBC_DY / 4];
    int dx = (int16_t)s->fbc_regs[FBC_DX / 4];
    int h = s->fbc_regs[FBC_BH / 4] & 0xfff;
    int w = s->fbc_regs[FBC_BW / 4] & 0xfff;
    uint32_t mask = ffb_write_mask(s);
    uint32_t d, old;
    int i, j, ystep, xstep, ys, xs;

    if (h <= 0 || w <= 0) {
        return;
    }
    ystep = dy > sy ? -1 : 1;
    xstep = dx > sx ? -1 : 1;
    for (i = 0; i < h; i++) {
        ys = ystep > 0 ? i : h - 1 - i;
        for (j = 0; j < w; j++) {
            xs = xstep > 0 ? j : w - 1 - j;
            if (ffb_clipped(s, sx + xs, sy + ys) ||
                ffb_clipped(s, dx + xs, dy + ys)) {
                continue;
            }
            d = (dy + ys) * FFB_STRIDE + dx + xs;
            old = ffb_get(s, d);
            ffb_put(s, d, (old & ~mask) |
                    (ffb_get(s, (sy + ys) * FFB_STRIDE + sx + xs) & mask));
        }
    }
    ffb_dirty_lines(s, dy, h);
}

/* One pixel in the foreground colour, through the clip */
static void ffb_dot(FFBState *s, int x, int y)
{
    if (!ffb_clipped(s, x, y)) {
        ffb_pp_write(s, y * FFB_STRIDE + x, s->fbc_regs[FBC_FG / 4]);
    }
}

/*
 * BRLINECAP and BRLINEOPEN: a Bresenham line from (BX, BY) to (BW, BH), the
 * write of BW drawing it; the end then becomes the start of the next one,
 * so a polyline writes only its next points. OPEN leaves the last pixel
 * out (the joints of a polyline are drawn once), CAP draws it. The line
 * pattern (LPAT) is not modelled: the lines are solid.
 */
static void ffb_line(FFBState *s, bool cap)
{
    int x0 = (int16_t)s->fbc_regs[FBC_BX / 4];
    int y0 = (int16_t)s->fbc_regs[FBC_BY / 4];
    int x1 = (int16_t)s->fbc_regs[FBC_BW / 4];
    int y1 = (int16_t)s->fbc_regs[FBC_BH / 4];
    int dx = abs(x1 - x0), dy = abs(y1 - y0);
    int sx = x1 < x0 ? -1 : 1, sy = y1 < y0 ? -1 : 1;
    int n = MAX(dx, dy) + (cap ? 1 : 0);
    int err, i, x = x0, y = y0;

    if (s->fbc_regs[FBC_LPAT / 4]) {
        qemu_log_mask(LOG_UNIMP, "ffb: line pattern 0x%x not implemented\n",
                      s->fbc_regs[FBC_LPAT / 4]);
    }
    if (dx >= dy) {
        err = 2 * dy - dx;
        for (i = 0; i < n; i++) {
            ffb_dot(s, x, y);
            if (err > 0 || (err == 0 && sx > 0)) {
                y += sy;
                err -= 2 * dx;
            }
            err += 2 * dy;
            x += sx;
        }
    } else {
        err = 2 * dx - dy;
        for (i = 0; i < n; i++) {
            ffb_dot(s, x, y);
            if (err > 0 || (err == 0 && sy > 0)) {
                x += sx;
                err -= 2 * dy;
            }
            err += 2 * dx;
            y += sy;
        }
    }
    ffb_dirty_lines(s, MIN(y0, y1), dy + 1);
    s->fbc_regs[FBC_BX / 4] = s->fbc_regs[FBC_BW / 4];
    s->fbc_regs[FBC_BY / 4] = s->fbc_regs[FBC_BH / 4];
}

/*
 * POLYGON: the vertices in order around it, each a Y then an X written to
 * BY and BX, BH and BW or EBY and EBX; the X adds the vertex, and the one
 * in EBX is the last and draws the polygon, filled as X11 fills one (a
 * pixel whose centre is inside, edges on the left and top included).
 */
static void ffb_poly_vertex(FFBState *s, uint32_t yreg, uint32_t x)
{
    if (s->poly_n < FFB_POLY_MAX) {
        s->poly_x[s->poly_n] = (int16_t)x;
        s->poly_y[s->poly_n] = (int16_t)s->fbc_regs[yreg / 4];
        s->poly_n++;
    } else {
        qemu_log_mask(LOG_UNIMP, "ffb: polygon of more than %d vertices\n",
                      FFB_POLY_MAX);
    }
}

static int ffb_cmp_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

static void ffb_polygon(FFBState *s)
{
    int n = s->poly_n, ymin = INT_MAX, ymax = INT_MIN, i, j, y, x;
    int xs[FFB_POLY_MAX];

    s->poly_n = 0;
    if (n < 3) {
        return;
    }
    for (i = 0; i < n; i++) {
        ymin = MIN(ymin, s->poly_y[i]);
        ymax = MAX(ymax, s->poly_y[i]);
    }
    /* only the lines and columns of the buffer */
    ymin = MAX(ymin, 0);
    ymax = MIN(ymax, FFB_LINES);
    for (y = ymin; y < ymax; y++) {
        int k = 0;

        /* where each edge crosses the line through the pixel centres */
        for (i = 0, j = n - 1; i < n; j = i++) {
            int ya = s->poly_y[j], yb = s->poly_y[i];
            int xa = s->poly_x[j], xb = s->poly_x[i];

            if ((ya <= y && yb > y) || (yb <= y && ya > y)) {
                /* x at y + 1/2, in halves; the first pixel is ceil(x - 1/2) */
                int64_t num = (int64_t)(2 * xa) * (2 * (yb - ya)) +
                              (int64_t)(2 * (xb - xa)) * (2 * y + 1 - 2 * ya);
                int64_t den = 2 * (yb - ya);
                int64_t h = num - den;       /* 2x - 1, times den */

                if (den < 0) {
                    num = -num;
                    h = -h;
                    den = -den;
                }
                /* ceil(h / (2 * den)) */
                xs[k++] = (int)(h >= 0 ? (h + 2 * den - 1) / (2 * den)
                                       : -((-h) / (2 * den)));
            }
        }
        qsort(xs, k, sizeof(int), ffb_cmp_int);
        for (i = 0; i + 1 < k; i += 2) {
            for (x = MAX(xs[i], 0); x < MIN(xs[i + 1], FFB_STRIDE); x++) {
                ffb_dot(s, x, y);
            }
        }
    }
    if (ymax > ymin) {
        ffb_dirty_lines(s, ymin, ymax - ymin);
    }
}

/* One line of a glyph: FONTW pixels from the top bits of val */
static void ffb_font(FFBState *s, uint32_t val)
{
    uint32_t xy = s->fbc_regs[FBC_FONTXY / 4];
    uint32_t inc = s->fbc_regs[FBC_FONTINC / 4];
    int y = (int16_t)(xy >> 16);
    int x = (int16_t)xy;
    int w = s->fbc_regs[FBC_FONTW / 4] & 0x3f;
    bool opaque = (s->fbc_regs[FBC_PPC / 4] & PPC_TBE_MASK) !=
                  PPC_TBE_TRANSPARENT;
    int i;

    if (w > 32) {
        w = 32;
    }
    for (i = 0; i < w; i++) {
        bool on = val & (0x80000000u >> i);

        if ((on || opaque) && !ffb_clipped(s, x + i, y)) {
            ffb_pp_write(s, y * FFB_STRIDE + x + i,
                         s->fbc_regs[(on ? FBC_FG : FBC_BG) / 4]);
        }
    }
    ffb_dirty_lines(s, y, 1);
    y += (int16_t)(inc >> 16);
    x += (int16_t)inc;
    s->fbc_regs[FBC_FONTXY / 4] = ((uint32_t)(y & 0xffff) << 16) | (x & 0xffff);
}

static uint64_t ffb_fbc_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t val;

    switch (addr) {
    case FBC_UCSR:
        val = UCSR_FIFO_FREE | (s->fbc_regs[FBC_UCSR / 4] & UCSR_ERRORS);
        break;
    case FBC_AFB_FEM:
        val = 0;
        break;
    default:
        val = s->fbc_regs[(addr & (FFB_REGS_SIZE - 1)) / 4];
        break;
    }
    trace_ffb_fbc_read(addr, val);
    return val;
}

/*
 * PPC and FBC are fields of two bits (FBC's write buffers three, in the top
 * nibble) where 00 leaves the field as it was: a driver writes only the
 * fields it changes.
 */
static uint32_t ffb_merge_fields(uint32_t old, uint32_t val, int top)
{
    int sh;

    for (sh = 0; sh < top; sh += 2) {
        if (val & (3u << sh)) {
            old = (old & ~(3u << sh)) | (val & (3u << sh));
        }
    }
    if (top < 32 && (val >> top)) {
        old = (old & ((1u << top) - 1)) | (val & ~((1u << top) - 1));
    }
    return old;
}

static void ffb_fbc_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    FFBState *s = opaque;

    trace_ffb_fbc_write(addr, val);
    switch (addr) {
    case FBC_UCSR:
        /* writing an error bit clears it */
        s->fbc_regs[FBC_UCSR / 4] &= ~(val & UCSR_ERRORS);
        return;
    case FBC_FONT:
        ffb_font(s, val);
        return;
    case FBC_DEVID:
    case FBC_AFB_FEM:
        return;
    case FBC_PPC:
        s->fbc_regs[FBC_PPC / 4] = ffb_merge_fields(s->fbc_regs[FBC_PPC / 4],
                                                    val, 24);
        return;
    case FBC_FBC:
        s->fbc_regs[FBC_FBC / 4] = ffb_merge_fields(s->fbc_regs[FBC_FBC / 4],
                                                    val, 28);
        return;
    case FBC_DRAWOP:
        s->poly_n = 0;
        break;
    }
    s->fbc_regs[(addr & (FFB_REGS_SIZE - 1)) / 4] = val;
    if ((s->fbc_regs[FBC_DRAWOP / 4] & 0xff) == DRAWOP_POLYGON) {
        switch (addr) {
        case FBC_BX:
            ffb_poly_vertex(s, FBC_BY, val);
            break;
        case FBC_BW:
            ffb_poly_vertex(s, FBC_BH, val);
            break;
        case FBC_EBX:
            ffb_poly_vertex(s, FBC_EBY, val);
            trace_ffb_draw(DRAWOP_POLYGON, s->poly_x[0], s->poly_y[0],
                           s->poly_n, 0, s->fbc_regs[FBC_PPC / 4],
                           s->fbc_regs[FBC_FBC / 4], s->fbc_regs[FBC_ROP / 4]);
            ffb_polygon(s);
            break;
        }
        return;
    }
    if (addr == FBC_BX &&
        (s->fbc_regs[FBC_DRAWOP / 4] & 0xff) == DRAWOP_FASTFILL) {
        trace_ffb_draw(DRAWOP_FASTFILL, (int16_t)s->fbc_regs[FBC_DX / 4],
                       (int16_t)s->fbc_regs[FBC_DY / 4], val,
                       s->fbc_regs[FBC_BH / 4], s->fbc_regs[FBC_PPC / 4],
                       s->fbc_regs[FBC_FBC / 4], s->fbc_regs[FBC_ROP / 4]);
        ffb_fastfill(s);
        return;
    }
    if (addr == FBC_BW) {
        trace_ffb_draw(s->fbc_regs[FBC_DRAWOP / 4],
                       (int16_t)s->fbc_regs[FBC_BX / 4],
                       (int16_t)s->fbc_regs[FBC_BY / 4],
                       s->fbc_regs[FBC_BW / 4], s->fbc_regs[FBC_BH / 4],
                       s->fbc_regs[FBC_PPC / 4], s->fbc_regs[FBC_FBC / 4],
                       s->fbc_regs[FBC_ROP / 4]);
        switch (s->fbc_regs[FBC_DRAWOP / 4] & 0xff) {
        case DRAWOP_DOT:
            ffb_dot(s, (int16_t)val, (int16_t)s->fbc_regs[FBC_BH / 4]);
            ffb_dirty_lines(s, (int16_t)s->fbc_regs[FBC_BH / 4], 1);
            break;
        case DRAWOP_BRLINECAP:
        case DRAWOP_BRLINEOPEN:
            ffb_line(s, (s->fbc_regs[FBC_DRAWOP / 4] & 0xff) ==
                        DRAWOP_BRLINECAP);
            break;
        case DRAWOP_RECTANGLE:
            ffb_fill(s);
            break;
        case DRAWOP_FASTFILL:
            /* started by BX */
            break;
        case DRAWOP_BCOPY:
        case DRAWOP_VSCROLL:
            ffb_copy(s);
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "ffb: drawop 0x%x not implemented\n",
                          s->fbc_regs[FBC_DRAWOP / 4]);
            break;
        }
    }
}

static const MemoryRegionOps ffb_fbc_ops = {
    .read = ffb_fbc_read,
    .write = ffb_fbc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* The kernel registers: kept, the configuration ones read back */
static uint64_t ffb_kreg_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t val = s->kregs[(addr & (FFB_REGS_SIZE - 1)) / 4];

    trace_ffb_kreg_read(addr, val);
    return val;
}

static void ffb_kreg_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    FFBState *s = opaque;

    trace_ffb_kreg_write(addr, val);
    s->kregs[(addr & (FFB_REGS_SIZE - 1)) / 4] = val;
}

static const MemoryRegionOps ffb_kreg_ops = {
    .read = ffb_kreg_read,
    .write = ffb_kreg_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- DAC --------------------------------------------------------------- */

static void ffb_dac_check_truecolor(FFBState *s)
{
    int i;

    s->truecolor = true;
    for (i = 0; i < 64; i++) {
        if (!(s->dac_apwlut[i] & WLUT_TRUECOLOR)) {
            s->truecolor = false;
        }
    }
    s->redraw = true;
}

static uint32_t *ffb_dac_reg(FFBState *s, uint32_t a)
{
    if (a >= DAC_CLUT && a < DAC_CLUT_END) {
        return &s->dac_clut[a - DAC_CLUT];
    }
    if (a >= DAC_SOVWLUT && a < DAC_SOVWLUT + 4) {
        return &s->dac_sovwlut[a - DAC_SOVWLUT];
    }
    /* the active overlay lookups (0x3210) sit among these, unreachable */
    if (a >= DAC_SPWLUT && a < DAC_SPWLUT + 64) {
        return &s->dac_spwlut[a - DAC_SPWLUT];
    }
    if (a >= DAC_APWLUT && a < DAC_APWLUT + 64) {
        return &s->dac_apwlut[a - DAC_APWLUT];
    }
    if (a >= DAC_TGEN && a < DAC_TIMING_END) {
        return &s->dac_timing[a - DAC_TGEN];
    }
    switch (a) {
    case DAC_PPLL:      return &s->dac_ppll;
    case DAC_GPLL:      return &s->dac_gpll;
    case DAC_PFCTRL:    return &s->dac_pfctrl;
    case DAC_UCTRL:     return &s->dac_uctrl;
    case DAC_WTCTRL:    return &s->dac_wtctrl;
    case DAC_TMCTRL:    return &s->dac_tmctrl;
    case DAC_TCOLORKEY: return &s->dac_tcolorkey;
    case DAC_WAMASK:    return &s->dac_wamask;
    case DAC_SANAL:     return &s->dac_sanal;
    case DAC_DACCTRL:   return &s->dac_dacctrl;
    case DAC_MPDATA:    return &s->dac_mpdata;
    }
    return NULL;
}

static uint32_t *ffb_cur_reg(FFBState *s, uint32_t a)
{
    if (a < DAC_CUR_CTRL) {
        return &s->cur_bits[a >> 7][a & 0x7f];
    }
    if (a == DAC_CUR_CTRL) {
        return &s->cur_ctrl;
    }
    if (a >= DAC_CUR_COLOR && a < DAC_CUR_COLOR + 3) {
        return &s->cur_color[a - DAC_CUR_COLOR];
    }
    if (a == DAC_CUR_POS) {
        return &s->cur_pos;
    }
    return NULL;
}

static uint64_t ffb_dac_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t *r, val = 0;

    switch (addr) {
    case DAC_TYPE:
        return s->dac_addr;
    case DAC_TYPE2:
        return s->dac_addr2;
    case DAC_VALUE:
        if (s->dac_addr == DAC_DID) {
            val = DAC_DID_PAC2;
        } else if (s->dac_addr == DAC_MPSENSE) {
            /* nothing on the monitor's DDC lines but our own levels */
            val = s->dac_mpdata & 3;
        } else if ((r = ffb_dac_reg(s, s->dac_addr))) {
            val = *r;
            if (s->dac_addr == DAC_UCTRL) {
                val |= DAC_UCTRL_MANREV;
            }
        }
        trace_ffb_dac_read(s->dac_addr, val);
        s->dac_addr = (s->dac_addr + 1) & 0xffff;
        return val;
    case DAC_VALUE2:
        if ((r = ffb_cur_reg(s, s->dac_addr2))) {
            val = *r;
        }
        trace_ffb_cursor_read(s->dac_addr2, val);
        s->dac_addr2 = (s->dac_addr2 + 1) & 0xfff;
        return val;
    }
    return 0;
}

static void ffb_dac_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    FFBState *s = opaque;
    uint32_t *r;

    switch (addr) {
    case DAC_TYPE:
        s->dac_addr = val & 0xffff;
        return;
    case DAC_TYPE2:
        s->dac_addr2 = val & 0xfff;
        return;
    case DAC_VALUE:
        trace_ffb_dac_write(s->dac_addr, val);
        if (s->dac_addr == DAC_WTCTRL) {
            if (val & DAC_WTCTRL_TCMD) {
                /* the shadow window lookups become the active ones */
                memcpy(s->dac_apwlut, s->dac_spwlut, sizeof(s->dac_apwlut));
                memcpy(s->dac_aovwlut, s->dac_sovwlut,
                       sizeof(s->dac_aovwlut));
                ffb_dac_check_truecolor(s);
            }
            s->dac_wtctrl = val & ~(DAC_WTCTRL_TCMD | 1);
        } else if ((r = ffb_dac_reg(s, s->dac_addr))) {
            *r = val;
            if (s->dac_addr >= DAC_APWLUT && s->dac_addr < DAC_APWLUT + 64) {
                ffb_dac_check_truecolor(s);
            } else if (s->dac_addr < DAC_SOVWLUT ||
                       s->dac_addr == DAC_TGEN) {
                s->redraw = true;
            }
        }
        s->dac_addr = (s->dac_addr + 1) & 0xffff;
        return;
    case DAC_VALUE2:
        trace_ffb_cursor_write(s->dac_addr2, val);
        if ((r = ffb_cur_reg(s, s->dac_addr2))) {
            *r = val;
        }
        s->dac_addr2 = (s->dac_addr2 + 1) & 0xfff;
        return;
    }
}

static const MemoryRegionOps ffb_dac_ops = {
    .read = ffb_dac_read,
    .write = ffb_dac_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- PROM and strapping ------------------------------------------------ */

static uint64_t ffb_prom_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint64_t val = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        val = (val << 8) | (addr + i < s->rom_len ? s->rom[addr + i] : 0);
    }
    return val;
}

static void ffb_prom_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR, "ffb: write to the PROM at 0x%" HWADDR_PRIx
                  "\n", addr);
}

static const MemoryRegionOps ffb_prom_ops = {
    .read = ffb_prom_read,
    .write = ffb_prom_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static uint64_t ffb_exp_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t val = addr == 0 ? FFB_STRAP_CREATOR3D : 0;

    trace_ffb_exp_read(addr, val);
    return val;
}

static void ffb_exp_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
}

static const MemoryRegionOps ffb_exp_ops = {
    .read = ffb_exp_read,
    .write = ffb_exp_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

/* ---- the frame buffer views -------------------------------------------- */

/* dfb8 and sfb8: one byte per pixel; which byte is the lane */
static const int ffb_lane_shift[4] = { 0, 8, 16, 24 };   /* r, g, b, x */

static uint64_t ffb_fb8_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    int shift = ffb_lane_shift[addr / FFB_LANE_SIZE];
    uint32_t idx = addr % FFB_LANE_SIZE;
    uint64_t val = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        val = (val << 8) | ((ffb_get(s, idx + i) >> shift) & 0xff);
    }
    trace_ffb_view_read("fb8", addr, size, val);
    return val;
}

static void ffb_fb8_write_common(FFBState *s, hwaddr addr, uint64_t val,
                                 unsigned size, bool smart)
{
    int shift = ffb_lane_shift[addr / FFB_LANE_SIZE];
    uint32_t idx = addr % FFB_LANE_SIZE;
    uint32_t mask = 0xffu << shift;
    unsigned i;

    trace_ffb_view_write(smart ? "sfb8" : "dfb8", addr, size, val);
    if (smart) {
        mask &= (s->fbc_regs[FBC_PMASK / 4] & 0x00ffffff) |
                (s->fbc_regs[FBC_XPMASK / 4] << 24);
    }
    for (i = 0; i < size; i++) {
        uint32_t b = (val >> ((size - 1 - i) * 8)) & 0xff;
        uint32_t old = ffb_get(s, idx + i);
        uint32_t new = (old & ~mask) | ((b << shift) & mask);

        if (new != old) {
            ffb_put(s, idx + i, new);
        }
    }
    ffb_dirty(s, idx, size);
}

static void ffb_dfb8_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    ffb_fb8_write_common(opaque, addr, val, size, false);
}

static void ffb_sfb8_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    ffb_fb8_write_common(opaque, addr, val, size, true);
}

static const MemoryRegionOps ffb_dfb8_ops = {
    .read = ffb_fb8_read,
    .write = ffb_dfb8_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps ffb_sfb8_ops = {
    .read = ffb_fb8_read,
    .write = ffb_sfb8_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* dfb24: the colour bytes of 32 bit pixels; the X byte is left alone */
static uint64_t ffb_dfb24_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t val = ffb_get(s, addr / 4) & 0x00ffffff;

    trace_ffb_view_read("dfb24", addr, size, val);
    return val;
}

static void ffb_dfb24_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    FFBState *s = opaque;
    uint32_t old = ffb_get(s, addr / 4);
    uint32_t new = (old & 0xff000000) | (val & 0x00ffffff);

    trace_ffb_view_write("dfb24", addr, size, val);
    if (new != old) {
        ffb_put(s, addr / 4, new);
        ffb_dirty(s, addr / 4, 1);
    }
}

static const MemoryRegionOps ffb_dfb24_ops = {
    .read = ffb_dfb24_read,
    .write = ffb_dfb24_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * sfb32 and sfb64: whole pixels through the pixel processor. With alpha
 * blending on and a constant colour, the top byte written is the alpha
 * of the foreground over what is there (what NetBSD's anti-aliased
 * console font uses).
 */
static void ffb_sfb32_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    FFBState *s = opaque;
    uint32_t ppc = s->fbc_regs[FBC_PPC / 4];
    uint32_t idx = addr / 4;

    trace_ffb_view_write("sfb32", addr, size, val);
    if ((ppc & PPC_ABE_MASK) == PPC_ABE_ENA &&
        (ppc & PPC_CS_MASK) == PPC_CS_CONST) {
        uint32_t fg = s->fbc_regs[FBC_FG / 4];
        uint32_t old = ffb_get(s, idx);
        uint32_t a = (val >> 24) & 0xff, res = 0;
        int sh;

        for (sh = 0; sh < 24; sh += 8) {
            uint32_t f = (fg >> sh) & 0xff, d = (old >> sh) & 0xff;

            res |= ((f * a + d * (255 - a) + 127) / 255) << sh;
        }
        ffb_pp_write(s, idx, res | (old & 0xff000000));
    } else {
        if ((ppc & PPC_CS_MASK) == PPC_CS_CONST) {
            val = (val & 0xff000000) |
                  (s->fbc_regs[FBC_FG / 4] & 0x00ffffff);
        }
        ffb_pp_write(s, idx, val);
    }
    ffb_dirty(s, idx, 1);
}

static uint64_t ffb_sfb32_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t val = ffb_get(s, addr / 4);

    trace_ffb_view_read("sfb32", addr, size, val);
    return val;
}

static const MemoryRegionOps ffb_sfb32_ops = {
    .read = ffb_sfb32_read,
    .write = ffb_sfb32_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t ffb_unimp_read(void *opaque, hwaddr addr, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "ffb: read of 0x%" HWADDR_PRIx " (%u)\n",
                  addr, size);
    return 0;
}

static void ffb_unimp_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "ffb: write of 0x%" HWADDR_PRIx " (%u) = 0x%"
                  PRIx64 "\n", addr, size, val);
}

static const MemoryRegionOps ffb_unimp_ops = {
    .read = ffb_unimp_read,
    .write = ffb_unimp_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/* ---- display ----------------------------------------------------------- */

static uint32_t ffb_color(FFBState *s, uint32_t p)
{
    uint32_t e, c;

    if (!s->truecolor) {
        e = s->dac_apwlut[PIX_X(p) & 0x3f];
        if (!(e & WLUT_TRUECOLOR)) {
            uint8_t idx;

            switch (WLUT_PCS(e)) {
            case 0:  idx = PIX_X(p); break;
            case 1:  idx = PIX_R(p); break;
            case 2:  idx = PIX_G(p); break;
            default: idx = PIX_B(p); break;
            }
            c = s->dac_clut[WLUT_PTBL(e) * 256 + idx];
            return rgb_to_pixel32(PIX_R(c), PIX_G(c), PIX_B(c));
        }
    }
    return rgb_to_pixel32(PIX_R(p), PIX_G(p), PIX_B(p));
}

/* The position is that of the cursor's bottom right corner */
static int ffb_cursor_left(FFBState *s)
{
    return (int)(s->cur_pos & 0xfff) - ((s->cur_pos & 0x8000) ? 0x1000 : 0) -
           (CUR_SIZE - 1);
}

static int ffb_cursor_top(FFBState *s)
{
    return (int)((s->cur_pos >> 16) & 0xfff) -
           ((s->cur_pos & 0x80000000) ? 0x1000 : 0) - (CUR_SIZE - 1);
}

static void ffb_draw_cursor(FFBState *s, uint8_t *d, int stride)
{
    int cx = ffb_cursor_left(s), cy = ffb_cursor_top(s), x, y;

    if ((s->cur_ctrl & 3) == 3) {
        return;
    }
    for (y = 0; y < CUR_SIZE; y++) {
        if (cy + y < 0 || cy + y >= s->height) {
            continue;
        }
        for (x = 0; x < CUR_SIZE; x++) {
            int w = y * 2 + x / 32, bit = 31 - (x % 32);
            int p0 = (s->cur_ctrl & 1) ? 0 : (s->cur_bits[0][w] >> bit) & 1;
            int p1 = (s->cur_ctrl & 2) ? 0 : (s->cur_bits[1][w] >> bit) & 1;
            int c = p0 | (p1 << 1);
            uint32_t col;

            if (!c || cx + x < 0 || cx + x >= s->width) {
                continue;
            }
            col = s->cur_color[c - 1];
            *(uint32_t *)(d + (cy + y) * stride + (cx + x) * 4) =
                rgb_to_pixel32(PIX_R(col), PIX_G(col), PIX_B(col));
        }
    }
}

static bool ffb_update_display(void *opaque)
{
    FFBState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    uint8_t *d = surface_data(surface);
    int stride = surface_stride(surface);
    bool video = s->dac_timing[0] & DAC_TGEN_VIDE;
    bool cursor = (s->cur_ctrl & 3) != 3;
    int cur_y = ffb_cursor_top(s);
    DirtyBitmapSnapshot *snap;
    int y, y0 = -1;

    if (surface_bits_per_pixel(surface) != 32) {
        return true;
    }
    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0,
               (hwaddr)FFB_STRIDE * 4 * s->height, DIRTY_MEMORY_VGA);
    for (y = 0; y < s->height; y++) {
        hwaddr off = (hwaddr)y * FFB_STRIDE * 4;
        bool dirty = s->redraw ||
            (cursor && y >= cur_y && y < cur_y + CUR_SIZE) ||
            (y >= s->cur_y_drawn && y < s->cur_y_drawn + CUR_SIZE) ||
            memory_region_snapshot_get_dirty(&s->vram, snap, off,
                                             s->width * 4);

        if (dirty) {
            uint32_t *p = (uint32_t *)(d + y * stride);
            const uint8_t *src = s->v + off;
            int x;

            if (!video) {
                memset(p, 0, s->width * 4);
            } else {
                for (x = 0; x < s->width; x++) {
                    p[x] = ffb_color(s, ldl_be_p(src + x * 4));
                }
            }
            if (y0 < 0) {
                y0 = y;
            }
        } else if (y0 >= 0) {
            qemu_console_update(s->con, 0, y0, s->width, y - y0);
            y0 = -1;
        }
    }
    if (video) {
        ffb_draw_cursor(s, d, stride);
    }
    if (y0 >= 0) {
        qemu_console_update(s->con, 0, y0, s->width, y - y0);
    }
    s->redraw = false;
    s->cur_y_drawn = cursor ? cur_y : INT_MIN / 2;
    g_free(snap);
    return true;
}

static void ffb_invalidate_display(void *opaque)
{
    FFBState *s = opaque;

    s->redraw = true;
}

static const GraphicHwOps ffb_gfx_ops = {
    .invalidate = ffb_invalidate_display,
    .gfx_update = ffb_update_display,
};

/* ---- device ------------------------------------------------------------ */

/*
 * The FCode carries placeholders for the screen size (b(lit) 0x5a5a5a01
 * for the width, 0x5a5a5a02 for the height), filled in here; the FCode
 * header's checksum (a 16 bit sum of everything after the header) is
 * fixed up afterwards.
 */
static void ffb_patch_fcode(uint8_t *rom, uint32_t len, uint32_t w,
                            uint32_t h)
{
    static const uint8_t pw[] = { 0x10, 0x5a, 0x5a, 0x5a, 0x01 };
    static const uint8_t ph[] = { 0x10, 0x5a, 0x5a, 0x5a, 0x02 };
    uint16_t sum = 0;
    uint32_t i;

    for (i = 0; i + sizeof(pw) <= len; i++) {
        if (!memcmp(rom + i, pw, sizeof(pw))) {
            stl_be_p(rom + i + 1, w);
        } else if (!memcmp(rom + i, ph, sizeof(ph))) {
            stl_be_p(rom + i + 1, h);
        }
    }
    for (i = 8; i < len; i++) {
        sum += rom[i];
    }
    if (len > 8) {
        stw_be_p(rom + 2, sum);
    }
}

static void ffb_realize(DeviceState *dev, Error **errp)
{
    FFBState *s = SUN_FFB(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    Object *obj = OBJECT(dev);
    g_autofree char *fcode = NULL;

    if (!((s->width == 1152 && s->height == 900) ||
          (s->width == 1280 && s->height == 1024))) {
        error_setg(errp, "ffb: the screen is 1152x900 or 1280x1024");
        return;
    }

    memory_region_init_io(&s->slot, obj, &ffb_unimp_ops, s, "ffb",
                          FFB_SLOT_SIZE);

    fcode = qemu_find_file(QEMU_FILE_TYPE_BIOS, FFB_ROM_FILE);
    if (fcode) {
        gchar *buf;
        gsize len;

        if (!g_file_get_contents(fcode, &buf, &len, NULL) ||
            len > FFB_PROM_SIZE) {
            warn_report("ffb: could not load prom '%s'", FFB_ROM_FILE);
        } else {
            s->rom = (uint8_t *)buf;
            s->rom_len = len;
            ffb_patch_fcode(s->rom, len, s->width, s->height);
        }
    } else {
        warn_report("ffb: prom '%s' not found, the OpenBoot console will "
                    "not be on this card", FFB_ROM_FILE);
    }

    memory_region_init_io(&s->prom, obj, &ffb_prom_ops, s, "ffb.prom",
                          FFB_PROM_SIZE);
    memory_region_add_subregion(&s->slot, FFB_PROM, &s->prom);
    memory_region_init_io(&s->exp, obj, &ffb_exp_ops, s, "ffb.exp",
                          FFB_REGS_SIZE);
    memory_region_add_subregion(&s->slot, FFB_EXP, &s->exp);
    memory_region_init_io(&s->dac, obj, &ffb_dac_ops, s, "ffb.dac",
                          FFB_REGS_SIZE);
    memory_region_add_subregion(&s->slot, FFB_DAC, &s->dac);
    memory_region_init_io(&s->fbc, obj, &ffb_fbc_ops, s, "ffb.fbc",
                          FFB_REGS_SIZE);
    memory_region_add_subregion(&s->slot, FFB_FBC, &s->fbc);
    memory_region_init_io(&s->kreg, obj, &ffb_kreg_ops, s, "ffb.kregs",
                          FFB_REGS_SIZE);
    memory_region_add_subregion(&s->slot, FFB_KREG, &s->kreg);

    memory_region_init_ram(&s->vram, obj, "ffb.vram", FFB_VRAM_SIZE, errp);
    if (*errp) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    s->v = memory_region_get_ram_ptr(&s->vram);
    /* dfb32 is the buffer itself */
    memory_region_add_subregion(&s->slot, FFB_DFB32, &s->vram);

    memory_region_init_io(&s->dfb8, obj, &ffb_dfb8_ops, s, "ffb.dfb8",
                          FFB_VIEW_SIZE);
    memory_region_add_subregion(&s->slot, FFB_DFB8, &s->dfb8);
    memory_region_init_io(&s->dfb24, obj, &ffb_dfb24_ops, s, "ffb.dfb24",
                          FFB_VIEW_SIZE);
    memory_region_add_subregion(&s->slot, FFB_DFB24, &s->dfb24);
    memory_region_init_io(&s->sfb8, obj, &ffb_sfb8_ops, s, "ffb.sfb8",
                          FFB_VIEW_SIZE);
    memory_region_add_subregion(&s->slot, FFB_SFB8, &s->sfb8);
    memory_region_init_io(&s->sfb32, obj, &ffb_sfb32_ops, s, "ffb.sfb32",
                          FFB_VIEW_SIZE);
    memory_region_add_subregion(&s->slot, FFB_SFB32, &s->sfb32);
    memory_region_init_io(&s->sfb64, obj, &ffb_sfb32_ops, s, "ffb.sfb64",
                          FFB_SFB64_SIZE);
    memory_region_add_subregion(&s->slot, FFB_SFB64, &s->sfb64);

    sysbus_init_mmio(sbd, &s->slot);

    s->con = qemu_graphic_console_create(dev, 0, &ffb_gfx_ops, s);
    qemu_console_resize(s->con, s->width, s->height);
}

static void ffb_unrealize(DeviceState *dev)
{
    FFBState *s = SUN_FFB(dev);

    g_free(s->rom);
    s->rom = NULL;
}

static void ffb_reset(DeviceState *dev)
{
    FFBState *s = SUN_FFB(dev);
    int i;

    s->dac_addr = s->dac_addr2 = 0;
    s->dac_ppll = s->dac_gpll = s->dac_pfctrl = s->dac_uctrl = 0;
    s->dac_wtctrl = s->dac_tmctrl = s->dac_tcolorkey = 0;
    s->dac_wamask = 0;
    s->dac_sanal = s->dac_dacctrl = s->dac_mpdata = 0;
    memset(s->dac_timing, 0, sizeof(s->dac_timing));
    s->dac_timing[0] = DAC_TGEN_VIDE | DAC_TGEN_TGE;
    for (i = 0; i < 256; i++) {
        /* a grey ramp in every table */
        s->dac_clut[i] = s->dac_clut[256 + i] = s->dac_clut[512 + i] =
            s->dac_clut[768 + i] = i | (i << 8) | (i << 16);
    }
    memset(s->dac_sovwlut, 0, sizeof(s->dac_sovwlut));
    memset(s->dac_aovwlut, 0, sizeof(s->dac_aovwlut));
    for (i = 0; i < 64; i++) {
        s->dac_spwlut[i] = s->dac_apwlut[i] = WLUT_TRUECOLOR;
    }
    memset(s->cur_bits, 0, sizeof(s->cur_bits));
    s->cur_ctrl = 3;
    memset(s->cur_color, 0, sizeof(s->cur_color));
    s->cur_pos = 0;

    memset(s->fbc_regs, 0, sizeof(s->fbc_regs));
    s->fbc_regs[FBC_PMASK / 4] = ~0;
    s->fbc_regs[FBC_XPMASK / 4] = ~0;
    s->fbc_regs[FBC_WIDPMASK / 4] = ~0;
    s->fbc_regs[FBC_ROP / 4] = 0x83 | (0x85 << 8);
    s->fbc_regs[FBC_FONTINC / 4] = 0x10000;
    s->fbc_regs[FBC_FBCFG0 / 4] = FBCFG0_RES_STD;
    memset(s->kregs, 0, sizeof(s->kregs));
    s->poly_n = 0;
    s->kregs[FBC_FBCFG0 / 4] = FBCFG0_RES_STD;

    s->truecolor = true;
    s->redraw = true;
    s->cur_y_drawn = INT_MIN / 2;
}

static int ffb_post_load(void *opaque, int version_id)
{
    FFBState *s = opaque;

    if (s->dac_addr > 0xffff || s->dac_addr2 > 0xfff ||
        s->poly_n > FFB_POLY_MAX) {
        return -EINVAL;
    }
    ffb_dac_check_truecolor(s);
    s->cur_y_drawn = INT_MIN / 2;
    return 0;
}

static const VMStateDescription vmstate_ffb = {
    .name = "sun-ffb",
    .version_id = 2,
    .minimum_version_id = 1,
    .post_load = ffb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(dac_addr, FFBState),
        VMSTATE_UINT32(dac_addr2, FFBState),
        VMSTATE_UINT32(dac_ppll, FFBState),
        VMSTATE_UINT32(dac_gpll, FFBState),
        VMSTATE_UINT32(dac_pfctrl, FFBState),
        VMSTATE_UINT32(dac_uctrl, FFBState),
        VMSTATE_UINT32_ARRAY(dac_clut, FFBState, 4 * 256),
        VMSTATE_UINT32_ARRAY(dac_sovwlut, FFBState, 4),
        VMSTATE_UINT32_ARRAY(dac_aovwlut, FFBState, 4),
        VMSTATE_UINT32_ARRAY(dac_spwlut, FFBState, 64),
        VMSTATE_UINT32_ARRAY(dac_apwlut, FFBState, 64),
        VMSTATE_UINT32(dac_wtctrl, FFBState),
        VMSTATE_UINT32(dac_tmctrl, FFBState),
        VMSTATE_UINT32(dac_tcolorkey, FFBState),
        VMSTATE_UINT32(dac_wamask, FFBState),
        VMSTATE_UINT32(dac_sanal, FFBState),
        VMSTATE_UINT32(dac_dacctrl, FFBState),
        VMSTATE_UINT32(dac_mpdata, FFBState),
        VMSTATE_UINT32_ARRAY(dac_timing, FFBState, DAC_TIMING_END - DAC_TGEN),
        VMSTATE_UINT32_2DARRAY(cur_bits, FFBState, 2, 128),
        VMSTATE_UINT32(cur_ctrl, FFBState),
        VMSTATE_UINT32_ARRAY(cur_color, FFBState, 3),
        VMSTATE_UINT32(cur_pos, FFBState),
        VMSTATE_UINT32_ARRAY(fbc_regs, FFBState, FBC_NREGS),
        VMSTATE_UINT32_ARRAY(kregs, FFBState, FBC_NREGS),
        VMSTATE_INT16_ARRAY_V(poly_x, FFBState, FFB_POLY_MAX, 2),
        VMSTATE_INT16_ARRAY_V(poly_y, FFBState, FFB_POLY_MAX, 2),
        VMSTATE_UINT32_V(poly_n, FFBState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ffb_properties[] = {
    DEFINE_PROP_UINT16("width", FFBState, width, 1152),
    DEFINE_PROP_UINT16("height", FFBState, height, 900),
};

static void ffb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sun FFB (Creator3D) UPA framebuffer";
    dc->realize = ffb_realize;
    dc->unrealize = ffb_unrealize;
    device_class_set_legacy_reset(dc, ffb_reset);
    dc->vmsd = &vmstate_ffb;
    device_class_set_props(dc, ffb_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo ffb_info = {
    .name          = TYPE_SUN_FFB,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(FFBState),
    .class_init    = ffb_class_init,
};

static void ffb_register_types(void)
{
    type_register_static(&ffb_info);
}

type_init(ffb_register_types)
