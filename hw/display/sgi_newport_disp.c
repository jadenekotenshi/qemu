/*
 * SGI Newport graphics: the display back end.
 *
 * The REX3 talks to these chips over the display control bus (DCB):
 *  - VC2: video timing, the cursor and the display IDs (DIDs), all made
 *    from tables in its RAM
 *  - XMAP9 (two, for even and odd pixels): what a display ID means
 *  - CMAP (two, likewise): the palettes
 *  - Bt445: the RAMDAC, used for its gamma ramps and its pixel clock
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

/* DCBMODE */
#define DCBMODE_ENCRSINC    BIT(3)
#define DCBMODE_SWAPENDIAN  BIT(28)
#define DCBMODE_RESET       (0xf << 7)

enum {
    DCB_VC2 = 0,
    DCB_CMAP01 = 1,
    DCB_CMAP0 = 2,
    DCB_CMAP1 = 3,
    DCB_XMAP01 = 4,
    DCB_XMAP0 = 5,
    DCB_XMAP1 = 6,
    DCB_RAMDAC = 7,
    DCB_CC1 = 12,           /* a video option board; none here */
};

/* States of the video timing table */
#define VT_A_HPOS_N         BIT(1)
#define VT_C_VISIBLE        BIT(6)      /* composite blank to the XMAPs */

/* ---- VC2 -------------------------------------------------------------- */

static void vc2_set(NewportDisplay *d, unsigned idx, uint16_t val)
{
    NewportVC2 *v = &d->vc2;
    bool changed = v->regs[idx] != val;

    v->regs[idx] = val;
    switch (idx) {
    case VC2_VIDEO_ENTRY_PTR:
        d->timing_changed |= changed;
        d->tables_changed |= changed;
        break;
    case VC2_DISPLAY_CONTROL:
        d->tables_changed |= changed;
        d->cursor_changed |= changed;
        break;
    case VC2_DID_ENTRY_PTR:
    case VC2_SCANLINE_LEN:
        d->tables_changed |= changed;
        break;
    case VC2_CURSOR_ENTRY_PTR:
    case VC2_CURRENT_CURSOR_X:
    case VC2_WORKING_CURSOR_Y:
        d->cursor_changed |= changed;
        break;
    }
}

static void vc2_write_reg(NewportDisplay *d, unsigned idx, uint16_t val)
{
    vc2_set(d, idx, val);
    /* The new X position holds from when Y is written. */
    if (idx == VC2_CURSOR_Y) {
        vc2_set(d, VC2_CURRENT_CURSOR_X, d->vc2.regs[VC2_CURSOR_X]);
    }
}

/* CONFIG 15:8 is the high byte of the last access through CRS 1. */
static void vc2_save_high(NewportDisplay *d, unsigned idx, uint16_t val)
{
    uint16_t *config = &d->vc2.regs[VC2_CONFIG];

    if (idx <= VC2_DISPLAY_CONTROL) {
        *config = (*config & 0xff) | (val & 0xff00);
    }
}

static void vc2_write_ram(NewportDisplay *d, uint16_t val)
{
    NewportVC2 *v = &d->vc2;
    unsigned addr = v->regs[VC2_RAM_ADDR];

    if (addr >= VC2_RAM_WORDS) {
        return;
    }
    v->regs[VC2_RAM_ADDR] = (addr + 1) % VC2_RAM_WORDS;
    if (v->ram[addr] != val) {
        v->ram[addr] = val;
        d->timing_changed = true;
        d->tables_changed = true;
        /* a 64x64 cursor has 256 words */
        if (addr - v->regs[VC2_CURSOR_ENTRY_PTR] < 256u) {
            d->cursor_changed = true;
        }
    }
}

static void vc2_write(NewportDisplay *d, unsigned crs, uint32_t val,
                      unsigned bytes)
{
    NewportVC2 *v = &d->vc2;
    unsigned idx = v->index;
    uint16_t reg = v->regs[idx];

    switch (bytes) {
    case 1:
        if (crs == 0) {
            v->index = val & 0x1f;
        } else if (crs == 1) {
            reg = (reg & 0xff) | val << 8;
            vc2_save_high(d, idx, reg);
            vc2_write_reg(d, idx, reg);
        } else if (crs == 2) {
            vc2_write_reg(d, idx, (reg & 0xff00) | (val & 0xff));
        }
        break;
    case 2:
        if (crs == 0) {
            v->index = val & 0x1f;
        } else if (crs == 3) {
            vc2_write_ram(d, val);
        } else {
            vc2_save_high(d, idx, val);
            vc2_write_reg(d, idx, val);
        }
        break;
    default:
        /* the index and the register in one access */
        if (crs == 0) {
            v->index = (val >> 24) & 0x1f;
            vc2_write_reg(d, v->index, val >> 8);
        }
        break;
    }
}

static uint32_t vc2_read(NewportDisplay *d, unsigned crs)
{
    NewportVC2 *v = &d->vc2;
    uint16_t val = 0;

    if (crs == 1) {
        val = v->regs[v->index];
        vc2_save_high(d, v->index, val);
    } else if (crs == 3) {
        unsigned addr = v->regs[VC2_RAM_ADDR];

        if (addr < VC2_RAM_WORDS) {
            val = v->ram[addr];
            v->regs[VC2_RAM_ADDR] = (addr + 1) % VC2_RAM_WORDS;
        }
    }
    return val;
}

/* ---- XMAP9 ------------------------------------------------------------ */

static void xmap_write(NewportDisplay *d, int n, unsigned crs, uint32_t val)
{
    NewportXMAP9 *x = &d->xmap[n];

    switch (crs) {
    case 0:
        x->config = val;
        break;
    case 3:
        x->cursor_cmap = val;
        d->cursor_changed |= n == 0;
        break;
    case 4:
        d->all_changed |= n == 0 && x->popup_cmap != (uint8_t)val;
        x->popup_cmap = val;
        break;
    case 5:
        /* the entry is in the top byte */
        if (x->mode[(val >> 24) & 0x1f] != (val & 0xffffff)) {
            x->mode[(val >> 24) & 0x1f] = val & 0xffffff;
            d->all_changed |= n == 0;
        }
        break;
    case 7:
        x->mode_addr = val;
        break;
    }
}

static uint8_t xmap_read(const NewportXMAP9 *x, unsigned crs)
{
    switch (crs) {
    case 0:
        return x->config;
    case 1:
        return 3;               /* revision: a 24-bit board */
    case 2:
        return 2;               /* free words in the FIFO: it is empty */
    case 3:
        return x->cursor_cmap;
    case 4:
        return x->popup_cmap;
    case 5:
        if ((x->mode_addr & 3) == 3) {
            return 0;
        }
        return x->mode[(x->mode_addr >> 2) & 0x1f] >> (x->mode_addr & 3) * 8;
    case 7:
        return x->mode_addr;
    default:
        return 0;
    }
}

/* ---- CMAP ------------------------------------------------------------- */

static unsigned cmap_address(const NewportCMAP *c)
{
    return c->addr_hi << 8 | c->addr_lo;
}

static void cmap_next(NewportCMAP *c)
{
    unsigned addr = (cmap_address(c) + 1) % CMAP_ENTRIES;

    c->addr_lo = addr;
    c->addr_hi = addr >> 8;
    c->rgb_counter = 0;
}

static void cmap_write(NewportDisplay *d, int n, unsigned crs, uint8_t val)
{
    NewportCMAP *c = &d->cmap[n];
    uint32_t color;

    switch (crs) {
    case 0:
        c->addr_lo = val;
        c->rgb_counter = 0;
        break;
    case 1:
        c->addr_hi = val;
        c->rgb_counter = 0;
        break;
    case 2:
        if (c->rgb_counter == 0) {
            c->red = val;
            c->rgb_counter = 1;
        } else if (c->rgb_counter == 1) {
            c->green = val;
            c->rgb_counter = 2;
        } else {
            color = val << 16 | c->green << 8 | c->red;
            if (cmap_address(c) < CMAP_ENTRIES &&
                c->palette[cmap_address(c)] != color) {
                c->palette[cmap_address(c)] = color;
                d->colors_changed |= n == 0;
            }
            cmap_next(c);
        }
        break;
    case 3:
        c->command = val;
        break;
    case 7:
        c->rgb_counter = 0;
        break;
    }
}

static uint8_t cmap_read(NewportCMAP *c, unsigned crs)
{
    uint32_t color;

    switch (crs) {
    case 0:
        return c->addr_lo;
    case 1:
        return c->addr_hi;
    case 2:
        color = c->palette[cmap_address(c) % CMAP_ENTRIES];
        color >>= c->rgb_counter * 8;
        if (c->rgb_counter == 2) {
            cmap_next(c);
        } else {
            c->rgb_counter++;
        }
        return color;
    case 3:
        return c->command;
    case 4:
        /* the write FIFO is neither full nor half full (active low) */
        return BIT(4) | BIT(3) | c->rgb_counter;
    case 5:
        if (c->rgb_counter == 0) {
            c->rgb_counter = 1;
            return c->red;
        }
        return c->rgb_counter == 1 ? c->green : 0;
    case 6:
        return c->revision;
    default:
        return 0;
    }
}

/* ---- Bt445 ------------------------------------------------------------ */

#define BT445_REFERENCE_HZ  20000000
#define BT445_PLL_RATE0     5
#define BT445_PLL_RATE1     6

static uint8_t *bt445_color(NewportBt445 *b, unsigned crs)
{
    uint8_t *table;

    switch (crs) {
    case 1:
        table = &b->palette[b->addr * 3];
        break;
    case 3:
        table = &b->overlay[(b->addr & 15) * 3];
        break;
    default:
        table = &b->cursor[(b->addr & 3) * 3];
        break;
    }
    table += b->rgb_counter;
    if (++b->rgb_counter == 3) {
        b->rgb_counter = 0;
        b->addr++;
    }
    return table;
}

static void bt445_write(NewportDisplay *d, unsigned crs, uint8_t val)
{
    NewportBt445 *b = &d->dac;
    uint8_t *color;

    switch (crs) {
    case 0:
        b->addr = val;
        b->rgb_counter = 0;
        break;
    case 1:
    case 3:
    case 7:
        color = bt445_color(b, crs);
        d->colors_changed |= crs == 1 && *color != val;
        *color = val;
        break;
    case 2:
        if (b->addr == 4) {
            b->read_enable = val;
        } else if (b->addr == 5) {
            b->blink_enable = val;
        } else if (b->addr == 6) {
            b->cmd0 = val;
        }
        break;
    case 5:
        if (b->addr < sizeof(b->rgb_ctrl)) {
            b->rgb_ctrl[b->addr] = val;
        }
        break;
    case 6:
        if (b->addr < sizeof(b->setup)) {
            b->setup[b->addr] = val;
            d->timing_changed = true;
        }
        break;
    }
}

static uint8_t bt445_read(NewportBt445 *b, unsigned crs)
{
    switch (crs) {
    case 0:
        return b->addr;
    case 1:
    case 3:
    case 7:
        return *bt445_color(b, crs);
    case 2:
        switch (b->addr) {
        case 0:
            return 0x3a;        /* ID */
        case 1:
            return 0xa0;        /* revision */
        case 2:
            return 0xff;
        case 4:
            return b->read_enable;
        case 5:
            return b->blink_enable;
        case 6:
            return b->cmd0;
        }
        return 0;
    case 5:
        return b->addr < sizeof(b->rgb_ctrl) ? b->rgb_ctrl[b->addr] : 0;
    case 6:
        return b->addr < sizeof(b->setup) ? b->setup[b->addr] : 0;
    default:
        return 0;
    }
}

uint64_t newport_display_pixel_clock(const NewportDisplay *d)
{
    uint8_t m = d->dac.setup[BT445_PLL_RATE0];
    uint8_t n = d->dac.setup[BT445_PLL_RATE1];

    return (uint64_t)BT445_REFERENCE_HZ * m / (((n & 0x3f) + 1) << (n >> 6));
}

static void bt445_reset(NewportBt445 *b)
{
    static const uint8_t rgb_ctrl[sizeof(b->rgb_ctrl)] = {
        [0x00] = 0x07, 0x08, 0xff,      /* red: position, width, enable */
        [0x08] = 0x07, 0x08, 0xff,      /* green */
        [0x10] = 0x07, 0x08, 0xff,      /* blue */
        [0x18] = 0x09, 0x02, 0x03,      /* overlay */
        [0x20] = 0x00, 0x02, 0x03,      /* cursor */
    };
    static const uint8_t setup[sizeof(b->setup)] = {
        0x00, 0x40, 0x00, 0x03, 0x00, 0x19, 0x04, 0x00,
        0x04, 0x28, 0x08, 0x03, 0x00, 0x0a, 0x00, 0x01,
    };

    memset(b, 0, sizeof(*b));
    b->cmd0 = 0x43;
    memcpy(b->rgb_ctrl, rgb_ctrl, sizeof(rgb_ctrl));
    memcpy(b->setup, setup, sizeof(setup));
}

/* ---- The display control bus ------------------------------------------ */

/* The register select for an access, which may then move on */
static unsigned dcb_crs(NewportDisplay *d, unsigned step)
{
    unsigned crs = extract32(d->dcbmode, 4, 3);

    if (d->dcbmode & DCBMODE_ENCRSINC) {
        d->dcbmode = deposit32(d->dcbmode, 4, 3, crs + step);
    }
    return crs;
}

static void dcb_write_unit(NewportDisplay *d, unsigned addr, unsigned crs,
                           uint32_t val)
{
    switch (addr) {
    case DCB_CMAP01:
        cmap_write(d, 0, crs, val);
        cmap_write(d, 1, crs, val);
        break;
    case DCB_CMAP0:
    case DCB_CMAP1:
        cmap_write(d, addr - DCB_CMAP0, crs, val);
        break;
    case DCB_XMAP01:
        xmap_write(d, 0, crs, val);
        xmap_write(d, 1, crs, val);
        break;
    case DCB_XMAP0:
    case DCB_XMAP1:
        xmap_write(d, addr - DCB_XMAP0, crs, val);
        break;
    case DCB_RAMDAC:
        bt445_write(d, crs, val);
        break;
    }
}

static uint8_t dcb_read_unit(NewportDisplay *d, unsigned addr, unsigned crs)
{
    switch (addr) {
    case DCB_CMAP0:
    case DCB_CMAP1:
        return cmap_read(&d->cmap[addr - DCB_CMAP0], crs);
    case DCB_XMAP0:
    case DCB_XMAP1:
        return xmap_read(&d->xmap[addr - DCB_XMAP0], crs);
    default:
        return bt445_read(&d->dac, crs);
    }
}

void newport_dcb_reset(NewportDisplay *d)
{
    d->dcbmode = DCBMODE_RESET;
    d->dcbdata = 0;
}

void newport_dcb_write(NewportDisplay *d, uint32_t val, bool *backbusy)
{
    unsigned addr = extract32(d->dcbmode, 7, 4);
    unsigned bytes = extract32(d->dcbmode, 0, 2);
    int i;

    bytes = bytes ? bytes : 4;
    *backbusy = addr == DCB_CC1;

    if (d->dcbmode & DCBMODE_SWAPENDIAN) {
        switch (bytes) {
        case 2:
            val = (val & 0x00ff00ff) << 8 | ((val >> 8) & 0x00ff00ff);
            break;
        case 3:
            val = (val & 0xff) << 16 | (val & 0xff00) | extract32(val, 16, 8);
            break;
        case 4:
            val = bswap32(val);
            break;
        }
    }

    switch (addr) {
    case DCB_VC2:
        if (bytes == 1) {
            val >>= 24;
        } else if (bytes == 2) {
            /* Drivers put a half word in either half. */
            val = val >> 16 ? val >> 16 : val;
        }
        vc2_write(d, dcb_crs(d, bytes), val, bytes);
        break;
    case DCB_XMAP01:
    case DCB_XMAP0:
    case DCB_XMAP1:
        if (bytes == 4) {
            dcb_write_unit(d, addr, dcb_crs(d, 4), val);
            break;
        }
        /* fall through */
    case DCB_CMAP01:
    case DCB_CMAP0:
    case DCB_CMAP1:
    case DCB_RAMDAC:
        for (i = 0; i < bytes; i++) {
            dcb_write_unit(d, addr, dcb_crs(d, 1), extract32(val, 24, 8));
            val <<= 8;
        }
        break;
    }
}

uint32_t newport_dcb_read(NewportDisplay *d, bool *backbusy)
{
    unsigned addr = extract32(d->dcbmode, 7, 4);
    unsigned bytes = extract32(d->dcbmode, 0, 2);
    uint32_t val = 0;
    int i;

    bytes = bytes ? bytes : 4;
    *backbusy = addr == DCB_CC1;

    switch (addr) {
    case DCB_VC2:
        val = vc2_read(d, dcb_crs(d, bytes));
        if (bytes == 1) {
            val <<= 24;
        } else if (bytes == 2) {
            val |= val << 16;
        }
        break;
    case DCB_CMAP0:
    case DCB_CMAP1:
    case DCB_XMAP0:
    case DCB_XMAP1:
    case DCB_RAMDAC:
        for (i = 0; i < bytes; i++) {
            val |= dcb_read_unit(d, addr, dcb_crs(d, 1)) << (24 - i * 8);
        }
        break;
    case DCB_CC1:
        return 0;
    }

    if (d->dcbmode & DCBMODE_SWAPENDIAN) {
        if (bytes == 2) {
            val = (val & 0x00ff00ff) << 8 | ((val >> 8) & 0x00ff00ff);
        } else if (bytes == 4) {
            val = bswap32(val);
        }
    }
    d->dcbdata = val;
    return val;
}

/* ---- Video timing ----------------------------------------------------- */

/*
 * The video timing table is a list of (line, count) pairs that ends with a
 * count of 0. A line is a list of runs, each some pixels long with its
 * states of the video signals. The word after a line points to the line
 * that comes next. The tables are the guest's and can be half loaded, so
 * all walks are bounded.
 */
typedef struct VTRun {
    unsigned pixels;
    uint8_t a;
    uint8_t c;
    bool last;
} VTRun;

static bool vt_run(const NewportVC2 *v, unsigned *ptr, VTRun *run)
{
    uint16_t w;

    if (*ptr >= VC2_RAM_WORDS) {
        return false;
    }
    w = v->ram[(*ptr)++];
    run->a = w & 0x7f;
    run->pixels = extract32(w, 8, 7) * 2;
    run->last = w & 0x8000;
    /* Without a second word, states B and C stay as they are. */
    if (!(w & 0x80)) {
        if (*ptr >= VC2_RAM_WORDS) {
            return false;
        }
        w = v->ram[(*ptr)++];
        run->c = w & 0x7f;
        run->last |= w & 0x8000;
    }
    return true;
}

#define VT_MAX_FRAMES   1000
#define VT_MAX_RUNS     1000            /* in a line */
#define VT_MAX_LINES    8192
#define VT_MAX_WORK     200000          /* runs in the whole table */

bool newport_display_timing(const NewportDisplay *d, NewportTiming *t)
{
    const NewportVC2 *v = &d->vc2;
    unsigned frame = v->regs[VC2_VIDEO_ENTRY_PTR];
    bool in_picture = false;
    int work = 0;
    int i, n;

    memset(t, 0, sizeof(*t));
    for (i = 0; i < VT_MAX_FRAMES; i++, frame += 2) {
        unsigned line, count;

        if (frame + 1 >= VC2_RAM_WORDS) {
            return false;
        }
        line = v->ram[frame];
        count = v->ram[frame + 1];
        if (!count) {
            break;
        }
        while (count--) {
            VTRun run = { 0 };
            uint32_t clocks = 0;
            bool visible = false;

            for (n = 0; n < VT_MAX_RUNS && !run.last; n++) {
                if (!vt_run(v, &line, &run)) {
                    return false;
                }
                visible |= run.c & VT_C_VISIBLE;
                clocks += run.pixels;
            }
            t->h_total = MAX(t->h_total, clocks);
            t->visible_lines += visible;
            t->fields += visible && !in_picture;
            in_picture = visible;
            work += n;
            if (++t->v_total > VT_MAX_LINES || work > VT_MAX_WORK ||
                line >= VC2_RAM_WORDS) {
                return false;
            }
            line = v->ram[line];
        }
    }
    return t->h_total && t->visible_lines;
}

/*
 * The size of the picture, and what to add to the cursor's X position: it
 * counts from the horizontal position signal, not from the first pixel.
 */
static void decode_geometry(NewportDisplay *d)
{
    const NewportVC2 *v = &d->vc2;
    unsigned frame = v->regs[VC2_VIDEO_ENTRY_PTR];
    int width = 0, height = 0, gap = -1, adjust = 11;
    int work = 0;
    int i, n;

    for (i = 0; i <= VT_MAX_FRAMES && frame + 1 < VC2_RAM_WORDS;
         i++, frame += 2) {
        unsigned line = v->ram[frame];
        unsigned count = v->ram[frame + 1];

        if (!count) {
            break;
        }
        while (count--) {
            VTRun run = { 0 };
            int pos = 0, visible = 0, first = -1, hpos = -1;
            bool hpos_high = false;

            for (n = 0; n <= VT_MAX_RUNS && !run.last; n++) {
                if (!vt_run(v, &line, &run)) {
                    break;
                }
                if (run.a & VT_A_HPOS_N) {
                    hpos_high = true;
                } else if (hpos_high && hpos < 0) {
                    hpos = pos;
                }
                if (run.c & VT_C_VISIBLE) {
                    first = first < 0 ? pos : first;
                    visible += run.pixels;
                }
                pos += run.pixels;
            }
            if (visible) {
                height++;
                width = MAX(width, visible);
                if (gap < 0 && hpos >= 0 && first >= hpos) {
                    gap = first - hpos;
                }
            }
            work += n + 1;
            if (work > VT_MAX_WORK || line >= VC2_RAM_WORDS) {
                break;
            }
            line = v->ram[line];
        }
    }

    if (!width || !height) {
        d->cursor_x_adjust = 0;
        return;
    }
    if (gap >= 31 - 16 && gap <= 31 + 64) {
        adjust = gap - 31;
    }
    d->cursor_x_adjust = adjust - 2;
    width = MIN(width, NEWPORT_FB_STRIDE);
    height = MIN(height, NEWPORT_FB_HEIGHT);
    if (width != d->width || height != d->height) {
        d->width = width;
        d->height = height;
        d->all_changed = true;
    }
}

/* ---- Display IDs ------------------------------------------------------ */

/*
 * The runs of display IDs of one line: the first word has the first ID, the
 * others where the next ID starts and what it is.
 */
static void decode_did_line(const NewportVC2 *v, unsigned ptr, int len,
                            uint8_t *did)
{
    unsigned x = 0, id;

    if (ptr >= VC2_RAM_WORDS) {
        memset(did, 0, len);
        return;
    }
    id = v->ram[ptr++] & 0x1f;
    while (x < len) {
        unsigned next = 0x7ff;
        uint16_t w = 0;

        if (ptr < VC2_RAM_WORDS) {
            w = v->ram[ptr++];
            next = extract32(w, 5, 11);
        }
        if (next == 0x7ff) {            /* the end of the line */
            memset(did + x, id, len - x);
            return;
        }
        next = MIN(next, len);
        if (next > x) {
            memset(did + x, id, next - x);
            x = next;
        }
        id = w & 0x1f;
    }
}

static void decode_did(NewportDisplay *d, uint8_t *lines)
{
    const NewportVC2 *v = &d->vc2;
    bool enabled = v->regs[VC2_DISPLAY_CONTROL] & VC2_CTRL_DID_EN;
    unsigned table = v->regs[VC2_DID_ENTRY_PTR];
    int len = v->regs[VC2_SCANLINE_LEN] >> 5;
    uint8_t row[NEWPORT_FB_STRIDE];
    int y;

    if (len == 0 || len > NEWPORT_FB_STRIDE) {
        len = d->width;
    }
    for (y = 0; y < (enabled ? d->height : NEWPORT_FB_HEIGHT); y++, table++) {
        uint8_t *did = d->did + y * NEWPORT_FB_STRIDE;

        memcpy(row, did, sizeof(row));
        if (!enabled) {
            memset(row, 0, sizeof(row));
        } else if (table >= VC2_RAM_WORDS || v->ram[table] == 0xffff) {
            break;
        } else {
            decode_did_line(v, v->ram[table], len, row);
        }
        if (memcmp(row, did, sizeof(row))) {
            memcpy(did, row, sizeof(row));
            lines[y] = 1;
        }
    }
}

/*
 * From the tables as they are now: d->did has what the last picture showed.
 * Another thread may be changing them, which at worst gives another mode.
 */
uint32_t newport_display_mode(const NewportDisplay *d, int x, int y)
{
    const NewportVC2 *v = &d->vc2;
    unsigned ptr = qatomic_read(&v->regs[VC2_DID_ENTRY_PTR]) + y;
    unsigned id = 0;

    if ((qatomic_read(&v->regs[VC2_DISPLAY_CONTROL]) & VC2_CTRL_DID_EN) &&
        ptr < VC2_RAM_WORDS) {
        ptr = qatomic_read(&v->ram[ptr]);
        if (ptr < VC2_RAM_WORDS) {
            id = qatomic_read(&v->ram[ptr]);
        }
        while (++ptr < VC2_RAM_WORDS) {
            uint16_t w = qatomic_read(&v->ram[ptr]);

            if (extract32(w, 5, 11) > x) {
                break;
            }
            id = w;
        }
    }
    return qatomic_read(&d->xmap[0].mode[id & 0x1f]);
}

/* ---- The picture ------------------------------------------------------ */

static uint32_t gamma_rgb(const NewportDisplay *d, uint32_t bgr)
{
    return d->lut_red[bgr & 0xff] | d->lut_green[(bgr >> 8) & 0xff] |
           d->lut_blue[(bgr >> 16) & 0xff];
}

static void make_luts(NewportDisplay *d)
{
    const uint8_t *ramp = d->dac.palette;
    int i;

    for (i = 0; i < 256; i++) {
        d->lut_red[i] = ramp[i * 3] << 16;
        d->lut_green[i] = ramp[i * 3 + 1] << 8;
        d->lut_blue[i] = ramp[i * 3 + 2];
    }
    for (i = 0; i < 16; i++) {
        d->lut_rgb4[i] = gamma_rgb(d, newport_expand4(i));
    }
    for (i = 0; i < 256; i++) {
        d->lut_rgb8[i] = gamma_rgb(d, newport_expand8(i));
    }
    for (i = 0; i < 4096; i++) {
        d->lut_rgb12[i] = gamma_rgb(d, newport_expand12(i));
    }
    for (i = 0; i < CMAP_ENTRIES; i++) {
        d->lut_cmap[i] = gamma_rgb(d, d->cmap[0].palette[i]);
    }
}

void newport_display_cursor(const NewportDisplay *d, bool live,
                            int *x, int *y, int *size)
{
    const uint16_t *regs = d->vc2.regs;

    *x = regs[VC2_CURRENT_CURSOR_X] - 31 + d->cursor_x_adjust;
    *y = regs[live ? VC2_CURSOR_Y : VC2_WORKING_CURSOR_Y] - 31;
    *size = regs[VC2_DISPLAY_CONTROL] & VC2_CTRL_CURSOR_64 ? 64 : 32;
}

static void mark_lines(uint8_t *lines, int y0, int y1)
{
    y0 = MAX(y0, 0);
    y1 = MIN(y1, NEWPORT_FB_HEIGHT);
    if (y0 < y1) {
        memset(lines + y0, 1, y1 - y0);
    }
}

void newport_display_update(NewportDisplay *d, uint32_t topscan,
                            uint8_t *fb_dirty, uint8_t *lines)
{
    uint16_t control = d->vc2.regs[VC2_DISPLAY_CONTROL];
    int adjust = d->cursor_x_adjust;
    int i;

    bool on = control & VC2_CTRL_DISPLAY_EN;

    if (d->on != on) {
        d->on = on;
        d->all_changed = true;
    }
    if (d->tables_changed && (control & VC2_CTRL_TIMING_EN) && on) {
        d->tables_changed = false;
        decode_geometry(d);
        decode_did(d, lines);
        d->cursor_changed |= adjust != d->cursor_x_adjust;
    }
    if (d->colors_changed) {
        make_luts(d);
        d->colors_changed = false;
        d->all_changed = true;
    }
    if (d->topscan != topscan) {
        d->topscan = topscan;
        d->all_changed = true;
    }
    if (d->cursor_changed) {
        int x, y, size;

        /* where it was, and where it is now */
        mark_lines(lines, d->cursor_y0, d->cursor_y1);
        d->cursor_y0 = d->cursor_y1 = 0;
        if (control & VC2_CTRL_CURSOR_EN) {
            newport_display_cursor(d, false, &x, &y, &size);
            d->cursor_y0 = y;
            d->cursor_y1 = y + size;
            mark_lines(lines, d->cursor_y0, d->cursor_y1);
        }
        d->cursor_changed = false;
    }
    if (d->all_changed) {
        memset(lines, 1, NEWPORT_FB_HEIGHT);
        d->all_changed = false;
    }
    for (i = 0; i < NEWPORT_FB_HEIGHT; i++) {
        uint8_t *dirty = &fb_dirty[(topscan + 1 + i) % NEWPORT_FB_HEIGHT];

        /* The guest may be drawing: clear it before the pixels are read. */
        if (qatomic_read(dirty)) {
            qatomic_xchg(dirty, 0);
            lines[i] = 1;
        }
    }
}

/* How to show the pixels of one display ID, from its XMAP9 mode word */
typedef struct PixelMode {
    unsigned shift;
    uint32_t mask;
    const uint32_t *lut;            /* NULL: 24-bit colour */
    uint32_t aux_mask;              /* planes that can hide the pixel */
    unsigned overlay_shift;
    const uint32_t *overlay_lut;
    const uint32_t *popup_lut;
} PixelMode;

static void decode_pixel_mode(const NewportDisplay *d, uint32_t mode,
                              PixelMode *p)
{
    static const uint8_t second_shift[4] = { 4, 8, 12, 0 };
    static const uint32_t mask[4] = { 0xf, 0xff, 0xfff, 0xffffff };
    unsigned size = extract32(mode, 10, 2);
    unsigned msb = extract32(mode, 3, 5);
    unsigned aux_mode = extract32(mode, 16, 3);

    p->shift = mode & 1 ? second_shift[size] : 0;
    p->mask = mask[size];
    if (extract32(mode, 8, 2) == 0) {
        /* colour index */
        p->lut = d->lut_cmap;
        if (size < 2) {
            p->lut += msb << 8;
        } else if (size == 2) {
            p->lut += (msb & 0x10) << 8;
        }
    } else {
        p->lut = size == 0 ? d->lut_rgb4 : size == 1 ? d->lut_rgb8 :
                 size == 2 ? d->lut_rgb12 : NULL;
    }

    p->overlay_shift = mode & 2 ? 16 : 8;
    p->overlay_lut = d->lut_cmap + (extract32(mode, 19, 5) << 8);
    p->popup_lut = d->lut_cmap + (d->xmap[0].popup_cmap << 5);
    p->aux_mask = 3 << 2;
    if (aux_mode == 2 || aux_mode == 6 || aux_mode == 7) {
        p->aux_mask |= 0xff << p->overlay_shift;
    }
}

enum { RUN_LUT, RUN_INDEX24, RUN_RGB24 };

static QEMU_ALWAYS_INLINE void line_run(const NewportDisplay *d,
                                        const PixelMode *p, int kind,
                                        const uint32_t *rgb,
                                        const uint32_t *aux, int x, int end,
                                        uint32_t *out)
{
    const uint32_t *lut = p->lut;
    uint32_t aux_mask = p->aux_mask, mask = p->mask;
    unsigned shift = p->shift;

    for (; x < end; x++) {
        uint32_t a = aux[x] & aux_mask;
        uint32_t v = (rgb[x] >> shift) & mask;

        if (unlikely(a)) {
            /* the pop-up planes are on top of the overlay */
            if (a & 0xc) {
                out[x] = p->popup_lut[(a >> 2) & 3];
            } else {
                out[x] = p->overlay_lut[a >> p->overlay_shift];
            }
        } else if (kind == RUN_LUT) {
            out[x] = lut[v];
        } else if (kind == RUN_INDEX24) {
            /* there are more indexes than colours */
            out[x] = v < CMAP_ENTRIES ? lut[v] : gamma_rgb(d, 0);
        } else {
            out[x] = gamma_rgb(d, v);
        }
    }
}

static void line_cursor(const NewportDisplay *d, int line, uint32_t *out)
{
    const NewportVC2 *v = &d->vc2;
    const uint32_t *lut = d->lut_cmap + (d->xmap[0].cursor_cmap << 5);
    int x0, y0, size, x;
    unsigned addr;

    newport_display_cursor(d, false, &x0, &y0, &size);
    line -= y0;
    if (line < 0 || line >= size) {
        return;
    }
    addr = v->regs[VC2_CURSOR_ENTRY_PTR] + line * (size / 16);

    for (x = 0; x < size; x++) {
        unsigned word = addr + x / 16;
        unsigned bit = 15 - x % 16;
        unsigned pixel;

        if (x0 + x < 0 || x0 + x >= d->width) {
            continue;
        }
        /* 64x64 with one bit for each pixel, or 32x32 with two */
        if (size == 64) {
            pixel = word < VC2_RAM_WORDS ? (v->ram[word] >> bit) & 1 : 0;
        } else if (word + 64 < VC2_RAM_WORDS) {
            pixel = ((v->ram[word] >> bit) & 1) |
                    ((v->ram[word + 64] >> bit) & 1) << 1;
        } else {
            pixel = 0;
        }
        if (pixel) {
            out[x0 + x] = lut[pixel];
        }
    }
}

void newport_display_line(const NewportDisplay *d, const uint32_t *rgb,
                          const uint32_t *aux, int y, uint32_t *out)
{
    const uint8_t *did = d->did + y * NEWPORT_FB_STRIDE;
    int fb = (d->topscan + 1 + y) % NEWPORT_FB_HEIGHT * NEWPORT_FB_STRIDE;
    int x = 0, end;

    if (!d->on) {               /* a screen saver */
        memset(out, 0, d->width * sizeof(*out));
        return;
    }
    rgb += fb;
    aux += fb;
    while (x < d->width) {
        PixelMode p;

        for (end = x + 1; end < d->width && did[end] == did[x]; end++) {
            /* find the end of the run */
        }
        decode_pixel_mode(d, d->xmap[0].mode[did[x]], &p);
        if (!p.lut) {
            line_run(d, &p, RUN_RGB24, rgb, aux, x, end, out);
        } else if (p.mask > 0xfff) {
            line_run(d, &p, RUN_INDEX24, rgb, aux, x, end, out);
        } else {
            line_run(d, &p, RUN_LUT, rgb, aux, x, end, out);
        }
        x = end;
    }
    if (d->vc2.regs[VC2_DISPLAY_CONTROL] & VC2_CTRL_CURSOR_EN) {
        line_cursor(d, y, out);
    }
}

void newport_display_retrace(NewportDisplay *d)
{
    vc2_set(d, VC2_WORKING_CURSOR_Y, d->vc2.regs[VC2_CURSOR_Y]);
}

void newport_display_invalidate(NewportDisplay *d)
{
    d->timing_changed = true;
    d->tables_changed = true;
    d->colors_changed = true;
    d->cursor_changed = true;
    d->all_changed = true;
}

void newport_display_reset(NewportDisplay *d)
{
    newport_dcb_reset(d);
    memset(&d->vc2, 0, sizeof(d->vc2));
    memset(d->xmap, 0, sizeof(d->xmap));
    memset(d->cmap, 0, sizeof(d->cmap));
    /* The board's revision; CMAP 1 has the monitor's ID in the top bits. */
    d->cmap[0].revision = 0x02;
    d->cmap[1].revision = 0xa2;
    bt445_reset(&d->dac);

    d->width = 1280;
    d->height = 1024;
    d->cursor_x_adjust = 0;
    memset(d->did, 0, NEWPORT_FB_WORDS);
    newport_display_invalidate(d);
}
