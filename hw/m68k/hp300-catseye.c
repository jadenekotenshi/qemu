/*
 * HP 98550A high-resolution colour graphics (catseye), 1280 x 1024 with
 * 8 video planes and 8 overlay planes, nereid colour map
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * After MAME's catseye.cpp and hp98550.cpp (BSD-3-Clause, Sven
 * Schnelle) and NetBSD's grf_hy/catseye code. One catseye chip drives
 * each plane, all at the same addresses; the card ORs what they answer.
 * Each chip keeps its own copy of the registers, as on the card: most
 * writes reach all of them, some only the ones whose write enable is
 * set.
 *
 *   0x200000  frame buffer, 2048 x 1024, a byte per pixel, a bit per
 *             plane (video, or overlay when ACNTL has 0x200)
 *   0x560000  card ROM (32 KB, a byte on each odd address); a write to
 *             0x560001 resets the card, 0x560003 is the interrupt register
 *   0x564000  catseye registers: the topcat ones, then the RUG and the
 *             two window movers (0x564200), patterns (0x564400), status
 *             (0x564800)
 *   0x566000  nereid colour map
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/timer.h"
#include "qemu/bitmap.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/m68k/hp300.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "hp300-nereid.h"
#include "system/qtest.h"

OBJECT_DECLARE_SIMPLE_TYPE(HPCatseyeState, HP300_CATSEYE)

#define CE_PLANES       8
#define CE_FB_WIDTH     2048
#define CE_FB_ROWS      1024
#define CE_WIDTH        1280
#define CE_HEIGHT       1024
#define CE_VRAM_SIZE    (CE_FB_WIDTH * CE_FB_ROWS)
#define CE_ROM_SIZE     0x8000
#define CE_ROM_FILE     "98550a.bin"
/* 108.108 MHz, 1689 x 1066 clocks a frame, 1024 lines shown */
#define CE_FRAME_NS     16655000
#define CE_ACTIVE_NS    15999000

#define VIDEO   0
#define OVERLAY 1

/* registers, as 16-bit word numbers from 0x564000 */
enum {
    TC_VBLANK = 0x20,
    TC_WMOVE_ACTIVE = 0x22,
    TC_VBLANK_IRQ = 0x24,
    TC_WMOVE_IRQ = 0x26,
    TC_NBLANK = 0x40,
    TC_SYNC = 0x42,
    TC_WEN = 0x44,
    TC_REN = 0x46,
    TC_FBEN = 0x48,
    TC_WMOVE_IE = 0x4a,
    TC_VBLANK_IE = 0x4c,
    TC_START_WMOVE = 0x4e,
    TC_BLINK = 0x50,
    TC_ALTFRAME = 0x54,
    TC_PRR = 0x75,
    TC_WRR = 0x77,
    TC_SOURCE_X = 0x79,
    TC_SOURCE_Y = 0x7b,
    TC_DEST_X = 0x7d,
    TC_DEST_Y = 0x7f,
    TC_WWIDTH = 0x81,
    TC_WHEIGHT = 0x83,

    CE_WMX = 0x100,
    CE_RUG_REV = 0x102,     /* misc: 0x80 clips the window mover */
    CE_RUG_SC = 0x103,      /* RUG command */
    CE_WMWIDTH = 0x104,
    CE_WMHEIGHT = 0x105,
    CE_LINEPATH = 0x106,
    CE_LINETYPE = 0x107,
    CE_WMSOURCEX = 0x108,
    CE_WMSOURCEY = 0x109,
    CE_WMDESTX = 0x10a,
    CE_WMDESTY = 0x10b,
    CE_WMCLIPLEFT = 0x10c,
    CE_WMCLIPRIGHT = 0x10d,
    CE_WMCLIPTOP = 0x10e,
    CE_WMCLIPBOTTOM = 0x10f,
    /* the same, and writing one starts the RUG */
    CE_TWMWIDTH = 0x184,
    CE_TWMHEIGHT = 0x185,
    CE_TWMSOURCEX = 0x188,
    CE_TWMSOURCEY = 0x189,
    CE_TWMDESTX = 0x18a,
    CE_TWMDESTY = 0x18b,

    /* window mover 1 (video) at 0x280, 2 (overlay) at 0x380 */
    CE_PATTERNS = 0x200,
    CE_FBEN = 0x80,
    CE_PRR = 0x81,
    CE_TCREN = 0x82,
    CE_WRR = 0x83,
    CE_TCWEN = 0x84,
    CE_BARC_REV = 0x85,
    CE_TRR = 0x86,
    CE_COLOR = 0x87,
    CE_VB = 0x88,
    CE_TRRCTL = 0x89,
    CE_ACNTL = 0x8a,
    CE_PLANEMODE = 0x8b,

    CE_STATUS = 0x400,
};

#define ST_READY            0x02
#define ST_UNCLIPPED        0x04
#define ST_NO_DAUGHTERBOARD 0x08
#define ST_VBLANK           0x10

#define VB_VECTOR           0x100
#define MISC_CLIP           0x80

typedef struct CatseyePlane {
    uint16_t write_enable[2];
    uint16_t read_enable[2];
    uint16_t fb_enable[2];
    uint16_t display_enable;
    uint16_t blink_enable;
    uint16_t sync_enable;
    uint16_t wm_int_pending, vblank_int_pending;
    uint16_t wm_int_enable, vblank_int_enable;
    uint16_t rugsc;
    uint16_t misc;
    uint16_t wmx;
    uint16_t wmwidth, wmheight, wmsourcex, wmsourcey, wmdestx, wmdesty;
    uint16_t wmclipleft, wmclipright, wmcliptop, wmclipbottom;
    uint16_t patterns[2][128];
    uint16_t linepath, linetype;
    uint16_t prr[2], wrr[2], trr[2], trrctl[2], color[2], vb[2];
    uint16_t acntrl;
    uint16_t planemode[2];
    uint16_t status;
} CatseyePlane;

struct HPCatseyeState {
    SysBusDevice parent_obj;

    MemoryRegion vram_mr;
    MemoryRegion ctrl_mr;
    QemuConsole *con;
    qemu_irq irq[HP300_IRQ_LEVELS];
    QEMUTimer *vblank_timer;

    char *romfile;
    uint8_t rom[CE_ROM_SIZE];
    uint8_t *vram[2];
    uint8_t intreg;
    CatseyePlane p[CE_PLANES];
    HPNereid nereid;

    unsigned long *dirty;
    bool full_update;
    bool blink_on;
};

static inline void combine(uint16_t *r, uint16_t data, uint16_t mask)
{
    *r = (*r & ~mask) | (data & mask);
}

/*
 * A replacement rule on 8 planes at once. Rule bit 0 gives the result
 * for source 1 and destination 1, bit 1 for 1 and 0, bit 2 for 0 and 1,
 * bit 3 for 0 and 0.
 */
static inline uint8_t rop8(int rule, uint8_t src, uint8_t dst)
{
    uint8_t r = 0;

    if (rule & 1) {
        r |= src & dst;
    }
    if (rule & 2) {
        r |= src & ~dst;
    }
    if (rule & 4) {
        r |= ~src & dst;
    }
    if (rule & 8) {
        r |= ~src & ~dst;
    }
    return r;
}

/* ---- interrupts ---- */

static bool ce_irq_pending(HPCatseyeState *s)
{
    for (int i = 0; i < CE_PLANES; i++) {
        CatseyePlane *p = &s->p[i];

        if ((p->wm_int_enable && p->wm_int_pending) ||
            (p->vblank_int_enable && p->vblank_int_pending)) {
            return true;
        }
    }
    return false;
}

static void ce_update_irq(HPCatseyeState *s)
{
    int line = (s->intreg >> 3) & 7;
    bool on = (s->intreg & 0x80) && ce_irq_pending(s);

    for (int i = 1; i < HP300_IRQ_LEVELS; i++) {
        qemu_set_irq(s->irq[i], on && i == line);
    }
}

static bool ce_in_vblank(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) % CE_FRAME_NS >=
           CE_ACTIVE_NS;
}

static void ce_vblank_timer(void *opaque)
{
    HPCatseyeState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (int i = 0; i < CE_PLANES; i++) {
        if (s->p[i].vblank_int_enable) {
            s->p[i].vblank_int_pending = 0x100 << i;
        }
    }
    ce_update_irq(s);
    timer_mod(s->vblank_timer, now - now % CE_FRAME_NS + CE_FRAME_NS +
              CE_ACTIVE_NS);
}

/* ---- drawing ---- */

static inline void ce_dirty(HPCatseyeState *s, uint32_t off)
{
    set_bit(off / CE_FB_WIDTH, s->dirty);
}

static inline bool ce_clipped(CatseyePlane *p, int x, int y)
{
    return (p->misc & MISC_CLIP) &&
           (y < p->wmcliptop || y > p->wmclipbottom ||
            x < p->wmclipleft || x > p->wmclipright);
}

/* the plane the window mover reads the destination from */
static inline int ce_dst_plane(CatseyePlane *p, int idx)
{
    if (p->acntrl == 0x0200) {
        return idx == VIDEO ? OVERLAY : VIDEO;
    }
    return idx;
}

/* HP Starbase GR2D_MASK_RULE: mask, source, destination truth table. */
static inline bool ce_trr_pixel(CatseyePlane *p, int plane, int idx,
                                int x, int y, bool src, bool dst)
{
    bool pat = p->patterns[idx][(plane << 4) | (y & 15)] &
               (0x8000 >> (x & 15));
    unsigned int entry = (pat << 2) | (src << 1) | dst;

    return (p->trr[idx] >> (8 + entry)) & 1;
}

/* one plane of the window mover, as MAME does it */
static void ce_window_move_plane(HPCatseyeState *s, int plane, int idx)
{
    CatseyePlane *p = &s->p[plane];
    uint8_t bit = 1 << plane;
    int w = p->wmwidth, h = p->wmheight;
    int y0, y1, dy, x0, x1, dx;

    if (p->wmdesty > p->wmsourcey) {
        y0 = h - 1; y1 = -1; dy = -1;
    } else {
        y0 = 0; y1 = h; dy = 1;
    }
    if (p->wmdestx > p->wmsourcex) {
        x0 = w - 1; x1 = -1; dx = -1;
    } else {
        x0 = 0; x1 = w; dx = 1;
    }
    for (int y = y0; y != y1; y += dy) {
        int sy = p->wmsourcey + y, ty = p->wmdesty + y;

        if (sy >= CE_FB_ROWS || ty >= CE_FB_ROWS) {
            continue;
        }
        for (int x = x0; x != x1; x += dx) {
            int sx = p->wmsourcex + x, tx = p->wmdestx + x;
            uint32_t toff = ty * CE_FB_WIDTH + tx;
            uint32_t soff = sy * CE_FB_WIDTH + sx;
            int sp;
            bool src, d;

            if (sx >= CE_FB_WIDTH || tx >= CE_FB_WIDTH ||
                ce_clipped(p, tx, ty)) {
                continue;
            }
            sp = (p->planemode[idx] >> 8) & 15;

            if (!(p->planemode[idx] & 0x1000)) {
                src = s->vram[idx][soff] & bit;
            } else if (sp < 8) {
                src = s->vram[VIDEO][soff] & (1 << sp);
            } else {
                src = s->vram[OVERLAY][soff] & (1 << (sp - 8));
            }
            d = s->vram[ce_dst_plane(p, idx)][toff] & bit;
            if (p->trrctl[idx] & 0x100) {
                d = ce_trr_pixel(p, plane, idx, tx, ty, src, d);
            } else {
                d = rop8(p->wrr[idx], src ? 0xff : 0, d ? 0xff : 0) & 1;
            }
            if (d) {
                s->vram[idx][toff] |= bit;
            } else {
                s->vram[idx][toff] &= ~bit;
            }
            p->status |= ST_UNCLIPPED;
        }
        set_bit(ty, s->dirty);
    }
}

/*
 * The window mover of all the planes in mask at once: they move the same
 * rectangle, each with its own rule. Planes that read another plane, use
 * patterns or swap video and overlay go one by one.
 */
static void ce_window_move(HPCatseyeState *s, uint8_t mask, int idx)
{
    uint8_t rmask[16] = { 0 };
    uint8_t fast = 0;
    CatseyePlane *p = NULL;
    int w, h, y0, y1, dy, x0, x1, dx;
    uint8_t *v = s->vram[idx];

    for (int i = 0; i < CE_PLANES; i++) {
        CatseyePlane *q = &s->p[i];

        if (!(mask & (1 << i))) {
            continue;
        }
        if ((q->trrctl[idx] & 0x100) || (q->planemode[idx] & 0x1000) ||
            q->acntrl == 0x0200) {
            ce_window_move_plane(s, i, idx);
            continue;
        }
        rmask[q->wrr[idx] & 15] |= 1 << i;
        fast |= 1 << i;
        p = q;
    }
    if (!fast) {
        return;
    }

    w = p->wmwidth;
    h = p->wmheight;
    if (p->wmdesty > p->wmsourcey) {
        y0 = h - 1; y1 = -1; dy = -1;
    } else {
        y0 = 0; y1 = h; dy = 1;
    }
    if (p->wmdestx > p->wmsourcex) {
        x0 = w - 1; x1 = -1; dx = -1;
    } else {
        x0 = 0; x1 = w; dx = 1;
    }
    for (int y = y0; y != y1; y += dy) {
        int sy = p->wmsourcey + y, ty = p->wmdesty + y;
        bool any = false;

        if (sy >= CE_FB_ROWS || ty >= CE_FB_ROWS) {
            continue;
        }
        for (int x = x0; x != x1; x += dx) {
            int sx = p->wmsourcex + x, tx = p->wmdestx + x;
            uint8_t *t, src, old, res;

            if (sx >= CE_FB_WIDTH || tx >= CE_FB_WIDTH ||
                ce_clipped(p, tx, ty)) {
                continue;
            }
            t = &v[ty * CE_FB_WIDTH + tx];
            src = v[sy * CE_FB_WIDTH + sx];
            old = *t;
            res = old & ~fast;
            for (int r = 0; r < 16; r++) {
                if (rmask[r]) {
                    res |= rop8(r, src, old) & rmask[r];
                }
            }
            *t = res;
            any = true;
        }
        if (any) {
            set_bit(ty, s->dirty);
        }
    }
    for (int i = 0; i < CE_PLANES; i++) {
        if (fast & (1 << i)) {
            s->p[i].status |= ST_UNCLIPPED;
        }
    }
}

static void ce_draw_pixel(HPCatseyeState *s, int plane, int idx, int x, int y,
                          int color)
{
    CatseyePlane *p = &s->p[plane];
    uint8_t bit = 1 << plane;
    uint32_t off;
    bool d;

    if (x < 0 || y < 0 || x >= CE_FB_WIDTH || y >= CE_FB_ROWS ||
        ce_clipped(p, x, y)) {
        return;
    }
    off = y * CE_FB_WIDTH + x;
    d = s->vram[ce_dst_plane(p, idx)][off] & bit;
    if (p->rugsc == 0x90 && (p->trrctl[idx] & 0x100)) {
        /* A vector-mode rectangle takes its source from COLOR. */
        d = ce_trr_pixel(p, plane, idx, x, y, (color & bit) != 0, d);
    } else {
        d = rop8(p->prr[idx] >> 8, (color & bit) ? 0xff : 0, d ? 0xff : 0) & 1;
    }
    if (d) {
        s->vram[idx][off] |= bit;
    } else {
        s->vram[idx][off] &= ~bit;
    }
    ce_dirty(s, off);
    p->status |= ST_UNCLIPPED;
}

/* the RUG's vector: Bresenham from source to destination */
static void ce_draw_line(HPCatseyeState *s, int plane, int idx)
{
    CatseyePlane *p = &s->p[plane];
    int color = p->color[idx] >> 8;
    int x1 = p->wmsourcex, y1 = p->wmsourcey;
    int x2 = p->wmdestx, y2 = p->wmdesty;
    int ddx = abs(x2 - x1), ddy = abs(y2 - y1);
    bool steep = ddy > ddx;
    int e, x, y, incy, horiz, diago, t;

    if (steep) {
        t = x1; x1 = y1; y1 = t;
        t = x2; x2 = y2; y2 = t;
        t = ddx; ddx = ddy; ddy = t;
    }
    if (x1 > x2) {
        t = x1; x1 = x2; x2 = t;
        t = y1; y1 = y2; y2 = t;
    }
    horiz = ddy << 1;
    diago = (ddy - ddx) << 1;
    e = (ddy << 1) - ddx;
    incy = y1 <= y2 ? 1 : -1;
    for (x = x1, y = y1; x <= x2; x++) {
        if (steep) {
            ce_draw_pixel(s, plane, idx, y, x, color);
        } else {
            ce_draw_pixel(s, plane, idx, x, y, color);
        }
        if (e > 0) {
            y += incy;
            e += diago;
        } else {
            e += horiz;
        }
    }
}

/* which of two triangles that share an edge gets the pixels on it */
static inline bool ce_edge_owns(int ax, int ay, int bx, int by)
{
    return by > ay || (by == ay && bx < ax);
}

static inline bool ce_edge_in(int ax, int ay, int bx, int by, int x, int y)
{
    int64_t w = (int64_t)(bx - ax) * (y - ay) - (int64_t)(by - ay) * (x - ax);

    return w > 0 || (w == 0 && ce_edge_owns(ax, ay, bx, by));
}

/* narrow [*lo, *hi] on row y to about where the edge lets pixels in */
static inline void ce_edge_span(int ax, int ay, int bx, int by, int y,
                                int *lo, int *hi)
{
    int64_t dy = by - ay, n = (int64_t)(bx - ax) * (y - ay), q;

    if (dy == 0) {
        return;
    }
    q = n / dy;
    if (n % dy && ((n < 0) != (dy < 0))) {
        q--;
    }
    if (dy > 0 && ax + q + 1 < *hi) {
        *hi = MAX(ax + q + 1, -1);
    } else if (dy < 0 && ax + q > *lo) {
        *lo = MIN(ax + q, CE_FB_WIDTH);
    }
}

/*
 * The RUG's polygon fan (command 0xd0): a filled triangle from the
 * point in WMWIDTH and WMHEIGHT to the source and the destination. With
 * the XOR rule, a fan of them from one corner of a polygon to each of
 * its edges leaves the inside set once (even-odd). HP-UX Starbase fills
 * its polygons so into a spare overlay plane, outlines them with 0x10
 * lines, then copies that plane to the video planes with the window
 * mover. Worked out from what Starbase writes, without documentation.
 */
static void ce_draw_triangle(HPCatseyeState *s, int plane, int idx)
{
    CatseyePlane *p = &s->p[plane];
    int color = p->color[idx] >> 8;
    int x0 = p->wmwidth, y0 = p->wmheight;
    int x1 = p->wmsourcex, y1 = p->wmsourcey;
    int x2 = p->wmdestx, y2 = p->wmdesty;
    int64_t area = (int64_t)(x1 - x0) * (y2 - y0) -
                   (int64_t)(y1 - y0) * (x2 - x0);
    int xmin, xmax, ymin, ymax;

    if (area == 0) {
        return;
    }
    if (area < 0) {
        int t = x1; x1 = x2; x2 = t;
        t = y1; y1 = y2; y2 = t;
    }
    xmin = MAX(MIN(x0, MIN(x1, x2)), 0);
    xmax = MIN(MAX(x0, MAX(x1, x2)), CE_FB_WIDTH - 1);
    ymin = MAX(MIN(y0, MIN(y1, y2)), 0);
    ymax = MIN(MAX(y0, MAX(y1, y2)), CE_FB_ROWS - 1);
    for (int y = ymin; y <= ymax; y++) {
        int lo = xmin, hi = xmax;

        ce_edge_span(x0, y0, x1, y1, y, &lo, &hi);
        ce_edge_span(x1, y1, x2, y2, y, &lo, &hi);
        ce_edge_span(x2, y2, x0, y0, y, &lo, &hi);
        for (int x = lo; x <= hi; x++) {
            if (ce_edge_in(x0, y0, x1, y1, x, y) &&
                ce_edge_in(x1, y1, x2, y2, x, y) &&
                ce_edge_in(x2, y2, x0, y0, x, y)) {
                ce_draw_pixel(s, plane, idx, x, y, color);
            }
        }
    }
}

/* Experimental patterned vector: hardware phase/count semantics TBD. */
static void ce_draw_patterned_line(HPCatseyeState *s, int plane, int idx)
{
    CatseyePlane *p = &s->p[plane];
    int x = p->wmsourcex, y = p->wmsourcey;
    int x2 = p->wmdestx, y2 = p->wmdesty;
    int dx = abs(x2 - x), dy = -abs(y2 - y);
    int sx = x < x2 ? 1 : -1, sy = y < y2 ? 1 : -1;
    int err = dx + dy;
    /* Hypothesis: repeat field is a 4-bit up-counter preload. */
    int repeat = 16 - ((p->linetype >> 8) & 15);
    int bit = (p->linetype >> 4) & 15;
    int count = (p->linetype & 15) % repeat;

    for (;;) {
        if (p->linepath & (1u << bit)) {
            ce_draw_pixel(s, plane, idx, x, y, p->color[idx] >> 8);
        }
        if (++count == repeat) {
            count = 0;
            bit = (bit + 15) & 15;
        }
        if (x == x2 && y == y2) {
            break;
        }
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y += sy;
        }
    }
}

/* a write to a TWM register starts the RUG on the enabled planes */
static void ce_trigger(HPCatseyeState *s, int idx)
{
    uint8_t moves = 0;

    for (int i = 0; i < CE_PLANES; i++) {
        CatseyePlane *p = &s->p[i];

        if (!p->fb_enable[idx]) {
            continue;
        }
        if ((p->vb[idx] & VB_VECTOR) && p->rugsc == 0x10) {
            ce_draw_line(s, i, idx);
        } else if ((p->vb[idx] & VB_VECTOR) && p->rugsc == 0x50) {
            ce_draw_patterned_line(s, i, idx);
        } else if (p->rugsc == 0x90 && (p->vb[idx] & VB_VECTOR)) {
            /* Vector-mode rectangle (solid or ternary-masked). */
            int xmax = MIN(p->wmdestx + p->wmwidth, CE_FB_WIDTH);
            int ymax = MIN(p->wmdesty + p->wmheight, CE_FB_ROWS);
            for (int y = p->wmdesty; y < ymax; y++) {
                for (int x = p->wmdestx; x < xmax; x++) {
                    ce_draw_pixel(s, i, idx, x, y, p->color[idx] >> 8);
                }
            }
        } else if (p->rugsc == 0x90) {
            moves |= 1 << i;
        } else if (p->rugsc == 0x10) {
            /* the same line without VECTOR: Starbase's polygon outlines */
            ce_draw_line(s, i, idx);
        } else if (p->rugsc == 0xd0) {
            ce_draw_triangle(s, i, idx);
        } else {
            qemu_log_mask(LOG_UNIMP, "hp-catseye: RUG command %04x vb %04x\n",
                          p->rugsc, p->vb[idx]);
        }
    }
    if (moves) {
        ce_window_move(s, moves, idx);
    }
}

/* ---- frame buffer ---- */

/* the host writes 16 pixels of one plane, a bit each (ACNTL 0x100) */
static void ce_vram_write_bits(HPCatseyeState *s, int idx, uint8_t planes,
                               int rule, uint32_t woff, uint16_t data,
                               uint16_t mask)
{
    uint32_t base = (woff & ~7) * 2;

    for (int i = 0; i < 16; i++) {
        uint32_t off = base + 15 - i;
        uint8_t old, src;

        if (!(mask & (1 << i))) {
            continue;
        }
        old = s->vram[idx][off];
        src = (data & (1 << i)) ? 0xff : 0;
        s->vram[idx][off] = (old & ~planes) | (rop8(rule, src, old) & planes);
        ce_dirty(s, off);
    }
}

static void ce_vram_write_word(HPCatseyeState *s, int idx, uint8_t planes,
                               int rule, uint32_t woff, uint16_t data,
                               uint16_t mask)
{
    for (int half = 0; half < 2; half++) {
        uint32_t off = woff * 2 + half;
        uint16_t lane = half ? 0x00ff : 0xff00;
        uint8_t src = half ? data : data >> 8;
        uint8_t old;

        if (!(mask & lane)) {
            continue;
        }
        old = s->vram[idx][off];
        s->vram[idx][off] = (old & ~planes) | (rop8(rule, src, old) & planes);
        ce_dirty(s, off);
    }
}

static void ce_vram_write16(HPCatseyeState *s, uint32_t woff, uint16_t data,
                            uint16_t mask)
{
    /* planes grouped by video or overlay, bit or word access, and rule */
    uint8_t groups[2][2][16] = { { { 0 } } };

    for (int i = 0; i < CE_PLANES; i++) {
        CatseyePlane *p = &s->p[i];

        for (int idx = 0; idx < 2; idx++) {
            if (p->fb_enable[idx]) {
                groups[idx][!!(p->acntrl & 0x100)][(p->prr[idx] >> 8) & 15] |=
                    1 << i;
            }
        }
    }
    for (int idx = 0; idx < 2; idx++) {
        for (int r = 0; r < 16; r++) {
            if (groups[idx][0][r]) {
                ce_vram_write_word(s, idx, groups[idx][0][r], r, woff, data,
                                   mask);
            }
            if (groups[idx][1][r]) {
                ce_vram_write_bits(s, idx, groups[idx][1][r], r, woff, data,
                                   mask);
            }
        }
    }
}

static uint16_t ce_vram_read16(HPCatseyeState *s, uint32_t woff)
{
    uint16_t ret = 0;

    for (int i = 0; i < CE_PLANES; i++) {
        CatseyePlane *p = &s->p[i];
        int idx = (p->acntrl & 0x200) ? OVERLAY : VIDEO;
        const uint8_t *v = s->vram[idx];

        if (p->acntrl & 0x100) {
            uint32_t base = (woff & ~7) * 2;
            int sp = (p->planemode[idx] >> 8) & 15;
            uint8_t bit = !p->planemode[idx] ? 1 << i :
                          sp < 8 ? 1 << sp : 1 << (sp - 8);

            for (int b = 0; b < 16; b++) {
                if (v[base + 15 - b] & bit) {
                    ret |= 1 << b;
                }
            }
        } else {
            ret |= ((v[woff * 2] & (1 << i)) << 8) | (v[woff * 2 + 1] &
                                                      (1 << i));
        }
    }
    return ret;
}

static uint64_t ce_vram_read(void *opaque, hwaddr addr, unsigned size)
{
    uint16_t v = ce_vram_read16(opaque, addr >> 1);

    if (size == 1) {
        return (addr & 1) ? (v & 0xff) : (v >> 8);
    }
    return v;
}

static void ce_vram_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    if (size == 1) {
        if (addr & 1) {
            ce_vram_write16(opaque, addr >> 1, val & 0xff, 0x00ff);
        } else {
            ce_vram_write16(opaque, addr >> 1, (val & 0xff) << 8, 0xff00);
        }
    } else {
        ce_vram_write16(opaque, addr >> 1, val, 0xffff);
    }
}

static const MemoryRegionOps ce_vram_ops = {
    .read = ce_vram_read,
    .write = ce_vram_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

/* ---- registers ---- */

static void ce_plane_write(HPCatseyeState *s, int plane, int reg,
                           uint16_t data, uint16_t mask, bool *trigger,
                           bool *start)
{
    CatseyePlane *p = &s->p[plane];
    uint16_t ml = 1 << plane, mh = 0x100 << plane;
    int idx;

    if (reg >= CE_PATTERNS && reg < CE_PATTERNS + 0x80) {
        if (p->write_enable[0]) {
            combine(&p->patterns[0][reg - CE_PATTERNS], data, mask);
        }
        return;
    }
    if (reg >= CE_PATTERNS + 0x100 && reg < CE_PATTERNS + 0x180) {
        if (p->write_enable[1]) {
            combine(&p->patterns[1][reg - CE_PATTERNS - 0x100], data, mask);
        }
        return;
    }
    if ((reg & ~0x100) >= 0x280 && (reg & ~0x100) <= 0x28b) {
        idx = (reg & 0x100) ? 1 : 0;
        switch (reg & 0xff) {
        case CE_FBEN:
            if (mask & 0xff00) {
                p->fb_enable[idx] = data & mh;
            }
            return;
        case CE_TCREN:
            if (mask & 0xff00) {
                p->read_enable[idx] = idx ? data & mh : data & ml;
            }
            return;
        case CE_TCWEN:
            if (mask & 0xff00) {
                p->write_enable[idx] = data & mh;
            }
            return;
        case CE_COLOR:
            combine(&p->color[idx], data, mask);
            return;
        case CE_PLANEMODE:
            if (idx == 0 || p->write_enable[1]) {
                combine(&p->planemode[idx], data, mask);
            }
            return;
        }
        if (!p->write_enable[idx]) {
            return;
        }
        switch (reg & 0xff) {
        case CE_PRR:
            combine(&p->prr[idx], data, mask);
            break;
        case CE_WRR:
            combine(&p->wrr[idx], data, mask);
            break;
        case CE_TRR:
            combine(&p->trr[idx], data, mask);
            break;
        case CE_VB:
            combine(&p->vb[idx], data, mask);
            break;
        case CE_TRRCTL:
            combine(&p->trrctl[idx], data, mask);
            break;
        case CE_ACNTL:
            combine(&p->acntrl, data, mask);
            break;
        }
        return;
    }

    switch (reg) {
    case TC_BLINK:
        if (mask & 0xff00) {
            p->blink_enable = data & mh;
            s->full_update = true;
        }
        break;
    case TC_NBLANK:
        if (mask & 0xff00) {
            p->display_enable = data & mh;
            s->full_update = true;
        }
        break;
    case TC_SYNC:
        if (mask & 0xff00) {
            p->sync_enable = data & mh;
        }
        break;
    case TC_VBLANK_IRQ:
        p->vblank_int_pending = 0;
        break;
    case TC_WMOVE_IRQ:
        p->wm_int_pending = 0;
        break;
    case TC_WMOVE_IE:
        if (mask & 0xff00) {
            p->wm_int_enable = data & mh;
        }
        break;
    case TC_VBLANK_IE:
        if (mask & 0xff00) {
            p->vblank_int_enable = data & mh;
        }
        break;
    case CE_WMX:
        combine(&p->wmx, data, mask);
        combine(&p->wmsourcex, data, mask);
        combine(&p->wmdestx, data, mask);
        break;
    case CE_RUG_SC:
        combine(&p->rugsc, data, mask);
        break;
    case TC_WWIDTH:
    case CE_WMWIDTH:
        combine(&p->wmwidth, data, mask);
        break;
    case TC_WHEIGHT:
    case CE_WMHEIGHT:
        combine(&p->wmheight, data, mask);
        break;
    case CE_LINEPATH:
        combine(&p->linepath, data, mask);
        break;
    case CE_LINETYPE:
        combine(&p->linetype, data, mask);
        break;
    case TC_SOURCE_X:
    case CE_WMSOURCEX:
        combine(&p->wmsourcex, data, mask);
        break;
    case TC_SOURCE_Y:
    case CE_WMSOURCEY:
        combine(&p->wmsourcey, data, mask);
        break;
    case TC_DEST_X:
    case CE_WMDESTX:
        combine(&p->wmdestx, data, mask);
        break;
    case TC_DEST_Y:
    case CE_WMDESTY:
        combine(&p->wmdesty, data, mask);
        break;
    case CE_WMCLIPLEFT:
        combine(&p->wmclipleft, data, mask);
        break;
    case CE_WMCLIPRIGHT:
        combine(&p->wmclipright, data, mask);
        break;
    case CE_WMCLIPTOP:
        combine(&p->wmcliptop, data, mask);
        break;
    case CE_WMCLIPBOTTOM:
        combine(&p->wmclipbottom, data, mask);
        break;
    case CE_TWMWIDTH:
        combine(&p->wmwidth, data, mask);
        *trigger = true;
        break;
    case CE_TWMHEIGHT:
        combine(&p->wmheight, data, mask);
        *trigger = true;
        break;
    case CE_TWMSOURCEX:
        combine(&p->wmsourcex, data, mask);
        *trigger = true;
        break;
    case CE_TWMSOURCEY:
        combine(&p->wmsourcey, data, mask);
        *trigger = true;
        break;
    case CE_TWMDESTX:
        combine(&p->wmdestx, data, mask);
        *trigger = true;
        break;
    case CE_TWMDESTY:
        combine(&p->wmdesty, data, mask);
        *trigger = true;
        break;
    case TC_START_WMOVE:
        if (p->write_enable[0]) {
            *start = true;
        }
        break;
    case CE_STATUS:
        combine(&p->status, data, mask);
        break;
    case TC_REN:
        if (mask & 0xff00) {
            p->read_enable[0] = data & ml;
        }
        break;
    case TC_WEN:
        if (mask & 0xff00) {
            p->write_enable[0] = data & mh;
        }
        break;
    case TC_FBEN:
        if (mask & 0xff00) {
            p->fb_enable[0] = data & mh;
        }
        break;
    case TC_PRR:
        if (p->write_enable[0]) {
            combine(&p->prr[0], data, mask);
        }
        break;
    case TC_WRR:
        if (p->write_enable[0]) {
            combine(&p->wrr[0], data, mask);
        }
        break;
    case CE_RUG_REV:
        combine(&p->misc, data, mask);
        break;
    }
}

static void ce_ctrl_write(HPCatseyeState *s, int reg, uint16_t data,
                          uint16_t mask)
{
    bool trigger = false;
    uint8_t movers = 0;

    for (int i = 0; i < CE_PLANES; i++) {
        bool t = false, st = false;

        ce_plane_write(s, i, reg, data, mask, &t, &st);
        trigger |= t;
        if (st) {
            movers |= 1 << i;
        }
    }
    if (trigger) {
        ce_trigger(s, VIDEO);
        ce_trigger(s, OVERLAY);
    }
    if (movers) {
        uint8_t fb = 0;

        for (int i = 0; i < CE_PLANES; i++) {
            if ((movers & (1 << i)) && s->p[i].fb_enable[0]) {
                fb |= 1 << i;
            }
        }
        ce_window_move(s, fb, VIDEO);
        for (int i = 0; i < CE_PLANES; i++) {
            if ((movers & (1 << i)) && s->p[i].wm_int_enable) {
                s->p[i].wm_int_pending = 0x100 << i;
            }
        }
    }
    ce_update_irq(s);
}

static uint16_t ce_plane_read(HPCatseyeState *s, int plane, int reg)
{
    CatseyePlane *p = &s->p[plane];
    uint16_t mh = 0x100 << plane;
    uint16_t v;
    int idx;

    if (reg >= CE_PATTERNS && reg < CE_PATTERNS + 0x80) {
        return p->patterns[0][reg - CE_PATTERNS];
    }
    if (reg >= CE_PATTERNS + 0x100 && reg < CE_PATTERNS + 0x180) {
        return p->patterns[1][reg - CE_PATTERNS - 0x100];
    }
    if ((reg & ~0x100) >= 0x280 && (reg & ~0x100) <= 0x28b) {
        idx = (reg & 0x100) ? 1 : 0;
        switch (reg & 0xff) {
        case CE_FBEN:
            return p->fb_enable[idx];
        case CE_TCREN:
            return p->read_enable[idx];
        case CE_TCWEN:
            return p->write_enable[idx];
        case CE_BARC_REV:
            return 0x0100;
        }
        /* as in MAME: a chip whose read enable is set answers 0 */
        if (p->read_enable[idx]) {
            return 0;
        }
        switch (reg & 0xff) {
        case CE_PRR:
            return p->prr[idx];
        case CE_WRR:
            return p->wrr[idx];
        case CE_TRR:
            return p->trr[idx];
        case CE_COLOR:
            return p->color[idx];
        case CE_VB:
            return p->vb[idx];
        case CE_TRRCTL:
            return p->trrctl[idx];
        case CE_ACNTL:
            return p->acntrl;
        case CE_PLANEMODE:
            return p->planemode[idx];
        }
        return 0xffff;
    }

    switch (reg) {
    case TC_WMOVE_ACTIVE:
        return 0;
    case TC_BLINK:
        return p->blink_enable;
    case TC_SYNC:
        return p->sync_enable;
    case TC_NBLANK:
        return p->display_enable;
    case TC_VBLANK:
        return ce_in_vblank() ? mh : 0;
    case TC_WMOVE_IRQ:
        return p->wm_int_pending;
    case TC_VBLANK_IRQ:
        v = p->vblank_int_pending;
        p->vblank_int_pending = 0;
        return v;
    case TC_WMOVE_IE:
        return p->wm_int_enable;
    case TC_VBLANK_IE:
        return p->vblank_int_enable;
    case CE_RUG_SC:
        return p->rugsc;
    case TC_WWIDTH:
    case CE_WMWIDTH:
    case CE_TWMWIDTH:
        return p->wmwidth;
    case TC_WHEIGHT:
    case CE_WMHEIGHT:
    case CE_TWMHEIGHT:
        return p->wmheight;
    case CE_LINEPATH:
        return p->linepath;
    case CE_LINETYPE:
        return p->linetype;
    case TC_SOURCE_X:
    case CE_WMSOURCEX:
    case CE_TWMSOURCEX:
        return p->wmsourcex;
    case TC_SOURCE_Y:
    case CE_WMSOURCEY:
    case CE_TWMSOURCEY:
        return p->wmsourcey;
    case TC_DEST_X:
    case CE_WMDESTX:
    case CE_TWMDESTX:
        return p->wmdestx;
    case TC_DEST_Y:
    case CE_WMDESTY:
    case CE_TWMDESTY:
        return p->wmdesty;
    case CE_WMCLIPLEFT:
        return p->wmclipleft;
    case CE_WMCLIPRIGHT:
        return p->wmclipright;
    case CE_WMCLIPTOP:
        return p->wmcliptop;
    case CE_WMCLIPBOTTOM:
        return p->wmclipbottom;
    case CE_STATUS:
        v = ST_READY | ST_NO_DAUGHTERBOARD | (p->status & ~ST_VBLANK);
        if (ce_in_vblank()) {
            v |= ST_VBLANK;
        }
        return v;
    case CE_STATUS + 1:
    case CE_STATUS + 2:
        return 0;
    case TC_START_WMOVE:
        p->wm_int_pending = 0;
        return 0;
    case CE_RUG_REV:
        return p->misc;
    case TC_FBEN:
        return p->fb_enable[0];
    case TC_REN:
        return p->read_enable[0];
    case TC_WEN:
        return p->write_enable[0];
    case TC_PRR:
        return p->read_enable[0] ? 0 : p->prr[0];
    case TC_WRR:
        return p->read_enable[0] ? 0 : p->wrr[0];
    }
    return 0xffff;
}

static uint16_t ce_ctrl_read(HPCatseyeState *s, int reg)
{
    uint16_t v = 0;

    for (int i = 0; i < CE_PLANES; i++) {
        v |= ce_plane_read(s, i, reg);
    }
    ce_update_irq(s);
    return v;
}

static void hp_catseye_reset(DeviceState *dev);

static uint16_t ce_word_read(HPCatseyeState *s, hwaddr addr)
{
    if (addr >= 0x4000 && addr < 0x4900) {
        return ce_ctrl_read(s, (addr - 0x4000) >> 1);
    }
    if (addr >= 0x6000 && addr < 0x6100) {
        return nereid_read(&s->nereid, (addr - 0x6000) >> 1);
    }
    if ((addr >> 1) == 1) {
        return s->intreg | (ce_irq_pending(s) ? 0x40 : 0);
    }
    return 0xff00 | s->rom[(addr >> 1) & (CE_ROM_SIZE - 1)];
}

static void ce_word_write(HPCatseyeState *s, hwaddr addr, uint16_t data,
                          uint16_t mask)
{
    if (addr >= 0x4000 && addr < 0x4900) {
        ce_ctrl_write(s, (addr - 0x4000) >> 1, data, mask);
        return;
    }
    if (addr >= 0x6000 && addr < 0x6100) {
        nereid_write(&s->nereid, (addr - 0x6000) >> 1, data);
        return;
    }
    switch (addr >> 1) {
    case 0:
        hp_catseye_reset(DEVICE(s));
        break;
    case 1:
        s->intreg = data & ~0x40;
        ce_update_irq(s);
        break;
    }
}

static uint64_t ce_ctrl_mr_read(void *opaque, hwaddr addr, unsigned size)
{
    uint16_t v = ce_word_read(opaque, addr & ~1);

    if (size == 1) {
        return (addr & 1) ? (v & 0xff) : (v >> 8);
    }
    return v;
}

static void ce_ctrl_mr_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    if (size == 1) {
        if (addr & 1) {
            ce_word_write(opaque, addr & ~1, val & 0xff, 0x00ff);
        } else {
            ce_word_write(opaque, addr, (val & 0xff) << 8, 0xff00);
        }
    } else {
        ce_word_write(opaque, addr, val, 0xffff);
    }
}

static const MemoryRegionOps ce_ctrl_ops = {
    .read = ce_ctrl_mr_read,
    .write = ce_ctrl_mr_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

/* ---- display ---- */

static void ce_invalidate(void *opaque)
{
    HPCatseyeState *s = opaque;

    s->full_update = true;
}

static bool ce_update(void *opaque)
{
    HPCatseyeState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    bool blink = (qemu_clock_get_ms(QEMU_CLOCK_REALTIME) / 200) & 1;
    uint8_t shown = 0;
    bool blinking = false;
    int first = -1;

    if (surface_bits_per_pixel(surface) != 32) {
        return true;
    }
    for (int i = 0; i < CE_PLANES; i++) {
        CatseyePlane *p = &s->p[i];

        if (p->blink_enable) {
            blinking = true;
        }
        if (p->display_enable && !(p->blink_enable && !blink)) {
            shown |= 1 << i;
        }
    }
    if (blinking && blink != s->blink_on) {
        s->full_update = true;
    }
    s->blink_on = blink;
    if (s->nereid.changed) {
        s->nereid.changed = false;
        s->full_update = true;
    }

    for (int y = 0; y <= CE_HEIGHT; y++) {
        bool draw = y < CE_HEIGHT && (s->full_update || test_bit(y, s->dirty));

        if (draw) {
            const uint8_t *v = s->vram[VIDEO] + y * CE_FB_WIDTH;
            const uint8_t *o = s->vram[OVERLAY] + y * CE_FB_WIDTH;
            uint32_t *dst = (uint32_t *)(surface_data(surface) +
                                         y * surface_stride(surface));

            clear_bit(y, s->dirty);
            for (int x = 0; x < CE_WIDTH; x++) {
                dst[x] = nereid_colour(&s->nereid, v[x] & shown, o[x] & shown);
            }
            if (first < 0) {
                first = y;
            }
        } else if (first >= 0) {
            qemu_console_update(s->con, 0, first, CE_WIDTH, y - first);
            first = -1;
        }
    }
    s->full_update = false;
    return true;
}

static const GraphicHwOps ce_gfx_ops = {
    .invalidate = ce_invalidate,
    .gfx_update = ce_update,
};

/* ---- device ---- */

static void hp_catseye_reset(DeviceState *dev)
{
    HPCatseyeState *s = HP300_CATSEYE(dev);

    s->intreg = 0;
    memset(s->p, 0, sizeof(s->p));
    for (int i = 0; i < CE_PLANES; i++) {
        s->p[i].display_enable = 0x100 << i;
    }
    s->full_update = true;
    ce_update_irq(s);
}

static void hp_catseye_power_on(DeviceState *dev)
{
    HPCatseyeState *s = HP300_CATSEYE(dev);

    memset(s->vram[VIDEO], 0, CE_VRAM_SIZE);
    memset(s->vram[OVERLAY], 0, CE_VRAM_SIZE);
    nereid_reset(&s->nereid);
    hp_catseye_reset(dev);
}

static void hp_catseye_realize(DeviceState *dev, Error **errp)
{
    HPCatseyeState *s = HP300_CATSEYE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    g_autofree char *path = NULL;
    const char *rom = s->romfile ? s->romfile : CE_ROM_FILE;

    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, rom);
    if ((!path || load_image_size(path, s->rom, CE_ROM_SIZE) != CE_ROM_SIZE) &&
        !qtest_enabled()) {
        error_setg(errp, "hp98550: cannot load the card ROM %s (32 KB)", rom);
        return;
    }

    s->vram[VIDEO] = g_malloc0(CE_VRAM_SIZE);
    s->vram[OVERLAY] = g_malloc0(CE_VRAM_SIZE);
    s->dirty = bitmap_new(CE_FB_ROWS);

    memory_region_init_io(&s->vram_mr, OBJECT(dev), &ce_vram_ops, s,
                          "hp98550.vram", CE_VRAM_SIZE);
    sysbus_init_mmio(sbd, &s->vram_mr);
    memory_region_init_io(&s->ctrl_mr, OBJECT(dev), &ce_ctrl_ops, s,
                          "hp98550.ctrl", 0x10000);
    sysbus_init_mmio(sbd, &s->ctrl_mr);
    qdev_init_gpio_out_named(dev, s->irq, "irq", HP300_IRQ_LEVELS);

    s->vblank_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ce_vblank_timer, s);
    timer_mod(s->vblank_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              CE_ACTIVE_NS);

    s->con = qemu_graphic_console_create(dev, 0, &ce_gfx_ops, s);
    qemu_console_resize(s->con, CE_WIDTH, CE_HEIGHT);
}

static int hp_catseye_post_load(void *opaque, int version_id)
{
    HPCatseyeState *s = opaque;

    s->full_update = true;
    return 0;
}

static const VMStateDescription vmstate_catseye_plane = {
    .name = "hp98550/plane",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(write_enable, CatseyePlane, 2),
        VMSTATE_UINT16_ARRAY(read_enable, CatseyePlane, 2),
        VMSTATE_UINT16_ARRAY(fb_enable, CatseyePlane, 2),
        VMSTATE_UINT16(display_enable, CatseyePlane),
        VMSTATE_UINT16(blink_enable, CatseyePlane),
        VMSTATE_UINT16(sync_enable, CatseyePlane),
        VMSTATE_UINT16(wm_int_pending, CatseyePlane),
        VMSTATE_UINT16(vblank_int_pending, CatseyePlane),
        VMSTATE_UINT16(wm_int_enable, CatseyePlane),
        VMSTATE_UINT16(vblank_int_enable, CatseyePlane),
        VMSTATE_UINT16(rugsc, CatseyePlane),
        VMSTATE_UINT16(misc, CatseyePlane),
        VMSTATE_UINT16(wmx, CatseyePlane),
        VMSTATE_UINT16(wmwidth, CatseyePlane),
        VMSTATE_UINT16(wmheight, CatseyePlane),
        VMSTATE_UINT16(wmsourcex, CatseyePlane),
        VMSTATE_UINT16(wmsourcey, CatseyePlane),
        VMSTATE_UINT16(wmdestx, CatseyePlane),
        VMSTATE_UINT16(wmdesty, CatseyePlane),
        VMSTATE_UINT16(wmclipleft, CatseyePlane),
        VMSTATE_UINT16(wmclipright, CatseyePlane),
        VMSTATE_UINT16(wmcliptop, CatseyePlane),
        VMSTATE_UINT16(wmclipbottom, CatseyePlane),
        VMSTATE_UINT16_2DARRAY(patterns, CatseyePlane, 2, 128),
        VMSTATE_UINT16(linepath, CatseyePlane),
        VMSTATE_UINT16(linetype, CatseyePlane),
        VMSTATE_UINT16_ARRAY(prr, CatseyePlane, 2),
        VMSTATE_UINT16_ARRAY(wrr, CatseyePlane, 2),
        VMSTATE_UINT16_ARRAY(trr, CatseyePlane, 2),
        VMSTATE_UINT16_ARRAY(trrctl, CatseyePlane, 2),
        VMSTATE_UINT16_ARRAY(color, CatseyePlane, 2),
        VMSTATE_UINT16_ARRAY(vb, CatseyePlane, 2),
        VMSTATE_UINT16(acntrl, CatseyePlane),
        VMSTATE_UINT16_ARRAY(planemode, CatseyePlane, 2),
        VMSTATE_UINT16(status, CatseyePlane),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_hp_catseye = {
    .name = "hp98550",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = hp_catseye_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER_POINTER_UNSAFE(vram[VIDEO], HPCatseyeState, 0,
                                      CE_VRAM_SIZE),
        VMSTATE_BUFFER_POINTER_UNSAFE(vram[OVERLAY], HPCatseyeState, 0,
                                      CE_VRAM_SIZE),
        VMSTATE_UINT8(intreg, HPCatseyeState),
        VMSTATE_STRUCT_ARRAY(p, HPCatseyeState, CE_PLANES, 1,
                             vmstate_catseye_plane, CatseyePlane),
        VMSTATE_STRUCT(nereid, HPCatseyeState, 1, vmstate_hp_nereid,
                       HPNereid),
        VMSTATE_TIMER_PTR(vblank_timer, HPCatseyeState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property hp_catseye_properties[] = {
    DEFINE_PROP_STRING("romfile", HPCatseyeState, romfile),
};

static void hp_catseye_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = hp_catseye_realize;
    device_class_set_legacy_reset(dc, hp_catseye_power_on);
    device_class_set_props(dc, hp_catseye_properties);
    dc->vmsd = &vmstate_hp_catseye;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo hp_catseye_info = {
    .name = TYPE_HP300_CATSEYE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(HPCatseyeState),
    .class_init = hp_catseye_class_init,
};

static void hp_catseye_register_types(void)
{
    type_register_static(&hp_catseye_info);
}

type_init(hp_catseye_register_types)
