/*
 * SGI Newport graphics: the REX3 raster engine.
 *
 * The REX3 draws spans, blocks and lines into the frame buffer, copies
 * inside it, and moves pixels between it and the host port. A primitive
 * starts with an access to a register's GO address and is finished when
 * this returns.
 *
 * draw_generic() is the reference: one pixel at a time, every feature.
 * draw_fill() and draw_copy() do whole rows for the common flat fills,
 * stipples and copies, and draw_variant() is the generic code compiled
 * for the common pixel formats. They must give the same result; set
 * generic_only to do without them.
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 *
 * The parts that come from IRIS are under this licence:
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "sgi_newport_int.h"

enum { OP_NOOP, OP_READ, OP_DRAW, OP_SCR2SCR };
enum { ADR_SPAN, ADR_BLOCK, ADR_I_LINE, ADR_F_LINE, ADR_A_LINE };
enum { PLANES_RGB = 1, PLANES_RGBA = 2, PLANES_OLAY = 4, PLANES_PUP = 5,
       PLANES_CID = 6 };
enum { DEPTH_4, DEPTH_8, DEPTH_12, DEPTH_24 };
enum { HOST_4, HOST_8, HOST_12, HOST_32 };

#define COMPARE_ALWAYS  7
#define LOGICOP_SRC     3

#define DM0_DOSETUP         BIT(5)
#define DM0_ENZPATTERN      BIT(12)

/* The octant's bits, as in BRESOCTINC1 */
#define OCTANT_YDEC     1
#define OCTANT_XDEC     2
#define OCTANT_XMAJOR   4

#define FIX             11              /* fraction bits of a coordinate */
#define ONE             (1 << FIX)
#define COORD_BIAS      4096            /* window coordinates start here */
#define YFLIP_ORIGIN    0x23ff

typedef struct Rex3Rect {
    int x0, x1, y0, y1;
} Rex3Rect;

/* What stays the same for all pixels of a primitive */
typedef struct Rex3Prim {
    uint32_t *plane;            /* NULL: these planes don't exist */
    uint32_t shift;
    uint32_t mask;
    uint32_t wmask;
    uint32_t fc_color;
    int xmove, ymove;
    int xwin, ywin;
    Rex3Rect smask[5];
} Rex3Prim;

/* ---- Colours ---------------------------------------------------------- */

static inline uint32_t clamp_component(uint32_t c)
{
    uint32_t v = (c >> 11) & 0x1ff;

    if ((c & BIT(31)) || v >= 0x180) {
        return 0;
    }
    return MIN(v, 0xff);
}

static inline uint32_t clamp_shade(uint32_t c)
{
    uint32_t v = (c >> 11) & 0x1ff;

    if ((c & BIT(31)) || v >= 0x180) {
        return 0;
    }
    return v > 0xff ? 0x7ffff : c;
}

static inline uint32_t get_colori(const NewportRex3 *s, bool rgb)
{
    if (rgb) {
        return clamp_component(s->colorblue) << 16 |
               clamp_component(s->colorgrn) << 8 |
               clamp_component(s->colorred);
    }
    return s->colorred >> 11;
}

static inline uint32_t compress4(uint32_t v)
{
    return ((v >> 23) & 1) << 3 | ((v >> 14) & 3) << 1 | ((v >> 7) & 1);
}

static inline uint32_t compress8(uint32_t v)
{
    return ((v >> 22) & 3) << 6 | ((v >> 13) & 7) << 3 | ((v >> 5) & 7);
}

static inline uint32_t compress12(uint32_t v)
{
    return ((v >> 20) & 0xf) << 8 | ((v >> 12) & 0xf) << 4 | ((v >> 4) & 0xf);
}

/* One component: @v has 4 fraction bits, and @max is the largest result */
static inline uint32_t dither1(uint32_t v, uint32_t max, uint32_t threshold)
{
    return MIN((v >> 4) + ((v & 0xf) > threshold), max);
}

static inline uint32_t dither_threshold(int x, int y)
{
    return (0x5d7f91b36e4ca280ull >> (((y & 3) << 2 | (x & 3)) * 4)) & 0xf;
}

static inline uint32_t compress_dither(uint32_t v, unsigned depth, int x, int y)
{
    uint32_t t = dither_threshold(x, y);
    uint32_t r = v & 0xff, g = (v >> 8) & 0xff, b = (v >> 16) & 0xff;

    switch (depth) {
    case DEPTH_4:
        return dither1((b >> 3) - (b >> 4), 1, t) << 3 |
               dither1((g >> 2) - (g >> 4), 3, t) << 1 |
               dither1((r >> 3) - (r >> 4), 1, t);
    case DEPTH_8:
        return dither1((b >> 2) - (b >> 4), 3, t) << 6 |
               dither1((g >> 1) - (g >> 4), 7, t) << 3 |
               dither1((r >> 1) - (r >> 4), 7, t);
    case DEPTH_12:
        return dither1(b - (b >> 4), 15, t) << 8 |
               dither1(g - (g >> 4), 15, t) << 4 |
               dither1(r - (r >> 4), 15, t);
    default:
        return v;
    }
}

/* 24-bit BGR to the depth of the planes. A colour index stays as it is. */
static QEMU_ALWAYS_INLINE uint32_t compress(const Rex3Mode *m, uint32_t v,
                                            int x, int y)
{
    if (!m->rgb) {
        return v;
    }
    if (m->dither) {
        return compress_dither(v, m->depth, x, y);
    }
    switch (m->depth) {
    case DEPTH_4:
        return compress4(v);
    case DEPTH_8:
        return compress8(v);
    case DEPTH_12:
        return compress12(v);
    default:
        return v;
    }
}

static QEMU_ALWAYS_INLINE uint32_t expand(const Rex3Mode *m, uint32_t v)
{
    if (!m->rgb) {
        return v;
    }
    switch (m->depth) {
    case DEPTH_4:
        return newport_expand4(v);
    case DEPTH_8:
        return newport_expand8(v);
    case DEPTH_12:
        return newport_expand12(v);
    default:
        return v;
    }
}

/* Copy a pixel to all the places in the word that WRMASK may choose from */
static QEMU_ALWAYS_INLINE uint32_t amplify(const Rex3Mode *m, uint32_t v)
{
    switch (m->planes) {
    case PLANES_RGB:
    case PLANES_RGBA:
        switch (m->depth) {
        case DEPTH_4:
            return v | v << 4;
        case DEPTH_8:
            return v | v << 8;
        case DEPTH_12:
            return v | v << 12;
        default:
            return v;
        }
    case PLANES_OLAY:
        return v << 8 | v << 16;
    case PLANES_CID:
        return v | v << 4;
    case PLANES_PUP:
        return v << 2 | v << 6;
    default:
        return 0;
    }
}

static QEMU_ALWAYS_INLINE uint32_t logic_op(unsigned op, uint32_t s, uint32_t d)
{
    switch (op) {
    case 0x0:
        return 0;
    case 0x1:
        return s & d;
    case 0x2:
        return s & ~d;
    case 0x3:
        return s;
    case 0x4:
        return ~s & d;
    case 0x5:
        return d;
    case 0x6:
        return s ^ d;
    case 0x7:
        return s | d;
    case 0x8:
        return ~(s | d);
    case 0x9:
        return ~(s ^ d);
    case 0xa:
        return ~d;
    case 0xb:
        return s | ~d;
    case 0xc:
        return ~s;
    case 0xd:
        return ~s | d;
    case 0xe:
        return ~(s & d);
    default:
        return ~0u;
    }
}

static inline bool alpha_compare(unsigned func, uint32_t a, uint32_t ref)
{
    /* bit 0: less, bit 1: equal, bit 2: greater */
    return func & (a < ref ? 1 : a == ref ? 2 : 4);
}

static inline uint32_t blend_factor(unsigned sel, uint32_t c, uint32_t a)
{
    switch (sel) {
    case 1:
        return 255;
    case 2:
        return c;
    case 3:
        return 255 - c;
    case 4:
        return a;
    case 5:
        return 255 - a;
    default:
        return 0;
    }
}

static uint32_t blend(const Rex3Mode *m, uint32_t src, uint32_t dst)
{
    uint32_t sa = src >> 24;
    uint32_t res = 0;
    int i;

    for (i = 0; i < 32; i += 8) {
        uint32_t s = (src >> i) & 0xff;
        uint32_t d = (dst >> i) & 0xff;
        /* without BLENDALPHA, alpha itself is multiplied by one */
        uint32_t a = i == 24 && !m->blendalpha ? 255 : sa;
        uint32_t v = (s * blend_factor(m->sfactor, d, a) +
                      d * blend_factor(m->dfactor, s, sa)) / 255;

        res |= MIN(v, 255) << i;
    }
    return res;
}

/*
 * The RAM planes of a 24-bit pixel, bits 23..0, are B0 R0 G0 ... B7 R7 G7.
 * With RWPACKED set, WRMASK and COLORVRAM are in this order.
 */
static uint32_t planes_component(uint32_t v)
{
    v &= 0x249249;
    v = (v | v >> 2) & 0x0c30c3;
    v = (v | v >> 4) & 0x00f00f;
    v = (v | v >> 8) & 0x0000ff;
    return revbit8(v);
}

static uint32_t planes_to_bgr(uint32_t v)
{
    return planes_component(v >> 1) | planes_component(v) << 8 |
           planes_component(v >> 2) << 16;
}

/* ---- Decoding the mode registers -------------------------------------- */

static void decode_mode(const NewportRex3 *s, Rex3Mode *m)
{
    uint32_t dm0 = s->drawmode0;
    uint32_t dm1 = s->drawmode1;
    bool is_host;

    m->opcode = extract32(dm0, 0, 2);
    m->adrmode = extract32(dm0, 2, 3);
    m->colorhost = extract32(dm0, 6, 1);
    m->alphahost = extract32(dm0, 7, 1);
    m->stoponx = extract32(dm0, 8, 1);
    m->stopony = extract32(dm0, 9, 1);
    m->skipfirst = extract32(dm0, 10, 1);
    m->skiplast = extract32(dm0, 11, 1);
    m->enzpattern = extract32(dm0, 12, 1);
    m->enlspattern = extract32(dm0, 13, 1);
    m->lsadvlast = m->enlspattern && extract32(dm0, 14, 1);
    m->length32 = extract32(dm0, 15, 1);
    m->zpopaque = extract32(dm0, 16, 1);
    m->lsopaque = extract32(dm0, 17, 1);
    m->shade = extract32(dm0, 18, 1);
    m->lronly = extract32(dm0, 19, 1);
    m->xyoffset = extract32(dm0, 20, 1);
    m->ciclamp = extract32(dm0, 21, 1);
    m->endptfilter = extract32(dm0, 22, 1);
    m->ystride = extract32(dm0, 23, 1);

    m->planes = extract32(dm1, 0, 3);
    m->depth = extract32(dm1, 3, 2);
    m->dblsrc = extract32(dm1, 5, 1);
    m->yflip = extract32(dm1, 6, 1);
    m->rwpacked = extract32(dm1, 7, 1);
    m->hostdepth = extract32(dm1, 8, 2);
    m->rwdouble = extract32(dm1, 10, 1);
    m->swapendian = extract32(dm1, 11, 1);
    m->compare = extract32(dm1, 12, 3);
    m->rgb = extract32(dm1, 15, 1);
    m->dither = extract32(dm1, 16, 1) && m->rgb && m->depth != DEPTH_24;
    m->blend = extract32(dm1, 18, 1);
    m->sfactor = extract32(dm1, 19, 3);
    m->dfactor = extract32(dm1, 22, 3);
    m->backblend = extract32(dm1, 25, 1);
    m->blendalpha = extract32(dm1, 27, 1);
    m->logicop = extract32(dm1, 28, 4);

    m->ensmask = extract32(s->clipmode, 0, 5);
    m->cid_mask = extract32(s->clipmode, 9, 4);
    m->cidtest = m->cid_mask != 0xf;

    /* A copy moves pixels that are dithered already. */
    if (m->opcode == OP_SCR2SCR) {
        m->dither = extract32(dm1, 17, 1) && m->dither;
    }

    /*
     * A fast clear has no work for each pixel, but the chip does one only
     * for a plain draw without window IDs.
     */
    m->fastclear = extract32(dm1, 17, 1) && m->opcode == OP_DRAW &&
                   !m->cidtest && !m->colorhost;
    if (extract32(dm1, 17, 1)) {
        m->blend = false;
    }
    if (m->fastclear) {
        m->dither = false;
        m->compare = COMPARE_ALWAYS;
        m->enzpattern = false;
        m->enlspattern = false;
        m->lsadvlast = false;
        m->shade = false;
    }

    is_host = m->colorhost || m->alphahost || m->opcode == OP_READ;
    if (!is_host) {
        m->rwpacked = m->rwpacked && m->planes == PLANES_RGB && m->rgb &&
                      m->depth == DEPTH_24;
    }
}

static uint32_t fastclear_color(const NewportRex3 *s, const Rex3Mode *m,
                                bool plane_order)
{
    uint32_t v = s->colorvram;

    if (plane_order) {
        return planes_to_bgr(v);
    }
    switch (m->depth) {
    case DEPTH_4:
        v = m->rgb ? compress4(v) : v & 0xf;
        return v | v << 4 | v << 8 | v << 16;
    case DEPTH_8:
        v = m->rgb ? compress8(v) : v & 0xff;
        return v | v << 8 | v << 16;
    case DEPTH_12:
        v = m->rgb ? compress12(v) : v & 0xfff;
        return v | v << 12;
    default:
        return v & 0xffffff;
    }
}

static void prepare(const NewportRex3 *s, const Rex3Mode *m, Rex3Prim *p)
{
    static const uint8_t second_shift[4] = { 4, 8, 12, 0 };
    static const uint32_t depth_mask[4] = { 0xf, 0xff, 0xfff, 0xffffff };
    bool plane_order = m->planes == PLANES_RGB && m->rgb &&
                       m->depth == DEPTH_24 && m->rwpacked;
    int i;

    p->plane = s->aux;
    switch (m->planes) {
    case PLANES_RGB:
    case PLANES_RGBA:
        p->plane = s->rgb;
        p->shift = m->dblsrc ? second_shift[m->depth] : 0;
        p->mask = depth_mask[m->depth];
        break;
    case PLANES_OLAY:
        p->shift = m->dblsrc ? 16 : 8;
        p->mask = 0xff;
        break;
    case PLANES_PUP:
        p->shift = m->dblsrc ? 6 : 2;
        p->mask = 3;
        break;
    case PLANES_CID:
        p->shift = m->dblsrc ? 4 : 0;
        p->mask = 3;
        break;
    default:
        p->plane = NULL;
        p->shift = 0;
        p->mask = 0;
        break;
    }

    p->wmask = plane_order ? planes_to_bgr(s->wrmask) : s->wrmask & 0xffffff;
    p->fc_color = m->fastclear ? fastclear_color(s, m, plane_order) : 0;

    p->xmove = p->ymove = 0;
    if (m->opcode == OP_SCR2SCR || m->xyoffset) {
        p->xmove = (int16_t)(s->xymove >> 16);
        p->ymove = (int16_t)s->xymove;
    }
    p->xwin = (int16_t)(s->xywin >> 16);
    p->ywin = (int16_t)s->xywin;

    for (i = 0; i < 5; i++) {
        if (m->ensmask & BIT(i)) {
            p->smask[i].x0 = (int16_t)(s->smaskx[i] >> 16);
            p->smask[i].x1 = (int16_t)s->smaskx[i];
            p->smask[i].y0 = (int16_t)(s->smasky[i] >> 16);
            p->smask[i].y1 = (int16_t)s->smasky[i];
        }
    }
}

/* ---- The generic pixel path ------------------------------------------- */

static inline bool rect_contains(const Rex3Rect *r, int x, int y)
{
    return x >= r->x0 && x <= r->x1 && y >= r->y0 && y <= r->y1;
}

/* Returns the word of the frame buffer, or -1 if there is no such pixel */
static QEMU_ALWAYS_INLINE int fb_address(const Rex3Mode *m, int x, int y,
                                         int limit)
{
    x -= COORD_BIAS;
    y = m->yflip ? YFLIP_ORIGIN - y : y - COORD_BIAS;
    if (x < 0 || x >= limit || y < 0 || y >= NEWPORT_FB_HEIGHT) {
        return -1;
    }
    return y * NEWPORT_FB_STRIDE + x;
}

static QEMU_ALWAYS_INLINE int dst_address(const Rex3Mode *m, const Rex3Prim *p,
                                          int x, int y)
{
    x += p->xmove;
    y += p->ymove;

    /* Mask 0 is relative to the window, the others are on the screen. */
    if ((m->ensmask & 1) && !rect_contains(&p->smask[0], x, y)) {
        return -1;
    }
    x += p->xwin;
    y += p->ywin;
    if (m->ensmask & 0x1e) {
        int i;

        for (i = 1; i < 5; i++) {
            if ((m->ensmask & BIT(i)) && rect_contains(&p->smask[i], x, y)) {
                break;
            }
        }
        if (i == 5) {
            return -1;
        }
    }
    return fb_address(m, x, y, NEWPORT_FB_WIDTH);
}

/*
 * To be called when the line has its new pixels: the display may look at the
 * frame buffer at any time, from another thread.
 */
static QEMU_ALWAYS_INLINE void mark_dirty(NewportRex3 *s, int line)
{
    qatomic_store_release(&s->dirty[line], 1);
}

static QEMU_ALWAYS_INLINE uint32_t read_plane(const Rex3Prim *p, int addr)
{
    return p->plane ? (p->plane[addr] >> p->shift) & p->mask : 0;
}

static QEMU_ALWAYS_INLINE void write_plane(NewportRex3 *s, const Rex3Prim *p,
                                           int addr, uint32_t val)
{
    if (p->plane) {
        p->plane[addr] = (p->plane[addr] & ~p->wmask) | (val & p->wmask);
        mark_dirty(s, addr / NEWPORT_FB_STRIDE);
    }
}

static QEMU_ALWAYS_INLINE bool cid_allows(const NewportRex3 *s,
                                          const Rex3Mode *m, int addr)
{
    return !m->cidtest || (m->cid_mask & BIT(s->aux[addr] & 3));
}

/* pixels in a host word */
static QEMU_ALWAYS_INLINE unsigned host_count(const Rex3Mode *m)
{
    static const uint8_t count[4] = { 4, 4, 2, 1 };

    return m->rwpacked ? count[m->hostdepth] << m->rwdouble : 1;
}

/* bits between two pixels in a host word */
static QEMU_ALWAYS_INLINE unsigned host_shift(const Rex3Mode *m)
{
    static const uint8_t shift[4] = { 8, 8, 16, 32 };

    return m->rwpacked ? shift[m->hostdepth] : 0;
}

/* HOSTRW with the first pixel at the top */
static QEMU_ALWAYS_INLINE uint64_t host_word(const NewportRex3 *s,
                                             const Rex3Mode *m)
{
    uint64_t v = s->hostrw;

    if (m->swapendian) {
        v = m->rwdouble ? bswap64(v) : deposit64(v, 32, 32, bswap32(v >> 32));
    }
    return v;
}

/* The pixel at the top of a host word */
static QEMU_ALWAYS_INLINE uint32_t host_pixel(const Rex3Mode *m, uint64_t v)
{
    uint32_t pixel;

    switch (m->hostdepth) {
    case HOST_4:
        pixel = (v >> 56) & 0xf;
        return m->rgb ? newport_expand4(pixel) : pixel;
    case HOST_8:
        pixel = v >> 56;
        return m->rgb ? newport_expand8(pixel) : pixel;
    case HOST_12:
        pixel = (v >> 48) & 0xfff;
        return m->rgb ? newport_expand12(pixel) : pixel;
    default:
        return v >> 32;
    }
}

static QEMU_ALWAYS_INLINE uint32_t fetch_host_pixel(NewportRex3 *s,
                                                    const Rex3Mode *m)
{
    uint64_t v;
    uint32_t pixel;

    if (s->hostcnt == 0) {
        s->host_shifter = host_word(s, m);
        s->host_used = 1;
        s->hostcnt = host_count(m);
    }

    v = s->host_shifter;
    pixel = host_pixel(m, v);
    /* With only alpha from the host, a pixel is one byte of alpha. */
    if (m->alphahost && !m->colorhost && m->hostdepth <= HOST_8) {
        pixel = (pixel & 0xffffff) | (uint32_t)(v >> 56) << 24;
    }
    s->host_shifter = v << host_shift(m);
    s->hostcnt--;
    return pixel;
}

static void send_host_word(NewportRex3 *s, const Rex3Mode *m)
{
    uint64_t v = s->host_shifter;

    if (m->swapendian) {
        v = bswap64(v);
    } else if (!m->rwdouble) {
        v <<= 32;
    }
    s->hostrw = v;
    s->host_used = 1;
}

static QEMU_ALWAYS_INLINE void store_host_pixel(NewportRex3 *s,
                                                const Rex3Mode *m, uint32_t v)
{
    uint64_t acc;

    if (s->hostcnt == 0) {
        s->hostcnt = host_count(m);
        s->host_shifter = 0;
    }
    acc = s->host_shifter;
    switch (m->hostdepth) {
    case HOST_4:
        acc = acc << 8 | (m->rgb ? compress4(v) : v & 0xf);
        break;
    case HOST_8:
        acc = acc << 8 | (m->rgb ? compress8(v) : v & 0xff);
        break;
    case HOST_12:
        acc = acc << 16 | (m->rgb ? compress12(v) : v & 0xfff);
        break;
    default:
        acc = acc << 32 | (m->rgb ? v | 0xff000000 : v);
        break;
    }
    s->host_shifter = acc;
    if (--s->hostcnt == 0) {
        send_host_word(s, m);
    }
}

/* Send a word that isn't full. The first pixel goes to the top. */
static void flush_host(NewportRex3 *s, const Rex3Mode *m)
{
    if (s->hostcnt) {
        /* The count can be left over from pixels of another size. */
        s->host_shifter <<= (s->hostcnt * host_shift(m)) & 63;
        send_host_word(s, m);
        s->hostcnt = 0;
    }
}

static QEMU_ALWAYS_INLINE uint32_t source_color(const NewportRex3 *s,
                                                const Rex3Mode *m,
                                                uint32_t host)
{
    uint32_t color = m->colorhost ? host : get_colori(s, m->rgb);
    uint32_t alpha;

    if (m->alphahost) {
        alpha = host >> 24;
    } else if (m->adrmode == ADR_A_LINE) {
        /* An antialiased line takes its alpha from the coverage: full. */
        alpha = 0xff;
    } else {
        alpha = clamp_component(s->coloralpha);
    }
    return (color & 0xffffff) | alpha << 24;
}

static QEMU_ALWAYS_INLINE void pixel_draw(NewportRex3 *s, const Rex3Mode *m,
                                          const Rex3Prim *p, int x, int y)
{
    bool background = false;
    uint32_t host = 0;
    uint32_t src, res;
    int addr;

    if (m->enzpattern && !((s->zpattern >> s->zpat_bit) & 1)) {
        if (!m->zpopaque) {
            return;
        }
        background = true;
    }
    if (m->enlspattern && !((s->lspattern >> s->pat_bit) & 1)) {
        if (!m->lsopaque) {
            return;
        }
        background = true;
    }
    /* A pixel that is clipped away takes its host data all the same. */
    if (!background && (m->alphahost || m->colorhost)) {
        host = fetch_host_pixel(s, m);
    }

    addr = dst_address(m, p, x, y);
    if (addr < 0 || !cid_allows(s, m, addr)) {
        return;
    }
    if (m->fastclear) {
        write_plane(s, p, addr, p->fc_color);
        return;
    }

    src = background ? s->colorback : source_color(s, m, host);
    if (m->compare != COMPARE_ALWAYS &&
        !alpha_compare(m->compare, src >> 24, s->alpharef & 0xff)) {
        return;
    }
    if (m->blend) {
        uint32_t dst = m->backblend ? s->colorback
                                    : expand(m, read_plane(p, addr));

        res = amplify(m, compress(m, blend(m, src, dst), x, y));
    } else {
        res = logic_op(m->logicop, amplify(m, compress(m, src, x, y)),
                       amplify(m, read_plane(p, addr)));
    }
    write_plane(s, p, addr, res);
}

static QEMU_ALWAYS_INLINE void pixel_read(NewportRex3 *s, const Rex3Mode *m,
                                          const Rex3Prim *p, int x, int y)
{
    int addr = fb_address(m, x + p->xmove + p->xwin, y + p->ymove + p->ywin,
                          NEWPORT_FB_STRIDE);

    store_host_pixel(s, m, addr < 0 ? 0 : expand(m, read_plane(p, addr)));
}

static QEMU_ALWAYS_INLINE void pixel_copy(NewportRex3 *s, const Rex3Mode *m,
                                          const Rex3Prim *p, int x, int y)
{
    int from = fb_address(m, x + p->xwin, y + p->ywin, NEWPORT_FB_WIDTH);
    int to = dst_address(m, p, x, y);
    uint32_t src, res;

    if (to < 0 || !cid_allows(s, m, to)) {
        return;
    }
    src = from < 0 ? 0 : expand(m, read_plane(p, from));
    if (m->blend) {
        uint32_t dst = m->backblend ? s->colorback
                                    : expand(m, read_plane(p, to));

        /* only one copy of the pixel here, unlike in a draw */
        res = compress(m, blend(m, src, dst), x, y);
    } else {
        res = logic_op(m->logicop, amplify(m, compress(m, src, x, y)),
                       amplify(m, read_plane(p, to)));
    }
    write_plane(s, p, to, res);
}

static QEMU_ALWAYS_INLINE void pixel(NewportRex3 *s, const Rex3Mode *m,
                                     const Rex3Prim *p, int x, int y)
{
    switch (m->opcode) {
    case OP_READ:
        pixel_read(s, m, p, x, y);
        break;
    case OP_DRAW:
        pixel_draw(s, m, p, x, y);
        break;
    case OP_SCR2SCR:
        pixel_copy(s, m, p, x, y);
        break;
    }
}

static QEMU_ALWAYS_INLINE void step_shade(NewportRex3 *s, const Rex3Mode *m)
{
    if (!m->shade) {
        return;
    }
    s->colorred += s->slopered;
    s->colorgrn += s->slopegrn;
    s->colorblue += s->slopeblue;
    s->coloralpha += s->slopealpha;
    if (m->rgb) {
        s->colorred = clamp_shade(s->colorred);
        s->colorgrn = clamp_shade(s->colorgrn);
        s->colorblue = clamp_shade(s->colorblue);
        s->coloralpha = clamp_shade(s->coloralpha);
    } else if (m->ciclamp) {
        if (m->depth == DEPTH_8 && (s->colorred & BIT(19))) {
            s->colorred = 0x7ffff;
        } else if (m->depth == DEPTH_12 && (s->colorred & BIT(21))) {
            s->colorred = 0x1fffff;
        }
    }
}

static QEMU_ALWAYS_INLINE void step_pattern(NewportRex3 *s, const Rex3Mode *m)
{
    if (m->enzpattern) {
        s->zpat_bit = (s->zpat_bit - 1) & 31;
    }
    if (m->enlspattern) {
        unsigned count = extract32(s->lsmode, 0, 8);

        if (count) {
            count--;
        } else {
            unsigned repeat = extract32(s->lsmode, 8, 8);
            /* the pattern has 17 to 32 bits, from bit 31 down */
            unsigned last = 15 - extract32(s->lsmode, 24, 4);

            count = repeat ? repeat - 1 : 0;
            s->pat_bit = s->pat_bit == last ? 31 : (s->pat_bit - 1) & 31;
        }
        s->lsmode = deposit32(s->lsmode, 0, 8, count);
    }
}

/* ---- The primitives --------------------------------------------------- */

static inline unsigned octant(const NewportRex3 *s)
{
    return extract32(s->bresoctinc1, 24, 3);
}

static QEMU_ALWAYS_INLINE void draw_block(NewportRex3 *s, const Rex3Mode *m,
                                          const Rex3Prim *p)
{
    /*
     * With host data, a GO is good for one host word; the next one goes on
     * from there. But a drawn block with STOPONY set is done in one go, and
     * takes the same word again when it has used it up.
     */
    bool word_stops = m->opcode == OP_READ || (m->colorhost && !m->stopony);
    bool stoponx = m->stoponx || word_stops;
    bool xdec = octant(s) & OCTANT_XDEC;
    bool ydec = octant(s) & OCTANT_YDEC;
    int stepx = xdec ? -ONE : ONE;
    int stepy = (ydec ? -ONE : ONE) * (m->ystride ? 2 : 1);
    bool limited = m->length32 && (abs(s->xend - s->xstart) >> FIX) >= 32;
    int limit = s->xstart + stepx * 32;
    bool first = true;

    for (;;) {
        int x = s->xstart >> FIX;
        int y = s->ystart >> FIX;
        bool x_end;

        s->xstart += stepx;
        x_end = xdec ? s->xstart < s->xend : s->xstart > s->xend;

        /* LRONLY leaves out a row from right to left, but still counts it. */
        if (!(first && m->skipfirst) && !(x_end && m->skiplast) &&
            !(m->lronly && xdec)) {
            pixel(s, m, p, x, y);
        }
        first = false;
        step_shade(s, m);
        step_pattern(s, m);

        if (x_end) {
            s->ystart += stepy;
            s->xstart = s->xsave;
            s->pat_bit = 31;
            s->zpat_bit = 31;
            if (!m->stopony ||
                (ydec ? s->ystart < s->yend : s->ystart > s->yend)) {
                break;
            }
            /* A new row starts with a new host word. */
            if (word_stops && s->hostcnt) {
                break;
            }
            if (m->colorhost && !word_stops) {
                s->hostcnt = 0;
            }
            first = true;
        } else if (limited && (xdec ? s->xstart <= limit
                                    : s->xstart >= limit)) {
            break;
        }
        if (word_stops && s->hostcnt == 0 && s->host_used) {
            break;
        }
        if (!stoponx) {
            break;
        }
    }

    if (m->opcode == OP_READ) {
        flush_host(s, m);
    }
}

/* A span always goes from left to right and leaves YSTART alone. */
static QEMU_ALWAYS_INLINE void draw_span(NewportRex3 *s, const Rex3Mode *m,
                                         const Rex3Prim *p)
{
    bool word_stops = m->opcode == OP_READ || m->colorhost;
    bool stoponx = m->stoponx || word_stops;
    bool limited = m->length32 && ((s->xend - s->xstart) >> FIX) >= 32;
    int limit = s->xstart + 32 * ONE;
    bool first = true;

    if (m->lronly && (octant(s) & OCTANT_XDEC)) {
        return;
    }

    for (;;) {
        int x = s->xstart >> FIX;
        bool x_end;

        s->xstart += ONE;
        x_end = s->xstart > s->xend;

        if (!(first && m->skipfirst) && !(x_end && m->skiplast)) {
            pixel(s, m, p, x, s->ystart >> FIX);
        }
        first = false;
        step_shade(s, m);
        step_pattern(s, m);

        if (x_end) {
            s->pat_bit = 31;
            s->zpat_bit = 31;
            break;
        }
        if (limited && s->xstart >= limit) {
            break;
        }
        if (word_stops && s->hostcnt == 0 && s->host_used) {
            break;
        }
        if (!stoponx) {
            break;
        }
    }

    if (m->opcode == OP_READ) {
        flush_host(s, m);
    }
}

/* Steps for each octant: straight on, and diagonal */
static const struct {
    int8_t x1, y1, x2, y2;
} bres_steps[8] = {
    {  0,  1,  1,  1 }, {  0, -1,  1, -1 },
    {  0,  1, -1,  1 }, {  0, -1, -1, -1 },
    {  1,  0,  1,  1 }, {  1,  0,  1, -1 },
    { -1,  0, -1,  1 }, { -1,  0, -1, -1 },
};

/* The octant's bit in BRESROUND */
static const uint8_t bres_round_bit[8] = { 1, 6, 2, 5, 0, 7, 3, 4 };

/*
 * An end of an antialiased line that isn't on a pixel is left out if the
 * weight for its fraction is 0. The coverage has no other effect here.
 */
static bool endpoint_filtered(int32_t x, int32_t y, uint32_t weights)
{
    unsigned f = extract32(x, 7, 4) + extract32(y, 7, 4);

    /* the weight registers have eight weights */
    return f && (f >= 8 || !extract32(weights, f * 4, 4));
}

static QEMU_ALWAYS_INLINE void draw_line(NewportRex3 *s, const Rex3Mode *m,
                                         const Rex3Prim *p)
{
    unsigned oct = octant(s);
    int x = s->xstart >> FIX;
    int y = s->ystart >> FIX;
    int dx = abs((s->xend >> FIX) - x);
    int dy = abs((s->yend >> FIX) - y);
    int incr1 = extract32(s->bresoctinc1, 0, 20);
    int incr2 = sextract32(s->bresrndinc2, 0, 21);
    int d = sextract32(s->bresd, 0, 27);
    bool straight_on_zero = !(extract32(s->bresrndinc2, 24, 8) &
                              BIT(bres_round_bit[oct]));
    bool one = !m->stoponx && !m->stopony;
    bool skipfirst = m->skipfirst;
    bool skiplast = m->skiplast;
    int count, i;

    if (m->adrmode == ADR_A_LINE && m->endptfilter) {
        skipfirst |= endpoint_filtered(s->xstart, s->ystart, s->aweight0);
        skiplast |= endpoint_filtered(s->xend, s->yend, s->aweight1);
    }

    /*
     * The octant of a line with fractions comes from the exact ends, and
     * near 45 degrees it can disagree with the whole pixels.
     */
    if (m->adrmode == ADR_I_LINE) {
        count = MAX(dx, dy) + 1;
    } else {
        count = (oct & OCTANT_XMAJOR ? dx : dy) + 1;
    }
    if (m->length32) {
        count = MIN(count, 32);
    }
    if (one) {
        count = 1;
        skipfirst = skiplast = false;
    }

    for (i = 0; i < count; i++) {
        bool last = i == count - 1;

        if (!(i == 0 && skipfirst) && !(last && skiplast)) {
            pixel(s, m, p, x, y);
        }
        step_shade(s, m);
        if (!last || m->lsadvlast) {
            step_pattern(s, m);
        }
        /* The next line may go on from the last pixel, so stay on it. */
        if (last && !one) {
            break;
        }
        if (d < 0 || (d == 0 && straight_on_zero)) {
            x += bres_steps[oct].x1;
            y += bres_steps[oct].y1;
            d += incr1;
        } else {
            x += bres_steps[oct].x2;
            y += bres_steps[oct].y2;
            d += incr2;
        }
    }

    s->xstart = x << FIX;
    s->ystart = y << FIX;
    s->bresd = d & 0x7ffffff;
}

static void draw_generic(NewportRex3 *s, const Rex3Mode *m, const Rex3Prim *p)
{
    if (m->opcode == OP_NOOP) {
        return;
    }
    switch (m->adrmode) {
    case ADR_SPAN:
        draw_span(s, m, p);
        break;
    case ADR_BLOCK:
        draw_block(s, m, p);
        break;
    case ADR_I_LINE:
    case ADR_F_LINE:
    case ADR_A_LINE:
        draw_line(s, m, p);
        break;
    }
}

/* ---- Whole rows ------------------------------------------------------- */

/* The rows of a block or span, and what the masks leave of them */
typedef struct Rex3Rows {
    int count;
    int y;                  /* the first row, before the window offset */
    int ystep;
    bool xdec;
    bool limited;           /* LENGTH32 cuts the only row to 32 pixels */
    int to_phys_x;          /* add to a coordinate for the column */
    int x_min, x_max;       /* the columns that may be written */
} Rex3Rows;

/* one row: the coordinates it covers */
typedef struct Rex3Row {
    int len;
    int first;              /* the coordinate of the first pixel */
    int lo, hi;
} Rex3Row;

static int steps(int32_t from, int32_t to, int step)
{
    return to < from ? 1 : (to - from) / step + 1;
}

/*
 * The columns that the masks leave. More than one of the screen masks 1 to 4
 * is rare and left to the generic path.
 */
static bool clip_columns(const Rex3Mode *m, const Rex3Prim *p, Rex3Rows *r)
{
    unsigned screen_masks = m->ensmask & 0x1e;
    int i;

    if (screen_masks & (screen_masks - 1)) {
        return false;
    }
    r->to_phys_x = p->xmove + p->xwin - COORD_BIAS;
    r->x_min = 0;
    r->x_max = NEWPORT_FB_WIDTH - 1;
    if (m->ensmask & 1) {
        r->x_min = MAX(r->x_min, p->smask[0].x0 + p->xwin - COORD_BIAS);
        r->x_max = MIN(r->x_max, p->smask[0].x1 + p->xwin - COORD_BIAS);
    }
    for (i = 1; i < 5; i++) {
        if (m->ensmask & BIT(i)) {
            r->x_min = MAX(r->x_min, p->smask[i].x0 - COORD_BIAS);
            r->x_max = MIN(r->x_max, p->smask[i].x1 - COORD_BIAS);
        }
    }
    return true;
}

/*
 * Whether the primitive is drawn to its end in one go and has no state that
 * must be followed pixel by pixel, except for the colours.
 */
static bool rows_init(const NewportRex3 *s, const Rex3Mode *m,
                      const Rex3Prim *p, Rex3Rows *r)
{
    bool block = m->adrmode == ADR_BLOCK;
    bool xdec = octant(s) & OCTANT_XDEC;

    if (m->adrmode > ADR_BLOCK || !m->stoponx || m->colorhost ||
        m->alphahost || m->enlspattern || m->blend || m->skipfirst ||
        m->skiplast || (m->lronly && xdec) || !p->plane ||
        !clip_columns(m, p, r)) {
        return false;
    }
    r->xdec = block && xdec;

    r->y = s->ystart >> FIX;
    r->ystep = 0;
    r->count = 1;
    if (block) {
        int step = m->ystride ? 2 * ONE : ONE;

        r->ystep = (octant(s) & OCTANT_YDEC) ? -step : step;
        if (m->stopony) {
            r->count = r->ystep < 0 ? steps(s->yend, s->ystart, step)
                                    : steps(s->ystart, s->yend, step);
        }
    }

    r->limited = false;
    if (m->length32 && abs(s->xend - s->xstart) >> FIX >= 32) {
        if (r->xdec ? s->xend > s->xstart : s->xend < s->xstart) {
            return false;       /* an octant that doesn't fit the end */
        }
        r->limited = true;
        r->count = 1;
    }
    return true;
}

/* The screen line of a row, or -1 if nothing of it can be written */
static int row_line(const Rex3Mode *m, const Rex3Prim *p, int y)
{
    int i;

    y += p->ymove;
    if ((m->ensmask & 1) && (y < p->smask[0].y0 || y > p->smask[0].y1)) {
        return -1;
    }
    y += p->ywin;
    for (i = 1; i < 5; i++) {
        if ((m->ensmask & BIT(i)) &&
            (y < p->smask[i].y0 || y > p->smask[i].y1)) {
            return -1;
        }
    }
    y = m->yflip ? YFLIP_ORIGIN - y : y - COORD_BIAS;
    return y >= 0 && y < NEWPORT_FB_HEIGHT ? y : -1;
}

/* Row @n: only the first one starts at XSTART */
static void row_extent(const NewportRex3 *s, const Rex3Rows *r, int n,
                       Rex3Row *row)
{
    int32_t start = n ? s->xsave : s->xstart;

    row->first = start >> FIX;
    if (r->xdec) {
        row->len = r->limited ? 32 : steps(s->xend, start, ONE);
        row->hi = row->first;
        row->lo = row->hi - row->len + 1;
    } else {
        row->len = r->limited ? 32 : steps(start, s->xend, ONE);
        row->lo = row->first;
        row->hi = row->lo + row->len - 1;
    }
}

/* Cut a row to what the masks leave of it. Returns false if that's nothing. */
static bool row_clip(const Rex3Rows *r, Rex3Row *row)
{
    row->lo = MAX(row->lo + r->to_phys_x, r->x_min) - r->to_phys_x;
    row->hi = MIN(row->hi + r->to_phys_x, r->x_max) - r->to_phys_x;
    return row->lo <= row->hi;
}

/* The word of the frame buffer for coordinate 0 of a row */
static uint32_t *row_start(const Rex3Prim *p, const Rex3Rows *r, int line)
{
    return p->plane + line * NEWPORT_FB_STRIDE + r->to_phys_x;
}

/* Leave the registers as the generic path does at the end */
static void rows_finish(NewportRex3 *s, const Rex3Mode *m, const Rex3Rows *r)
{
    if (r->limited) {
        /* the patterns have made a whole turn */
        s->xstart += r->xdec ? -32 * ONE : 32 * ONE;
        return;
    }
    if (m->adrmode == ADR_BLOCK) {
        s->ystart += r->count * r->ystep;
        s->xstart = s->xsave;
    } else {
        s->xstart += steps(s->xstart, s->xend, ONE) * ONE;
    }
    s->pat_bit = 31;
    s->zpat_bit = 31;
}

/* A logic op with a constant source: (dst & and) ^ xor */
typedef struct Rex3Rop {
    uint32_t and;
    uint32_t xor;
} Rex3Rop;

/* One for each place in the dither pattern, or only the first one */
static void make_rops(const Rex3Mode *m, uint32_t color, Rex3Rop rop[16])
{
    int count = m->dither ? 16 : 1;
    int i;

    for (i = 0; i < count; i++) {
        uint32_t src = amplify(m, compress(m, color, i & 3, i >> 2));

        rop[i].xor = logic_op(m->logicop, src, 0);
        rop[i].and = logic_op(m->logicop, src, ~0u) ^ rop[i].xor;
    }
}

static QEMU_ALWAYS_INLINE unsigned rop_index(const Rex3Mode *m, int x, int y)
{
    return m->dither ? (y & 3) << 2 | (x & 3) : 0;
}

static QEMU_ALWAYS_INLINE void rop_row(uint32_t *d, int n, const Rex3Mode *m,
                                       const Rex3Prim *p, Rex3Rop rop)
{
    uint32_t shift = p->shift, mask = p->mask, wmask = p->wmask;
    int i;

    for (i = 0; i < n; i++) {
        uint32_t old = d[i];
        uint32_t v = (amplify(m, (old >> shift) & mask) & rop.and) ^ rop.xor;

        d[i] = (old & ~wmask) | (v & wmask);
    }
}

static void solid_row(uint32_t *d, int n, const Rex3Mode *mode,
                      const Rex3Prim *p, Rex3Rop rop)
{
    Rex3Mode m = *mode;
    int i;

    if (!rop.and) {
        uint32_t keep = ~p->wmask;
        uint32_t set = rop.xor & p->wmask;

        for (i = 0; i < n; i++) {
            d[i] = (d[i] & keep) | set;
        }
        return;
    }
    if (m.planes <= PLANES_RGBA) {
        m.planes = PLANES_RGB;
        switch (m.depth) {
        case DEPTH_8:
            m.depth = DEPTH_8;
            rop_row(d, n, &m, p, rop);
            return;
        case DEPTH_12:
            m.depth = DEPTH_12;
            rop_row(d, n, &m, p, rop);
            return;
        case DEPTH_24:
            m.depth = DEPTH_24;
            rop_row(d, n, &m, p, rop);
            return;
        }
    }
    rop_row(d, n, mode, p, rop);
}

/* A draw in one colour, or in two through the Z pattern */
/*
 * A row of one colour where the pattern has a 1, from left to right: text.
 * The leftmost pixel has the top bit of @bits. There is no branch for each
 * pixel, since the bits of a glyph are hard to predict.
 */
static QEMU_ALWAYS_INLINE void stipple_pixels(const NewportRex3 *s,
                                              uint32_t *d, int len,
                                              uint32_t bits, uint32_t color,
                                              const Rex3Prim *p, bool cidtest,
                                              uint8_t cid_mask)
{
    const uint32_t *cid = s->aux + (d - p->plane);
    int i;

    for (i = 0; i < len; i++) {
        uint32_t wmask = p->wmask & -(bits >> 31);

        if (cidtest) {
            wmask &= -((uint32_t)(cid_mask >> (cid[i] & 3)) & 1);
        }
        d[i] = (d[i] & ~wmask) | (color & wmask);
        bits = rol32(bits, 1);
    }
}

static void stipple_row(const NewportRex3 *s, uint32_t *d, int len,
                        uint32_t bits, uint32_t color, const Rex3Mode *m,
                        const Rex3Prim *p)
{
    if (m->cidtest) {
        stipple_pixels(s, d, len, bits, color, p, true, m->cid_mask);
    } else {
        stipple_pixels(s, d, len, bits, color, p, false, 0);
    }
}

static bool draw_fill(NewportRex3 *s, const Rex3Mode *m, const Rex3Prim *p)
{
    QEMU_UNINITIALIZED Rex3Rop fg[16], bg[16];
    Rex3Rows r;
    bool flat, stipple;
    int n;

    if (m->shade || m->compare != COMPARE_ALWAYS || !rows_init(s, m, p, &r)) {
        return false;
    }

    if (m->fastclear) {
        fg[0].and = 0;
        fg[0].xor = p->fc_color;
    } else {
        make_rops(m, source_color(s, m, 0), fg);
        if (m->enzpattern && m->zpopaque) {
            make_rops(m, s->colorback, bg);
        }
    }
    flat = !m->enzpattern && !m->dither && !m->cidtest;
    stipple = m->enzpattern && !m->zpopaque && !m->dither && !fg[0].and &&
              !r.xdec;

    for (n = 0; n < r.count; n++) {
        int y = r.y + n * (r.ystep >> FIX);
        int line = row_line(m, p, y);
        uint32_t *d;
        Rex3Row row;
        int x;

        row_extent(s, &r, n, &row);
        if (line < 0 || !row_clip(&r, &row)) {
            continue;
        }
        d = row_start(p, &r, line);
        if (flat) {
            solid_row(d + row.lo, row.hi - row.lo + 1, m, p, fg[0]);
            mark_dirty(s, line);
            continue;
        }
        if (stipple) {
            unsigned bit = (n ? 31 : s->zpat_bit) - (row.lo - row.first);

            stipple_row(s, d + row.lo, row.hi - row.lo + 1,
                        rol32(s->zpattern, 31 - (bit & 31)), fg[0].xor, m, p);
            mark_dirty(s, line);
            continue;
        }
        for (x = row.lo; x <= row.hi; x++) {
            const Rex3Rop *rop = &fg[rop_index(m, x, y)];
            uint32_t v;

            if (!cid_allows(s, m, d - p->plane + x)) {
                continue;
            }
            if (m->enzpattern) {
                unsigned bit = (n ? 31 : s->zpat_bit) - abs(x - row.first);

                if (!((s->zpattern >> (bit & 31)) & 1)) {
                    if (!m->zpopaque) {
                        continue;
                    }
                    rop = &bg[rop_index(m, x, y)];
                }
            }
            v = rop->xor;
            if (rop->and) {
                v ^= amplify(m, (d[x] >> p->shift) & p->mask) & rop->and;
            }
            d[x] = (d[x] & ~p->wmask) | (v & p->wmask);
        }
        mark_dirty(s, line);
    }
    rows_finish(s, m, &r);
    return true;
}

/*
 * A line in one colour. It is drawn as draw_line() does it, with the masks
 * made into one rectangle, and without a pattern or anything else that has to
 * be followed from pixel to pixel.
 */
static bool draw_solid_line(NewportRex3 *s, const Rex3Mode *m,
                            const Rex3Prim *p)
{
    unsigned oct = octant(s);
    int x = s->xstart >> FIX;
    int y = s->ystart >> FIX;
    int dx = abs((s->xend >> FIX) - x);
    int dy = abs((s->yend >> FIX) - y);
    int incr1 = extract32(s->bresoctinc1, 0, 20);
    int incr2 = sextract32(s->bresrndinc2, 0, 21);
    int d = sextract32(s->bresd, 0, 27);
    bool straight_on_zero = !(extract32(s->bresrndinc2, 24, 8) &
                              BIT(bres_round_bit[oct]));
    int straight = straight_on_zero ? 1 : 0;    /* straight on if d < this */
    int first, last, count, i, y0, y1, line_step;
    int col, col0, cols, line, line0, lines;
    ptrdiff_t next1, next2;
    uint32_t *fb;
    Rex3Rop rop;
    Rex3Rows r;

    if ((m->adrmode != ADR_I_LINE && m->adrmode != ADR_F_LINE) ||
        (!m->stoponx && !m->stopony) || m->shade || m->enzpattern ||
        m->enlspattern || m->colorhost || m->alphahost || m->dither ||
        m->blend || m->compare != COMPARE_ALWAYS || !p->plane ||
        !clip_columns(m, p, &r)) {
        return false;
    }

    /* the lines of the screen that the masks leave */
    y0 = m->yflip ? YFLIP_ORIGIN - (NEWPORT_FB_HEIGHT - 1) : COORD_BIAS;
    y1 = y0 + NEWPORT_FB_HEIGHT - 1;
    if (m->ensmask & 1) {
        y0 = MAX(y0, p->smask[0].y0 + p->ywin);
        y1 = MIN(y1, p->smask[0].y1 + p->ywin);
    }
    for (i = 1; i < 5; i++) {
        if (m->ensmask & BIT(i)) {
            y0 = MAX(y0, p->smask[i].y0);
            y1 = MIN(y1, p->smask[i].y1);
        }
    }

    if (m->adrmode == ADR_I_LINE) {
        count = MAX(dx, dy) + 1;
    } else {
        count = (oct & OCTANT_XMAJOR ? dx : dy) + 1;
    }
    if (m->length32) {
        count = MIN(count, 32);
    }
    first = m->skipfirst ? 1 : 0;
    last = count - (m->skiplast ? 2 : 1);

    if (m->fastclear) {
        rop.and = 0;
        rop.xor = p->fc_color;
    } else {
        make_rops(m, source_color(s, m, 0), &rop);
    }

    /* from here on, columns and lines count from the edge of the masks */
    line = y + p->ymove + p->ywin;
    fb = p->plane + x + r.to_phys_x +
         (m->yflip ? YFLIP_ORIGIN - line : line - COORD_BIAS) *
         (ptrdiff_t)NEWPORT_FB_STRIDE;
    line_step = m->yflip ? -NEWPORT_FB_STRIDE : NEWPORT_FB_STRIDE;
    next1 = bres_steps[oct].x1 + bres_steps[oct].y1 * line_step;
    next2 = bres_steps[oct].x2 + bres_steps[oct].y2 * line_step;
    col = col0 = x + r.to_phys_x - r.x_min;
    cols = r.x_max - r.x_min;
    line = line0 = line - y0;
    lines = y1 - y0;

    if (cols < 0 || lines < 0) {
        last = -1;
    }

    if (!rop.and && !m->cidtest && last >= 0 &&
        col - count >= 0 && col + count <= cols &&
        line - count >= 0 && line + count <= lines) {
        /* The masks don't cut it, and each pixel is written only once. */
        uint32_t keep = ~p->wmask, set = rop.xor & p->wmask;
        uint32_t *start = fb, old = *fb;
        int diagonal = 0;

        for (i = 1; i < count; i++) {
            int on = -(d < straight);

            *fb = (*fb & keep) | set;
            fb += (next1 & on) | (next2 & ~on);
            d += (incr1 & on) | (incr2 & ~on);
            diagonal += 1 + on;
        }
        if (last == count - 1) {
            *fb = (*fb & keep) | set;
        }
        if (first) {
            *start = old;
        }
        col += (count - 1 - diagonal) * bres_steps[oct].x1 +
               diagonal * bres_steps[oct].x2;
        line += (count - 1 - diagonal) * bres_steps[oct].y1 +
                diagonal * bres_steps[oct].y2;
        goto drawn;
    }

    for (i = 0; ; i++) {
        bool on = d < straight;

        if (i >= first && i <= last &&
            (unsigned)col <= (unsigned)cols &&
            (unsigned)line <= (unsigned)lines &&
            cid_allows(s, m, fb - p->plane)) {
            uint32_t v = rop.xor;

            if (rop.and) {
                v ^= amplify(m, (*fb >> p->shift) & p->mask) & rop.and;
            }
            *fb = (*fb & ~p->wmask) | (v & p->wmask);
        }
        /* The next line may go on from the last pixel, so stay on it. */
        if (i == count - 1) {
            break;
        }
        col += on ? bres_steps[oct].x1 : bres_steps[oct].x2;
        line += on ? bres_steps[oct].y1 : bres_steps[oct].y2;
        fb += on ? next1 : next2;
        d += on ? incr1 : incr2;
    }

drawn:
    if (last >= 0) {
        int from = MAX(MIN(line0, line), 0);
        int to = MIN(MAX(line0, line), lines);

        for (i = from; i <= to; i++) {
            mark_dirty(s, m->yflip ? YFLIP_ORIGIN - (y0 + i)
                                   : y0 + i - COORD_BIAS);
        }
    }

    x += col - col0;
    y += line - line0;
    s->xstart = x << FIX;
    s->ystart = y << FIX;
    s->bresd = d & 0x7ffffff;
    return true;
}

/*
 * A shaded row without a colour that runs into its limits: @color and @slope
 * are red, green and blue at the first pixel to draw, and from there on.
 */
static QEMU_ALWAYS_INLINE void shade_pixels(const NewportRex3 *s, uint32_t *d,
                                            const Rex3Row *row, int y,
                                            const uint32_t color[3],
                                            const uint32_t slope[3],
                                            unsigned bit, int bit_step,
                                            const Rex3Mode *m,
                                            const Rex3Prim *p)
{
    uint32_t r = color[0], g = color[1], b = color[2];
    uint32_t wmask = p->wmask;
    int x;

    for (x = row->lo; x <= row->hi; x++) {
        uint32_t v = (b >> 11) << 16 | (g >> 11) << 8 | r >> 11;
        bool draw = !m->cidtest || cid_allows(s, m, d - p->plane + x);

        if (m->enzpattern) {
            if (!((s->zpattern >> (bit & 31)) & 1)) {
                draw &= m->zpopaque;
                v = s->colorback;
            }
            bit += bit_step;
        }
        if (draw) {
            v = amplify(m, compress(m, v, x, y));
            d[x] = (d[x] & ~wmask) | (v & wmask);
        }
        r += slope[0];
        g += slope[1];
        b += slope[2];
    }
}

static void shade_row(const NewportRex3 *s, uint32_t *d, const Rex3Row *row,
                      int y, const uint32_t color[3], const uint32_t slope[3],
                      unsigned bit, int bit_step, const Rex3Mode *mode,
                      const Rex3Prim *p)
{
    Rex3Mode m = *mode;

    m.planes = PLANES_RGB;
    m.rgb = true;
    if (!m.enzpattern && !m.cidtest) {
        m.enzpattern = false;
        m.cidtest = false;
        if (m.depth == DEPTH_24) {
            m.depth = DEPTH_24;
            m.dither = false;
            shade_pixels(s, d, row, y, color, slope, bit, bit_step, &m, p);
            return;
        } else if (m.depth == DEPTH_12 && m.dither) {
            m.depth = DEPTH_12;
            m.dither = true;
            shade_pixels(s, d, row, y, color, slope, bit, bit_step, &m, p);
            return;
        }
    }
    shade_pixels(s, d, row, y, color, slope, bit, bit_step, &m, p);
}

static bool draw_shaded(NewportRex3 *s, const Rex3Mode *m, const Rex3Prim *p)
{
    uint32_t *const color[4] = {
        &s->colorred, &s->colorgrn, &s->colorblue, &s->coloralpha
    };
    const int32_t slope[4] = {
        s->slopered, s->slopegrn, s->slopeblue, s->slopealpha
    };
    Rex3Rows r;
    int n, i;

    if (!m->shade || !m->rgb || m->planes > PLANES_RGBA ||
        m->logicop != LOGICOP_SRC || m->compare != COMPARE_ALWAYS ||
        !rows_init(s, m, p, &r)) {
        return false;
    }

    for (n = 0; n < r.count; n++) {
        int y = r.y + n * (r.ystep >> FIX);
        int line = row_line(m, p, y);
        unsigned bit = n ? 31 : s->zpat_bit;
        bool linear = true;
        Rex3Row row;
        bool visible;

        row_extent(s, &r, n, &row);
        visible = line >= 0 && row_clip(&r, &row);

        for (i = 0; i < 4; i++) {
            int64_t end = *color[i] + (int64_t)slope[i] * (row.len - 1);

            linear &= *color[i] <= 0x7ffff && end >= 0 && end <= 0x7ffff;
        }

        if (linear) {
            if (visible) {
                int skip = abs((r.xdec ? row.hi : row.lo) - row.first);
                int dir = r.xdec ? -1 : 1;
                uint32_t c[3], sl[3];

                if (r.xdec) {
                    /* draw it from left to right all the same */
                    skip += row.hi - row.lo;
                }
                for (i = 0; i < 3; i++) {
                    c[i] = *color[i] + slope[i] * skip;
                    sl[i] = slope[i] * dir;
                }
                shade_row(s, row_start(p, &r, line), &row, y, c, sl,
                          bit - skip, -dir, m, p);
                mark_dirty(s, line);
            }
            for (i = 0; i < 4; i++) {
                *color[i] += slope[i] * (row.len - 1);
            }
            step_shade(s, m);
        } else {
            uint32_t *d = visible ? row_start(p, &r, line) : NULL;

            for (i = 0; i < row.len; i++) {
                Rex3Row one;

                one.lo = one.hi = r.xdec ? row.first - i : row.first + i;
                if (visible && one.lo >= row.lo && one.lo <= row.hi) {
                    uint32_t c[3], sl[3] = { 0 };

                    c[0] = clamp_component(s->colorred) << 11;
                    c[1] = clamp_component(s->colorgrn) << 11;
                    c[2] = clamp_component(s->colorblue) << 11;
                    shade_pixels(s, d, &one, y, c, sl, bit - i, 0, m, p);
                }
                step_shade(s, m);
            }
            if (visible) {
                mark_dirty(s, line);
            }
        }
    }
    rows_finish(s, m, &r);
    return true;
}

/* The pixels @lo to @hi of a host word, which belongs at column @d */
static QEMU_ALWAYS_INLINE void host_pixels(const NewportRex3 *s, uint32_t *d,
                                           uint64_t v, int lo, int hi, int x,
                                           int y, const Rex3Mode *m,
                                           const Rex3Prim *p)
{
    int i;

    for (i = lo; i <= hi; i++) {
        uint32_t c = host_pixel(m, v << (i * host_shift(m)));

        if (!m->cidtest || cid_allows(s, m, d - p->plane + i)) {
            c = amplify(m, compress(m, c, x + i, y));
            d[i] = (d[i] & ~p->wmask) | (c & p->wmask);
        }
    }
}

/* A host word drawn as it is: images */
static bool draw_host(NewportRex3 *s, const Rex3Mode *mode, const Rex3Prim *p)
{
    Rex3Mode m = *mode;
    bool block = m.adrmode == ADR_BLOCK;
    bool xdec = octant(s) & OCTANT_XDEC;
    unsigned count = host_count(&m);
    unsigned shift = host_shift(&m);
    int x = s->xstart >> FIX, y = s->ystart >> FIX;
    int left = steps(s->xstart, s->xend, ONE);
    int len = MIN(left, count);
    uint64_t v;
    Rex3Rows r;
    int line;

    if (!m.colorhost || s->hostcnt || m.adrmode > ADR_BLOCK ||
        (block && m.stopony) || (xdec && (block || m.lronly)) || m.shade ||
        m.enzpattern || m.enlspattern || m.skipfirst || m.skiplast ||
        m.length32 || m.blend || m.compare != COMPARE_ALWAYS ||
        m.logicop != LOGICOP_SRC || !p->plane || !clip_columns(&m, p, &r)) {
        return false;
    }

    v = host_word(s, &m);
    line = row_line(&m, p, y);
    if (line >= 0) {
        int column = x + r.to_phys_x;
        int lo = MAX(column, r.x_min) - column;
        int hi = MIN(column + len - 1, r.x_max) - column;
        uint32_t *d = p->plane + line * NEWPORT_FB_STRIDE + column;

        if (lo <= hi) {
            if (!m.rgb && !m.cidtest && m.planes == PLANES_RGB &&
                m.depth == DEPTH_8 && m.hostdepth == HOST_8 && m.rwpacked) {
                m.rgb = false;
                m.cidtest = false;
                m.planes = PLANES_RGB;
                m.depth = DEPTH_8;
                m.hostdepth = HOST_8;
                m.rwpacked = true;
                host_pixels(s, d, v, lo, hi, x, y, &m, p);
            } else {
                host_pixels(s, d, v, lo, hi, x, y, &m, p);
            }
            mark_dirty(s, line);
        }
    }

    s->hostcnt = count - len;
    s->host_shifter = len * shift < 64 ? v << (len * shift) : 0;
    s->xstart += len * ONE;
    if (len == left) {
        s->pat_bit = 31;
        s->zpat_bit = 31;
        if (block) {
            int step = m.ystride ? 2 * ONE : ONE;

            s->ystart += (octant(s) & OCTANT_YDEC) ? -step : step;
            s->xstart = s->xsave;
        }
    }
    return true;
}

static QEMU_ALWAYS_INLINE void copy_pixels(uint32_t *d, const uint32_t *src,
                                           int n, int step, const Rex3Mode *m,
                                           const Rex3Prim *p)
{
    uint32_t shift = p->shift, mask = p->mask, wmask = p->wmask;
    int i;

    for (i = 0; i < n; i++, d += step, src += step) {
        uint32_t v = amplify(m, (*src >> shift) & mask);

        if (m->logicop != LOGICOP_SRC) {
            v = logic_op(m->logicop, v, amplify(m, (*d >> shift) & mask));
        }
        *d = (*d & ~wmask) | (v & wmask);
    }
}

static void copy_row(uint32_t *restrict d, const uint32_t *restrict src, int n,
                     const Rex3Mode *mode, const Rex3Prim *p)
{
    Rex3Mode m = *mode;

    if (m.planes <= PLANES_RGBA && m.logicop == LOGICOP_SRC) {
        m.planes = PLANES_RGB;
        m.logicop = LOGICOP_SRC;
        switch (m.depth) {
        case DEPTH_8:
            m.depth = DEPTH_8;
            copy_pixels(d, src, n, 1, &m, p);
            return;
        case DEPTH_12:
            m.depth = DEPTH_12;
            copy_pixels(d, src, n, 1, &m, p);
            return;
        case DEPTH_24:
            m.depth = DEPTH_24;
            copy_pixels(d, src, n, 1, &m, p);
            return;
        }
    }
    copy_pixels(d, src, n, 1, mode, p);
}

static bool draw_copy(NewportRex3 *s, const Rex3Mode *m, const Rex3Prim *p)
{
    QEMU_UNINITIALIZED uint32_t tmp[NEWPORT_FB_WIDTH];
    Rex3Rows r;
    int n;

    if (m->shade || m->cidtest || !rows_init(s, m, p, &r)) {
        return false;
    }
    /*
     * The copy goes through 24-bit colour, which changes nothing, except
     * with dithering or if 8-bit overlay pixels are taken for 4-bit ones.
     */
    if (m->dither ||
        (m->rgb && m->planes == PLANES_OLAY && m->depth == DEPTH_4)) {
        return false;
    }

    /* A source outside the frame buffer reads as 0: not here. */
    for (n = 0; n < r.count; n++) {
        int y = r.y + n * (r.ystep >> FIX) + p->ywin;
        Rex3Row row;

        y = m->yflip ? YFLIP_ORIGIN - y : y - COORD_BIAS;
        if (y < 0 || y >= NEWPORT_FB_HEIGHT) {
            return false;
        }
        row_extent(s, &r, n, &row);
        if (row.lo + p->xwin - COORD_BIAS < 0 ||
            row.hi + p->xwin - COORD_BIAS >= NEWPORT_FB_WIDTH) {
            return false;
        }
    }

    for (n = 0; n < r.count; n++) {
        int y = r.y + n * (r.ystep >> FIX);
        int line = row_line(m, p, y);
        const uint32_t *src;
        uint32_t *d;
        Rex3Row row;
        int len;

        row_extent(s, &r, n, &row);
        if (line < 0 || !row_clip(&r, &row)) {
            continue;
        }
        len = row.hi - row.lo + 1;
        d = row_start(p, &r, line) + row.lo;
        y += p->ywin;
        y = m->yflip ? YFLIP_ORIGIN - y : y - COORD_BIAS;
        src = p->plane + y * NEWPORT_FB_STRIDE + row.lo + p->xwin - COORD_BIAS;

        if (src + len <= d || d + len <= src) {
            copy_row(d, src, len, m, p);
        } else if (r.xdec ? d >= src : d <= src) {
            /* each pixel is read before the copy gets to it */
            memcpy(tmp, src, len * sizeof(*tmp));
            copy_row(d, tmp, len, m, p);
        } else if (r.xdec) {
            copy_pixels(d + len - 1, src + len - 1, len, -1, m, p);
        } else {
            copy_pixels(d, src, len, 1, m, p);
        }
        mark_dirty(s, line);
    }
    rows_finish(s, m, &r);
    return true;
}

/* ---- Starting a primitive --------------------------------------------- */

/*
 * Line setup from end points with a fraction (REX3 specification 3.6.1.2).
 * The specification's table maps the fractions into its octant 1; its y
 * axis points up. In 1/256 pixels all terms are exact. The first pixel is
 * the one the start point is in.
 */
static void setup_fractional(NewportRex3 *s)
{
    int x1 = s->xstart >> 7, y1 = s->ystart >> 7;
    int x2 = s->xend >> 7, y2 = s->yend >> 7;
    int dx = abs(x1 - x2), dy = abs(y1 - y2);
    int xf = x1 & 0xf, yf = 16 - (y1 & 0xf);
    unsigned oct = (y1 > y2 ? OCTANT_YDEC : 0) | (x1 > x2 ? OCTANT_XDEC : 0) |
                   (dx > dy ? OCTANT_XMAJOR : 0);
    int major = MAX(dx, dy), minor = MIN(dx, dy);
    int incr1, incr2, d, t;

    switch (oct) {
    case 0:
        t = 16 - yf;
        yf = xf;
        xf = t;
        break;
    case 1:
        t = xf;
        xf = yf;
        yf = t;
        break;
    case 2:
        t = 16 - xf;
        xf = 16 - yf;
        yf = t;
        break;
    case 3:
        t = 16 - xf;
        xf = yf;
        yf = t;
        break;
    case 4:
        yf = 16 - yf;
        break;
    case 6:
        xf = 16 - xf;
        yf = 16 - yf;
        break;
    case 7:
        xf = 16 - xf;
        break;
    }
    incr1 = 32 * minor;
    incr2 = 32 * (minor - major);
    d = 16 * (3 * minor - 2 * major) + 2 * (major * yf - minor * xf);

    s->bresoctinc1 = deposit32(s->bresoctinc1, 24, 3, oct);
    s->bresoctinc1 = deposit32(s->bresoctinc1, 0, 20, incr1);
    s->bresrndinc2 = deposit32(s->bresrndinc2, 0, 21, incr2);
    s->bresd = d & 0x7ffffff;
    s->xstart = (x1 >> 4) << FIX;
    s->ystart = (y1 >> 4) << FIX;
}

static void setup(NewportRex3 *s)
{
    unsigned adrmode = extract32(s->drawmode0, 2, 3);
    int dx = s->xend - s->xstart, dy = s->yend - s->ystart;
    int adx = abs(dx) >> FIX, ady = abs(dy) >> FIX;
    int major = MAX(adx, ady), minor = MIN(adx, ady);
    unsigned oct = (dy < 0 ? OCTANT_YDEC : 0) | (dx < 0 ? OCTANT_XDEC : 0) |
                   (adx > ady ? OCTANT_XMAJOR : 0);

    if (adrmode == ADR_F_LINE || adrmode == ADR_A_LINE) {
        setup_fractional(s);
        return;
    }
    s->bresoctinc1 = deposit32(s->bresoctinc1, 24, 3, oct);
    s->bresoctinc1 = deposit32(s->bresoctinc1, 0, 20, 2 * minor);
    s->bresrndinc2 = deposit32(s->bresrndinc2, 0, 21, 2 * (minor - major));
    s->bresd = (2 * minor - major) & 0x7ffffff;
}

/* Returns false if this primitive needs the generic path */
static bool draw_fast(NewportRex3 *s, const Rex3Mode *m, const Rex3Prim *p)
{
    switch (m->opcode) {
    case OP_DRAW:
        if (m->adrmode > ADR_BLOCK) {
            return draw_solid_line(s, m, p);
        }
        return draw_fill(s, m, p) || draw_shaded(s, m, p) || draw_host(s, m, p);
    case OP_SCR2SCR:
        return draw_copy(s, m, p);
    default:
        return false;
    }
}

static const Rex3Mode *current_mode(NewportRex3 *s)
{
    if (!s->mode_valid || s->mode_key[0] != s->drawmode0 ||
        s->mode_key[1] != s->drawmode1 || s->mode_key[2] != s->clipmode) {
        decode_mode(s, &s->mode);
        s->mode_key[0] = s->drawmode0;
        s->mode_key[1] = s->drawmode1;
        s->mode_key[2] = s->clipmode;
        s->mode_valid = true;
    }
    return &s->mode;
}

static void execute_go(NewportRex3 *s)
{
    const Rex3Mode *m;
    Rex3Prim p;

    if (s->drawmode0 & DM0_DOSETUP) {
        s->pat_bit = 31;
        s->zpat_bit = 31;
        setup(s);
    } else if (extract32(s->drawmode0, 2, 3) == ADR_I_LINE) {
        /*
         * A line that goes on without a setup may have turned to the other
         * axis, for instance after a setup for a line of one pixel.
         */
        int adx = abs((s->xend >> FIX) - (s->xstart >> FIX));
        int ady = abs((s->yend >> FIX) - (s->ystart >> FIX));

        if (adx != ady && (adx > ady) != !!(octant(s) & OCTANT_XMAJOR)) {
            setup(s);
        }
    }

    m = current_mode(s);
    prepare(s, m, &p);
    if (s->generic_only || !draw_fast(s, m, &p)) {
        draw_generic(s, m, &p);
    }
    s->host_used = 0;
}

void newport_rex3_go(NewportRex3 *s, uint32_t reg)
{
    uint32_t drawmode0 = s->drawmode0;
    uint32_t zpattern = s->zpattern;
    uint32_t bit;

    if (reg != REX3_STEPZ) {
        execute_go(s);
        return;
    }

    /* STEPZ: the software Z buffer rejects the next pixel. */
    bit = drawmode0 & DM0_DOSETUP ? 31 : s->zpat_bit;
    if (!(drawmode0 & DM0_ENZPATTERN)) {
        s->zpattern = ~0u;
    }
    s->zpattern &= ~BIT(bit);
    s->drawmode0 |= DM0_ENZPATTERN;
    execute_go(s);
    s->drawmode0 = drawmode0;
    s->zpattern = zpattern;
    if (!(drawmode0 & DM0_ENZPATTERN)) {
        s->zpat_bit = bit;
    }
}

/* ---- Registers -------------------------------------------------------- */

void newport_rex3_reset(NewportRex3 *s)
{
    memset(s, 0, NEWPORT_REX3_REGS_SIZE);
    s->drawmode1 = COMPARE_ALWAYS << 12;
    memset(s->rgb, 0, NEWPORT_FB_WORDS * sizeof(uint32_t));
    memset(s->aux, 0, NEWPORT_FB_WORDS * sizeof(uint32_t));
    memset(s->dirty, 1, NEWPORT_FB_HEIGHT);
}

/* 16.4(7): the low 7 bits don't exist, and bit 26 is the sign */
static int32_t coord_16_4(uint32_t v)
{
    return sextract32(v & ~0x7f, 0, 27);
}

/* 12.4(7): the mantissa of an IEEE float */
static int32_t coord_12_4(uint32_t v)
{
    return v & 0x7fff80;
}

static int32_t coord_int(uint32_t v)
{
    return (int32_t)(int16_t)v * ONE;
}

static uint32_t coord_pair(int32_t hi, int32_t lo)
{
    return (uint32_t)(hi >> FIX) << 16 | ((lo >> FIX) & 0xffff);
}

static void set_xstart(NewportRex3 *s, int32_t v)
{
    s->xstart = v;
    s->xsave = v;
}

/* Slopes are written as sign and magnitude. */
static int32_t slope(uint32_t v, unsigned bits)
{
    int32_t mag = extract32(v, 0, bits - 1);

    return v & BIT(31) ? -mag : mag;
}

/* 12-bit colour indexes come with 9 fraction bits, the rest with 11 */
static uint32_t color_red(const NewportRex3 *s, uint32_t v)
{
    if (!extract32(s->drawmode1, 15, 1) &&
        extract32(s->drawmode1, 3, 2) == DEPTH_12) {
        v <<= 2;
    }
    return v & 0xffffff;
}

static void set_colori(NewportRex3 *s, uint32_t v)
{
    if (extract32(s->drawmode1, 15, 1)) {
        s->colorred = extract32(v, 0, 8) << 11;
        s->colorgrn = extract32(v, 8, 8) << 11;
        s->colorblue = extract32(v, 16, 8) << 11;
    } else {
        s->colorred = v << 11;
    }
}

void newport_rex3_write_hostrw64(NewportRex3 *s, uint64_t val)
{
    s->hostrw = val;
    s->hostcnt = 0;
}

void newport_rex3_write(NewportRex3 *s, uint32_t reg, uint32_t val)
{
    switch (reg) {
    case REX3_HOSTRW0:
        s->hostrw = deposit64(s->hostrw, 32, 32, val);
        s->hostcnt = 0;
        break;
    case REX3_HOSTRW1:
        s->hostrw = deposit64(s->hostrw, 0, 32, val);
        s->hostcnt = 0;
        break;
    case REX3_DRAWMODE1:
        s->drawmode1 = val;
        break;
    case REX3_DRAWMODE0:
        s->drawmode0 = val;
        break;
    case REX3_LSMODE:
        s->lsmode = val;
        break;
    case REX3_LSPATTERN:
        s->lspattern = val;
        break;
    case REX3_LSPATSAVE:
        s->lspatsave = val;
        break;
    case REX3_ZPATTERN:
        /* the first pixel is bit 31, wherever the last primitive ended */
        s->zpattern = val;
        s->zpat_bit = 31;
        break;
    case REX3_COLORBACK:
        s->colorback = val;
        break;
    case REX3_COLORVRAM:
        s->colorvram = val;
        break;
    case REX3_ALPHAREF:
        s->alpharef = val;
        break;
    case REX3_STALL0:
        s->stall0 = val;
        break;
    case REX3_STALL1:
        s->stall1 = val;
        break;
    case REX3_SMASK0X:
        s->smaskx[0] = val;
        break;
    case REX3_SMASK0Y:
        s->smasky[0] = val;
        break;
    case REX3_SETUP:
        setup(s);
        break;
    case REX3_STEPZ:
        s->stepz = val;
        break;
    case REX3_LSSAVE:
        s->lssave = val;
        s->lspatsave = s->lspattern;
        s->lsmode = deposit32(s->lsmode, 16, 8, s->lsmode);
        break;
    case REX3_LSRESTORE:
        s->lsrestore = val;
        s->lspattern = s->lspatsave;
        s->lsmode = deposit32(s->lsmode, 0, 8, s->lsmode >> 16);
        break;

    case REX3_XSTART:
        set_xstart(s, coord_16_4(val));
        break;
    case REX3_YSTART:
        s->ystart = coord_16_4(val);
        break;
    case REX3_XEND:
        s->xend = coord_16_4(val);
        break;
    case REX3_YEND:
        s->yend = coord_16_4(val);
        break;
    case REX3_XSAVE:
        s->xsave = coord_int(val);
        break;
    case REX3_XYMOVE:
        s->xymove = val;
        break;
    case REX3_BRESD:
        s->bresd = val & 0x7ffffff;
        break;
    case REX3_BRESS1:
        s->bress1 = val & 0x1ffff;
        break;
    case REX3_BRESOCTINC1:
        s->bresoctinc1 = val & 0x70fffff;
        break;
    case REX3_BRESRNDINC2:
        s->bresrndinc2 = val & 0xff1fffff;
        break;
    case REX3_BRESE1:
        s->brese1 = val & 0xffff;
        break;
    case REX3_BRESS2:
        s->bress2 = val & 0x3ffffff;
        break;
    case REX3_AWEIGHT0:
        s->aweight0 = val;
        break;
    case REX3_AWEIGHT1:
        s->aweight1 = val;
        break;
    case REX3_XSTARTF:
        set_xstart(s, coord_12_4(val));
        break;
    case REX3_YSTARTF:
        s->ystart = coord_12_4(val);
        break;
    case REX3_XENDF:
    case REX3_XENDF1:
        s->xend = coord_12_4(val);
        break;
    case REX3_YENDF:
        s->yend = coord_12_4(val);
        break;
    case REX3_XSTARTI:
        set_xstart(s, coord_int(val));
        break;
    case REX3_XYSTARTI:
        set_xstart(s, coord_int(val >> 16));
        s->ystart = coord_int(val);
        break;
    case REX3_XYENDI:
        s->xend = coord_int(val >> 16);
        s->yend = coord_int(val);
        break;
    case REX3_XSTARTENDI:
        set_xstart(s, coord_int(val >> 16));
        s->xend = coord_int(val);
        break;

    case REX3_COLORRED:
        s->colorred = color_red(s, val);
        break;
    case REX3_COLORALPHA:
        s->coloralpha = val & 0xfffff;
        break;
    case REX3_COLORGRN:
        s->colorgrn = val & 0xfffff;
        break;
    case REX3_COLORBLUE:
        s->colorblue = val & 0xfffff;
        break;
    case REX3_SLOPERED:
    case REX3_SLOPERED1:
        s->slopered = slope(val, 24);
        break;
    case REX3_SLOPEALPHA:
        s->slopealpha = slope(val, 20);
        break;
    case REX3_SLOPEGRN:
        s->slopegrn = slope(val, 20);
        break;
    case REX3_SLOPEBLUE:
        s->slopeblue = slope(val, 20);
        break;
    case REX3_WRMASK:
        s->wrmask = val;
        break;
    case REX3_COLORI:
        set_colori(s, val);
        break;
    case REX3_COLORX:
        s->colorx = color_red(s, val);
        break;

    case REX3_SMASK1X:
    case REX3_SMASK2X:
    case REX3_SMASK3X:
    case REX3_SMASK4X:
        s->smaskx[(reg - REX3_SMASK1X) / 8 + 1] = val;
        break;
    case REX3_SMASK1Y:
    case REX3_SMASK2Y:
    case REX3_SMASK3Y:
    case REX3_SMASK4Y:
        s->smasky[(reg - REX3_SMASK1Y) / 8 + 1] = val;
        break;
    case REX3_TOPSCAN:
        s->topscan = val;
        break;
    case REX3_XYWIN:
        s->xywin = val;
        break;
    case REX3_CLIPMODE:
        s->clipmode = val;
        break;
    }
}

uint32_t newport_rex3_read(NewportRex3 *s, uint32_t reg)
{
    switch (reg) {
    case REX3_HOSTRW0:
        return s->hostrw >> 32;
    case REX3_HOSTRW1:
        return s->hostrw;
    case REX3_DRAWMODE1:
        return s->drawmode1;
    case REX3_DRAWMODE0:
        return s->drawmode0 & 0xffffff;
    case REX3_LSMODE:
        return s->lsmode & 0xfffffff;
    case REX3_LSPATTERN:
        return s->lspattern;
    case REX3_LSPATSAVE:
        return s->lspatsave;
    case REX3_ZPATTERN:
        return s->zpattern;
    case REX3_COLORBACK:
        return s->colorback;
    case REX3_COLORVRAM:
        return s->colorvram;
    case REX3_ALPHAREF:
        return s->alpharef & 0xff;
    case REX3_STALL0:
        return s->stall0;
    case REX3_STALL1:
        return s->stall1;
    case REX3_SMASK0X:
        return s->smaskx[0];
    case REX3_SMASK0Y:
        return s->smasky[0];
    case REX3_STEPZ:
        return s->stepz;
    case REX3_LSSAVE:
        return s->lssave;
    case REX3_LSRESTORE:
        return s->lsrestore;

    case REX3_XSTART:
        return s->xstart & 0x7ffff80;
    case REX3_YSTART:
        return s->ystart & 0x7ffff80;
    case REX3_XEND:
        return s->xend & 0x7ffff80;
    case REX3_YEND:
        return s->yend & 0x7ffff80;
    case REX3_XSAVE:
        return (s->xsave >> FIX) & 0xffff;
    case REX3_XYMOVE:
        return s->xymove;
    case REX3_BRESD:
        return s->bresd;
    case REX3_BRESS1:
        return s->bress1;
    case REX3_BRESOCTINC1:
        return s->bresoctinc1;
    case REX3_BRESRNDINC2:
        return s->bresrndinc2;
    case REX3_BRESE1:
        return s->brese1;
    case REX3_BRESS2:
        return s->bress2;
    case REX3_AWEIGHT0:
        return s->aweight0;
    case REX3_AWEIGHT1:
        return s->aweight1;
    case REX3_XSTARTF:
        return s->xstart & 0x7fff80;
    case REX3_YSTARTF:
        return s->ystart & 0x7fff80;
    case REX3_XENDF:
    case REX3_XENDF1:
        return s->xend & 0x7fff80;
    case REX3_YENDF:
        return s->yend & 0x7fff80;
    case REX3_XSTARTI:
        return (s->xstart >> FIX) & 0xffff;
    case REX3_XYSTARTI:
        return coord_pair(s->xstart, s->ystart);
    case REX3_XYENDI:
        return coord_pair(s->xend, s->yend);
    case REX3_XSTARTENDI:
        return coord_pair(s->xstart, s->xend);

    case REX3_COLORRED:
        return s->colorred & 0xffffff;
    case REX3_COLORALPHA:
        return s->coloralpha & 0xfffff;
    case REX3_COLORGRN:
        return s->colorgrn & 0xfffff;
    case REX3_COLORBLUE:
        return s->colorblue & 0xfffff;
    case REX3_SLOPERED:
    case REX3_SLOPERED1:
        return s->slopered & 0xffffff;
    case REX3_SLOPEALPHA:
        return s->slopealpha & 0xfffff;
    case REX3_SLOPEGRN:
        return s->slopegrn & 0xfffff;
    case REX3_SLOPEBLUE:
        return s->slopeblue & 0xfffff;
    case REX3_WRMASK:
        return s->wrmask & 0xffffff;
    case REX3_COLORI:
        return get_colori(s, extract32(s->drawmode1, 15, 1)) & 0xffffff;
    case REX3_COLORX:
        return s->colorx;

    case REX3_SMASK1X:
    case REX3_SMASK2X:
    case REX3_SMASK3X:
    case REX3_SMASK4X:
        return s->smaskx[(reg - REX3_SMASK1X) / 8 + 1];
    case REX3_SMASK1Y:
    case REX3_SMASK2Y:
    case REX3_SMASK3Y:
    case REX3_SMASK4Y:
        return s->smasky[(reg - REX3_SMASK1Y) / 8 + 1];
    case REX3_TOPSCAN:
        return s->topscan & 0x3ff;
    case REX3_XYWIN:
        return s->xywin;
    case REX3_CLIPMODE:
        return s->clipmode & 0x1fff;
    default:
        return 0;
    }
}
