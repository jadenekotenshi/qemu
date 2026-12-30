/*
 * Sun Creator3D Series 2 (SUNW,ffb: an FFB2+), the UPA graphics card of the
 * Ultra 1, 2, 30 and 60
 *
 * The registers are those of the NetBSD, OpenBSD, Linux and X.Org drivers;
 * the IDs are those in the device tree of a real one (501-4788).
 *
 * Each pixel has two buffers (A and B) of 24 bits with 8 bits of X planes
 * each, and 4 bits of Y and 28 of Z planes. A pixel in the 32-bit apertures
 * is X, B, G, R from the top. A's X planes have the window ID; with the
 * separate window modes, which Solaris' X server uses, A's have the overlay
 * and B's the window ID.
 *
 * Not modelled: 3D (triangles, lines with fractions, depth, blending, fog),
 * the 4:2:2 apertures and stereo.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bitmap.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "system/memory.h"
#include "trace.h"

#define TYPE_SUN_FFB "sun-ffb"
OBJECT_DECLARE_SIMPLE_TYPE(FFBState, SUN_FFB)

#define FFB_ROM_FILE    "QEMU,ffb.bin"
#define FFB_ROM_SIZE    (64 * KiB)
#define FFB_SIZE        0x10000000

/* the frame buffer: 2048 pixels to a line in every aperture */
#define FFB_STRIDE      2048
#define FFB_LINES       2048
#define FFB_PIXELS      (FFB_STRIDE * FFB_LINES)
#define FFB_LINE_MASK   (FFB_LINES - 1)

#define FFB_DAC_BASE    0x00400000
#define FFB_EXP_BASE    0x00200000
#define FFB_FBC_BASE    0x00600000
#define FFB_FBC_SIZE    0x00012000

#define FFB_BOARD_TYPE  0x33            /* FFB2+/vertical, Z, two buffers */
#define FFB_FBC_ID      0x3241906d
#define FFB_DAC_ID      0x1236e1ad      /* a Bt498 */
#define FFB_FIFO_FREE   0x80
#define FFB_VFREQ       76              /* Hz: as v_freq in the FCode */
#define FFB_HOLD_NS     (100 * SCALE_MS)

/* the FBC's registers */
#define FBC_DY          0x068
#define FBC_DX          0x06c
#define FBC_EBY         0x050
#define FBC_EBX         0x054
#define FBC_BY          0x060
#define FBC_BX          0x064
#define FBC_BH          0x070
#define FBC_BW          0x074
#define FBC_PPC         0x200
#define FBC_WID         0x204
#define FBC_FG          0x208
#define FBC_BG          0x20c
#define FBC_VCLIPMIN    0x220
#define FBC_VCLIPMAX    0x224
#define FBC_BLENDC      0x244
#define FBC_FBC         0x254
#define FBC_ROP         0x258
#define FBC_FBCFG0      0x270
#define FBC_PMASK       0x290
#define FBC_XPMASK      0x294
#define FBC_CLIP0MIN    0x2a0
#define FBC_DRAWOP      0x300
#define FBC_WIDPMASK    0x35c
#define FBC_FONTXY      0x314
#define FBC_FONTW       0x318
#define FBC_FONTINC     0x31c
#define FBC_FONT        0x320
#define FBC_PATTERN     0x380
#define FBC_DEVID       0x800
#define FBC_UCSR        0x900
#define FBC_KREGS       0x10000

/*
 * The retrace interrupt in the UCSR. Written, two bits are an order: 01
 * turns it off and forgets a pending one, 10 turns it on, anything else
 * leaves it alone. Read, one says that it is on and one that it is pending.
 */
#define UCSR_VINT_MASK  0x0000000c
#define UCSR_VINT_OFF   0x00000004
#define UCSR_VINT_ON    0x00000008
#define UCSR_VINT_PEND  0x00000004

#define FBC_WB_A        0x20000000
#define FBC_WB_B        0x40000000
#define FBC_WM_MASK     0x000c0000
#define FBC_WM_SEPARATE 0x000c0000
#define FBC_RB_MASK     0x0000c000
#define FBC_RB_B        0x00008000
/* The enables of the plane groups: 1 is off, 2 all planes, 3 those in a mask */
#define FBC_XE_SHIFT    6
#define FBC_BE_SHIFT    4
#define FBC_GE_SHIFT    2
#define FBC_RE_SHIFT    0
#define FBC_ENABLE_ON   2
#define FBC_ENABLE_MASK 3
#define FBC_RGB_ON      0x0000002a

#define PPC_ACE_MASK    0x000c0000
#define PPC_ACE_DISABLE 0x00040000
#define PPC_ACE_SUB     0x00080000
#define PPC_ACE_ADD     0x000c0000
#define PPC_ABE_MASK    0x0000c000
#define PPC_ABE_ENABLE  0x0000c000
#define PPC_VCE_MASK    0x00003000
#define PPC_VCE_DISABLE 0x00001000
#define PPC_APE_MASK    0x00000c00
#define PPC_APE_ENABLE  0x00000c00
#define PPC_TBE_MASK    0x00000300
#define PPC_TBE_TRANSP  0x00000300
#define PPC_XS_MASK     0x0000000c
#define PPC_XS_WID      0x00000004
#define PPC_XS_CONST    0x0000000c
#define PPC_CS_MASK     0x00000003
#define PPC_CS_CONST    0x00000003

/* what the source and the destination are multiplied with */
#define BLENDC_SF_SHIFT 0
#define BLENDC_DF_SHIFT 2
#define BLEND_ONE       1

#define ROP_EDIT        0x80
#define ROP_NEW         0x03

#define DRAWOP_DOT          0x00
#define DRAWOP_BRLINECAP    0x02
#define DRAWOP_BRLINEOPEN   0x03
#define DRAWOP_POLYGON      0x07
#define DRAWOP_RECTANGLE    0x08
#define DRAWOP_FASTFILL     0x09
#define DRAWOP_BCOPY        0x0a
#define DRAWOP_VSCROLL      0x0b
#define FASTFILL_COLOR_BLK  0x03

/* the DAC's registers, behind an address and a data register */
#define DAC_UCTRL       0x1001
#define DAC_CLUT        0x2000
#define DAC_CLUT_SIZE   0x400
#define DAC_SOVWLUT     0x3100
#define DAC_WTCTRL      0x3150
#define DAC_TMCTRL      0x3151
#define DAC_TCOLORKEY   0x3152
#define DAC_WAMASK      0x3153
/*
 * X.Org's ffb_dac.h has the active overlay table at 0x3210, in the middle of
 * the shadow table here. Only the latter is modelled.
 */
#define DAC_SPWLUT      0x3200
#define DAC_APWLUT      0x3240
#define DAC_WLUT_SIZE   64
#define DAC_TGEN        0x6000
#define DAC_TGVC        0x600f
#define DAC_DID         0x8000
#define DAC_MPSENSE     0x8002
#define DAC_REGS        0x8010

#define UCTRL_ABLANK    0x02
#define UCTRL_OVENAB    0x08
#define UCTRL_WMODE     0x30
#define UCTRL_WM_S4     0x10
#define UCTRL_WM_S8     0x20
#define WTCTRL_TCMD     0x02
#define TGEN_VIDE       0x01

#define WLUT_PTBL_SHIFT 4
#define WLUT_LKUP       0x0100
#define WLUT_PCS_SHIFT  12
#define WLUT_TRUECOLOR  0x4000
#define WLUT_DB         0x8000
#define OVWLUT_TYPE     0x0c00
#define OVWLUT_TRANSP   0x0400

#define DAC_CUR_CTRL    0x100
#define DAC_CUR_COLOR0  0x101
#define DAC_CUR_POS     0x104
#define DAC_CUR_REGS    0x105
#define CUR_CTRL_OFF    0x3
#define CUR_SIZE        64

/* the apertures: which planes, and through the pixel processor or not */
typedef enum {
    AP_8R, AP_8G, AP_8B, AP_8X, AP_24, AP_32, AP_64,
} FFBApertureKind;

typedef struct FFBAperture {
    FFBState *ffb;
    MemoryRegion mr;
    uint8_t kind;
    bool smart;
} FFBAperture;

static const struct {
    const char *name;
    uint32_t base;
    uint32_t size;
    uint8_t kind;
    bool smart;
} ffb_apertures[] = {
    { "ffb.dfb8r", 0x01000000, 0x00400000, AP_8R, false },
    { "ffb.dfb8g", 0x01400000, 0x00400000, AP_8G, false },
    { "ffb.dfb8b", 0x01800000, 0x00400000, AP_8B, false },
    { "ffb.dfb8x", 0x01c00000, 0x00400000, AP_8X, false },
    { "ffb.dfb24", 0x02000000, 0x01000000, AP_24, false },
    { "ffb.dfb32", 0x03000000, 0x01000000, AP_32, false },
    { "ffb.sfb8r", 0x04000000, 0x00400000, AP_8R, true },
    { "ffb.sfb8g", 0x04400000, 0x00400000, AP_8G, true },
    { "ffb.sfb8b", 0x04800000, 0x00400000, AP_8B, true },
    { "ffb.sfb8x", 0x04c00000, 0x00400000, AP_8X, true },
    { "ffb.sfb32", 0x05000000, 0x01000000, AP_32, true },
    { "ffb.sfb64", 0x06000000, 0x02000000, AP_64, true },
};

struct FFBState {
    SysBusDevice parent_obj;

    MemoryRegion card;
    MemoryRegion vram;
    MemoryRegion rom;
    MemoryRegion exp;
    MemoryRegion dac_mr;
    MemoryRegion fbc_mr;
    FFBAperture ap[ARRAY_SIZE(ffb_apertures)];
    QemuConsole *con;
    QEMUTimer *vtimer;
    qemu_irq irq;

    /* A and B with their X planes in the top byte, and the Y and Z planes */
    uint32_t *buf[2];
    uint32_t *yz;

    uint32_t fbc[FFB_FBC_SIZE / 4];
    uint32_t poly_n;        /* a polygon's vertices so far */
    int32_t poly[4];        /* ... the first and the last of them */
    uint32_t dac[DAC_REGS];
    uint32_t ovwlut[4];     /* the active overlay table */
    uint32_t cur_bits[2][CUR_SIZE * 2];
    uint32_t cur[DAC_CUR_REGS - DAC_CUR_CTRL];
    uint32_t dac_addr;
    uint32_t cur_addr;
    uint32_t vint;          /* UCSR_VINT_ON and UCSR_VINT_PEND */

    DECLARE_BITMAP(dirty, FFB_LINES);

    /* for the display only: see ffb_drawn() */
    DECLARE_BITMAP(held, FFB_LINES);    /* new window IDs, but no colors yet */
    DECLARE_BITMAP(rendered, FFB_LINES);
    uint32_t n_held;
    int64_t held_until;
    bool new_wid;           /* what the drawing since the last call did */
    bool new_color;

    uint16_t width;
    uint16_t height;
};

/* what a drawing operation needs of the registers, looked up once */
typedef struct FFBClip {
    int32_t x0, y0, x1, y1; /* the last pixels are in it */
} FFBClip;

typedef struct FFBDraw {
    uint32_t mask[2];       /* the planes that change, by buffer */
    uint32_t fg, bg;
    FFBClip clip;           /* the view clip */
    FFBClip aux[4];         /* more of it, or holes in it */
    uint32_t ace;
    uint8_t rop, xrop;
    bool pattern;
    bool transparent;
    bool blend;
    uint8_t sf, df;
} FFBDraw;

static inline uint32_t fbc_reg(FFBState *s, unsigned reg)
{
    return s->fbc[reg / 4];
}

static void ffb_dirty(FFBState *s, uint32_t y, uint32_t n)
{
    if (y < FFB_LINES) {
        bitmap_set(s->dirty, y, MIN(n, FFB_LINES - y));
    }
}

static void ffb_render(FFBState *s);

/*
 * After drawing. To move a window, Solaris copies the window IDs of all of it,
 * and then the colors. The CPU does that, which takes a card a moment and us a
 * few refreshes: what was there before would show in the wrong colors, such as
 * the index of an 8-bit pixel as a shade of red, and lines of the old and the
 * new place side by side. So the picture as it was before the window IDs stays
 * on the screen until each line with a new one has got colors, or until none
 * did for FFB_HOLD_NS. The guest sees none of this.
 */
static void ffb_drawn(FFBState *s, uint32_t y, uint32_t n)
{
    uint32_t end = MIN((uint64_t)y + n, FFB_LINES);

    if (s->new_color && s->n_held) {
        for (uint32_t i = y; i < end; i++) {
            if (test_and_clear_bit(i, s->held)) {
                s->n_held--;
                s->held_until = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                FFB_HOLD_NS;
            }
        }
    } else if (s->new_wid && !s->new_color) {
        if (!s->n_held) {
            s->held_until = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                            FFB_HOLD_NS;
        }
        for (uint32_t i = y; i < end; i++) {
            s->n_held += !test_and_set_bit(i, s->held);
        }
    }
    s->new_wid = s->new_color = false;
    ffb_dirty(s, y, n);
}

static void ffb_unhold(FFBState *s)
{
    bitmap_zero(s->held, FFB_LINES);
    s->n_held = 0;
}

static void ffb_all_dirty(FFBState *s)
{
    bitmap_fill(s->dirty, FFB_LINES);
}

static uint32_t ffb_rop(uint8_t rop, uint32_t new, uint32_t old)
{
    uint32_t val = 0;

    val |= rop & 1 ? new & old : 0;
    val |= rop & 2 ? new & ~old : 0;
    val |= rop & 4 ? ~new & old : 0;
    val |= rop & 8 ? ~new & ~old : 0;
    return val;
}

static FFBClip ffb_clip(FFBState *s, unsigned reg)
{
    uint32_t min = fbc_reg(s, reg), max = fbc_reg(s, reg + 4);

    return (FFBClip) { min & 0xffff, min >> 16,
                       MIN(max & 0xffff, FFB_STRIDE - 1),
                       MIN(max >> 16, FFB_LINES - 1) };
}

/*
 * The planes of a group that can change. Without the mask it does not matter
 * what that is: Java's blits on Solaris leave it at 0.
 */
static uint32_t ffb_planes(uint32_t fbc, unsigned shift, uint32_t mask)
{
    switch (extract32(fbc, shift, 2)) {
    case FBC_ENABLE_ON:
        return UINT32_MAX;
    case FBC_ENABLE_MASK:
        return mask;
    default:
        return 0;
    }
}

/* The planes that the plane groups' enables and the masks let change */
static void ffb_draw_start(FFBState *s, FFBDraw *d)
{
    uint32_t fbc = fbc_reg(s, FBC_FBC);
    uint32_t ppc = fbc_reg(s, FBC_PPC);
    uint32_t rop = fbc_reg(s, FBC_ROP);
    uint32_t pmask = fbc_reg(s, FBC_PMASK);
    uint32_t xpmask = fbc_reg(s, FBC_XPMASK);
    uint32_t rgb, x;

    rgb = ffb_planes(fbc, FBC_RE_SHIFT, pmask) & 0x0000ff;
    rgb |= ffb_planes(fbc, FBC_GE_SHIFT, pmask) & 0x00ff00;
    rgb |= ffb_planes(fbc, FBC_BE_SHIFT, pmask) & 0xff0000;
    x = ffb_planes(fbc, FBC_XE_SHIFT, xpmask) << 24;
    d->mask[0] = fbc & FBC_WB_A ? rgb | x : 0;
    if ((fbc & FBC_WM_MASK) == FBC_WM_SEPARATE) {
        /* B's are the window ID, which has a mask of its own */
        x = ffb_planes(fbc, FBC_XE_SHIFT, fbc_reg(s, FBC_WIDPMASK)) << 24;
    }
    d->mask[1] = fbc & FBC_WB_B ? rgb | x : 0;

    d->fg = fbc_reg(s, FBC_FG);
    d->bg = fbc_reg(s, FBC_BG);
    if ((ppc & PPC_XS_MASK) == PPC_XS_WID) {
        x = fbc_reg(s, FBC_WID) << 24;
        d->fg = (d->fg & 0xffffff) | x;
        d->bg = (d->bg & 0xffffff) | x;
    }
    d->rop = rop & 0xf;
    d->xrop = (rop >> 8) & 0xf;
    d->pattern = (ppc & PPC_APE_MASK) == PPC_APE_ENABLE;
    d->transparent = (ppc & PPC_TBE_MASK) == PPC_TBE_TRANSP;
    d->blend = (ppc & PPC_ABE_MASK) == PPC_ABE_ENABLE;
    d->sf = extract32(fbc_reg(s, FBC_BLENDC), BLENDC_SF_SHIFT, 2);
    d->df = extract32(fbc_reg(s, FBC_BLENDC), BLENDC_DF_SHIFT, 2);

    d->clip = (FFBClip) { 0, 0, FFB_STRIDE - 1, FFB_LINES - 1 };
    d->ace = PPC_ACE_DISABLE;
    if ((ppc & PPC_VCE_MASK) > PPC_VCE_DISABLE) {
        d->clip = ffb_clip(s, FBC_VCLIPMIN);
        d->ace = ppc & PPC_ACE_MASK;
        if (d->ace > PPC_ACE_DISABLE) {
            for (int i = 0; i < ARRAY_SIZE(d->aux); i++) {
                d->aux[i] = ffb_clip(s, FBC_CLIP0MIN + i * 8);
            }
        }
    }
}

/* The factors: 0, 1, and one each with the alpha of the source, 0xff being 1 */
static uint32_t ffb_blend(const FFBDraw *d, uint32_t new, uint32_t old)
{
    uint32_t a = new >> 24;
    uint32_t sf = d->sf <= BLEND_ONE ? d->sf * 255 : d->sf == 2 ? 255 - a : a;
    uint32_t df = d->df <= BLEND_ONE ? d->df * 255 : d->df == 2 ? 255 - a : a;
    uint32_t val = new & 0xff000000;

    for (int i = 0; i < 24; i += 8) {
        uint32_t c = extract32(new, i, 8) * sf + extract32(old, i, 8) * df;

        val |= MIN((c + 127) / 255, 255) << i;
    }
    return val;
}

static inline void ffb_put(FFBState *s, const FFBDraw *d, uint32_t i,
                           uint32_t val)
{
    for (int b = 0; b < 2; b++) {
        uint32_t mask = d->mask[b];
        uint32_t old, new;

        if (!mask) {
            continue;
        }
        old = s->buf[b][i];
        new = d->blend ? ffb_blend(d, val, old) : val;
        if (d->rop != ROP_NEW || d->xrop != ROP_NEW) {
            new = (ffb_rop(d->rop, new, old) & 0xffffff) |
                  (ffb_rop(d->xrop, new, old) & 0xff000000);
        }
        new = (old & ~mask) | (new & mask);
        /* B's X planes are the window ID, if the DAC has 8 bits of it */
        if (b == 0 || (mask & 0xffffff)) {
            s->new_color = true;
        } else if (new != old && !s->new_wid &&
                   (s->dac[DAC_UCTRL] & UCTRL_WMODE) == UCTRL_WM_S8) {
            s->new_wid = true;
            if (!s->n_held) {
                ffb_render(s);
            }
        }
        s->buf[b][i] = new;
    }
}

static inline bool ffb_in_clip(const FFBClip *c, int32_t x, int32_t y)
{
    return x >= c->x0 && x <= c->x1 && y >= c->y0 && y <= c->y1;
}

/* A region is the view clip with four rectangles added, or taken out */
static bool ffb_clipped(const FFBDraw *d, int32_t x, int32_t y)
{
    bool in = ffb_in_clip(&d->clip, x, y);

    if (d->ace > PPC_ACE_DISABLE && in == (d->ace == PPC_ACE_SUB)) {
        for (int i = 0; i < ARRAY_SIZE(d->aux); i++) {
            if (ffb_in_clip(&d->aux[i], x, y)) {
                return in;
            }
        }
    }
    return !in;
}

/* A pixel in the foreground colour, or as the area pattern has it */
static void ffb_plot(FFBState *s, const FFBDraw *d, int32_t x, int32_t y)
{
    uint32_t val = d->fg;

    if (ffb_clipped(d, x, y)) {
        return;
    }
    if (d->pattern &&
        !(fbc_reg(s, FBC_PATTERN + (y & 31) * 4) & (0x80000000U >> (x & 31)))) {
        if (d->transparent) {
            return;
        }
        val = d->bg;
    }
    ffb_put(s, d, y * FFB_STRIDE + x, val);
}

static void ffb_rectangle(FFBState *s, int32_t x, int32_t y, uint32_t w,
                          uint32_t h)
{
    FFBDraw d;
    int32_t x1, y1;

    ffb_draw_start(s, &d);
    x1 = MIN((int64_t)x + w, FFB_STRIDE);
    y1 = MIN((int64_t)y + h, FFB_LINES);
    x = MAX(x, 0);
    y = MAX(y, 0);
    if (x >= x1 || y >= y1) {
        return;
    }
    for (int32_t j = y; j < y1; j++) {
        for (int32_t i = x; i < x1; i++) {
            ffb_plot(s, &d, i, j);
        }
    }
    ffb_drawn(s, y, y1 - y);
}

static void ffb_line(FFBState *s, int32_t x0, int32_t y0, int32_t x1,
                     int32_t y1, bool cap)
{
    FFBDraw d;
    int32_t dx = ABS(x1 - x0), dy = -ABS(y1 - y0);
    int32_t sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int32_t err = dx + dy;
    int32_t top = MIN(y0, y1), end = MAX(y0, y1) + 1;

    ffb_draw_start(s, &d);
    while (x0 != x1 || y0 != y1) {
        int32_t e2 = 2 * err;

        ffb_plot(s, &d, x0, y0);
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
    if (cap) {
        ffb_plot(s, &d, x1, y1);
    }
    if (end > 0) {
        ffb_drawn(s, MAX(top, 0), end - MAX(top, 0));
    }
}

/* A copy from the read buffer, in the order that keeps an overlap whole */
static void ffb_copy(FFBState *s, int32_t sx, int32_t sy, int32_t dx,
                     int32_t dy, uint32_t w, uint32_t h)
{
    uint32_t *src = s->buf[(fbc_reg(s, FBC_FBC) & FBC_RB_MASK) == FBC_RB_B];
    bool back = dy > sy || (dy == sy && dx > sx);
    FFBDraw d;

    ffb_draw_start(s, &d);
    /* the ROP is "old": the source, which is the old pixel at (sx, sy) */
    d.rop = d.xrop = ROP_NEW;
    d.blend = false;
    w = MIN(w, FFB_STRIDE);
    h = MIN(h, FFB_LINES);
    for (uint32_t n = 0; n < h; n++) {
        int32_t j = back ? h - 1 - n : n;

        if (sy + j < 0 || sy + j >= FFB_LINES) {
            continue;
        }
        for (uint32_t m = 0; m < w; m++) {
            int32_t i = back ? w - 1 - m : m;
            uint32_t from, val;

            if (sx + i < 0 || sx + i >= FFB_STRIDE ||
                ffb_clipped(&d, dx + i, dy + j)) {
                continue;
            }
            from = (sy + j) * FFB_STRIDE + sx + i;
            val = src[from];
            ffb_put(s, &d, (dy + j) * FFB_STRIDE + dx + i, val);
        }
    }
    if (dy + (int32_t)h > 0) {
        ffb_drawn(s, MAX(dy, 0), dy + (int32_t)h - MAX(dy, 0));
    }
}

static void ffb_font(FFBState *s, uint32_t bits)
{
    uint32_t xy = fbc_reg(s, FBC_FONTXY);
    uint32_t inc = fbc_reg(s, FBC_FONTINC);
    uint32_t w = MIN(fbc_reg(s, FBC_FONTW) & 0x3f, 32);
    int32_t x = xy & 0xffff, y = xy >> 16;
    FFBDraw d;

    ffb_draw_start(s, &d);
    for (uint32_t i = 0; i < w; i++) {
        bool set = bits & (0x80000000U >> i);

        if ((set || !d.transparent) && !ffb_clipped(&d, x + i, y)) {
            ffb_put(s, &d, y * FFB_STRIDE + x + i, set ? d.fg : d.bg);
        }
    }
    ffb_drawn(s, y, 1);
    s->fbc[FBC_FONTXY / 4] = (((xy >> 16) + (inc >> 16)) << 16) |
                             ((xy + inc) & 0xffff);
}

/* Where the edge from A to B crosses line Y: the first pixel at or after it */
static int32_t ffb_edge(const int32_t *a, const int32_t *b, int32_t y)
{
    int64_t num, den;

    if (a[1] > b[1]) {
        const int32_t *t = a;
        a = b;
        b = t;
    }
    den = b[1] - a[1];
    num = (int64_t)(b[0] - a[0]) * (y - a[1]);
    return a[0] + (num >= 0 ? (num + den - 1) / den : -(-num / den));
}

/* Pixels on the left and top edges are in it, on the right and bottom not */
static void ffb_triangle(FFBState *s, const int32_t *a, const int32_t *b,
                         const int32_t *c)
{
    const int32_t *v[] = { a, b, c, a };
    int32_t y0 = MAX(MIN(MIN(a[1], b[1]), c[1]), 0);
    int32_t y1 = MIN(MAX(MAX(a[1], b[1]), c[1]), FFB_LINES);
    FFBDraw d;

    if (y0 >= y1) {
        return;
    }
    ffb_draw_start(s, &d);
    for (int32_t y = y0; y < y1; y++) {
        int32_t x0 = INT32_MAX, x1 = INT32_MIN;

        for (int i = 0; i < 3; i++) {
            if ((v[i][1] <= y) != (v[i + 1][1] <= y)) {
                int32_t x = ffb_edge(v[i], v[i + 1], y);

                x0 = MIN(x0, x);
                x1 = MAX(x1, x);
            }
        }
        for (int32_t x = MAX(x0, 0); x < MIN(x1, FFB_STRIDE); x++) {
            ffb_plot(s, &d, x, y);
        }
    }
    ffb_drawn(s, y0, y1 - y0);
}

/* A polygon's next vertex: with the first and the last one, a triangle */
static void ffb_vertex(FFBState *s, int32_t x, int32_t y)
{
    int32_t v[2] = { x, y };

    if (ABS((int64_t)x) >= 0x8000 || ABS((int64_t)y) >= 0x8000) {
        return;
    }
    if (s->poly_n == 0) {
        memcpy(s->poly, v, sizeof(v));
    } else if (s->poly_n > 1) {
        ffb_triangle(s, s->poly, s->poly + 2, v);
    }
    memcpy(s->poly + 2, v, sizeof(v));
    s->poly_n = MIN(s->poly_n + 1, 2);
}

/*
 * The write of the width starts the operation. For a fast fill that is BX, as
 * Solaris has it. The size counts from the start of the block of 8 by 4 pixels
 * that DX and DY are in; BY has the kind of fill, one of which loads the colour only.
 */
static void ffb_draw(FFBState *s)
{
    int32_t by = fbc_reg(s, FBC_BY), bx = fbc_reg(s, FBC_BX);
    int32_t dy = fbc_reg(s, FBC_DY), dx = fbc_reg(s, FBC_DX);
    int32_t bh = fbc_reg(s, FBC_BH), bw = fbc_reg(s, FBC_BW);
    uint32_t op = fbc_reg(s, FBC_DRAWOP) & 0xf;

    trace_sun_ffb_draw(op, bx, by, dx, dy, bw, bh);
    switch (op) {
    case DRAWOP_DOT:
        ffb_rectangle(s, bw, bh, 1, 1);
        break;
    case DRAWOP_BRLINECAP:
    case DRAWOP_BRLINEOPEN:
        if (MAX(MAX(ABS(bx), ABS(by)), MAX(ABS(bw), ABS(bh))) < 0x8000) {
            ffb_line(s, bx, by, bw, bh, op == DRAWOP_BRLINECAP);
        }
        /* the next line of a polyline starts here: only its end is written */
        s->fbc[FBC_BY / 4] = bh;
        s->fbc[FBC_BX / 4] = bw;
        break;
    case DRAWOP_POLYGON:
        ffb_vertex(s, bw, bh);
        break;
    case DRAWOP_RECTANGLE:
        ffb_rectangle(s, bx, by, bw, bh);
        break;
    case DRAWOP_FASTFILL:
        if (by != FASTFILL_COLOR_BLK) {
            ffb_rectangle(s, dx, dy, bx - (dx & 7), bh - (dy & 3));
        }
        break;
    case DRAWOP_BCOPY:
    case DRAWOP_VSCROLL:
        ffb_copy(s, bx, by, dx, dy, bw, bh);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sun-ffb: drawing operation %u\n", op);
        break;
    }
}

/* A field of these registers with no bit set stays as it was */
static uint32_t ffb_merge(uint32_t old, uint32_t val, const uint32_t *fields)
{
    for (; *fields; fields++) {
        if (val & *fields) {
            old = (old & ~*fields) | (val & *fields);
        }
    }
    return old;
}

/*
 * Write buffer C, which is not modelled, is a field apart from A and B. For a
 * process that maps the card Solaris loads registers that are all 0, and
 * writes C and then 0 here: A has to stay, for a program that only uses the
 * dumb apertures, as SunPC does.
 */
static const uint32_t ffb_fbc_fields[] = {
    0x80000000, 0x60000000, 0x00300000, 0x000c0000, 0x0000c000, 0x00003000,
    0x00000c00, 0x00000300, 0x000000c0, 0x00000030, 0x0000000c, 0x00000003, 0
};

static const uint32_t ffb_ppc_fields[] = {
    0x00c00000, 0x000c0000, 0x00030000, 0x0000c000, 0x00003000, 0x00000c00,
    0x00000300, 0x000000c0, 0x00000030, 0x0000000c, 0x00000003, 0
};

static uint64_t ffb_fbc_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t val;

    switch (addr) {
    case FBC_DEVID:
        val = FFB_FBC_ID;
        break;
    case FBC_UCSR:
    case FBC_KREGS + FBC_UCSR:
        /* never busy, and no error */
        val = FFB_FIFO_FREE | s->vint;
        break;
    default:
        val = s->fbc[addr / 4];
        break;
    }
    trace_sun_ffb_fbc_read(addr, val);
    return val;
}

/* Wake up at the next retrace, but only while the guest wants to know of it */
static void ffb_vtimer_arm(FFBState *s)
{
    int64_t period = NANOSECONDS_PER_SECOND / FFB_VFREQ;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    timer_mod(s->vtimer, now - now % period + period);
}

static void ffb_vtimer_cb(void *opaque)
{
    FFBState *s = opaque;

    if (s->vint & UCSR_VINT_ON) {
        trace_sun_ffb_retrace();
        s->vint |= UCSR_VINT_PEND;
        qemu_irq_pulse(s->irq);
        ffb_vtimer_arm(s);
    }
}

static void ffb_ucsr_write(FFBState *s, uint32_t val)
{
    switch (val & UCSR_VINT_MASK) {
    case UCSR_VINT_OFF:
        s->vint = 0;
        timer_del(s->vtimer);
        break;
    case UCSR_VINT_ON:
        if (!(s->vint & UCSR_VINT_ON)) {
            s->vint = UCSR_VINT_ON;
            ffb_vtimer_arm(s);
        }
        break;
    default:
        break;
    }
}

static void ffb_fbc_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    FFBState *s = opaque;
    uint32_t *reg = &s->fbc[addr / 4];

    trace_sun_ffb_fbc_write(addr, val);
    switch (addr) {
    case FBC_FBC:
        *reg = ffb_merge(*reg, val, ffb_fbc_fields);
        break;
    case FBC_PPC:
        *reg = ffb_merge(*reg, val, ffb_ppc_fields);
        break;
    case FBC_ROP:
        for (int i = 0; i < 24; i += 8) {
            if (val & (ROP_EDIT << i)) {
                *reg = deposit32(*reg, i, 8, val >> i);
            }
        }
        break;
    case FBC_DRAWOP:
        *reg = val;
        s->poly_n = 0;
        break;
    case FBC_EBX:
        *reg = val;
        if ((fbc_reg(s, FBC_DRAWOP) & 0xf) == DRAWOP_POLYGON) {
            ffb_vertex(s, val, fbc_reg(s, FBC_EBY));
            s->poly_n = 0;
        }
        break;
    case FBC_BX:
        *reg = val;
        if ((fbc_reg(s, FBC_DRAWOP) & 0xf) == DRAWOP_POLYGON) {
            ffb_vertex(s, val, fbc_reg(s, FBC_BY));
        }
        if ((fbc_reg(s, FBC_DRAWOP) & 0xf) == DRAWOP_FASTFILL) {
            ffb_draw(s);
        }
        break;
    case FBC_BW:
        *reg = val;
        if ((fbc_reg(s, FBC_DRAWOP) & 0xf) != DRAWOP_FASTFILL) {
            ffb_draw(s);
        }
        break;
    case FBC_FONT:
        *reg = val;
        ffb_font(s, val);
        break;
    case FBC_UCSR:
    case FBC_KREGS + FBC_UCSR:
        ffb_ucsr_write(s, val);
        break;
    default:
        *reg = val;
        break;
    }
}

static const MemoryRegionOps ffb_fbc_ops = {
    .read = ffb_fbc_read,
    .write = ffb_fbc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    /* a pair of registers, such as BH and BW, goes in 8 bytes: in order */
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static uint32_t ffb_dac_reg_read(FFBState *s, uint32_t reg)
{
    int64_t us;

    switch (reg) {
    case DAC_DID:
        return FFB_DAC_ID;
    case DAC_MPSENSE:
        /* no monitor pulls the DDC lines down */
        return 3;
    case DAC_TGVC:
        /* the line, at 76 Hz, for who waits for the vertical blank */
        us = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) % 13157;
        return us * (s->height + 42) / 13157;
    default:
        return reg < DAC_REGS ? s->dac[reg] : 0;
    }
}

static void ffb_dac_reg_write(FFBState *s, uint32_t reg, uint32_t val)
{
    if (reg >= DAC_REGS || reg == DAC_DID) {
        return;
    }
    if (reg == DAC_WTCTRL) {
        /* the shadow tables become the active ones, at once */
        if (val & WTCTRL_TCMD) {
            memcpy(s->ovwlut, &s->dac[DAC_SOVWLUT], sizeof(s->ovwlut));
            memcpy(&s->dac[DAC_APWLUT], &s->dac[DAC_SPWLUT],
                   DAC_WLUT_SIZE * sizeof(uint32_t));
        }
        val = 0;
    }
    s->dac[reg] = val;
    ffb_all_dirty(s);
}

static void ffb_cursor_dirty(FFBState *s)
{
    int32_t y = sextract32(s->cur[DAC_CUR_POS - DAC_CUR_CTRL], 16, 16);

    if (y > -CUR_SIZE) {
        ffb_dirty(s, MAX(y, 0), CUR_SIZE);
    }
}

static uint32_t ffb_cur_reg_read(FFBState *s, uint32_t reg)
{
    if (reg < 2 * CUR_SIZE * 2) {
        return s->cur_bits[reg / (CUR_SIZE * 2)][reg % (CUR_SIZE * 2)];
    }
    if (reg >= DAC_CUR_CTRL && reg < DAC_CUR_REGS) {
        return s->cur[reg - DAC_CUR_CTRL];
    }
    return 0;
}

static void ffb_cur_reg_write(FFBState *s, uint32_t reg, uint32_t val)
{
    ffb_cursor_dirty(s);
    if (reg < 2 * CUR_SIZE * 2) {
        s->cur_bits[reg / (CUR_SIZE * 2)][reg % (CUR_SIZE * 2)] = val;
    } else if (reg >= DAC_CUR_CTRL && reg < DAC_CUR_REGS) {
        s->cur[reg - DAC_CUR_CTRL] = val;
    }
    ffb_cursor_dirty(s);
}

/* An address and a data register for each half; the address counts up */
static uint64_t ffb_dac_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBState *s = opaque;
    uint32_t val = 0;

    switch (addr) {
    case 0x0:
        val = s->dac_addr;
        break;
    case 0x4:
        val = ffb_dac_reg_read(s, s->dac_addr);
        trace_sun_ffb_dac_read(s->dac_addr, val);
        s->dac_addr = (s->dac_addr + 1) & 0xffff;
        break;
    case 0x8:
        val = s->cur_addr;
        break;
    case 0xc:
        val = ffb_cur_reg_read(s, s->cur_addr);
        s->cur_addr = (s->cur_addr + 1) & 0xffff;
        break;
    }
    return val;
}

static void ffb_dac_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    FFBState *s = opaque;

    switch (addr) {
    case 0x0:
        s->dac_addr = val & 0xffff;
        break;
    case 0x4:
        trace_sun_ffb_dac_write(s->dac_addr, val);
        ffb_dac_reg_write(s, s->dac_addr, val);
        s->dac_addr = (s->dac_addr + 1) & 0xffff;
        break;
    case 0x8:
        s->cur_addr = val & 0xffff;
        break;
    case 0xc:
        trace_sun_ffb_cur_write(s->cur_addr, val);
        ffb_cur_reg_write(s, s->cur_addr, val);
        s->cur_addr = (s->cur_addr + 1) & 0xffff;
        break;
    }
}

static const MemoryRegionOps ffb_dac_ops = {
    .read = ffb_dac_read,
    .write = ffb_dac_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

/* The board type is on the expansion bus: straps, in every byte */
static uint64_t ffb_exp_read(void *opaque, hwaddr addr, unsigned size)
{
    return FFB_BOARD_TYPE * 0x01010101U;
}

static void ffb_exp_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
}

static const MemoryRegionOps ffb_exp_ops = {
    .read = ffb_exp_read,
    .write = ffb_exp_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.max_access_size = 4,
};

static uint32_t *ffb_read_buffer(FFBState *s)
{
    return s->buf[(fbc_reg(s, FBC_FBC) & FBC_RB_MASK) == FBC_RB_B];
}

static uint32_t ffb_pixel(FFBState *s, uint32_t i)
{
    return ffb_read_buffer(s)[i];
}

static uint64_t ffb_ap_read(void *opaque, hwaddr addr, unsigned size)
{
    FFBAperture *ap = opaque;
    FFBState *s = ap->ffb;
    uint64_t val = 0;

    for (unsigned n = 0; n < size; n++, addr++) {
        uint32_t byte;

        switch (ap->kind) {
        case AP_8R:
        case AP_8G:
        case AP_8B:
        case AP_8X:
            byte = ffb_pixel(s, addr) >> ((ap->kind - AP_8R) * 8);
            break;
        case AP_64:
            byte = (addr & 4 ? ffb_pixel(s, addr / 8) : s->yz[addr / 8]) >>
                   ((3 - (addr & 3)) * 8);
            break;
        default:
            byte = ffb_pixel(s, addr / 4) >> ((3 - (addr & 3)) * 8);
            break;
        }
        val = (val << 8) | (byte & 0xff);
    }
    return val;
}

/*
 * The "dumb" apertures write the planes they are for to the buffers that the
 * FBC register has as targets. The "smart" ones go through the pixel
 * processor: the window ID, the plane masks, the ROP and the clipping.
 */
static void ffb_ap_put(FFBAperture *ap, FFBDraw *d, uint32_t i, uint32_t val,
                       uint32_t planes)
{
    FFBState *s = ap->ffb;
    FFBDraw p = *d;
    uint32_t ppc = fbc_reg(s, FBC_PPC);

    if (ap->smart) {
        if (ffb_clipped(d, i % FFB_STRIDE, i / FFB_STRIDE)) {
            return;
        }
        if ((ppc & PPC_CS_MASK) == PPC_CS_CONST) {
            val = (val & 0xff000000) | (d->fg & 0xffffff);
        }
        if ((ppc & PPC_XS_MASK) == PPC_XS_WID ||
            (ppc & PPC_XS_MASK) == PPC_XS_CONST) {
            val = (val & 0xffffff) | (d->fg & 0xff000000);
            /* these planes come with any pixel, whatever the aperture */
            planes |= 0xff000000;
        }
        p.mask[0] &= planes;
        p.mask[1] &= planes;
    } else {
        uint32_t fbc = fbc_reg(s, FBC_FBC);

        p.rop = p.xrop = ROP_NEW;
        p.blend = false;
        p.mask[0] = fbc & FBC_WB_A ? planes : 0;
        p.mask[1] = fbc & FBC_WB_B ? planes : 0;
    }
    ffb_put(s, &p, i, val);
}

static void ffb_ap_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    FFBAperture *ap = opaque;
    FFBState *s = ap->ffb;
    unsigned bpp = ap->kind == AP_64 ? 8 : ap->kind >= AP_24 ? 4 : 1;
    uint32_t i = addr / bpp;
    FFBDraw d;

    ffb_draw_start(s, &d);
    if (bpp == 1) {
        for (unsigned n = 0; n < size; n++) {
            uint32_t byte = extract64(val, (size - 1 - n) * 8, 8);

            /* the byte is the source of each colour, one of which changes */
            ffb_ap_put(ap, &d, i + n, byte * 0x01010101U,
                       0xffU << ((ap->kind - AP_8R) * 8));
        }
    } else {
        /* the bytes from addr on, each in the plane group it is for */
        for (unsigned n = 0; n < size; ) {
            unsigned word = (addr + n) & 3;
            unsigned len = MIN(4 - word, size - n);
            uint32_t part = extract64(val, (size - n - len) * 8, len * 8);
            unsigned shift = (4 - word - len) * 8;
            uint32_t planes = MAKE_64BIT_MASK(shift, len * 8);

            i = (addr + n) / bpp;
            part <<= shift;
            if (ap->kind == AP_64 && !((addr + n) & 4)) {
                s->yz[i] = (s->yz[i] & ~planes) | part;
            } else {
                if (ap->kind == AP_24) {
                    planes &= 0xffffff;
                }
                ffb_ap_put(ap, &d, i, part, planes);
            }
            n += len;
        }
    }
    ffb_drawn(s, addr / bpp / FFB_STRIDE, 1);
}

static const MemoryRegionOps ffb_ap_ops = {
    .read = ffb_ap_read,
    .write = ffb_ap_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 8,
};

/* What the DAC makes of a pixel: x8b8g8r8, as the planes have it */
static uint32_t ffb_dac_pixel(FFBState *s, uint32_t i, uint32_t mode)
{
    uint32_t x = s->buf[0][i] >> 24;
    uint32_t wid, wlut, pix, idx;
    const uint32_t *clut;

    switch (mode & UCTRL_WMODE) {
    case UCTRL_WM_S8:
        wid = s->buf[1][i] >> 24;
        break;
    case UCTRL_WM_S4:
        wid = x >> 4;
        x &= 0xf;
        break;
    default:
        wid = x;
        break;
    }
    if ((mode & UCTRL_OVENAB) && (mode & UCTRL_WMODE)) {
        /* the top bits of the window ID */
        uint32_t ov = s->ovwlut[(wid >> 6) & (s->dac[DAC_WAMASK] >> 8) & 3];
        bool clear = ((x ^ s->dac[DAC_TCOLORKEY]) & s->dac[DAC_TMCTRL] &
                      0xff) == 0;

        if ((ov & OVWLUT_TYPE) &&
            !((ov & OVWLUT_TYPE) == OVWLUT_TRANSP && clear)) {
            return s->dac[DAC_CLUT + ((ov >> WLUT_PTBL_SHIFT) & 3) * 256 + x];
        }
    }

    wlut = s->dac[DAC_APWLUT + (wid & s->dac[DAC_WAMASK] & 0x3f)];
    pix = s->buf[!!(wlut & WLUT_DB)][i];
    clut = &s->dac[DAC_CLUT + ((wlut >> WLUT_PTBL_SHIFT) & 3) * 256];
    if (wlut & WLUT_TRUECOLOR) {
        if (!(wlut & WLUT_LKUP)) {
            return pix;
        }
        return (clut[pix & 0xff] & 0x0000ff) |
               (clut[(pix >> 8) & 0xff] & 0x00ff00) |
               (clut[(pix >> 16) & 0xff] & 0xff0000);
    }
    switch ((wlut >> WLUT_PCS_SHIFT) & 3) {
    case 0:
        idx = x;
        break;
    case 1:
        idx = pix & 0xff;
        break;
    case 2:
        idx = (pix >> 8) & 0xff;
        break;
    default:
        idx = (pix >> 16) & 0xff;
        break;
    }
    return wlut & WLUT_LKUP ? clut[idx] : idx * 0x010101;
}

static void ffb_draw_cursor(FFBState *s, uint32_t *line, int32_t y)
{
    uint32_t ctrl = s->cur[0];
    uint32_t pos = s->cur[DAC_CUR_POS - DAC_CUR_CTRL];
    int32_t cx = sextract32(pos, 0, 16);
    int32_t row = y - sextract32(pos, 16, 16);

    if ((ctrl & CUR_CTRL_OFF) == CUR_CTRL_OFF || row < 0 || row >= CUR_SIZE) {
        return;
    }
    for (int i = 0; i < CUR_SIZE; i++) {
        uint32_t bit = 0x80000000U >> (i & 31);
        unsigned word = row * 2 + i / 32;
        unsigned c = 0;
        uint32_t rgb;

        c |= !(ctrl & 1) && (s->cur_bits[0][word] & bit) ? 1 : 0;
        c |= !(ctrl & 2) && (s->cur_bits[1][word] & bit) ? 2 : 0;
        if (!c || cx + i < 0 || cx + i >= s->width) {
            continue;
        }
        /* plane 1 is the mask: alone it is color 1, with plane 0 color 2 */
        rgb = s->cur[DAC_CUR_COLOR0 - DAC_CUR_CTRL + c - 1];
        line[cx + i] = rgb_to_pixel32(rgb & 0xff, (rgb >> 8) & 0xff,
                                      (rgb >> 16) & 0xff);
    }
}

/* Bring the surface up to date; ffb_update_display() tells the console */
static void ffb_render(FFBState *s)
{
    DisplaySurface *surface = qemu_console_surface(s->con);
    uint32_t mode = s->dac[DAC_UCTRL];
    bool on = (s->dac[DAC_TGEN] & TGEN_VIDE) && !(mode & UCTRL_ABLANK);

    if (surface_width(surface) != s->width ||
        surface_height(surface) != s->height) {
        return;
    }
    for (int y = find_first_bit(s->dirty, s->height); y < s->height;
         y = find_next_bit(s->dirty, s->height, y + 1)) {
        uint32_t *line = surface_data(surface) + y * surface_stride(surface);

        clear_bit(y, s->dirty);
        set_bit(y, s->rendered);
        for (int x = 0; x < s->width; x++) {
            uint32_t p = on ? ffb_dac_pixel(s, y * FFB_STRIDE + x, mode) : 0;

            line[x] = rgb_to_pixel32(p & 0xff, (p >> 8) & 0xff,
                                     (p >> 16) & 0xff);
        }
        if (on) {
            ffb_draw_cursor(s, line, y);
        }
    }
}

static bool ffb_update_display(void *opaque)
{
    FFBState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    int y, end;

    if (surface_width(surface) != s->width ||
        surface_height(surface) != s->height) {
        qemu_console_resize(s->con, s->width, s->height);
        ffb_all_dirty(s);
        ffb_unhold(s);
    }
    if (s->n_held &&
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= s->held_until) {
        ffb_unhold(s);
    }
    if (!s->n_held) {
        ffb_render(s);
    }
    for (y = find_first_bit(s->rendered, s->height); y < s->height;
         y = find_next_bit(s->rendered, s->height, end)) {
        end = find_next_zero_bit(s->rendered, s->height, y);
        qemu_console_update(s->con, 0, y, s->width, end - y);
    }
    bitmap_zero(s->rendered, FFB_LINES);
    return true;
}

static void ffb_invalidate_display(void *opaque)
{
    FFBState *s = opaque;

    ffb_all_dirty(s);
    /* the surface has the picture, if it waits for colors */
    bitmap_fill(s->rendered, FFB_LINES);
}

static const GraphicHwOps ffb_gfx_ops = {
    .invalidate = ffb_invalidate_display,
    .gfx_update = ffb_update_display,
};

static void ffb_reset(DeviceState *dev)
{
    FFBState *s = SUN_FFB(dev);

    memset(s->fbc, 0, sizeof(s->fbc));
    memset(s->dac, 0, sizeof(s->dac));
    memset(s->ovwlut, 0, sizeof(s->ovwlut));
    memset(s->cur, 0, sizeof(s->cur));
    memset(s->cur_bits, 0, sizeof(s->cur_bits));
    s->dac_addr = 0;
    s->cur_addr = 0;
    s->vint = 0;
    timer_del(s->vtimer);
    s->cur[0] = CUR_CTRL_OFF;
    s->dac[DAC_WAMASK] = 0x3f;
    s->dac[DAC_UCTRL] = 0x300;      /* the manufacturing revision */
    s->fbc[FBC_FBC / 4] = FBC_WB_A | 0x00004000 | FBC_RGB_ON;
    s->fbc[FBC_PPC / 4] = 0x00800000 | PPC_VCE_DISABLE | PPC_CS_CONST;
    s->fbc[FBC_ROP / 4] = 0x838383;
    s->fbc[FBC_PMASK / 4] = 0xffffffff;
    s->fbc[FBC_XPMASK / 4] = 0xff;
    s->fbc[FBC_WIDPMASK / 4] = 0xff;
    /* two buffers with a Z buffer, for 1280x1024 */
    s->fbc[FBC_FBCFG0 / 4] = 0x20;
    memcpy(&s->fbc[(FBC_KREGS + FBC_FBCFG0) / 4], &s->fbc[FBC_FBCFG0 / 4], 4);
    ffb_unhold(s);
    s->new_wid = s->new_color = false;
    ffb_all_dirty(s);
}

static void ffb_realize(DeviceState *dev, Error **errp)
{
    FFBState *s = SUN_FFB(dev);
    Object *obj = OBJECT(dev);
    g_autofree char *fcode = NULL;

    if (s->width > FFB_STRIDE || s->height > FFB_LINES || s->width < 640 ||
        s->height < 480) {
        error_setg(errp, "sun-ffb: %ux%u is not a size it has",
                   s->width, s->height);
        return;
    }

    /* the CPU never sees this: the apertures are ways into it */
    if (!memory_region_init_ram(&s->vram, obj, "ffb.vram",
                                3 * FFB_PIXELS * sizeof(uint32_t), errp)) {
        return;
    }
    s->buf[0] = memory_region_get_ram_ptr(&s->vram);
    s->buf[1] = s->buf[0] + FFB_PIXELS;
    s->yz = s->buf[1] + FFB_PIXELS;

    memory_region_init(&s->card, obj, "ffb", FFB_SIZE);
    if (!memory_region_init_rom(&s->rom, obj, "ffb.prom", FFB_ROM_SIZE,
                                errp)) {
        return;
    }
    memory_region_add_subregion(&s->card, 0, &s->rom);
    fcode = qemu_find_file(QEMU_FILE_TYPE_BIOS, FFB_ROM_FILE);
    if (!fcode || load_image_mr(fcode, &s->rom) < 0) {
        warn_report("sun-ffb: could not load '%s': OpenBoot will not see "
                    "the card", FFB_ROM_FILE);
    }

    memory_region_init_io(&s->exp, obj, &ffb_exp_ops, s, "ffb.exp", 0x1000);
    memory_region_add_subregion(&s->card, FFB_EXP_BASE, &s->exp);
    memory_region_init_io(&s->dac_mr, obj, &ffb_dac_ops, s, "ffb.dac", 0x10);
    memory_region_add_subregion(&s->card, FFB_DAC_BASE, &s->dac_mr);
    memory_region_init_io(&s->fbc_mr, obj, &ffb_fbc_ops, s, "ffb.fbc",
                          FFB_FBC_SIZE);
    memory_region_add_subregion(&s->card, FFB_FBC_BASE, &s->fbc_mr);

    for (int i = 0; i < ARRAY_SIZE(ffb_apertures); i++) {
        FFBAperture *ap = &s->ap[i];

        ap->ffb = s;
        ap->kind = ffb_apertures[i].kind;
        ap->smart = ffb_apertures[i].smart;
        memory_region_init_io(&ap->mr, obj, &ffb_ap_ops, ap,
                              ffb_apertures[i].name, ffb_apertures[i].size);
        memory_region_add_subregion(&s->card, ffb_apertures[i].base, &ap->mr);
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->card);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    s->vtimer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ffb_vtimer_cb, s);

    s->con = qemu_graphic_console_create(dev, 0, &ffb_gfx_ops, s);
    qemu_console_resize(s->con, s->width, s->height);
}

static int ffb_post_load(void *opaque, int version_id)
{
    ffb_all_dirty(opaque);
    return 0;
}

static const VMStateDescription vmstate_sun_ffb = {
    .name = "sun-ffb",
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = ffb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(fbc, FFBState, FFB_FBC_SIZE / 4),
        VMSTATE_UINT32(poly_n, FFBState),
        VMSTATE_INT32_ARRAY(poly, FFBState, 4),
        VMSTATE_UINT32_ARRAY(dac, FFBState, DAC_REGS),
        VMSTATE_UINT32_ARRAY(ovwlut, FFBState, 4),
        VMSTATE_UINT32_2DARRAY(cur_bits, FFBState, 2, CUR_SIZE * 2),
        VMSTATE_UINT32_ARRAY(cur, FFBState, DAC_CUR_REGS - DAC_CUR_CTRL),
        VMSTATE_UINT32(dac_addr, FFBState),
        VMSTATE_UINT32(cur_addr, FFBState),
        VMSTATE_UINT32(vint, FFBState),
        VMSTATE_TIMER_PTR(vtimer, FFBState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ffb_properties[] = {
    DEFINE_PROP_UINT16("width", FFBState, width, 1280),
    DEFINE_PROP_UINT16("height", FFBState, height, 1024),
};

static void ffb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sun Creator3D Series 2 (SUNW,ffb)";
    dc->realize = ffb_realize;
    dc->vmsd = &vmstate_sun_ffb;
    dc->hotpluggable = false;
    device_class_set_legacy_reset(dc, ffb_reset);
    device_class_set_props(dc, ffb_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo ffb_info = {
    .name = TYPE_SUN_FFB,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(FFBState),
    .class_init = ffb_class_init,
};

static void ffb_register_types(void)
{
    type_register_static(&ffb_info);
}

type_init(ffb_register_types)
