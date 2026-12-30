/*
 * Sony POP-COLOR (DSC-008), the colour frame buffer of the NEWS NWS-1500
 *
 * Eight planes of 1024x1024, of which 1024x768 are seen, a Bt458 RAMDAC, an
 * HD6445 CRTC and a font ROM. The CPU can't see the planes: it gives commands
 * to the raster operation chips, which copy inside the planes or take and
 * give words through a data register.
 *
 *   00000  status; w control
 *   02000  CRTC: address and data
 *   04000  RAMDAC, on the odd bytes: address, palette, control, overlay
 *   20000  registers of the raster operation, see ropc_write()
 *   28000  destination: Y is in the address, X is the data
 *   30000  source, the same
 *   38000  limit, the same: the right edge, and the number of lines less one
 *
 * In the last four, 2000 in the address sets the shift between the source
 * and the destination, and 4000 starts the command. Commands take no time
 * here. The CRTC only gives the first line.
 *
 * Ported from MAME's news_popc.cpp and news_cxd1029_engine.cpp.
 *
 * Copyright (c) Brice Onken
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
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
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/sysbus.h"
#include "hw/display/news_popc.h"
#include "migration/vmstate.h"
#include "system/qtest.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(NewsPopcState, NEWS_POPC)

#define PLANES          8
#define FB_WIDTH        1024
#define FB_LINES        1024
#define FB_WORDS        (FB_WIDTH / 16)         /* in a line */
#define SCREEN_LINES    768

#define KROM_WORDS      (128 * KiB)
#define KROM_Y          0x800                   /* this bit of Y selects it */

/* bits 7 and 6 say that it is a colour board; 5 is its version */
#define STATUS_BOARD    0xc0
#define STATUS_CMD_IRQ  0x10
#define STATUS_VSYNC_IRQ 0x08
#define STATUS_VSYNC    0x04
#define STATUS_EXEC     0x02

#define CTRL_ENABLE     0x01
#define CTRL_KROM       0x02
#define CTRL_VSYNC_IRQ  0x08
#define CTRL_CMD_IRQ    0x10

/* in the address of a register */
#define ADDR_SHIFT      0x2000
#define ADDR_EXEC       0x4000

/* command port */
#define CMD_WORDS       0x01                    /* else a pixel */
#define CMD_SRC_FB      0x02                    /* else the host or the ROM */
#define CMD_X_FWD       0x04
#define CMD_Y_FWD       0x08
#define CMD_ROW_FILL    0x20
#define CMD_OP(cmd)     extract32(cmd, 6, 2)
enum { OP_COPY, OP_PLANE_COPY, OP_WRITE, OP_READ };

#define CRTC_START_HI   12
#define CRTC_START_LO   13

#define FRAME_NS        (NANOSECONDS_PER_SECOND / 60)
#define VSYNC_NS        (100 * SCALE_US)

struct NewsPopcState {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    QemuConsole *con;
    qemu_irq irq;
    QEMUTimer *vsync_timer;

    uint16_t vram[PLANES][FB_LINES * FB_WORDS];
    uint16_t krom[KROM_WORDS];
    bool dirty[FB_LINES];
    bool full_update;

    uint8_t ctrl;
    bool vsync_irq, cmd_irq;

    /* registers of the raster operation */
    uint16_t dst_x, dst_y, src_x, src_y, limit_x, limit_y;
    uint8_t cmd;
    uint8_t plane_mask, read_plane;
    uint8_t func[PLANES];
    uint16_t rop_mask;                          /* 1: keep this pixel */
    uint16_t write_data;

    /* the command that runs */
    bool exec;
    uint16_t cur_dst_x, cur_src_x;
    uint16_t src_words, dst_words;              /* in a line */
    uint16_t src_left, dst_left;
    uint16_t mask1, mask2;                      /* left and right edge */
    uint8_t shift;
    /* the source is ahead: its first word only fills the shifter */
    bool prime, prime_pending;
    uint16_t carry[PLANES];

    uint8_t crtc_addr;
    uint8_t crtc[64];
    uint8_t dac_addr, dac_rgb;
    uint8_t dac_read_mask;
    uint8_t dac_color[256][3];
    uint32_t pen[256];
};

static bool popc_x_fwd(NewsPopcState *s)
{
    return s->cmd & CMD_X_FWD;
}

static bool popc_reads(NewsPopcState *s)
{
    return CMD_OP(s->cmd) == OP_READ;
}

/* ---- interrupts -------------------------------------------------------- */

static void popc_update_irq(NewsPopcState *s)
{
    qemu_set_irq(s->irq, s->vsync_irq || s->cmd_irq);
}

static void popc_vsync(void *opaque)
{
    NewsPopcState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->vsync_irq = true;
    popc_update_irq(s);
    timer_mod(s->vsync_timer, now - now % FRAME_NS + FRAME_NS);
}

static uint16_t popc_status(NewsPopcState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    return STATUS_BOARD | (s->cmd_irq ? STATUS_CMD_IRQ : 0) |
           (s->vsync_irq ? STATUS_VSYNC_IRQ : 0) |
           (now % FRAME_NS < VSYNC_NS ? STATUS_VSYNC : 0) |
           (s->exec ? STATUS_EXEC : 0);
}

/* ---- the raster operation ---------------------------------------------- */

static uint32_t fb_offset(uint16_t x, uint16_t y)
{
    return (y % FB_LINES) * FB_WORDS + (x % FB_WIDTH) / 16;
}

static uint16_t popc_source(NewsPopcState *s, int plane, uint16_t x,
                            uint16_t y)
{
    if ((y & KROM_Y) && (s->ctrl & CTRL_KROM) && !(s->cmd & CMD_SRC_FB)) {
        /* the board swaps address lines, so that a glyph is a rectangle */
        uint32_t word = (y & (KROM_Y - 1)) << 6 | (x % FB_WIDTH) / 16;

        return s->krom[(word & 0x1fc00) | (word & 0x3f) << 4 |
                       (word & 0x3c0) >> 6];
    }
    return s->vram[plane][fb_offset(x, y)];
}

static uint16_t rop(uint8_t func, uint16_t src, uint16_t dst)
{
    switch (func) {
    case 0x0:
        return ~src;
    case 0x1:
        return ~(src | dst);
    case 0x2:
        return ~src & dst;
    case 0x3:
        return 0;
    case 0x4:
        return ~(src & dst);
    case 0x5:
        return ~dst;
    case 0x6:
        return src ^ dst;
    case 0x7:
        return src & ~dst;
    case 0x8:
        return ~src | dst;
    case 0x9:
        return ~(src ^ dst);
    case 0xa:
        return dst;
    case 0xb:
        return src & dst;
    case 0xc:
        return 0xffff;
    case 0xd:
        return src | ~dst;
    case 0xe:
        return src | dst;
    default:
        return src;
    }
}

/* Move the source over to the destination's place in the word */
static uint16_t popc_shift(NewsPopcState *s, int plane, uint16_t data)
{
    uint16_t val;

    if (popc_x_fwd(s)) {
        val = data >> s->shift | s->carry[plane];
        s->carry[plane] = (uint32_t)data << (16 - s->shift);
    } else {
        int left = (16 - s->shift) & 15;

        val = data << left | s->carry[plane];
        s->carry[plane] = (uint32_t)data >> (16 - left);
    }
    return val;
}

static void popc_put_word(NewsPopcState *s, int plane, uint16_t src)
{
    uint16_t *p = &s->vram[plane][fb_offset(s->cur_dst_x, s->dst_y)];
    uint16_t keep = s->rop_mask;

    if (s->dst_left == s->dst_words) {
        keep |= popc_x_fwd(s) ? s->mask1 : s->mask2;
    }
    if (s->dst_left == 1) {
        keep |= popc_x_fwd(s) ? s->mask2 : s->mask1;
    }
    *p = (rop(s->func[plane], src, *p) & ~keep) | (*p & keep);
}

static void popc_next_src(NewsPopcState *s)
{
    s->cur_src_x += popc_x_fwd(s) ? 16 : -16;
    s->src_left--;
}

static void popc_next_dst(NewsPopcState *s)
{
    s->cur_dst_x += popc_x_fwd(s) ? 16 : -16;
    s->dst_left--;
}

static void popc_start_line(NewsPopcState *s)
{
    /* when it goes to the left, X is the first pixel that it leaves alone */
    s->cur_dst_x = popc_x_fwd(s) ? s->dst_x : s->dst_x - 1;
    s->cur_src_x = popc_x_fwd(s) ? s->src_x : s->src_x - 1;
    s->dst_left = s->dst_words;
    s->src_left = s->src_words;
    s->prime_pending = s->prime;
}

static void popc_end(NewsPopcState *s)
{
    s->exec = false;
    s->src_x &= ~15;
    s->dst_x &= ~15;
    if (s->ctrl & CTRL_CMD_IRQ) {
        s->cmd_irq = true;
        popc_update_irq(s);
    }
}

static void popc_end_line(NewsPopcState *s)
{
    int step = s->cmd & CMD_Y_FWD ? 1 : -1;

    if (!popc_reads(s)) {
        s->dirty[s->dst_y % FB_LINES] = true;
    }
    s->dst_y += step;
    s->src_y += step;
    memset(s->carry, 0, sizeof(s->carry));
    if (!s->limit_y) {
        popc_end(s);
        return;
    }
    s->limit_y--;
    popc_start_line(s);
}

/* One word of the source, for each plane its own */
static void popc_word(NewsPopcState *s, const uint16_t *src)
{
    int i;

    if (s->prime_pending) {
        for (i = 0; i < PLANES; i++) {
            if (s->plane_mask & (1 << i)) {
                popc_shift(s, i, src[i]);
            }
        }
        s->prime_pending = false;
    } else {
        for (i = 0; i < PLANES; i++) {
            if (s->plane_mask & (1 << i)) {
                popc_put_word(s, i, popc_shift(s, i, src[i]));
            }
        }
        popc_next_dst(s);
    }
    popc_next_src(s);
    if (!s->src_left && s->dst_left) {
        /* what the shifter still holds */
        for (i = 0; i < PLANES; i++) {
            if (s->plane_mask & (1 << i)) {
                popc_put_word(s, i, s->carry[i]);
            }
        }
        popc_next_dst(s);
    }
    if (!s->dst_left) {
        popc_end_line(s);
    }
}

static void popc_copy(NewsPopcState *s)
{
    bool one = CMD_OP(s->cmd) == OP_PLANE_COPY;
    uint16_t src[PLANES];
    int i;

    while (s->exec) {
        for (i = 0; i < PLANES; i++) {
            src[i] = popc_source(s, one ? s->read_plane : i, s->cur_src_x,
                                 s->src_y);
        }
        popc_word(s, src);
    }
}

static void popc_start(NewsPopcState *s)
{
    bool fwd = popc_x_fwd(s), read = popc_reads(s);
    int src_phase, dst_phase, width;

    if (s->exec) {
        return;
    }
    if (read && !fwd) {
        qemu_log_mask(LOG_GUEST_ERROR, "news-popc: read to the left\n");
        return;
    }
    width = fwd ? s->limit_x - s->dst_x : s->dst_x - s->limit_x;
    width += read;              /* here the limit is part of it */
    if (width <= 0) {
        popc_end(s);
        return;
    }

    src_phase = (fwd ? s->src_x : -s->src_x) & 15;
    dst_phase = (fwd ? s->dst_x : -s->dst_x) & 15;
    s->prime = src_phase > dst_phase;
    s->dst_words = (dst_phase + width + 15) / 16;
    s->src_words = (src_phase + width + 15) / 16;
    if (read) {
        s->dst_words -= s->prime;
        s->src_words = s->dst_words;
        if (!s->dst_words) {
            popc_end(s);
            return;
        }
    } else {
        int left = fwd ? s->dst_x : s->limit_x;
        int right = fwd ? s->limit_x : s->dst_x;

        s->mask1 = ~(0xffff >> (left & 15));
        s->mask2 = 0xffff >> (((right - 1) & 15) + 1);
    }
    s->exec = true;
    popc_start_line(s);
    if (CMD_OP(s->cmd) == OP_COPY || CMD_OP(s->cmd) == OP_PLANE_COPY) {
        popc_copy(s);
    }
}

/* A word from the CPU for a write command */
static void popc_host_write(NewsPopcState *s, uint16_t data)
{
    uint16_t src[PLANES];
    int i;

    if (!s->exec || popc_reads(s)) {
        qemu_log_mask(LOG_GUEST_ERROR, "news-popc: data without a command\n");
        return;
    }
    if (!(s->cmd & CMD_ROW_FILL)) {
        for (i = 0; i < PLANES; i++) {
            src[i] = data;
        }
        popc_word(s, src);
        return;
    }
    /* the word fills the line */
    while (s->dst_left) {
        for (i = 0; i < PLANES; i++) {
            if (s->plane_mask & (1 << i)) {
                popc_put_word(s, i, popc_shift(s, i, data));
            }
        }
        popc_next_dst(s);
    }
    popc_end_line(s);
}

/* A word for the CPU from a read command */
static uint16_t popc_host_read(NewsPopcState *s)
{
    int plane = s->read_plane;
    uint16_t val;

    if (!s->exec || !popc_reads(s)) {
        return 0;
    }
    if (s->prime_pending) {
        popc_shift(s, plane, popc_source(s, plane, s->cur_src_x, s->src_y));
        s->prime_pending = false;
        popc_next_src(s);
    }
    val = popc_shift(s, plane, popc_source(s, plane, s->cur_src_x, s->src_y));
    popc_next_src(s);
    popc_next_dst(s);
    if (!s->dst_left) {
        popc_end_line(s);
    }
    return val;
}

static void popc_pixel(NewsPopcState *s)
{
    uint32_t offset = fb_offset(s->dst_x, s->dst_y);
    uint16_t bit = 0x8000 >> (s->dst_x & 15);
    uint16_t src = s->write_data & 1 ? 0xffff : 0;
    int i;

    for (i = 0; i < PLANES; i++) {
        if (s->plane_mask & (1 << i)) {
            uint16_t *p = &s->vram[i][offset];

            *p = (rop(s->func[i], src, *p) & bit) | (*p & ~bit);
        }
    }
    s->dirty[s->dst_y % FB_LINES] = true;
}

/* ---- registers --------------------------------------------------------- */

static void popc_reset_rop(NewsPopcState *s)
{
    s->dst_x = s->dst_y = s->src_x = s->src_y = s->limit_x = s->limit_y = 0;
    s->cmd = 0;
    s->plane_mask = s->read_plane = 0;
    memset(s->func, 0, sizeof(s->func));
    s->rop_mask = s->write_data = 0;
    s->exec = false;
    s->shift = 0;
    memset(s->carry, 0, sizeof(s->carry));
}

static void popc_write_ctrl(NewsPopcState *s, uint8_t val)
{
    if (!(val & CTRL_ENABLE)) {
        popc_reset_rop(s);
    }
    s->full_update |= (s->ctrl ^ val) & CTRL_ENABLE;
    s->ctrl = val;
    s->cmd_irq &= !!(val & CTRL_CMD_IRQ);
    if (!(val & CTRL_VSYNC_IRQ)) {
        s->vsync_irq = false;
        timer_del(s->vsync_timer);
    } else if (!timer_pending(s->vsync_timer)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        timer_mod(s->vsync_timer, now - now % FRAME_NS + FRAME_NS);
    }
    popc_update_irq(s);
}

static void popc_write_rop(NewsPopcState *s, hwaddr addr, uint16_t val)
{
    int plane = extract32(addr, 1, 3);

    switch (extract32(addr, 4, 3)) {
    case 0:
        s->read_plane = val & 7;
        break;
    case 1:
        s->func[plane] = val & 15;
        break;
    case 2:
        s->rop_mask = val;
        break;
    case 3:
        s->cmd = val;
        break;
    case 5:
        s->write_data = val;
        break;
    case 6:             /* the drivers */
    case 7:             /* the manual */
        s->plane_mask = val;
        break;
    }
}

static void popc_dac_pen(NewsPopcState *s, uint8_t n)
{
    const uint8_t *c = s->dac_color[n];

    s->pen[n] = rgb_to_pixel32(c[0], c[1], c[2]);
    s->full_update = true;
}

static uint8_t popc_dac_read(NewsPopcState *s, int reg)
{
    uint8_t val = 0;

    switch (reg) {
    case 0:
        val = s->dac_addr;
        break;
    case 1:
        val = s->dac_color[s->dac_addr][s->dac_rgb];
        if (++s->dac_rgb == 3) {
            s->dac_rgb = 0;
            s->dac_addr++;
        }
        break;
    case 2:
        val = s->dac_addr == 4 ? s->dac_read_mask : 0;
        break;
    }
    return val;
}

static void popc_dac_write(NewsPopcState *s, int reg, uint8_t val)
{
    switch (reg) {
    case 0:
        s->dac_addr = val;
        s->dac_rgb = 0;
        break;
    case 1:
        s->dac_color[s->dac_addr][s->dac_rgb] = val;
        if (++s->dac_rgb == 3) {
            s->dac_rgb = 0;
            popc_dac_pen(s, s->dac_addr++);
        }
        break;
    case 2:
        if (s->dac_addr == 4) {
            s->dac_read_mask = val;
            s->full_update = true;
        }
        break;
    }
}

static uint64_t popc_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsPopcState *s = opaque;
    uint16_t val = 0;

    if (addr < 0x2000) {
        val = popc_status(s);
    } else if (addr < 0x4000) {
        val = s->crtc[s->crtc_addr % ARRAY_SIZE(s->crtc)];
    } else if (addr < 0x6000) {
        val = popc_dac_read(s, extract32(addr, 1, 2));
    } else if (addr >= 0x20000 && addr < 0x28000 && (s->ctrl & CTRL_ENABLE)) {
        s->read_plane = extract32(addr, 1, 3);
        val = popc_host_read(s);
    }
    trace_news_popc_read(addr, val);
    return val;
}

static void popc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    NewsPopcState *s = opaque;
    int y = extract32(addr, 1, 12);

    trace_news_popc_write(addr, val);
    if (addr < 0x2000) {
        popc_write_ctrl(s, val);
        return;
    } else if (addr < 0x4000) {
        if (size == 2) {
            s->crtc_addr = val >> 8;
        } else if (!(addr & 1)) {
            s->crtc_addr = val;
            return;
        }
        s->crtc[s->crtc_addr % ARRAY_SIZE(s->crtc)] = val;
        s->full_update = true;
        return;
    } else if (addr < 0x6000) {
        if (size == 2 || (addr & 1)) {
            popc_dac_write(s, extract32(addr, 1, 2), val);
        }
        return;
    } else if (addr < 0x20000 || !(s->ctrl & CTRL_ENABLE)) {
        qemu_log_mask(LOG_GUEST_ERROR, "news-popc: write of 0x%05" HWADDR_PRIx
                      "\n", addr);
        return;
    }

    switch (extract32(addr, 15, 2)) {
    case 0:
        popc_write_rop(s, addr, val);
        break;
    case 1:
        s->dst_x = val & 0xfff;
        s->dst_y = y;
        break;
    case 2:
        s->src_x = val & 0xfff;
        s->src_y = y;
        break;
    case 3:
        s->limit_x = val & 0xfff;
        s->limit_y = y;
        break;
    }
    if (addr & ADDR_SHIFT) {
        s->shift = (s->dst_x - s->src_x) & 15;
    }
    if (addr & ADDR_EXEC) {
        if (s->cmd & CMD_WORDS) {
            popc_start(s);
        } else {
            popc_pixel(s);
        }
    }
    if (extract32(addr, 15, 2) == 0 && extract32(addr, 4, 3) == 5 &&
        (s->cmd & CMD_WORDS)) {
        popc_host_write(s, val);
    }
}

static const MemoryRegionOps popc_ops = {
    .read = popc_read,
    .write = popc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

/* ---- the screen -------------------------------------------------------- */

static void popc_invalidate(void *opaque)
{
    NewsPopcState *s = opaque;

    s->full_update = true;
}

static void popc_draw_line(NewsPopcState *s, uint32_t *dst, int line)
{
    int x, i, bit;

    for (x = 0; x < FB_WORDS; x++) {
        uint32_t offset = line * FB_WORDS + x;

        for (bit = 15; bit >= 0; bit--) {
            uint8_t color = 0;

            for (i = 0; i < PLANES; i++) {
                color |= ((s->vram[i][offset] >> bit) & 1) << i;
            }
            *dst++ = s->pen[color & s->dac_read_mask];
        }
    }
}

static bool popc_update(void *opaque)
{
    NewsPopcState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    int first = (lduw_be_p(s->crtc + CRTC_START_HI) >> 6) * 8;
    int y, ymin = -1, ymax = -1;
    bool full;

    if (surface_width(surface) != FB_WIDTH ||
        surface_height(surface) != SCREEN_LINES) {
        qemu_console_resize(s->con, FB_WIDTH, SCREEN_LINES);
        surface = qemu_console_surface(s->con);
        s->full_update = true;
    }
    full = s->full_update;
    s->full_update = false;
    for (y = 0; y < SCREEN_LINES; y++) {
        int line = (first + y) % FB_LINES;

        if (full || s->dirty[line]) {
            popc_draw_line(s, (uint32_t *)(surface_data(surface) +
                                           y * surface_stride(surface)), line);
            s->dirty[line] = false;
            ymin = ymin < 0 ? y : ymin;
            ymax = y;
        }
    }
    if (ymin >= 0) {
        qemu_console_update(s->con, 0, ymin, FB_WIDTH, ymax - ymin + 1);
    }
    return true;
}

static const GraphicHwOps popc_gfx_ops = {
    .invalidate = popc_invalidate,
    .gfx_update = popc_update,
};

/* ---- device ------------------------------------------------------------ */

/* Two ROMs of 128 KiB, the first with the high bytes */
static void popc_load_krom(NewsPopcState *s)
{
    static const char * const names[2] = { "aa1.ic14", "aa2.ic15" };
    g_autofree uint8_t *data = g_malloc(KROM_WORDS);
    int n, i;

    memset(s->krom, 0xff, sizeof(s->krom));
    for (n = 0; n < 2; n++) {
        g_autofree char *full = g_strconcat("hn62321bp-", names[n], NULL);
        g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, full);

        if (!path) {
            path = qemu_find_file(QEMU_FILE_TYPE_BIOS, names[n]);
        }
        if (!path || load_image_size(path, data, KROM_WORDS) != KROM_WORDS) {
            if (!qtest_enabled()) {
                warn_report("news-popc: no font ROM %s: no text on the "
                            "console", full);
            }
            continue;
        }
        for (i = 0; i < KROM_WORDS; i++) {
            s->krom[i] = deposit32(s->krom[i], n ? 0 : 8, 8, data[i]);
        }
    }
}

static void popc_reset(DeviceState *dev)
{
    NewsPopcState *s = NEWS_POPC(dev);

    s->ctrl = 0;
    s->vsync_irq = s->cmd_irq = false;
    timer_del(s->vsync_timer);
    popc_reset_rop(s);
    s->crtc_addr = 0;
    memset(s->crtc, 0, sizeof(s->crtc));
    s->dac_addr = s->dac_rgb = 0;
    s->dac_read_mask = 0xff;
    s->full_update = true;
    popc_update_irq(s);
}

static void popc_realize(DeviceState *dev, Error **errp)
{
    NewsPopcState *s = NEWS_POPC(dev);

    popc_load_krom(s);
    s->vsync_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, popc_vsync, s);
    s->con = qemu_graphic_console_create(dev, 0, &popc_gfx_ops, s);
    qemu_console_resize(s->con, FB_WIDTH, SCREEN_LINES);
}

static void popc_init(Object *obj)
{
    NewsPopcState *s = NEWS_POPC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mr, obj, &popc_ops, s, TYPE_NEWS_POPC,
                          NEWS_POPC_SIZE);
    sysbus_init_mmio(sbd, &s->mr);
    sysbus_init_irq(sbd, &s->irq);
}

static const VMStateDescription vmstate_popc = {
    .name = TYPE_NEWS_POPC,
    .unmigratable = 1,
};

static void popc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = popc_realize;
    dc->vmsd = &vmstate_popc;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_legacy_reset(dc, popc_reset);
}

static const TypeInfo popc_info = {
    .name = TYPE_NEWS_POPC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsPopcState),
    .instance_init = popc_init,
    .class_init = popc_class_init,
};

static void popc_register_types(void)
{
    type_register_static(&popc_info);
}

type_init(popc_register_types)
