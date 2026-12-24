/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * IBM 8514/A display adapter, with a VGA on the same board
 *
 * The 8514/A of 1987 is a drawing engine that the CPU reaches only
 * through I/O ports: there is no frame buffer window. The real card sits
 * next to a VGA and passes the VGA's picture through until ADVFUNC_CNTL
 * turns its own on. Here both are one device with one screen.
 *
 * The register meanings are those of the IBM 8514/A as its clones copied
 * them; hw/display/s3_trio.c and hw/alpha/jensen-mach32.c have two of its
 * descendants. Two things differ from the card on purpose:
 *
 * - The drawing map is 2048x2048, not 1024x1024, and the CRT controller
 *   shows any size that fits in it. A guest that programs a mode larger
 *   than 1024x768 gets it.
 * - Commands run at once, so the queue is always empty. The engine is busy
 *   only while it waits for pixel data from the CPU.
 *
 * Not here: the interrupt, the polygon boundary fill, the ROM pages.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/isa/isa.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "vga_int.h"
#include "trace.h"

#define TYPE_IBM8514 "ibm8514"
OBJECT_DECLARE_SIMPLE_TYPE(IBM8514State, IBM8514)

#define FB_SIDE         2048            /* pixels in a line, and lines */
#define FB_MASK         (FB_SIDE - 1)

#define DISP_STAT       0x02e8          /* write: H_TOTAL */
#define DAC_MASK        0x02ea
#define DAC_RINDEX      0x02eb
#define DAC_WINDEX      0x02ec
#define DAC_DATA        0x02ed
#define H_DISP          0x06e8
#define V_DISP          0x16e8
#define DISP_CNTL       0x22e8
#define SUBSYS          0x42e8
#define ADVFUNC_CNTL    0x4ae8
#define CUR_Y           0x82e8
#define CUR_X           0x86e8
#define DESTY_AXSTP     0x8ae8
#define DESTX_DIASTP    0x8ee8
#define ERR_TERM        0x92e8
#define MAJ_AXIS_PCNT   0x96e8
#define CMD             0x9ae8          /* read: GP_STAT */
#define SHORT_STROKE    0x9ee8
#define BKGD_COLOR      0xa2e8
#define FRGD_COLOR      0xa6e8
#define WRT_MASK        0xaae8
#define RD_MASK         0xaee8
#define COLOR_CMP       0xb2e8
#define BKGD_MIX        0xb6e8
#define FRGD_MIX        0xbae8
#define MULTIFUNC_CNTL  0xbee8
#define PIX_TRANS       0xe2e8

static const uint16_t ibm8514_port[] = {
    DISP_STAT, H_DISP, 0x0ae8, 0x0ee8, 0x12e8, V_DISP, 0x1ae8, 0x1ee8,
    DISP_CNTL, SUBSYS, ADVFUNC_CNTL, CUR_Y, CUR_X, DESTY_AXSTP, DESTX_DIASTP,
    ERR_TERM, MAJ_AXIS_PCNT, CMD, SHORT_STROKE, BKGD_COLOR, FRGD_COLOR,
    WRT_MASK, RD_MASK, COLOR_CMP, BKGD_MIX, FRGD_MIX, MULTIFUNC_CNTL,
    PIX_TRANS,
};

/* MULTIFUNC_CNTL indexes */
enum {
    MF_MIN_AXIS = 0, MF_SCISSORS_T, MF_SCISSORS_L, MF_SCISSORS_B,
    MF_SCISSORS_R, MF_MEM_CNTL, MF_PATTERN_L = 8, MF_PATTERN_H,
    MF_PIX_CNTL,
};

#define CMD_WRITE       0x0001
#define CMD_PLANAR      0x0002
#define CMD_LAST_OFF    0x0004
#define CMD_VECTOR      0x0008
#define CMD_DRAW        0x0010
#define CMD_INC_X       0x0020
#define CMD_YMAJOR      0x0040
#define CMD_INC_Y       0x0080
#define CMD_PCDATA      0x0100
#define CMD_16BIT       0x0200
#define CMD_BYTSEQ      0x1000
#define CMD_OP(c)       ((c) >> 13)
enum { OP_NOP, OP_LINE, OP_RECT, OP_RECTV1, OP_RECTV2, OP_LINEAF, OP_BITBLT };

#define GP_DATA_READY   0x0100
#define GP_BUSY         0x0200

struct IBM8514State {
    ISADevice parent_obj;

    VGACommonState vga;
    PortioList portio_vga, portio_vbe;
    GraphicHwOps hw_ops;
    MemoryRegion io[ARRAY_SIZE(ibm8514_port)];

    uint16_t reg[64];           /* by bits 15:10 of the port */
    uint16_t mf[16];
    uint8_t dac[256][3], dac_latch[3];
    uint8_t dac_mask, dac_rindex, dac_windex, dac_rsub, dac_wsub;
    int64_t vblank_seen;        /* number of the last vertical blank cleared */

    /* the command that waits for pixel data, or runs */
    bool active;
    int32_t x, y, err;          /* now */
    int32_t left, width, rows;  /* pixels left in the line; the rectangle */

    bool was_on;
    int last_w, last_h;
    uint8_t row_dirty[FB_SIDE];
    uint8_t fb[FB_SIDE * FB_SIDE];
};

#define REG(s, port)    ((s)->reg[(port) >> 10])

static int ibm8514_s14(uint16_t v)
{
    return sextract32(v, 0, 14);
}

/* ---- Display ---------------------------------------------------------- */

static bool ibm8514_on(IBM8514State *s)
{
    return REG(s, ADVFUNC_CNTL) & 1;
}

static void ibm8514_all_dirty(IBM8514State *s)
{
    memset(s->row_dirty, 1, sizeof(s->row_dirty));
}

/*
 * The size of the picture. The vertical counter skips values: how it
 * counts depends on the way the memory is fitted (DISP_CNTL bits 2:1).
 */
static void ibm8514_size(IBM8514State *s, int *w, int *h)
{
    unsigned v = REG(s, V_DISP) & 0xfff;

    switch ((REG(s, DISP_CNTL) >> 1) & 3) {
    case 0:
        v = ((v >> 2) & ~1) | (v & 1);
        break;
    case 1:
        v = ((v >> 1) & ~3) | (v & 3);
        break;
    }
    *w = ((REG(s, H_DISP) & 0xff) + 1) * 8;
    *h = v + 1;
    if (REG(s, DISP_CNTL) & 8) {        /* double scan */
        *h /= 2;
    }
}

static void ibm8514_draw(IBM8514State *s)
{
    QemuConsole *con = s->vga.con;
    DisplaySurface *surface = qemu_console_surface(con);
    uint32_t palette[256];
    int w, h, y, y0 = -1;

    ibm8514_size(s, &w, &h);
    if (w < 64 || h < 64 || w > FB_SIDE || h > FB_SIDE) {
        return;
    }
    if (!s->was_on || w != s->last_w || h != s->last_h ||
        surface_width(surface) != w || surface_height(surface) != h ||
        surface_bits_per_pixel(surface) != 32) {
        trace_ibm8514_mode(w, h);
        qemu_console_resize(con, w, h);
        surface = qemu_console_surface(con);
        s->last_w = w;
        s->last_h = h;
        s->was_on = true;
        ibm8514_all_dirty(s);
    }
    for (int i = 0; i < 256; i++) {
        const uint8_t *c = s->dac[i & s->dac_mask];

        palette[i] = rgb_to_pixel32(c[0] << 2 | c[0] >> 4,
                                    c[1] << 2 | c[1] >> 4,
                                    c[2] << 2 | c[2] >> 4);
    }
    for (y = 0; y < h; y++) {
        if (s->row_dirty[y]) {
            uint32_t *d = (uint32_t *)(surface_data(surface) +
                                       y * surface_stride(surface));
            const uint8_t *p = s->fb + y * FB_SIDE;

            for (int x = 0; x < w; x++) {
                d[x] = palette[p[x]];
            }
            s->row_dirty[y] = 0;
            if (y0 < 0) {
                y0 = y;
            }
        } else if (y0 >= 0) {
            qemu_console_update(con, 0, y0, w, y - y0);
            y0 = -1;
        }
    }
    if (y0 >= 0) {
        qemu_console_update(con, 0, y0, w, h - y0);
    }
}

static bool ibm8514_update_display(void *opaque)
{
    VGACommonState *vga = opaque;
    IBM8514State *s = container_of(vga, IBM8514State, vga);

    if (ibm8514_on(s)) {
        ibm8514_draw(s);
        return true;
    }
    if (s->was_on) {
        s->was_on = false;
        s->last_w = s->last_h = 0;
        vga->hw_ops->invalidate(vga);
        vga->graphic_mode = -1;
    }
    return vga->hw_ops->gfx_update(vga);
}

static void ibm8514_invalidate(void *opaque)
{
    VGACommonState *vga = opaque;
    IBM8514State *s = container_of(vga, IBM8514State, vga);

    ibm8514_all_dirty(s);
    vga->hw_ops->invalidate(vga);
}

/* ---- Drawing ---------------------------------------------------------- */

static uint8_t ibm8514_mix(unsigned fn, uint8_t src, uint8_t dst)
{
    int a = src, b = dst, r;

    switch (fn & 0x1f) {
    case 0x00: return ~dst;
    case 0x01: return 0;
    case 0x02: return 0xff;
    case 0x03: return dst;
    case 0x04: return ~src;
    case 0x05: return src ^ dst;
    case 0x06: return ~(src ^ dst);
    case 0x07: return src;
    case 0x08: return ~(src & dst);
    case 0x09: return ~src | dst;
    case 0x0a: return src | ~dst;
    case 0x0b: return src | dst;
    case 0x0c: return src & dst;
    case 0x0d: return src & ~dst;
    case 0x0e: return ~src & dst;
    case 0x0f: return ~(src | dst);
    case 0x10: return MIN(a, b);
    case 0x11: return b - a;
    case 0x12: return a - b;
    case 0x13: return a + b;
    case 0x14: return MAX(a, b);
    case 0x15: return (b - a) >> 1;
    case 0x16: return (a - b) >> 1;
    case 0x17: return (a + b) >> 1;
    case 0x18:
    case 0x19:
        r = b - a;
        break;
    case 0x1a:
        r = a - b;
        break;
    case 0x1b:
        r = a + b;
        break;
    case 0x1c:
    case 0x1d:
        r = (b - a) >> 1;
        break;
    case 0x1e:
        r = (a - b) >> 1;
        break;
    default:
        r = (a + b) >> 1;
        break;
    }
    return MIN(MAX(r, 0), 255);         /* 0x18 to 0x1f saturate */
}

/* PIX_CNTL can keep pixels whose old value compares true with COLOR_CMP */
static bool ibm8514_keeps(IBM8514State *s, uint8_t dst)
{
    uint8_t cmp = REG(s, COLOR_CMP);

    switch ((s->mf[MF_PIX_CNTL] >> 3) & 7) {
    case 1: return true;
    case 2: return dst >= cmp;
    case 3: return dst < cmp;
    case 4: return dst != cmp;
    case 5: return dst == cmp;
    case 6: return dst <= cmp;
    case 7: return dst > cmp;
    default: return false;
    }
}

static uint8_t *ibm8514_pixel(IBM8514State *s, int x, int y)
{
    return &s->fb[(y & FB_MASK) * FB_SIDE + (x & FB_MASK)];
}

/*
 * One pixel. @host is the CPU's data for it: a colour, or for monochrome
 * data (@mono) the choice of the foreground or background mix. @mem is
 * the pixel a BitBLT copies.
 */
static void ibm8514_put(IBM8514State *s, int x, int y, bool mono, uint8_t host,
                        uint8_t mem)
{
    uint8_t *p = ibm8514_pixel(s, x, y), src, wm = REG(s, WRT_MASK);
    uint16_t mix;
    bool fg = true;

    x &= FB_MASK;
    y &= FB_MASK;
    if (!(REG(s, CMD) & CMD_DRAW) ||
        x < s->mf[MF_SCISSORS_L] || x > s->mf[MF_SCISSORS_R] ||
        y < s->mf[MF_SCISSORS_T] || y > s->mf[MF_SCISSORS_B] ||
        ibm8514_keeps(s, *p)) {
        return;
    }
    switch ((s->mf[MF_PIX_CNTL] >> 6) & 3) {
    case 1:                             /* the pattern, in bits 4 to 1 */
        fg = (s->mf[x & 4 ? MF_PATTERN_H : MF_PATTERN_L] >>
              (4 - (x & 3))) & 1;
        break;
    case 2:
        fg = !mono || host;
        break;
    case 3:
        fg = (mem & REG(s, RD_MASK) & 0xff) == (REG(s, RD_MASK) & 0xff);
        break;
    }
    mix = REG(s, fg ? FRGD_MIX : BKGD_MIX);
    switch ((mix >> 5) & 3) {
    case 0:
        src = REG(s, BKGD_COLOR);
        break;
    case 1:
        src = REG(s, FRGD_COLOR);
        break;
    case 2:
        src = host;
        break;
    default:
        src = mem;
        break;
    }
    *p = (ibm8514_mix(mix, src, *p) & wm) | (*p & ~wm);
    s->row_dirty[y] = 1;
}

static void ibm8514_dir(unsigned dir, int32_t *x, int32_t *y)
{
    static const int8_t dx[8] = { 1, 1, 0, -1, -1, -1, 0, 1 };
    static const int8_t dy[8] = { 0, -1, -1, -1, 0, 1, 1, 1 };

    *x += dx[dir & 7];
    *y += dy[dir & 7];
}

/* Is this pixel the last one of a line whose last pixel is not drawn? */
static bool ibm8514_skips(IBM8514State *s)
{
    uint16_t cmd = REG(s, CMD);

    return CMD_OP(cmd) != OP_RECT && CMD_OP(cmd) != OP_RECTV1 &&
           CMD_OP(cmd) != OP_RECTV2 && s->left == 1 && (cmd & CMD_LAST_OFF);
}

/* Go to the next pixel of a line or a rectangle, or end the command. */
static void ibm8514_next(IBM8514State *s)
{
    uint16_t cmd = REG(s, CMD);
    int xs = cmd & CMD_INC_X ? 1 : -1, ys = cmd & CMD_INC_Y ? 1 : -1;

    switch (CMD_OP(cmd)) {
    case OP_RECT:
    case OP_RECTV1:
    case OP_RECTV2:
        s->x += xs;
        if (--s->left > 0) {
            return;
        }
        s->x = REG(s, CUR_X);
        s->y += ys;
        s->left = s->width;
        if (--s->rows > 0) {
            return;
        }
        break;
    default:
        if (--s->left <= 0) {
            REG(s, CUR_X) = s->x & FB_MASK;
            break;
        }
        if (cmd & CMD_VECTOR) {
            ibm8514_dir(cmd >> 5, &s->x, &s->y);
            return;
        }
        if (cmd & CMD_YMAJOR) {
            s->y += ys;
        } else {
            s->x += xs;
        }
        if (s->err >= 0) {
            if (cmd & CMD_YMAJOR) {
                s->x += xs;
            } else {
                s->y += ys;
            }
            s->err += ibm8514_s14(REG(s, DESTX_DIASTP));
        } else {
            s->err += ibm8514_s14(REG(s, DESTY_AXSTP));
        }
        REG(s, ERR_TERM) = s->err & 0x3fff;
        return;
    }
    REG(s, CUR_Y) = s->y & FB_MASK;
    s->active = false;
}

/* Cut a rectangle to the scissors. The source moves along. */
static bool ibm8514_clip(IBM8514State *s, int *x, int *y, int *w, int *h,
                         int *sx, int *sy)
{
    int cut = MAX(s->mf[MF_SCISSORS_L] - *x, 0);

    *x += cut;
    *sx += cut;
    *w = MIN(*w - cut, s->mf[MF_SCISSORS_R] + 1 - *x);
    cut = MAX(s->mf[MF_SCISSORS_T] - *y, 0);
    *y += cut;
    *sy += cut;
    *h = MIN(*h - cut, s->mf[MF_SCISSORS_B] + 1 - *y);
    return *w > 0 && *h > 0;
}

/* Does every pixel just take the source of the foreground mix? */
static bool ibm8514_plain(IBM8514State *s)
{
    return (REG(s, CMD) & CMD_DRAW) && !(s->mf[MF_PIX_CNTL] & 0xf8) &&
           (REG(s, FRGD_MIX) & 0x1f) == 7 && (REG(s, WRT_MASK) & 0xff) == 0xff;
}

/* A rectangle of one colour, a line at a time */
static bool ibm8514_fast_fill(IBM8514State *s)
{
    uint16_t cmd = REG(s, CMD);
    unsigned from = (REG(s, FRGD_MIX) >> 5) & 3;
    int w = s->width, h = s->rows, sx = 0, sy = 0;
    int x = cmd & CMD_INC_X ? s->x : s->x - w + 1;
    int y = cmd & CMD_INC_Y ? s->y : s->y - h + 1;

    if (!ibm8514_plain(s) || from > 1 || x < 0 || y < 0 ||
        x + w > FB_SIDE || y + h > FB_SIDE) {
        return false;
    }
    s->y += cmd & CMD_INC_Y ? h : -h;
    if (ibm8514_clip(s, &x, &y, &w, &h, &sx, &sy)) {
        for (int i = y; i < y + h; i++) {
            memset(ibm8514_pixel(s, x, i),
                   REG(s, from ? FRGD_COLOR : BKGD_COLOR), w);
            s->row_dirty[i] = 1;
        }
    }
    REG(s, CUR_Y) = s->y & FB_MASK;
    s->active = false;
    return true;
}

static void ibm8514_blit(IBM8514State *s)
{
    uint16_t cmd = REG(s, CMD);
    int xs = cmd & CMD_INC_X ? 1 : -1, ys = cmd & CMD_INC_Y ? 1 : -1;
    int w = s->width, h = s->rows, sx = s->x, sy = s->y;
    int dx = REG(s, DESTX_DIASTP) & FB_MASK, dy = REG(s, DESTY_AXSTP) & FB_MASK;
    int x = xs > 0 ? dx : dx - w + 1, y = ys > 0 ? dy : dy - h + 1;
    int fx = xs > 0 ? sx : sx - w + 1, fy = ys > 0 ? sy : sy - h + 1;
    /* a line copied over itself towards its own source smears */
    bool smears = y == fy && (xs > 0 ? x > fx : x < fx) && ABS(x - fx) < w;

    if (ibm8514_plain(s) && (REG(s, FRGD_MIX) & 0x60) == 0x60 && !smears &&
        x >= 0 && y >= 0 && fx >= 0 && fy >= 0 &&
        MAX(x, fx) + w <= FB_SIDE && MAX(y, fy) + h <= FB_SIDE) {
        if (ibm8514_clip(s, &x, &y, &w, &h, &fx, &fy)) {
            for (int i = 0; i < h; i++) {
                int row = ys > 0 ? i : h - 1 - i;

                memmove(ibm8514_pixel(s, x, y + row),
                        ibm8514_pixel(s, fx, fy + row), w);
                s->row_dirty[y + row] = 1;
            }
        }
        w = s->width;
        h = s->rows;
    } else {
        for (int j = 0; j < h; j++) {
            for (int i = 0; i < w; i++) {
                ibm8514_put(s, dx + i * xs, dy + j * ys, false, 0,
                            *ibm8514_pixel(s, sx + i * xs, sy + j * ys));
            }
        }
    }
    REG(s, DESTX_DIASTP) = (dx + w * xs) & FB_MASK;
    REG(s, DESTY_AXSTP) = (dy + h * ys) & FB_MASK;
    REG(s, CUR_Y) = (sy + h * ys) & FB_MASK;
    s->active = false;
}

static void ibm8514_command(IBM8514State *s)
{
    uint16_t cmd = REG(s, CMD);

    trace_ibm8514_command(cmd, REG(s, CUR_X), REG(s, CUR_Y),
                          REG(s, DESTX_DIASTP), REG(s, DESTY_AXSTP),
                          REG(s, MAJ_AXIS_PCNT), s->mf[MF_MIN_AXIS]);
    s->x = REG(s, CUR_X);
    s->y = REG(s, CUR_Y);
    s->err = ibm8514_s14(REG(s, ERR_TERM));
    s->left = s->width = (REG(s, MAJ_AXIS_PCNT) & FB_MASK) + 1;
    s->rows = (s->mf[MF_MIN_AXIS] & FB_MASK) + 1;
    s->active = true;

    switch (CMD_OP(cmd)) {
    case OP_LINEAF:
        qemu_log_mask(LOG_UNIMP, "ibm8514: polygon boundary line\n");
        /* fall through */
    case OP_LINE:
        break;
    case OP_RECT:
    case OP_RECTV1:
    case OP_RECTV2:
        if (!(cmd & CMD_PCDATA) && ibm8514_fast_fill(s)) {
            return;
        }
        break;
    case OP_BITBLT:
        ibm8514_blit(s);
        return;
    default:
        s->active = false;
        return;
    }
    while (s->active && !(cmd & CMD_PCDATA)) {
        if (!ibm8514_skips(s)) {
            ibm8514_put(s, s->x, s->y, false, 0,
                        *ibm8514_pixel(s, s->x, s->y));
        }
        ibm8514_next(s);
    }
}

/* Bits 7:5 the direction, bit 4 draw or only move, bits 3:0 the length */
static void ibm8514_short_stroke(IBM8514State *s, uint8_t v)
{
    int32_t x = REG(s, CUR_X), y = REG(s, CUR_Y);
    int len = v & 0xf;

    for (int i = 0; i <= len; i++) {
        if ((v & 0x10) && (i < len || !(REG(s, CMD) & CMD_LAST_OFF))) {
            ibm8514_put(s, x, y, false, 0, *ibm8514_pixel(s, x, y));
        }
        if (i < len) {
            ibm8514_dir(v >> 5, &x, &y);
        }
    }
    REG(s, CUR_X) = x & FB_MASK;
    REG(s, CUR_Y) = y & FB_MASK;
}

/* ---- Pixel data to and from the CPU ----------------------------------- */

/*
 * Monochrome data has four pixels in a byte, in bits 4 to 1. They belong
 * to four pixels on a boundary of four: one that starts in the middle of
 * such a group takes only the bits from there on.
 */
static void ibm8514_mono_byte(IBM8514State *s, uint8_t *v, bool write)
{
    int group = (s->x & FB_MASK) >> 2, y = s->y;

    while (s->active && (s->x & FB_MASK) >> 2 == group && s->y == y) {
        unsigned bit = 4 - (s->x & 3);
        uint8_t mem = *ibm8514_pixel(s, s->x, s->y);

        if (!write) {
            *v |= !!(mem & REG(s, RD_MASK) & 0xff) << bit;
        } else if (!ibm8514_skips(s)) {
            ibm8514_put(s, s->x, s->y, true, (*v >> bit) & 1, mem);
        }
        ibm8514_next(s);
    }
}

static void ibm8514_data_byte(IBM8514State *s, uint8_t *v, bool write)
{
    if (!s->active) {
        return;
    }
    if (REG(s, CMD) & CMD_PLANAR) {
        ibm8514_mono_byte(s, v, write);
        return;
    }
    if (!write) {
        *v = *ibm8514_pixel(s, s->x, s->y);
    } else if (!ibm8514_skips(s)) {
        ibm8514_put(s, s->x, s->y, false, *v, *ibm8514_pixel(s, s->x, s->y));
    }
    ibm8514_next(s);
}

static uint16_t ibm8514_data(IBM8514State *s, uint16_t v, unsigned size,
                             bool write)
{
    uint16_t cmd = REG(s, CMD);
    uint8_t b[2] = { v, v >> 8 };
    unsigned first = !(cmd & CMD_BYTSEQ);       /* the high byte */

    if (!s->active || !!(cmd & CMD_WRITE) != write) {
        return 0;
    }
    if (!write) {
        b[0] = b[1] = 0;
    }
    if (size == 2 && (cmd & CMD_16BIT)) {
        ibm8514_data_byte(s, &b[first], write);
        ibm8514_data_byte(s, &b[!first], write);
    } else {
        ibm8514_data_byte(s, &b[0], write);
    }
    return b[1] << 8 | b[0];
}

/* ---- Ports ------------------------------------------------------------ */

/* 60 pictures a second, 1.5 ms of each in the vertical blank */
static int64_t ibm8514_frame(bool *blank)
{
    int64_t us = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL);

    *blank = us % 16667 < 1500;
    return us / 16667;
}

static uint8_t ibm8514_dac_read(IBM8514State *s, unsigned port)
{
    uint8_t v;

    switch (port) {
    case DAC_MASK:
        return s->dac_mask;
    case DAC_RINDEX:
        return 0;
    case DAC_WINDEX:
        return s->dac_windex;
    default:
        v = s->dac[s->dac_rindex][s->dac_rsub];
        if (++s->dac_rsub == 3) {
            s->dac_rsub = 0;
            s->dac_rindex++;
        }
        return v;
    }
}

static void ibm8514_dac_write(IBM8514State *s, unsigned port, uint8_t v)
{
    switch (port) {
    case DAC_MASK:
        s->dac_mask = v;
        break;
    case DAC_RINDEX:
        s->dac_rindex = v;
        s->dac_rsub = 0;
        return;
    case DAC_WINDEX:
        s->dac_windex = v;
        s->dac_wsub = 0;
        return;
    default:
        s->dac_latch[s->dac_wsub] = v & 0x3f;
        if (++s->dac_wsub < 3) {
            return;
        }
        s->dac_wsub = 0;
        memcpy(s->dac[s->dac_windex++], s->dac_latch, 3);
        break;
    }
    ibm8514_all_dirty(s);
}

static uint16_t ibm8514_reg_read(IBM8514State *s, unsigned port, unsigned size)
{
    int64_t frame;
    bool blank;

    switch (port) {
    case DISP_STAT:
        ibm8514_frame(&blank);
        return blank ? 2 : 0;
    case SUBSYS:                        /* 8 planes, the 8514 monitor */
        frame = ibm8514_frame(&blank);
        return 0x80 | 0x20 | 0x08 | (frame != s->vblank_seen);
    case CMD:
        if (!s->active) {
            return 0;
        }
        return REG(s, CMD) & CMD_WRITE ? GP_BUSY : GP_BUSY | GP_DATA_READY;
    case PIX_TRANS:
        return ibm8514_data(s, 0, size, false);
    case ERR_TERM:
    case CUR_X:
    case CUR_Y:
        return REG(s, port);
    default:                            /* the others can only be written */
        return 0xffff;
    }
}

static void ibm8514_reg_write(IBM8514State *s, unsigned port, uint16_t v,
                              unsigned size)
{
    bool blank;

    switch (port) {
    case CUR_X:
    case CUR_Y:
        v &= FB_MASK;
        break;
    case PIX_TRANS:
        ibm8514_data(s, v, size, true);
        return;
    }
    REG(s, port) = v;

    switch (port) {
    case SUBSYS:
        if (v & 1) {
            s->vblank_seen = ibm8514_frame(&blank);
        }
        if (v >> 14 == 2) {             /* reset the engine */
            s->active = false;
        }
        break;
    case CMD:
        ibm8514_command(s);
        break;
    case SHORT_STROKE:
        ibm8514_short_stroke(s, REG(s, CMD) & CMD_BYTSEQ ? v : v >> 8);
        ibm8514_short_stroke(s, REG(s, CMD) & CMD_BYTSEQ ? v >> 8 : v);
        break;
    case MULTIFUNC_CNTL:
        /* the scissors have 11 bits, like the coordinates */
        s->mf[v >> 12] = v & (v >> 12 <= MF_SCISSORS_R ? FB_MASK : 0xfff);
        break;
    }
}

static uint64_t ibm8514_read(void *opaque, hwaddr addr, unsigned size)
{
    MemoryRegion *mr = opaque;
    IBM8514State *s = IBM8514(memory_region_owner(mr));
    unsigned port = ibm8514_port[mr - s->io] + addr;
    uint64_t v;

    if (port >= DAC_MASK && port <= DAC_DATA) {
        v = ibm8514_dac_read(s, port);
        if (size == 2) {
            v |= (port < DAC_DATA ? ibm8514_dac_read(s, port + 1) : 0xff) << 8;
        }
    } else if (addr & ~1) {
        v = 0xffff;
    } else {
        v = ibm8514_reg_read(s, port & ~1, size) >> (port & 1 ? 8 : 0);
    }
    v &= size == 1 ? 0xff : 0xffff;
    trace_ibm8514_read(port, v, size);
    return v;
}

static void ibm8514_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    MemoryRegion *mr = opaque;
    IBM8514State *s = IBM8514(memory_region_owner(mr));
    unsigned port = ibm8514_port[mr - s->io] + addr, even = port & ~1;

    trace_ibm8514_write(port, v, size);
    if (port >= DAC_MASK && port <= DAC_DATA) {
        ibm8514_dac_write(s, port, v);
        if (size == 2 && port < DAC_DATA) {
            ibm8514_dac_write(s, port + 1, v >> 8);
        }
        return;
    }
    if (addr & ~1) {
        return;
    }
    if (size == 1 && even != PIX_TRANS) {
        uint16_t old = REG(s, even);

        v = port & 1 ? (old & 0xff) | v << 8 : (old & 0xff00) | v;
        if (port == CMD || port == SHORT_STROKE || port == MULTIFUNC_CNTL) {
            /* the high byte, which comes next, starts it */
            REG(s, port) = v;
            return;
        }
    }
    ibm8514_reg_write(s, even, v, size);
}

static const MemoryRegionOps ibm8514_ops = {
    .read = ibm8514_read,
    .write = ibm8514_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 2 },
};

/* ---- Device ----------------------------------------------------------- */

static void ibm8514_reset(DeviceState *dev)
{
    IBM8514State *s = IBM8514(dev);

    vga_common_reset(&s->vga);
    memset(s->reg, 0, sizeof(s->reg));
    memset(s->mf, 0, sizeof(s->mf));
    s->mf[MF_SCISSORS_R] = s->mf[MF_SCISSORS_B] = FB_MASK;
    REG(s, WRT_MASK) = REG(s, RD_MASK) = 0xffff;
    s->dac_mask = 0xff;
    s->dac_rsub = s->dac_wsub = 0;
    s->active = false;
    ibm8514_all_dirty(s);
}

static void ibm8514_realize(DeviceState *dev, Error **errp)
{
    IBM8514State *s = IBM8514(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    VGACommonState *vga = &s->vga;
    const MemoryRegionPortio *vga_ports, *vbe_ports;
    MemoryRegion *lowmem;

    if (!vga_common_init(vga, OBJECT(dev), errp)) {
        return;
    }
    vga->legacy_address_space = isa_address_space(isa);
    lowmem = vga_init_io(vga, OBJECT(dev), &vga_ports, &vbe_ports);
    isa_register_portio_list(isa, &s->portio_vga, 0x3b0, vga_ports, vga,
                             "vga");
    if (vbe_ports) {
        isa_register_portio_list(isa, &s->portio_vbe, 0x1ce, vbe_ports, vga,
                                 "vbe");
    }
    memory_region_add_subregion_overlap(isa_address_space(isa), 0xa0000,
                                        lowmem, 1);
    memory_region_set_coalescing(lowmem);

    for (unsigned i = 0; i < ARRAY_SIZE(ibm8514_port); i++) {
        /* the DAC is next to the first port */
        memory_region_init_io(&s->io[i], OBJECT(dev), &ibm8514_ops, &s->io[i],
                              "ibm8514", ibm8514_port[i] == DISP_STAT ? 6 : 2);
        memory_region_add_subregion(isa_address_space_io(isa),
                                    ibm8514_port[i], &s->io[i]);
    }

    s->hw_ops = *vga->hw_ops;
    s->hw_ops.gfx_update = ibm8514_update_display;
    s->hw_ops.invalidate = ibm8514_invalidate;
    vga->con = qemu_graphic_console_create(dev, 0, &s->hw_ops, vga);
    rom_add_vga(VGABIOS_FILENAME);
}

static int ibm8514_post_load(void *opaque, int version_id)
{
    IBM8514State *s = opaque;

    if (s->dac_rsub > 2 || s->dac_wsub > 2) {
        return -EINVAL;
    }
    ibm8514_all_dirty(s);
    return 0;
}

static const VMStateDescription ibm8514_vmstate = {
    .name = TYPE_IBM8514,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ibm8514_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(vga, IBM8514State, 0, vmstate_vga_common,
                       VGACommonState),
        VMSTATE_UINT16_ARRAY(reg, IBM8514State, 64),
        VMSTATE_UINT16_ARRAY(mf, IBM8514State, 16),
        VMSTATE_UINT8_2DARRAY(dac, IBM8514State, 256, 3),
        VMSTATE_UINT8_ARRAY(dac_latch, IBM8514State, 3),
        VMSTATE_UINT8(dac_mask, IBM8514State),
        VMSTATE_UINT8(dac_rindex, IBM8514State),
        VMSTATE_UINT8(dac_windex, IBM8514State),
        VMSTATE_UINT8(dac_rsub, IBM8514State),
        VMSTATE_UINT8(dac_wsub, IBM8514State),
        VMSTATE_INT64(vblank_seen, IBM8514State),
        VMSTATE_BOOL(active, IBM8514State),
        VMSTATE_INT32(x, IBM8514State),
        VMSTATE_INT32(y, IBM8514State),
        VMSTATE_INT32(err, IBM8514State),
        VMSTATE_INT32(left, IBM8514State),
        VMSTATE_INT32(width, IBM8514State),
        VMSTATE_INT32(rows, IBM8514State),
        VMSTATE_UINT8_ARRAY(fb, IBM8514State, FB_SIDE * FB_SIDE),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ibm8514_properties[] = {
    DEFINE_PROP_UINT32("vgamem_mb", IBM8514State, vga.vram_size_mb, 8),
};

static void ibm8514_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "IBM 8514/A with VGA";
    dc->realize = ibm8514_realize;
    dc->vmsd = &ibm8514_vmstate;
    device_class_set_legacy_reset(dc, ibm8514_reset);
    device_class_set_props(dc, ibm8514_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo ibm8514_info = {
    .name = TYPE_IBM8514,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(IBM8514State),
    .class_init = ibm8514_class_init,
};

static void ibm8514_register_types(void)
{
    type_register_static(&ibm8514_info);
}

type_init(ibm8514_register_types)
