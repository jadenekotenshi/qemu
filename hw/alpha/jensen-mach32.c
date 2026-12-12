/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ATI Mach32 (68800) ISA board for the Jensen: a VGA, the Mach32
 * accelerator with 2 MB of VRAM, an ATI68875 DAC and a 64x64 hardware
 * cursor. DEC OSF/1 V3.2 drives it as "ATI32" at 1280x1024 with 256
 * colours; see machines/jensen/README.md.
 *
 * The register semantics of the extended engine (DP_CONFIG sources, the
 * non-conforming BitBLT, BRES_COUNT and LINEDRAW lines, PIX_TRANS host
 * data, the cursor and the CRT registers) follow 86Box
 * src/video/vid_ati_mach8.c, Copyright 2022-2024 TheCollector1995,
 * GPL-2.0-or-later. Only the 8 bpp paths are here. The VGA core is
 * QEMU's and the firmware runs the plain VGA BIOS: no ATI ROM is
 * included. The engine runs each command when it starts, so it never
 * reports busy and the FIFO is always empty.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/isa/isa.h"
#include "../display/vga_int.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "trace.h"

#define TYPE_JENSEN_MACH32 "jensen-mach32"
OBJECT_DECLARE_SIMPLE_TYPE(JensenM32State, JENSEN_MACH32)

#define M32_VRAM_SIZE   (2 * MiB)
#define M32_CURSOR      64
#define M32_MMIO        0x3ffe00        /* registers at the aperture's end */

/* Register index: bits 15:10 of the port; xxE8 and xxEE banks. */
#define R(port)         ((port) >> 10)

/* 8514 registers (xxE8) */
#define H_DISP          0x06e8
#define V_DISP          0x16e8
#define SUBSYS_CNTL     0x42e8
#define ADVFUNC_CNTL    0x4ae8
#define CUR_Y           0x82e8
#define CUR_X           0x86e8
#define SRC_Y           0x8ae8          /* also DESTY_AXSTP */
#define SRC_X           0x8ee8          /* also DESTX_DIASTP */
#define ERR_TERM        0x92e8
#define GE_STAT         0x9ae8
#define BKGD_COLOR      0xa2e8
#define FRGD_COLOR      0xa6e8
#define WRT_MASK        0xaae8
#define RD_MASK         0xaee8
#define BKGD_MIX        0xb6e8
#define FRGD_MIX        0xbae8
#define MULTIFUNC_CNTL  0xbee8
#define PIX_TRANS       0xe2e8

/* Mach32 registers (xxEE) */
#define CURSOR_OFF_LO   0x0aee
#define CURSOR_OFF_HI   0x0eee
#define CURSOR_POSN_X   0x12ee          /* read: CONFIG_STATUS_1 */
#define CURSOR_POSN_Y   0x16ee          /* read: CONFIG_STATUS_2 */
#define CURSOR_COLOR    0x1aee
#define CURSOR_OFFSET   0x1eee
#define CRT_PITCH       0x26ee
#define CRT_OFFSET_LO   0x2aee
#define CRT_OFFSET_HI   0x2eee
#define CLOCK_SEL       0x4aee
#define MEM_CFG         0x5eee
#define EXT_GE_STATUS   0x62ee
#define GE_OFFSET_LO    0x6eee
#define GE_OFFSET_HI    0x72ee
#define GE_PITCH        0x76ee
#define EXT_GE_CONFIG   0x7aee
#define MISC_CNTL       0x7eee
#define PATT_DATA_INDEX 0x82ee
#define PATT_DATA       0x8eee          /* read: R_EXT_GE_CONFIG */
#define R_MISC_CNTL     0x92ee
#define BRES_COUNT      0x96ee
#define LINEDRAW_INDEX  0x9aee          /* read: EXT_FIFO_STATUS */
#define LINEDRAW_OPT    0xa2ee
#define DEST_X_START    0xa6ee
#define DEST_X_END      0xaaee
#define DEST_Y_END      0xaeee
#define SRC_X_START     0xb2ee
#define ALU_BG_FN       0xb6ee
#define ALU_FG_FN       0xbaee
#define SRC_X_END       0xbeee
#define SRC_Y_DIR       0xc2ee
#define DP_CONFIG       0xceee
#define PATT_LENGTH     0xd2ee
#define PATT_INDEX      0xd6ee
#define SCISSOR_L       0xdaee
#define SCISSOR_T       0xdeee
#define SCISSOR_R       0xe2ee
#define SCISSOR_B       0xe6ee
#define ASIC_ID         0xfaee
#define LINEDRAW        0xfeee

#define CONFIG1_ISA     0x0420          /* ISA bus, ATI68875 DAC */
#define ASIC_ID_VALUE   0x22f7

/* LINEDRAW_OPT */
#define OPT_POLY        0x02
#define OPT_LAST_OFF    0x04
#define OPT_VECTOR      0x08
#define OPT_X_POS       0x20
#define OPT_Y_MAJOR     0x40
#define OPT_Y_POS       0x80

typedef struct JensenM32Ports {
    MemoryRegion mr;
    struct JensenM32State *s;
    uint16_t base;
} JensenM32Ports;

/* A rectangle being drawn; with host data it waits for PIX_TRANS words. */
typedef struct M32Rect {
    bool active;
    int x, y, col, row, width, width0, height, stepx, stepy, x_start;
    int sx, sy, scol, swidth, swidth0, sstepx, sstepy, sx_start;
} M32Rect;

struct JensenM32State {
    ISADevice parent_obj;
    VGACommonState vga;
    GraphicHwOps hw_ops;
    MemoryRegion vga_io, aperture, vram_alias, mmio;
    JensenM32Ports ports[64];
    PortioList vbe_ports;

    uint8_t gr_index;
    uint8_t gr_ext[256];        /* VGA GR 0x09-0xFF, the ATI ones */

    uint16_t e8[64], ee[64];    /* last value written to each register */
    uint8_t dac_ext[4][4];      /* ATI68875 banks 1-3 at 0x2EA-0x2ED */
    bool on;
    uint32_t ap_base, ap_size;

    /* engine */
    uint8_t frgd_mix, bkgd_mix;
    int clip_l, clip_t, clip_r, clip_b;
    uint8_t patt[32];        /* bytes; mono pattern from 0x10 */
    unsigned patt_index;
    uint16_t line[8];
    unsigned line_index;
    M32Rect rect;
    uint32_t dirty_lo, dirty_hi;

    /* display */
    uint32_t palette[256];
    int last_w, last_h;
    int cursor_last_y;
    bool was_on;
};

static int m32_coord(uint16_t v)
{
    v &= 0x7ff;
    return v >= 0x600 ? (int)v - 0x800 : v;
}

static int m32_s12(uint16_t v)
{
    return (int16_t)(v << 4) >> 4;
}

static int m32_s14(uint16_t v)
{
    return (int16_t)(v << 2) >> 2;
}

static uint16_t m32_ee(JensenM32State *s, unsigned port)
{
    return s->ee[R(port)];
}

static uint16_t m32_e8(JensenM32State *s, unsigned port)
{
    return s->e8[R(port)];
}

/* ---- Display ---------------------------------------------------------- */

static void m32_mode(JensenM32State *s, int *w, int *h, int *pitch,
                     uint32_t *start)
{
    int vd = (m32_e8(s, V_DISP) + 1) >> 1;

    if (vd == 478 || vd == 598 || vd == 766 || vd == 898 || vd == 1022) {
        vd += 2;
    }
    *w = ((m32_e8(s, H_DISP) & 0xff) + 1) * 8;
    *h = vd;
    *pitch = (m32_ee(s, CRT_PITCH) & 0xff) * 8;
    if (!*pitch) {
        *pitch = *w;
    }
    *start = (m32_ee(s, CRT_OFFSET_LO) |
              (uint32_t)(m32_ee(s, CRT_OFFSET_HI) & 0x0f) << 16) * 4;
}

static uint32_t m32_rgb(JensenM32State *s, unsigned index)
{
    const uint8_t *p = &s->vga.palette[index * 3];

    if (s->vga.dac_8bit) {
        return rgb_to_pixel32(p[0], p[1], p[2]);
    }
    return rgb_to_pixel32(c6_to_8(p[0]), c6_to_8(p[1]), c6_to_8(p[2]));
}

static uint32_t m32_cursor_addr(JensenM32State *s)
{
    return (m32_ee(s, CURSOR_OFF_LO) |
            (uint32_t)(m32_ee(s, CURSOR_OFF_HI) & 0x0f) << 16) * 4;
}

static bool m32_cursor_on(JensenM32State *s)
{
    return m32_ee(s, CURSOR_OFF_HI) & 0x8000;
}

/* Rows of the cursor on the screen: top line and height. */
static void m32_cursor_rows(JensenM32State *s, int *y, int *h)
{
    int yoff = (m32_ee(s, CURSOR_OFFSET) >> 8) & 0x3f;

    *y = m32_ee(s, CURSOR_POSN_Y) & 0xfff;
    *h = m32_cursor_on(s) ? M32_CURSOR - yoff : 0;
}

/*
 * 64x64 at 2 bits per pixel, 16 bytes a row, the leftmost pixel in the
 * low bits: 0 colour 0, 1 colour 1, 2 transparent, 3 invert. The offset
 * register skips the first columns and rows of the image.
 */
static void m32_cursor_line(JensenM32State *s, uint32_t *d, int width, int y)
{
    int xoff = m32_ee(s, CURSOR_OFFSET) & 0x3f;
    int yoff = (m32_ee(s, CURSOR_OFFSET) >> 8) & 0x3f;
    int cx = m32_ee(s, CURSOR_POSN_X) & 0x7ff;
    int top, h, row = 0, i;
    uint32_t addr, c0, c1;

    m32_cursor_rows(s, &top, &h);
    if (!h || y < top || y >= top + h) {
        return;
    }
    row = y - top + yoff;
    addr = m32_cursor_addr(s) + row * 16;
    c0 = s->palette[m32_ee(s, CURSOR_COLOR) & 0xff];
    c1 = s->palette[m32_ee(s, CURSOR_COLOR) >> 8];
    for (i = xoff; i < M32_CURSOR; i++) {
        uint8_t byte = s->vga.vram_ptr[(addr + i / 4) & (M32_VRAM_SIZE - 1)];
        unsigned v = (byte >> ((i & 3) * 2)) & 3;
        int x = cx + i - xoff;

        if (x < 0 || x >= width) {
            continue;
        }
        switch (v) {
        case 0:
            d[x] = c0;
            break;
        case 1:
            d[x] = c1;
            break;
        case 3:
            d[x] ^= 0x00ffffff;
            break;
        }
    }
}

static bool m32_cursor_state(void *opaque, QemuCursorState *cs)
{
    VGACommonState *vga = opaque;
    JensenM32State *s = container_of(vga, JensenM32State, vga);
    int xoff = m32_ee(s, CURSOR_OFFSET) & 0x3f;
    int yoff = (m32_ee(s, CURSOR_OFFSET) >> 8) & 0x3f;

    if (!s->on) {
        return false;
    }
    cs->visible = m32_cursor_on(s);
    cs->x = (m32_ee(s, CURSOR_POSN_X) & 0x7ff) - xoff;
    cs->y = (m32_ee(s, CURSOR_POSN_Y) & 0xfff) - yoff;
    cs->w = cs->h = M32_CURSOR;
    cs->shape = qemu_cursor_shape(0, vga->vram_ptr +
                                  (m32_cursor_addr(s) & (M32_VRAM_SIZE - 1)),
                                  MIN(M32_CURSOR * 16, M32_VRAM_SIZE -
                                      (m32_cursor_addr(s) &
                                       (M32_VRAM_SIZE - 1))));
    return true;
}

static void m32_draw(JensenM32State *s)
{
    VGACommonState *vga = &s->vga;
    DisplaySurface *surface;
    DirtyBitmapSnapshot *snap;
    int w, h, pitch, y, cy, ch, y0 = -1;
    uint32_t start;
    bool full = !s->was_on;
    unsigned i;

    m32_mode(s, &w, &h, &pitch, &start);
    if (w < 64 || h < 64 || w > 2048 || h > 2048 ||
        start + (uint64_t)pitch * (h - 1) + w > M32_VRAM_SIZE) {
        return;
    }
    s->was_on = true;
    surface = qemu_console_surface(vga->con);
    if (w != s->last_w || h != s->last_h ||
        surface_width(surface) != w || surface_height(surface) != h ||
        surface_bits_per_pixel(surface) != 32) {
        qemu_console_resize(vga->con, w, h);
        surface = qemu_console_surface(vga->con);
        s->last_w = w;
        s->last_h = h;
        trace_jensen_mach32_mode(w, h, pitch, start);
        full = true;
    }
    for (i = 0; i < 256; i++) {
        uint32_t c = m32_rgb(s, i);

        if (c != s->palette[i]) {
            s->palette[i] = c;
            full = true;
        }
    }
    if (vga->full_update_gfx) {
        vga->full_update_gfx = false;
        full = true;
    }
    m32_cursor_rows(s, &cy, &ch);

    snap = memory_region_snapshot_and_clear_dirty(&vga->vram, start,
                                                  (uint64_t)pitch * h,
                                                  DIRTY_MEMORY_VGA);
    for (y = 0; y < h; y++) {
        uint32_t addr = start + y * pitch;
        bool update = full ||
            memory_region_snapshot_get_dirty(&vga->vram, snap, addr, w) ||
            (y >= cy && y < cy + ch) ||
            (y >= s->cursor_last_y && y < s->cursor_last_y + M32_CURSOR);

        if (update) {
            uint32_t *d = (uint32_t *)(surface_data(surface) +
                                       y * surface_stride(surface));
            const uint8_t *p = vga->vram_ptr + addr;
            int x;

            for (x = 0; x < w; x++) {
                d[x] = s->palette[p[x]];
            }
            m32_cursor_line(s, d, w, y);
            if (y0 < 0) {
                y0 = y;
            }
        } else if (y0 >= 0) {
            qemu_console_update(vga->con, 0, y0, w, y - y0);
            y0 = -1;
        }
    }
    if (y0 >= 0) {
        qemu_console_update(vga->con, 0, y0, w, h - y0);
    }
    g_free(snap);
    s->cursor_last_y = ch ? cy : -M32_CURSOR;
}

static bool m32_update_display(void *opaque)
{
    VGACommonState *vga = opaque;
    JensenM32State *s = container_of(vga, JensenM32State, vga);

    if (s->on) {
        m32_draw(s);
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

static void m32_invalidate(void *opaque)
{
    VGACommonState *vga = opaque;
    JensenM32State *s = container_of(vga, JensenM32State, vga);

    s->last_w = s->last_h = 0;
    vga->hw_ops->invalidate(vga);
}

/* ---- Engine ----------------------------------------------------------- */

static void m32_dirty(JensenM32State *s, uint32_t addr)
{
    s->dirty_lo = MIN(s->dirty_lo, addr);
    s->dirty_hi = MAX(s->dirty_hi, addr);
}

static void m32_flush_dirty(JensenM32State *s)
{
    if (s->dirty_lo <= s->dirty_hi) {
        memory_region_set_dirty(&s->vga.vram, s->dirty_lo,
                                s->dirty_hi - s->dirty_lo + 1);
    }
    s->dirty_lo = UINT32_MAX;
    s->dirty_hi = 0;
}

static uint32_t m32_ge_offset(JensenM32State *s)
{
    return (m32_ee(s, GE_OFFSET_LO) |
            (uint32_t)(m32_ee(s, GE_OFFSET_HI) & 0x0f) << 16) * 4;
}

static int m32_ge_pitch(JensenM32State *s)
{
    int pitch = (m32_ee(s, GE_PITCH) & 0xff) * 8;

    return pitch ? pitch : 1024;
}

static uint32_t m32_addr(JensenM32State *s, int x, int y)
{
    return (m32_ge_offset(s) + y * m32_ge_pitch(s) + x) & (M32_VRAM_SIZE - 1);
}

static uint8_t m32_read(JensenM32State *s, int x, int y)
{
    return s->vga.vram_ptr[m32_addr(s, x, y)];
}

static uint8_t m32_mix(unsigned fn, uint8_t d, uint8_t src)
{
    int a = src, b = d, r;

    switch (fn & 0x1f) {
    case 0x00: return ~d;
    case 0x01: return 0;
    case 0x02: return 0xff;
    case 0x03: return d;
    case 0x04: return ~src;
    case 0x05: return src ^ d;
    case 0x06: return ~(src ^ d);
    case 0x07: return src;
    case 0x08: return ~(src & d);
    case 0x09: return ~src | d;
    case 0x0a: return src | ~d;
    case 0x0b: return src | d;
    case 0x0c: return src & d;
    case 0x0d: return src & ~d;
    case 0x0e: return ~src & d;
    case 0x0f: return ~(src | d);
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
    return r < 0 ? 0 : r > 255 ? 255 : r;   /* 0x18-0x1F saturate */
}

static unsigned m32_mono_src(JensenM32State *s)
{
    return (m32_ee(s, DP_CONFIG) >> 5) & 3;
}

static unsigned m32_fg_sel(JensenM32State *s)
{
    return (m32_ee(s, DP_CONFIG) >> 13) & 7;
}

static unsigned m32_bg_sel(JensenM32State *s)
{
    return (m32_ee(s, DP_CONFIG) >> 7) & 3;
}

/* Does the current DP_CONFIG take data from PIX_TRANS? */
static bool m32_host_data(JensenM32State *s)
{
    return m32_mono_src(s) == 2 || m32_fg_sel(s) == 2 || m32_bg_sel(s) == 2;
}

/* One mono pattern bit, for dashed lines; PATT_INDEX moves on. */
static bool m32_patt_bit(JensenM32State *s)
{
    unsigned len = (m32_ee(s, PATT_LENGTH) & 0x1f) + 1;
    unsigned i = s->patt_index % 32;
    bool bit = (s->patt[0x10 + i / 8] >> (7 - (i & 7))) & 1;

    s->patt_index = (i + 1) % len;
    return bit;
}

/*
 * Write one pixel at x,y of the drawing surface. @fg picks the foreground
 * or background source and mix. @src is the blit source pixel and @host
 * the host colour, for the sources that use them.
 */
static void m32_pixel(JensenM32State *s, int x, int y, bool fg, uint8_t src,
                      uint8_t host)
{
    uint8_t d, v, wm;
    uint32_t addr;

    if (x < s->clip_l || x > s->clip_r || y < s->clip_t || y > s->clip_b) {
        return;
    }
    switch (fg ? m32_fg_sel(s) : m32_bg_sel(s)) {
    case 0:
        v = m32_e8(s, BKGD_COLOR);
        break;
    case 1:
        v = m32_e8(s, FRGD_COLOR);
        break;
    case 2:
        v = host;
        break;
    case 3:
        v = src;
        break;
    default:
        v = s->patt[0];
        break;
    }
    if (!(m32_ee(s, DP_CONFIG) & 0x10)) {
        return;
    }
    addr = m32_addr(s, x, y);
    d = s->vga.vram_ptr[addr];
    v = m32_mix(fg ? s->frgd_mix : s->bkgd_mix, d, v);
    wm = m32_e8(s, WRT_MASK);
    s->vga.vram_ptr[addr] = (v & wm) | (d & ~wm);
    m32_dirty(s, addr);
}

/* -- Rectangles: the non-conforming BitBLT started by DEST_Y_END -- */

static void m32_rect_start(JensenM32State *s)
{
    M32Rect *r = &s->rect;
    int cur_x = m32_coord(m32_e8(s, CUR_X));
    int cur_y = m32_coord(m32_e8(s, CUR_Y));
    int xs = m32_coord(m32_ee(s, DEST_X_START));
    int xe = m32_coord(m32_ee(s, DEST_X_END));
    int ye = m32_coord(m32_ee(s, DEST_Y_END));
    int src_x = m32_coord(m32_e8(s, SRC_X));
    int src_y = m32_coord(m32_e8(s, SRC_Y));
    int sxs = m32_coord(m32_ee(s, SRC_X_START));
    int sxe = m32_coord(m32_ee(s, SRC_X_END));

    memset(r, 0, sizeof(*r));
    r->stepx = xe < xs ? -1 : 1;
    r->width = abs(xe - xs);
    r->stepy = ye < cur_y ? -1 : 1;
    r->height = abs(ye - cur_y);
    r->width0 = r->height == 1 || cur_x != xs ? abs(xe - cur_x) : r->width;
    if (r->height == 1) {
        r->stepx = xe < cur_x ? -1 : 1;
    }
    r->x_start = xs;
    r->x = r->stepx < 0 ? cur_x - 1 : cur_x;
    r->y = cur_y;

    r->sstepx = sxe < sxs ? -1 : 1;
    r->swidth = abs(sxe - sxs);
    r->swidth0 = r->height == 1 || src_x != sxs ? abs(sxe - src_x) : r->swidth;
    if (r->height == 1) {
        r->sstepx = sxe < src_x ? -1 : 1;
    }
    r->sstepy = m32_ee(s, SRC_Y_DIR) & 1 ? 1 : -1;
    r->sx_start = sxs;
    r->sx = r->sstepx < 0 ? src_x - 1 : src_x;
    r->sy = src_y;

    trace_jensen_mach32_rect(m32_ee(s, DP_CONFIG), cur_x, cur_y, xs, xe, ye,
                             src_x, src_y, sxe, s->frgd_mix << 8 | s->bkgd_mix);
    if (!r->height || !r->width0) {
        return;
    }
    r->active = true;
}

/*
 * Draw up to @n pixels of the rectangle (all of it if n < 0). @mono holds
 * host monochrome bits, first pixel in bit 31; @host is host colour data.
 */
static void m32_rect_run(JensenM32State *s, int n, uint32_t mono,
                         const uint8_t *host)
{
    M32Rect *r = &s->rect;
    unsigned msrc = m32_mono_src(s);
    bool need_src = msrc == 3 || m32_fg_sel(s) == 3 || m32_bg_sel(s) == 3;
    uint8_t rd = m32_e8(s, RD_MASK);
    int k = 0;

    while (r->active && (n < 0 || k < n)) {
        uint8_t src = need_src ? m32_read(s, r->sx, r->sy) : 0;
        bool fg;

        switch (msrc) {
        case 0:
            fg = true;
            break;
        case 1:
            fg = m32_patt_bit(s);
            break;
        case 2:
            fg = mono >> 31;
            mono <<= 1;
            break;
        default:
            fg = (src & rd) == rd;
            break;
        }
        m32_pixel(s, r->x, r->y, fg, src, host ? host[k] : 0);
        k++;

        if (need_src) {
            r->sx += r->sstepx;
            if (++r->scol >= (r->row ? r->swidth : r->swidth0) &&
                r->swidth) {
                r->scol = 0;
                r->sx = r->sstepx < 0 ? r->sx_start - 1 : r->sx_start;
                r->sy += r->sstepy;
            }
        }
        r->x += r->stepx;
        if (++r->col >= (r->row ? r->width : r->width0)) {
            r->col = 0;
            r->x = r->stepx < 0 ? r->x_start - 1 : r->x_start;
            r->y += r->stepy;
            if (++r->row >= r->height || !r->width) {
                r->active = false;
            }
        }
    }
    m32_flush_dirty(s);
}

/* -- Lines -- */

static void m32_line_pixel(JensenM32State *s, int x, int y)
{
    bool fg = true;

    switch (m32_mono_src(s)) {
    case 1:
        fg = m32_patt_bit(s);
        break;
    case 3: {
        uint8_t rd = m32_e8(s, RD_MASK);
        fg = (m32_read(s, x, y) & rd) == rd;
        break;
    }
    }
    m32_pixel(s, x, y, fg, m32_read(s, x, y), 0);
}

/*
 * Take the minor step? On a tie (err 0) a line going left stays, one going
 * right steps. This is what the DEC X server draws in its own pixmaps, with
 * the same error terms it gives the engine.
 */
static bool m32_bres_step(int err, int sx)
{
    return sx > 0 ? err >= 0 : err > 0;
}

/* BRES_COUNT: a line from CUR_X,CUR_Y with the 8514 Bresenham terms. */
static void m32_bres(JensenM32State *s)
{
    uint16_t opt = m32_ee(s, LINEDRAW_OPT);
    int x = m32_coord(m32_e8(s, CUR_X)), y = m32_coord(m32_e8(s, CUR_Y));
    int count = m32_ee(s, BRES_COUNT) & 0x7ff;
    int err = m32_s14(m32_e8(s, ERR_TERM));
    int axial = m32_s14(m32_e8(s, SRC_Y)), diag = m32_s14(m32_e8(s, SRC_X));
    int sx = opt & OPT_X_POS ? 1 : -1, sy = opt & OPT_Y_POS ? 1 : -1;
    int i;

    trace_jensen_mach32_bres(x, y, count, err, axial, diag, opt,
                             m32_ee(s, DP_CONFIG));
    if (m32_host_data(s)) {
        return;
    }
    for (i = 0; i <= count; i++) {
        if (i < count || !(opt & OPT_LAST_OFF)) {
            m32_line_pixel(s, x, y);
        }
        if (i == count) {
            break;
        }
        if (opt & OPT_VECTOR) {
            static const int8_t dx[8] = { 1, 1, 0, -1, -1, -1, 0, 1 };
            static const int8_t dy[8] = { 0, -1, -1, -1, 0, 1, 1, 1 };
            unsigned dir = (opt >> 5) & 7;

            x += dx[dir];
            y += dy[dir];
        } else if (opt & OPT_Y_MAJOR) {
            y += sy;
            if (m32_bres_step(err, sx)) {
                err += diag;
                x += sx;
            } else {
                err += axial;
            }
        } else {
            x += sx;
            if (m32_bres_step(err, sx)) {
                err += diag;
                y += sy;
            } else {
                err += axial;
            }
        }
    }
    s->e8[R(CUR_X)] = x & 0x7ff;
    s->e8[R(CUR_Y)] = y & 0x7ff;
    s->e8[R(ERR_TERM)] = err & 0x3fff;
    m32_flush_dirty(s);
}

/* LINEDRAW: a line between two points, the 8514 Bresenham setup. */
static void m32_line(JensenM32State *s, int x0, int y0, int x1, int y1)
{
    uint16_t opt = m32_ee(s, LINEDRAW_OPT);
    int dx = abs(x1 - x0), dy = abs(y1 - y0);
    int sx = x1 < x0 ? -1 : 1, sy = y1 < y0 ? -1 : 1;
    int major = MAX(dx, dy), minor = MIN(dx, dy);
    int err = 2 * minor - major;
    int x = x0, y = y0, i;

    trace_jensen_mach32_line(x0, y0, x1, y1, opt, m32_ee(s, DP_CONFIG));
    for (i = 0; i <= major; i++) {
        if (i < major || !(opt & OPT_LAST_OFF)) {
            m32_line_pixel(s, x, y);
        }
        if (i == major) {
            break;
        }
        if (m32_bres_step(err, sx)) {
            if (dx >= dy) {
                y += sy;
            } else {
                x += sx;
            }
            err -= 2 * major;
        }
        err += 2 * minor;
        if (dx >= dy) {
            x += sx;
        } else {
            y += sy;
        }
    }
    s->e8[R(CUR_X)] = x1 & 0x7ff;
    s->e8[R(CUR_Y)] = y1 & 0x7ff;
    m32_flush_dirty(s);
}

/*
 * LINEDRAW takes X and Y in turn: index 0,1 the start, 2,3 the end. The
 * end draws the line and becomes the next start (index back to 2).
 * Indexes 4,5 move the current point without drawing.
 */
static void m32_linedraw(JensenM32State *s, uint16_t v)
{
    unsigned i = s->line_index & 7;

    s->line[i] = v;
    switch (i) {
    case 3:
        m32_line(s, m32_coord(s->line[0]), m32_coord(s->line[1]),
                 m32_coord(s->line[2]), m32_coord(s->line[3]));
        s->line[0] = s->line[2];
        s->line[1] = s->line[3];
        s->line_index = 2;
        return;
    case 5:
        s->line[0] = s->line[4];
        s->line[1] = s->line[5];
        s->e8[R(CUR_X)] = s->line[4] & 0x7ff;
        s->e8[R(CUR_Y)] = s->line[5] & 0x7ff;
        s->line_index = 4;
        return;
    }
    s->line_index = i + 1;
}

/* A word written to PIX_TRANS feeds the rectangle that waits for it. */
static void m32_pix_trans(JensenM32State *s, uint16_t v, unsigned size)
{
    uint16_t dp = m32_ee(s, DP_CONFIG);
    uint8_t host[2];

    if (!s->rect.active || !m32_host_data(s)) {
        return;
    }
    if (m32_mono_src(s) == 2) {
        uint32_t bits;
        int n;

        if (dp & 0x200) {
            /* 16 bits; LSB_FIRST (bit 12) takes the low byte first. */
            if (size == 1) {
                v &= 0xff;
            }
            if (dp & 0x1000) {
                v = bswap16(v);
            }
            bits = (uint32_t)v << 16;
            n = 16;
        } else {
            bits = (uint32_t)(v & 0xff) << 24;
            n = 8;
        }
        m32_rect_run(s, n, bits, NULL);
        return;
    }
    host[0] = v;
    host[1] = v >> 8;
    m32_rect_run(s, (dp & 0x200) && size == 2 ? 2 : 1, 0, host);
}

/* ---- Aperture --------------------------------------------------------- */

static void m32_map_aperture(JensenM32State *s)
{
    uint16_t cfg = m32_ee(s, MEM_CFG);
    uint32_t base = (cfg & 0xff00) << 12;
    uint32_t size = (cfg & 3) == 1 ? 1 * MiB : (cfg & 3) ? 4 * MiB : 0;
    MemoryRegion *mem = isa_address_space(ISA_DEVICE(s));

    if (!base) {
        size = 0;
    }
    if (base == s->ap_base && size == s->ap_size) {
        return;
    }
    trace_jensen_mach32_map(base, size);
    if (s->ap_size) {
        memory_region_del_subregion(mem, &s->aperture);
    }
    s->ap_base = base;
    s->ap_size = size;
    if (size) {
        memory_region_set_enabled(&s->mmio, size == 4 * MiB);
        memory_region_add_subregion_overlap(mem, base, &s->aperture, 2);
    }
}

/* ---- Registers -------------------------------------------------------- */

static void m32_set_on(JensenM32State *s, bool on)
{
    if (on != s->on) {
        trace_jensen_mach32_on(on);
        s->on = on;
        s->vga.full_update_gfx = true;
    }
}

static uint8_t m32_dac_bank(JensenM32State *s)
{
    return (m32_ee(s, EXT_GE_CONFIG) >> 12) & 3;
}

static uint8_t m32_dac_read(JensenM32State *s, unsigned port)
{
    unsigned bank = m32_dac_bank(s);

    if (bank) {
        return s->dac_ext[bank][port - 0x2ea];
    }
    switch (port) {
    case 0x2ea:
        return vga_ioport_read(&s->vga, 0x3c6);
    case 0x2eb:
        return vga_ioport_read(&s->vga, 0x3c7);
    case 0x2ec:
        return vga_ioport_read(&s->vga, 0x3c8);
    default:
        return vga_ioport_read(&s->vga, 0x3c9);
    }
}

static void m32_dac_write(JensenM32State *s, unsigned port, uint8_t v)
{
    unsigned bank = m32_dac_bank(s);
    static const uint16_t vga_port[4] = { 0x3c6, 0x3c7, 0x3c8, 0x3c9 };

    if (bank) {
        s->dac_ext[bank][port - 0x2ea] = v;
        return;
    }
    vga_ioport_write(&s->vga, vga_port[port - 0x2ea], v);
    s->vga.full_update_gfx = true;
}

static uint16_t m32_reg_read(JensenM32State *s, unsigned port)
{
    switch (port) {
    case 0x02e8: {         /* DISP_STATUS: VBLANK for 1 ms of each 16 */
        int64_t ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
        return (ms % 16) == 0 ? 0x02 : 0;
    }
    case SUBSYS_CNTL:       /* SUBSYS_STAT: 8 planes, colour monitor */
        return 0x80 | 0x20;
    case GE_STAT:
    case EXT_GE_STATUS:
    case LINEDRAW_INDEX:    /* EXT_FIFO_STATUS */
        return 0;
    case CURSOR_POSN_X:     /* CONFIG_STATUS_1 */
        return CONFIG1_ISA;
    case CURSOR_POSN_Y:     /* CONFIG_STATUS_2 */
        return 0;
    case PATT_DATA:         /* R_EXT_GE_CONFIG */
        return m32_ee(s, EXT_GE_CONFIG);
    case R_MISC_CNTL:
        return m32_ee(s, MISC_CNTL);
    case ASIC_ID:
        return ASIC_ID_VALUE;
    }
    if ((port & 0x3ff) == 0x2e8) {
        return s->e8[R(port)];
    }
    if ((port & 0x3ff) == 0x2ee) {
        return s->ee[R(port)];
    }
    return 0xffff;
}

static void m32_reg_write(JensenM32State *s, unsigned port, uint16_t v,
                          unsigned size)
{
    if ((port & 0x3ff) == 0x2e8) {
        s->e8[R(port)] = v;
    } else if ((port & 0x3ff) == 0x2ee) {
        s->ee[R(port)] = v;
    }

    switch (port) {
    case ADVFUNC_CNTL:
        m32_set_on(s, v & 1);
        if (v & 1) {
            s->ee[R(CLOCK_SEL)] &= ~1;
        }
        break;
    case CLOCK_SEL:
        m32_set_on(s, v & 1);
        if (v & 1) {
            s->e8[R(ADVFUNC_CNTL)] &= ~1;
        }
        break;
    case FRGD_MIX:
    case ALU_FG_FN:
        s->frgd_mix = v & 0x1f;
        break;
    case BKGD_MIX:
    case ALU_BG_FN:
        s->bkgd_mix = v & 0x1f;
        break;
    case MULTIFUNC_CNTL:
        switch (v >> 12) {
        case 1:
            s->clip_t = m32_s12(v);
            break;
        case 2:
            s->clip_l = m32_s12(v);
            break;
        case 3:
            s->clip_b = m32_s12(v);
            break;
        case 4:
            s->clip_r = m32_s12(v);
            break;
        }
        break;
    case SCISSOR_L:
        s->clip_l = m32_s12(v);
        break;
    case SCISSOR_T:
        s->clip_t = m32_s12(v);
        break;
    case SCISSOR_R:
        s->clip_r = m32_s12(v);
        break;
    case SCISSOR_B:
        s->clip_b = m32_s12(v);
        break;
    case PATT_DATA_INDEX:
        s->ee[R(PATT_DATA_INDEX)] = v & 0x1f;
        break;
    case PATT_DATA:
        /* PATT_DATA_INDEX counts bytes: a word fills two, low byte first. */
        s->patt[m32_ee(s, PATT_DATA_INDEX) & 0x1f] = v;
        s->patt[(m32_ee(s, PATT_DATA_INDEX) + 1) & 0x1f] = v >> 8;
        s->ee[R(PATT_DATA_INDEX)] = (m32_ee(s, PATT_DATA_INDEX) + 2) & 0x1f;
        break;
    case PATT_INDEX:
        s->patt_index = v & 0x1f;
        break;
    case MEM_CFG:
        m32_map_aperture(s);
        break;
    case EXT_GE_CONFIG:
        s->vga.dac_8bit = !!(v & 0x4000);
        s->vga.full_update_gfx = true;
        break;
    case H_DISP:
    case V_DISP:
    case CRT_PITCH:
    case CRT_OFFSET_LO:
    case CRT_OFFSET_HI:
    case CURSOR_COLOR:
        s->vga.full_update_gfx = true;
        break;
    case DEST_Y_END:
        m32_rect_start(s);
        if (!m32_host_data(s)) {
            m32_rect_run(s, -1, 0, NULL);
        }
        break;
    case BRES_COUNT:
        m32_bres(s);
        break;
    case LINEDRAW_INDEX:
        s->line_index = v & 7;
        break;
    case LINEDRAW:
        m32_linedraw(s, v);
        break;
    case PIX_TRANS:
        m32_pix_trans(s, v, size);
        break;
    }
}

static uint64_t m32_ports_read(void *opaque, hwaddr addr, unsigned size)
{
    JensenM32Ports *p = opaque;
    JensenM32State *s = p->s;
    unsigned port = p->base + addr;
    uint64_t value;

    if (port >= 0x2ea && port <= 0x2ed) {
        value = m32_dac_read(s, port);
        if (size == 2) {
            value |= (uint64_t)m32_dac_read(s, port + 1) << 8;
        }
    } else {
        value = m32_reg_read(s, port & ~1);
        if (port & 1) {
            value >>= 8;
        }
        value &= size == 1 ? 0xff : 0xffff;
    }
    trace_jensen_mach32_io(port, value, size, false);
    return value;
}

static void m32_ports_write(void *opaque, hwaddr addr, uint64_t value,
                            unsigned size)
{
    JensenM32Ports *p = opaque;
    JensenM32State *s = p->s;
    unsigned port = p->base + addr, even = port & ~1;
    uint16_t v;

    trace_jensen_mach32_io(port, value, size, true);
    if (port >= 0x2ea && port <= 0x2ed) {
        m32_dac_write(s, port, value);
        if (size == 2) {
            m32_dac_write(s, port + 1, value >> 8);
        }
        return;
    }
    v = (even & 0x3ff) == 0x2e8 ? s->e8[R(even)] : s->ee[R(even)];
    if (size == 2) {
        v = value;
    } else if (port & 1) {
        v = (v & 0x00ff) | (value & 0xff) << 8;
    } else {
        v = (v & 0xff00) | (value & 0xff);
    }
    /*
     * A byte to the low half of a command register waits for the high
     * byte. PIX_TRANS takes a byte on its own.
     */
    if (size == 1 && !(port & 1) &&
        (even == DEST_Y_END || even == BRES_COUNT || even == LINEDRAW ||
         even == PIX_TRANS || even == PATT_DATA)) {
        if ((even & 0x3ff) == 0x2e8) {
            s->e8[R(even)] = v;
        } else {
            s->ee[R(even)] = v;
        }
        if (even != PIX_TRANS) {
            return;
        }
    }
    m32_reg_write(s, even, v, size);
}

static const MemoryRegionOps m32_ports_ops = {
    .read = m32_ports_read,
    .write = m32_ports_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 2 },
};

/* Memory-mapped registers: 0x3FFE00 + 4 * (port >> 10), xxEE at +0x100. */
static unsigned m32_mmio_port(hwaddr addr)
{
    return ((addr & 0xfc) << 8) | (addr & 0x100 ? 0x2ee : 0x2e8) | (addr & 1);
}

static uint64_t m32_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    JensenM32State *s = opaque;
    unsigned port = m32_mmio_port(addr);
    JensenM32Ports *p = &s->ports[R(port)];

    return m32_ports_read(p, port - p->base, MIN(size, 2u));
}

static void m32_mmio_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    JensenM32State *s = opaque;
    unsigned port = m32_mmio_port(addr);
    JensenM32Ports *p = &s->ports[R(port)];

    m32_ports_write(p, port - p->base, value, MIN(size, 2u));
}

static const MemoryRegionOps m32_mmio_ops = {
    .read = m32_mmio_read,
    .write = m32_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 2 },
};

/*
 * VGA ports 0x3B0-0x3DF. QEMU's VGA core keeps only 4 bits of the GR
 * index; the ATI driver writes GR 0x50 and 0x51, which would otherwise
 * land in GR 0 and 1.
 */
static uint64_t m32_vga_read(void *opaque, hwaddr addr, unsigned size)
{
    JensenM32State *s = opaque;
    unsigned port = addr + 0x3b0;

    switch (port) {
    case 0x3ce:
        return s->gr_index;
    case 0x3cf:
        if (s->gr_index > 8) {
            return s->gr_ext[s->gr_index];
        }
        break;
    }
    return vga_ioport_read(&s->vga, port);
}

static void m32_vga_write(void *opaque, hwaddr addr, uint64_t value,
                          unsigned size)
{
    JensenM32State *s = opaque;
    unsigned port = addr + 0x3b0;

    switch (port) {
    case 0x3ce:
        s->gr_index = value;
        break;
    case 0x3cf:
        if (s->gr_index > 8) {
            s->gr_ext[s->gr_index] = value;
            return;
        }
        break;
    }
    vga_ioport_write(&s->vga, port, value);
}

static const MemoryRegionOps m32_vga_ops = {
    .read = m32_vga_read,
    .write = m32_vga_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

/* ---- Device ----------------------------------------------------------- */

static void m32_reset(DeviceState *dev)
{
    JensenM32State *s = JENSEN_MACH32(dev);

    vga_common_reset(&s->vga);
    s->gr_index = 0;
    memset(s->gr_ext, 0, sizeof(s->gr_ext));
    memset(s->e8, 0, sizeof(s->e8));
    memset(s->ee, 0, sizeof(s->ee));
    memset(s->dac_ext, 0, sizeof(s->dac_ext));
    s->dac_ext[2][1] = 0x2d;
    s->on = s->was_on = false;
    s->frgd_mix = 7;
    s->bkgd_mix = 3;
    s->clip_l = s->clip_t = 0;
    s->clip_r = s->clip_b = 2047;
    memset(s->patt, 0, sizeof(s->patt));
    s->patt_index = 0;
    memset(s->line, 0, sizeof(s->line));
    s->line_index = 0;
    memset(&s->rect, 0, sizeof(s->rect));
    s->dirty_lo = UINT32_MAX;
    s->dirty_hi = 0;
    s->e8[R(WRT_MASK)] = s->e8[R(RD_MASK)] = 0xff;
    s->ee[R(SRC_Y_DIR)] = 1;
    s->vga.dac_8bit = 0;
    s->last_w = s->last_h = 0;
    s->cursor_last_y = -M32_CURSOR;
    m32_map_aperture(s);
}

static void m32_realize(DeviceState *dev, Error **errp)
{
    JensenM32State *s = JENSEN_MACH32(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    VGACommonState *vga = &s->vga;
    const MemoryRegionPortio *vga_ports, *vbe_ports;
    MemoryRegion *lowmem;
    unsigned i;

    vga->vram_size_mb = M32_VRAM_SIZE / MiB;
    if (!vga_common_init(vga, OBJECT(dev), errp)) {
        return;
    }
    vga->legacy_address_space = isa_address_space(isa);
    lowmem = vga_init_io(vga, OBJECT(dev), &vga_ports, &vbe_ports);
    memory_region_add_subregion_overlap(isa_address_space(isa), 0xa0000,
                                        lowmem, 1);
    memory_region_set_coalescing(lowmem);
    /* The VGA BIOS looks for the Bochs VBE ports, as on the plain VGA. */
    if (vbe_ports) {
        isa_register_portio_list(isa, &s->vbe_ports, 0x1ce, vbe_ports,
                                 vga, "vbe");
    }
    memory_region_init_io(&s->vga_io, OBJECT(dev), &m32_vga_ops, s,
                          "jensen-mach32-vga", 0x30);
    memory_region_add_subregion(isa_address_space_io(isa), 0x3b0, &s->vga_io);

    /* Ports xxE8-xxEF for every xx = 4n + 2: the 8514 and Mach32 sets. */
    for (i = 0; i < 64; i++) {
        JensenM32Ports *p = &s->ports[i];

        p->s = s;
        p->base = (i << 10) | 0x2e8;
        memory_region_init_io(&p->mr, OBJECT(dev), &m32_ports_ops, p,
                              "jensen-mach32-regs", 8);
        memory_region_add_subregion(isa_address_space_io(isa), p->base,
                                    &p->mr);
    }

    memory_region_init(&s->aperture, OBJECT(dev), "jensen-mach32-aperture",
                       4 * MiB);
    memory_region_init_alias(&s->vram_alias, OBJECT(dev), "jensen-mach32-lfb",
                             &vga->vram, 0, M32_VRAM_SIZE);
    memory_region_add_subregion(&s->aperture, 0, &s->vram_alias);
    memory_region_init_io(&s->mmio, OBJECT(dev), &m32_mmio_ops, s,
                          "jensen-mach32-mmio", 0x200);
    memory_region_add_subregion(&s->aperture, M32_MMIO, &s->mmio);

    s->hw_ops = *vga->hw_ops;
    s->hw_ops.gfx_update = m32_update_display;
    s->hw_ops.invalidate = m32_invalidate;
    s->hw_ops.cursor_state = m32_cursor_state;
    vga->con = qemu_graphic_console_create(dev, 0, &s->hw_ops, vga);
}

static const VMStateDescription m32_vmstate = {
    .name = TYPE_JENSEN_MACH32,
    .unmigratable = true,
};

static void m32_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = m32_realize;
    dc->vmsd = &m32_vmstate;
    device_class_set_legacy_reset(dc, m32_reset);
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo m32_info = {
    .name = TYPE_JENSEN_MACH32,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(JensenM32State),
    .class_init = m32_class_init,
};

static void m32_register_types(void)
{
    type_register_static(&m32_info);
}

type_init(m32_register_types)
