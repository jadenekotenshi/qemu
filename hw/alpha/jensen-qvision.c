/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Compaq QVision 1024/E (Triton ASIC, EISA ID CPQ3011) and QVision 1280/E
 * (Orion ASIC, EISA ID CPQ3112) for the Jensen.
 *
 * A VGA with 1 MB (1024/E) or 2 MB (1280/E) of VRAM, an 8 bpp packed-pixel
 * mode, a linear frame buffer on the EISA bus, a BitBLT engine, a line
 * engine and a Brooktree RAMDAC: a Bt484 with a 32x32 cursor on the 1024/E,
 * a Bt485 with a 32x32 or 64x64 cursor on the 1280/E. Modelled on how the
 * DEC OSF/1 driver and X server and the Jensen firmware use its registers;
 * see machines/jensen/README.md. The VGA core is QEMU's. Without a romfile
 * the firmware runs the plain VGA BIOS; with one, the card's 64 KB ROM
 * appears as a 32 KB window at C0000, banked by zC85 bit 4.
 *
 * Every BLT and line runs to completion when it starts, so the engine never
 * reports busy. A BLT with CPU data as its source waits for that data: the
 * host writes it anywhere in the linear frame buffer.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/isa/isa.h"
#include "hw/core/loader.h"
#include "../display/vga_int.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "trace.h"

#define TYPE_JENSEN_QVISION "jensen-qvision"
OBJECT_DECLARE_SIMPLE_TYPE(JensenQVState, JENSEN_QVISION)

#define QV_CHIP_TRITON  0x30    /* GC 0x0C: QVision 1024/E ASIC */
#define QV_CHIP_ORION   0x70    /* GC 0x0C: QVision 1280/E ASIC */
#define QV_ROM_SIZE     (64 * KiB)
#define QV_ROM_WINDOW   (32 * KiB)

/* Register groups at 0xN3C0-0xN3CF, in the order of qv_group_base[]. */
enum { G13, G23, G33, G63, G83, G93, QV_GROUPS };
static const uint16_t qv_group_base[QV_GROUPS] = {
    0x13c0, 0x23c0, 0x33c0, 0x63c0, 0x83c0, 0x93c0,
};

/* GC extended registers */
#define GC_CHIP_ID      0x0c
#define GC_LOCK         0x0f    /* 0x05 in bits 3:0 unlocks the rest */
#define GC_BLT_CONFIG   0x10
#define GC_CONTROL0     0x40
#define GC_OVERFLOW1    0x42
#define GC_FG           0x43
#define GC_BG           0x44
#define GC_MAP_LO       0x48
#define GC_MAP_HI       0x49
#define GC_DATAPATH     0x5a
#define GC_LINE_CMD     0x60
#define GC_PAT_PTR      0x61
#define GC_PAT_END      0x62
#define GC_SIGN         0x63
#define GC_LINE_COUNT   0x64
#define GC_LINE_ERR     0x66
#define GC_K1           0x68
#define GC_K2           0x6a

/* GC 0x60 line command */
#define LINE_START      0x01
#define LINE_CALC_ONLY  0x02
#define LINE_LAST_NULL  0x04
#define LINE_KEEP_XY    0x08
#define LINE_RESET_PTR  0x10
#define LINE_NO_AXIAL0  0x20
#define LINE_ROUND_DOWN 0x40
#define LINE_RESET      0x80

/* GC 0x63 sign codes */
#define SIGN_Y_MAJOR    0x01
#define SIGN_Y_NEG      0x02
#define SIGN_X_NEG      0x04

typedef struct JensenQVPorts {
    MemoryRegion mr;
    JensenQVState *s;
    uint16_t base;
} JensenQVPorts;

struct JensenQVState {
    ISADevice parent_obj;
    VGACommonState vga;
    GraphicHwOps hw_ops;
    MemoryRegion vga_io, fb, setup_io;
    JensenQVPorts ports[QV_GROUPS + 1];
    PortioList vbe_ports;
    int (*vga_bpp)(VGACommonState *);
    void (*vga_params)(VGACommonState *, VGADisplayParams *);
    uint32_t slot;
    uint32_t model;             /* 1024 or 1280 */
    char *romfile;
    uint32_t vram_size;
    MemoryRegion rom, rom_window;

    uint8_t gr_index;
    uint8_t gr[256];            /* GC 0x09-0xFF; 0x00-0x08 are the core's */
    uint8_t regs[QV_GROUPS][16];
    uint8_t eisa_ctl, eisa_cfg;
    uint8_t setup;              /* 0x46E8; bit 3 enables the VGA ports */
    uint32_t fb_base;           /* EISA address of the linear window, or 0 */
    uint8_t latch[4];

    uint8_t preg[8];
    uint8_t preg_high;          /* bit n: the next write to port n is 4+n */
    uint32_t line_pattern;
    bool start_blt, start_line;

    struct {
        bool active, drop;
        unsigned w, h, row, col, skip, line_skip;
        uint32_t base;
        int pitch;
        bool backward;
    } host;
    uint32_t dirty_lo, dirty_hi;

    /* Bt484 / Bt485 */
    uint8_t dac_cmd[4];         /* command registers 0-3; 3 is Bt485 only */
    uint8_t dac_addr;
    uint8_t cursor_addr, cursor_comp;
    uint8_t cursor_color[4][3];
    uint8_t cursor_ram[1024];
    uint16_t cursor_x, cursor_y;
    int cursor_last_y, cursor_last_h;
};

static uint16_t qv_rd16(JensenQVState *s, unsigned g, unsigned i)
{
    return s->regs[g][i] | s->regs[g][i + 1] << 8;
}

static uint32_t qv_rd32(JensenQVState *s, unsigned g, unsigned i)
{
    return qv_rd16(s, g, i) | (uint32_t)qv_rd16(s, g, i + 2) << 16;
}

static void qv_wr32(JensenQVState *s, unsigned g, unsigned i, uint32_t v)
{
    unsigned b;

    for (b = 0; b < 4; b++) {
        s->regs[g][i + b] = v >> (b * 8);
    }
}

static uint16_t qv_gr16(JensenQVState *s, unsigned index)
{
    return s->gr[index] | s->gr[index + 1] << 8;
}

static void qv_set_gr16(JensenQVState *s, unsigned index, uint16_t v)
{
    s->gr[index] = v;
    s->gr[index + 1] = v >> 8;
}

static bool qv_unlocked(JensenQVState *s)
{
    return (s->gr[GC_LOCK] & 0x0f) == 0x05;
}

static uint8_t qv_ctrl1(JensenQVState *s)
{
    return s->regs[G63][0x0a];
}

/* CTRL_REG_1 bit 0: Triton (packed pixel) mode. */
static bool qv_triton(JensenQVState *s)
{
    return qv_ctrl1(s) & 1;
}

/* CTRL_REG_1 bits 4:3: 0 packed, 1 planar, 2 expand, 3 expand inverted. */
static unsigned qv_view(JensenQVState *s)
{
    return (qv_ctrl1(s) >> 3) & 3;
}

/* Scanout pitch and BLT pitch registers count dwords; 0 means 1024 bytes. */
static int qv_pitch(JensenQVState *s, unsigned index)
{
    unsigned dwords = qv_rd16(s, G23, index) & 0x3ff;

    return dwords ? dwords * 4 : 1024;
}

/* ---- Display ---------------------------------------------------------- */

static bool qv_native(VGACommonState *vga)
{
    return qv_triton(container_of(vga, JensenQVState, vga));
}

static int qv_bpp(VGACommonState *vga)
{
    JensenQVState *s = container_of(vga, JensenQVState, vga);

    if (!qv_triton(s)) {
        return s->vga_bpp(vga);
    }
    /* Only 8 bpp: 1024x768 on 1 MB, 1280x1024 on 2 MB. */
    return 8;
}

static void qv_params(VGACommonState *vga, VGADisplayParams *params)
{
    JensenQVState *s = container_of(vga, JensenQVState, vga);

    s->vga_params(vga, params);
    /* GC 0x42 bits 3:2 extend the CRTC start address. */
    params->start_addr |= ((s->gr[GC_OVERFLOW1] >> 2) & 3) << 16;
}

static bool qv_cursor_on(JensenQVState *s)
{
    return s->dac_cmd[2] & 3;
}

static bool qv_bt485(JensenQVState *s)
{
    return s->model == 1280;
}

/* Bt485 command register 3 bit 2 selects the 64x64 cursor. */
static int qv_cursor_size(JensenQVState *s)
{
    return qv_bt485(s) && (s->dac_cmd[3] & 4) ? 64 : 32;
}

/* X,Y give the lower right corner of the cursor. */
static int qv_cursor_top(JensenQVState *s)
{
    return (int)s->cursor_y - qv_cursor_size(s);
}

static int qv_cursor_left(JensenQVState *s)
{
    return (int)s->cursor_x - qv_cursor_size(s);
}

static void qv_cursor_invalidate(VGACommonState *vga)
{
    JensenQVState *s = container_of(vga, JensenQVState, vga);
    int y = qv_cursor_top(s);

    vga_invalidate_scanlines(vga, MAX(0, s->cursor_last_y),
                             MAX(0, s->cursor_last_y + s->cursor_last_h));
    s->cursor_last_y = y;
    s->cursor_last_h = qv_cursor_on(s) ? qv_cursor_size(s) : 0;
    vga_invalidate_scanlines(vga, MAX(0, y), MAX(0, y + s->cursor_last_h));
}

static uint32_t qv_cursor_rgb(JensenQVState *s, unsigned index)
{
    const uint8_t *c = s->cursor_color[index];

    if (s->vga.dac_8bit) {
        return rgb_to_pixel32(c[0], c[1], c[2]);
    }
    return rgb_to_pixel32(c6_to_8(c[0]), c6_to_8(c[1]), c6_to_8(c[2]));
}

/*
 * Cursor RAM: plane 0, then plane 1, a row at a time, the leftmost pixel
 * in bit 7. 32x32: rows of 4 bytes, plane 1 at 128. 64x64 (Bt485): rows
 * of 8 bytes, plane 1 at 512. The top-left corner of the cursor is at
 * (X - size, Y - size).
 */
static void qv_cursor_draw_line(VGACommonState *vga, uint8_t *dest, int y)
{
    JensenQVState *s = container_of(vga, JensenQVState, vga);
    uint32_t *pixels = (uint32_t *)dest;
    int size = qv_cursor_size(s);
    int row = y - qv_cursor_top(s);
    int x0 = qv_cursor_left(s);
    int width = surface_width(qemu_console_surface(vga->con));
    unsigned mode = s->dac_cmd[2] & 3;
    unsigned plane1 = size * size / 8;
    int i;

    if (!mode || row < 0 || row >= size) {
        return;
    }
    for (i = 0; i < size; i++) {
        unsigned offset = row * (size / 8) + i / 8, bit = 7 - (i & 7);
        unsigned v = ((s->cursor_ram[offset] >> bit) & 1) |
                     (((s->cursor_ram[offset + plane1] >> bit) & 1) << 1);
        int x = x0 + i;

        if (x < 0 || x >= width) {
            continue;
        }
        switch (mode) {
        case 1:     /* three colours, 0 transparent */
            if (v) {
                pixels[x] = qv_cursor_rgb(s, v);
            }
            break;
        case 2:     /* XGA: colour 1, colour 2, transparent, invert */
            if (v < 2) {
                pixels[x] = qv_cursor_rgb(s, v + 1);
            } else if (v == 3) {
                pixels[x] ^= 0x00ffffff;
            }
            break;
        case 3:     /* X Window System: plane 1 enables, plane 0 selects */
            if (v & 2) {
                pixels[x] = qv_cursor_rgb(s, (v & 1) + 1);
            }
            break;
        }
    }
}

static bool qv_cursor_state(void *opaque, QemuCursorState *cs)
{
    VGACommonState *vga = opaque;
    JensenQVState *s = container_of(vga, JensenQVState, vga);

    if (!qv_triton(s)) {
        return false;
    }
    cs->visible = qv_cursor_on(s);
    cs->x = qv_cursor_left(s);
    cs->y = qv_cursor_top(s);
    cs->w = cs->h = qv_cursor_size(s);
    cs->shape = qemu_cursor_shape(0, s->cursor_ram, cs->w * cs->h / 4);
    return true;
}

/* ---- Pixel data path -------------------------------------------------- */

/* ROP code bit (2 * source + destination) gives the result bit. */
static uint8_t qv_rop(unsigned code, uint8_t p, uint8_t d)
{
    uint8_t r = 0;

    if (code & 8) {
        r |= p & d;
    }
    if (code & 4) {
        r |= p & ~d;
    }
    if (code & 2) {
        r |= ~p & d;
    }
    if (code & 1) {
        r |= ~p & ~d;
    }
    return r;
}

static void qv_dirty(JensenQVState *s, uint32_t addr)
{
    s->dirty_lo = MIN(s->dirty_lo, addr);
    s->dirty_hi = MAX(s->dirty_hi, addr);
}

static void qv_flush_dirty(JensenQVState *s)
{
    if (s->dirty_lo <= s->dirty_hi) {
        memory_region_set_dirty(&s->vga.vram, s->dirty_lo,
                                s->dirty_hi - s->dirty_lo + 1);
    }
    s->dirty_lo = UINT32_MAX;
    s->dirty_hi = 0;
}

/*
 * Write one pixel through the data path (GC 0x5A). @bit < 0: @value is a
 * packed pixel. Otherwise @bit is a one-bit source that the expand view
 * turns into the foreground (GC 0x43) or background (GC 0x44) colour.
 * Bits 5:4 = 01 make zero source bits transparent; bits 7:6 = 01 (only the
 * primary ROP) leave background pixels alone, as dashed lines and NT's
 * transparent text need.
 */
static void qv_pixel(JensenQVState *s, uint32_t addr, uint8_t value, int bit)
{
    uint8_t dp = s->gr[GC_DATAPATH];
    uint8_t *p, d, pm;

    if (bit >= 0) {
        if ((!bit && (dp & 0x30) == 0x10) || (!bit && (dp & 0xc0) == 0x40)) {
            return;
        }
        value = (!!bit ^ (qv_view(s) == 3)) ? s->gr[GC_FG] : s->gr[GC_BG];
    }
    addr &= s->vram_size - 1;
    p = &s->vga.vram_ptr[addr];
    d = *p;
    if (dp & 0xc0) {
        value = qv_rop(s->regs[G33][7] & 15, value, d);
    }
    pm = (dp & 0x0c) == 0x04 ? 0xff : s->vga.gr[8];
    *p = (value & pm) | (d & ~pm);
    qv_dirty(s, addr);
}

static int qv_line_pattern_bit(JensenQVState *s)
{
    unsigned ptr = s->gr[GC_PAT_PTR] & 31;
    int bit = (s->line_pattern >> ptr) & 1;

    s->gr[GC_PAT_PTR] = ptr == (s->gr[GC_PAT_END] & 31) ? 31 : ptr - 1;
    return bit;
}

/* ---- Line engine ------------------------------------------------------ */

static void qv_line_reset(JensenQVState *s)
{
    s->line_pattern = 0xffffffff;
    qv_wr32(s, G83, 0, s->line_pattern);
    s->gr[GC_PAT_PTR] = 31;
    s->gr[GC_PAT_END] = 0;
}

/* Draw count + 1 pixels from X0,Y0 with the Bresenham terms in GC 0x63-6B. */
static void qv_line_draw(JensenQVState *s)
{
    uint8_t cmd = s->gr[GC_LINE_CMD];
    uint8_t sign = s->gr[GC_SIGN];
    uint32_t xy = qv_rd32(s, G63, 0);
    int x = (int16_t)xy, y = (int16_t)(xy >> 16);
    int count = qv_gr16(s, GC_LINE_COUNT) & 0xfff;
    int err = (int16_t)qv_gr16(s, GC_LINE_ERR);
    int k1 = (int16_t)qv_gr16(s, GC_K1), k2 = (int16_t)qv_gr16(s, GC_K2);
    int sx = sign & SIGN_X_NEG ? -1 : 1, sy = sign & SIGN_Y_NEG ? -1 : 1;
    int pitch = qv_pitch(s, 0x0e);
    int i;

    trace_jensen_qvision_line(x, y, count, err, k1, k2, sign, cmd);
    if (cmd & LINE_RESET_PTR) {
        s->gr[GC_PAT_PTR] = 31;
    }
    for (i = 0; i <= count; i++) {
        if (i < count || !(cmd & LINE_LAST_NULL)) {
            int bit = qv_line_pattern_bit(s);

            if (x >= 0 && x < pitch && y >= 0) {
                uint32_t addr = y * pitch + x;
                if ((s->gr[GC_DATAPATH] & 3) == 3) {
                    qv_pixel(s, addr, 0, bit);
                } else {
                    qv_pixel(s, addr, s->gr[GC_FG], -1);
                }
            }
        }
        if (i == count) {
            break;
        }
        if (err >= 0) {
            if (sign & SIGN_Y_MAJOR) {
                x += sx;
            } else {
                y += sy;
            }
            err += k2;
        } else {
            err += k1;
        }
        if (sign & SIGN_Y_MAJOR) {
            y += sy;
        } else {
            x += sx;
        }
    }
    qv_set_gr16(s, GC_LINE_ERR, err);
    if (!(cmd & LINE_KEEP_XY)) {
        qv_wr32(s, G63, 0, (uint16_t)x | (uint32_t)(uint16_t)y << 16);
    }
    qv_flush_dirty(s);
}

/* A write of X1,Y1 computes the terms; without CALC_ONLY it also draws. */
static void qv_line_endpoint(JensenQVState *s)
{
    uint32_t p0 = qv_rd32(s, G63, 0), p1 = qv_rd32(s, G83, 0x0c);
    int dx = (int16_t)p1 - (int16_t)p0;
    int dy = (int16_t)(p1 >> 16) - (int16_t)(p0 >> 16);
    int adx = abs(dx), ady = abs(dy);
    int major = MAX(adx, ady), minor = MIN(adx, ady);
    uint8_t cmd = s->gr[GC_LINE_CMD];
    int err = 2 * minor - major;

    if (!(cmd & LINE_NO_AXIAL0) && (cmd & LINE_ROUND_DOWN)) {
        err--;
    }
    s->gr[GC_SIGN] = (ady > adx ? SIGN_Y_MAJOR : 0) |
                     (dy < 0 ? SIGN_Y_NEG : 0) | (dx < 0 ? SIGN_X_NEG : 0);
    qv_set_gr16(s, GC_LINE_COUNT, major);
    qv_set_gr16(s, GC_LINE_ERR, err);
    qv_set_gr16(s, GC_K1, 2 * minor);
    qv_set_gr16(s, GC_K2, 2 * minor - 2 * major);
    if (!(cmd & LINE_CALC_ONLY)) {
        qv_line_draw(s);
    }
}

/* ---- BitBLT engine ---------------------------------------------------- */

static void qv_blt_address(JensenQVState *s, uint32_t reg, bool xy, int pitch,
                           uint32_t *addr, int *x, int *y)
{
    if (xy) {
        *x = reg & 0xffff;
        *y = reg >> 16;
        *addr = *y * pitch + *x;
    } else {
        /* Linear addresses count bits. */
        *addr = reg >> 3;
        *x = *addr % pitch;
        *y = *addr / pitch;
    }
}

static uint32_t qv_step(uint32_t base, int pitch, unsigned i, unsigned j,
                        bool backward)
{
    return backward ? base - j * pitch - i : base + j * pitch + i;
}

static void qv_blt_abort(JensenQVState *s)
{
    s->host.active = false;
    qv_flush_dirty(s);
}

static void qv_blt_start(JensenQVState *s)
{
    uint8_t cmd0 = s->regs[G33][0x0e], cmd1 = s->regs[G33][0x0f];
    unsigned w = qv_rd16(s, G23, 2) & 0x1fff, h = qv_rd16(s, G23, 4) & 0x1fff;
    unsigned source = s->gr[GC_DATAPATH] & 3, view = qv_view(s);
    int dpitch = qv_pitch(s, 0x0e), spitch = qv_pitch(s, 0x0a);
    bool backward = cmd0 & 0x40, expand = view >= 2;
    uint32_t dst, src;
    int dx, dy, sx, sy;
    unsigned i, j;

    qv_blt_address(s, qv_rd32(s, G63, 0x0c), cmd1 & 0x80, dpitch,
                   &dst, &dx, &dy);
    qv_blt_address(s, qv_rd32(s, G63, 0), cmd1 & 0x40, spitch,
                   &src, &sx, &sy);
    trace_jensen_qvision_blt(cmd0, cmd1, s->gr[GC_DATAPATH], qv_ctrl1(s),
                             dx, dy, sx, sy, w, h);
    s->host.active = false;
    s->preg_high = 0;
    if (!w || !h) {
        return;
    }
    if (source == 0) {
        /* Each line drops its first pixels: the source alignment. */
        unsigned skip = expand ? (cmd1 & 0x40 ? sx : qv_rd32(s, G63, 0)) & 7
                               : sx & 3;

        s->host = (typeof(s->host)) {
            .active = true, .w = w, .h = h, .base = dst, .pitch = dpitch,
            .backward = backward, .skip = skip, .line_skip = skip,
        };
        return;
    }
    for (j = 0; j < h; j++) {
        for (i = 0; i < w; i++) {
            uint32_t d = qv_step(dst, dpitch, i, j, backward);

            switch (source) {
            case 1:     /* VRAM: packed pixels, or bits for expansion */
                if (expand) {
                    uint32_t bitaddr = (cmd1 & 0x40 ? src * 8 :
                                        qv_rd32(s, G63, 0)) +
                                       j * spitch * 8 + i;
                    uint8_t byte = s->vga.vram_ptr[(bitaddr >> 3) &
                                                   (s->vram_size - 1)];
                    qv_pixel(s, d, 0, (byte >> (7 - (bitaddr & 7))) & 1);
                } else {
                    uint32_t a = qv_step(src, spitch, i, j, backward);
                    qv_pixel(s, d, s->vga.vram_ptr[a & (s->vram_size - 1)],
                             -1);
                }
                break;
            case 2:     /* pattern registers */
                if (expand) {
                    uint8_t row = s->preg[(sy + j) & 7];
                    qv_pixel(s, d, 0, (row >> (7 - ((sx + i) & 7))) & 1);
                } else {
                    qv_pixel(s, d, s->preg[(sx + i) & 7], -1);
                }
                break;
            default:    /* line pattern */
                qv_pixel(s, d, 0, qv_line_pattern_bit(s));
                break;
            }
        }
    }
    qv_flush_dirty(s);
}

static void qv_host_next_line(JensenQVState *s)
{
    s->host.col = 0;
    s->host.skip = s->host.line_skip;
    s->host.drop = qv_view(s) < 2;
    if (++s->host.row == s->host.h) {
        s->host.active = false;
    }
}

/* One byte of CPU data for the running BLT, in address order. */
static void qv_host_byte(JensenQVState *s, uint8_t byte)
{
    int b;

    if (qv_view(s) >= 2) {
        for (b = 7; b >= 0 && s->host.active; b--) {
            if (s->host.skip) {
                s->host.skip--;
                continue;
            }
            qv_pixel(s, qv_step(s->host.base, s->host.pitch, s->host.col,
                                s->host.row, s->host.backward),
                     0, (byte >> b) & 1);
            if (++s->host.col == s->host.w) {
                qv_host_next_line(s);
                return;     /* the rest of the byte is padding */
            }
        }
        return;
    }
    if (s->host.skip) {
        s->host.skip--;
        return;
    }
    qv_pixel(s, qv_step(s->host.base, s->host.pitch, s->host.col,
                        s->host.row, s->host.backward), byte, -1);
    if (++s->host.col == s->host.w) {
        qv_host_next_line(s);
    }
}

/* ---- Linear frame buffer ---------------------------------------------- */

static uint64_t qv_fb_read(void *opaque, hwaddr addr, unsigned size)
{
    JensenQVState *s = opaque;
    uint64_t value = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        uint8_t byte = s->vga.vram_ptr[(addr + i) & (s->vram_size - 1)];
        s->latch[(addr + i) & 3] = byte;
        value |= (uint64_t)byte << (i * 8);
    }
    return value;
}

static void qv_fb_write(void *opaque, hwaddr addr, uint64_t value,
                        unsigned size)
{
    JensenQVState *s = opaque;
    unsigned i;

    if (s->host.active) {
        s->host.drop = false;
        for (i = 0; i < size && s->host.active && !s->host.drop; i++) {
            qv_host_byte(s, value >> (i * 8));
        }
        s->host.drop = false;
        qv_flush_dirty(s);
        return;
    }
    for (i = 0; i < size; i++) {
        uint32_t a = (addr + i) & (s->vram_size - 1);
        uint8_t byte = value >> (i * 8);

        if (qv_triton(s)) {
            switch (s->gr[GC_DATAPATH] & 3) {
            case 1:
                byte = s->latch[a & 3];
                break;
            case 2:
                byte = s->preg[a & 7];
                break;
            }
            qv_pixel(s, a, byte, -1);
        } else {
            s->vga.vram_ptr[a] = byte;
            qv_dirty(s, a);
        }
    }
    qv_flush_dirty(s);
}

static const MemoryRegionOps qv_fb_ops = {
    .read = qv_fb_read,
    .write = qv_fb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* GC 0x49:0x48 place the window at bits 31:20 of the EISA address. */
static void qv_map_fb(JensenQVState *s)
{
    uint32_t base = ((s->gr[GC_MAP_HI] & 0x0f) << 28) |
                    (s->gr[GC_MAP_LO] << 20);
    MemoryRegion *mem = isa_address_space(ISA_DEVICE(s));

    if (base == s->fb_base) {
        return;
    }
    trace_jensen_qvision_map(base);
    if (s->fb_base) {
        memory_region_del_subregion(mem, &s->fb);
    }
    s->fb_base = base;
    if (base) {
        memory_region_add_subregion_overlap(mem, base, &s->fb, 2);
    }
}

/* ---- Graphics controller extensions ----------------------------------- */

static uint8_t qv_gc_read_raw(JensenQVState *s, uint8_t index);

static uint8_t qv_gc_read(JensenQVState *s, uint8_t index)
{
    uint8_t v = qv_gc_read_raw(s, index);

    trace_jensen_qvision_gc(index, v, false);
    return v;
}

static uint8_t qv_gc_read_raw(JensenQVState *s, uint8_t index)
{
    if (index != GC_LOCK && !qv_unlocked(s)) {
        return 0xff;
    }
    switch (index) {
    case GC_CHIP_ID:
        return qv_bt485(s) ? QV_CHIP_ORION : QV_CHIP_TRITON;
    case GC_LINE_CMD:
        return s->gr[index] & ~LINE_START;
    default:
        return s->gr[index];
    }
}

static void qv_gc_write(JensenQVState *s, uint8_t index, uint8_t value)
{
    trace_jensen_qvision_gc(index, value, true);
    if (index != GC_LOCK && !qv_unlocked(s)) {
        return;
    }
    switch (index) {
    case GC_CHIP_ID:
        return;
    case GC_BLT_CONFIG:
        if (value & 0x40) {
            qv_blt_abort(s);
        }
        break;
    case GC_LINE_CMD:
        if (value & LINE_RESET) {
            qv_line_reset(s);
        }
        s->gr[index] = value & ~LINE_RESET;
        if (value & LINE_START) {
            qv_line_draw(s);
        }
        return;
    }
    s->gr[index] = value;
    switch (index) {
    case GC_MAP_LO:
    case GC_MAP_HI:
        qv_map_fb(s);
        break;
    case GC_OVERFLOW1:
    case GC_CONTROL0:
        s->vga.full_update_gfx = true;
        break;
    }
}

/* ---- Bt484 ------------------------------------------------------------ */

static uint8_t qv_cursor_color_io(JensenQVState *s, bool write, uint8_t value)
{
    uint8_t *c = &s->cursor_color[s->cursor_addr & 3][s->cursor_comp];

    if (write) {
        *c = value;
    } else {
        value = s->vga.dac_8bit ? *c : *c & 0x3f;
    }
    if (++s->cursor_comp == 3) {
        s->cursor_comp = 0;
        s->cursor_addr = (s->cursor_addr + 1) & 3;
    }
    return value;
}

/*
 * The next cursor RAM address. The DAC address register (0x3C7/0x3C8)
 * gives bits 7:0; with the Bt485's 64x64 cursor, command register 3 bits
 * 1:0 give bits 9:8 and take the carry of the increment.
 */
static unsigned qv_cursor_ram_next(JensenQVState *s)
{
    unsigned a = s->dac_addr;

    if (qv_cursor_size(s) == 64) {
        a |= (s->dac_cmd[3] & 3) << 8;
        if (s->dac_addr == 0xff) {
            s->dac_cmd[3] = (s->dac_cmd[3] & ~3) | ((s->dac_cmd[3] + 1) & 3);
        }
    }
    s->dac_addr++;
    return a;
}

/* ---- I/O ports -------------------------------------------------------- */

static uint8_t qv_port_read(JensenQVState *s, uint16_t port)
{
    unsigned g, i = port & 15;

    for (g = 0; qv_group_base[g] != (port & ~15); g++) {
        /* find the group */
    }
    switch (port) {
    case 0x13c6:
        /* Bt485: command register 0 bit 7 and address 1 reach register 3. */
        if (qv_bt485(s) && (s->dac_cmd[0] & 0x80) && s->dac_addr == 1) {
            return s->dac_cmd[3];
        }
        return qv_bt485(s) ? 0x80 : 0x40;  /* status: the DAC's ID */
    case 0x13c7:
        return s->cursor_ram[qv_cursor_ram_next(s)];
    case 0x13c8:
        return s->dac_cmd[1];
    case 0x13c9:
        return s->dac_cmd[2];
    case 0x83c6:
        return s->dac_cmd[0];
    case 0x83c7:
    case 0x83c8:
        return s->cursor_addr;
    case 0x83c9:
        return qv_cursor_color_io(s, false, 0);
    case 0x93c6:
        return s->cursor_y;
    case 0x93c7:
        return s->cursor_y >> 8;
    case 0x93c8:
        return s->cursor_x;
    case 0x93c9:
        return s->cursor_x >> 8;
    case 0x63ca:
        return qv_ctrl1(s) & 0x1f;      /* never busy */
    case 0x33ce:
        return s->regs[G33][i] & ~1;
    case 0x33ca ... 0x33cd:
        return s->preg[i - 0x0a];
    default:
        return s->regs[g][i];
    }
}

static void qv_port_write(JensenQVState *s, uint16_t port, uint8_t value)
{
    unsigned g, i = port & 15;

    for (g = 0; qv_group_base[g] != (port & ~15); g++) {
        /* find the group */
    }
    switch (port) {
    case 0x13c6:
        /* Bt485 command register 3 (the status register is read-only). */
        if (qv_bt485(s)) {
            s->dac_cmd[3] = value;
            s->vga.full_update_gfx = true;
        }
        return;
    case 0x13c7:
        s->cursor_ram[qv_cursor_ram_next(s)] = value;
        s->vga.full_update_gfx = true;
        return;
    case 0x13c8:
        s->dac_cmd[1] = value;
        return;
    case 0x13c9:
        s->dac_cmd[2] = value;
        s->vga.full_update_gfx = true;
        return;
    case 0x83c6:
        s->dac_cmd[0] = value;
        s->vga.dac_8bit = !!(value & 2);
        s->vga.full_update_gfx = true;
        return;
    case 0x83c7:
    case 0x83c8:
        s->cursor_addr = value & 3;
        s->cursor_comp = 0;
        return;
    case 0x83c9:
        qv_cursor_color_io(s, true, value);
        s->vga.full_update_gfx = true;
        return;
    case 0x93c6:
        s->cursor_y = (s->cursor_y & 0xf00) | value;
        return;
    case 0x93c7:
        s->cursor_y = (s->cursor_y & 0xff) | (value & 15) << 8;
        return;
    case 0x93c8:
        s->cursor_x = (s->cursor_x & 0xf00) | value;
        return;
    case 0x93c9:
        s->cursor_x = (s->cursor_x & 0xff) | (value & 15) << 8;
        return;
    case 0x33ca ... 0x33cd:
        /* Each pattern port takes two writes: rows 0-3, then 4-7. */
        s->preg[i - 0x0a + (s->preg_high & (1 << (i - 0x0a)) ? 4 : 0)] = value;
        s->preg_high ^= 1 << (i - 0x0a);
        return;
    }
    s->regs[g][i] = value;
    switch (port) {
    case 0x33ce:
        if (value & 1) {
            s->start_blt = true;
        } else if (s->host.active) {
            qv_blt_abort(s);
        }
        break;
    case 0x63ca:
        s->vga.full_update_gfx = true;
        break;
    case 0x83c0 ... 0x83c3:
        s->line_pattern = qv_rd32(s, G83, 0);
        break;
    case 0x83cf:
        s->start_line = true;
        break;
    }
}

static uint64_t qv_ports_read(void *opaque, hwaddr addr, unsigned size)
{
    JensenQVPorts *p = opaque;
    uint64_t value = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        value |= (uint64_t)qv_port_read(p->s, p->base + addr + i) << (i * 8);
    }
    trace_jensen_qvision_io(p->base + addr, value, size, false);
    return value;
}

/* Multi-byte writes go low byte first; X1,Y1 and BLT start act at the end. */
static void qv_ports_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    JensenQVPorts *p = opaque;
    JensenQVState *s = p->s;
    unsigned i;

    trace_jensen_qvision_io(p->base + addr, value, size, true);
    for (i = 0; i < size; i++) {
        qv_port_write(s, p->base + addr + i, value >> (i * 8));
    }
    if (s->start_line) {
        s->start_line = false;
        qv_line_endpoint(s);
    }
    if (s->start_blt) {
        s->start_blt = false;
        qv_blt_start(s);
    }
}

static const MemoryRegionOps qv_ports_ops = {
    .read = qv_ports_read,
    .write = qv_ports_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* zC85 bit 4 ("Extended ROM") shows the upper 32 KB of the ROM at C0000. */
static void qv_map_rom(JensenQVState *s)
{
    if (s->romfile) {
        memory_region_set_alias_offset(&s->rom_window,
                                       s->eisa_cfg & 0x10 ? QV_ROM_WINDOW : 0);
    }
}

/*
 * EISA slot registers: the ID at zC80 (CPQ3011 or CPQ3112), control at
 * zC84, controller order and ROM bank at zC85.
 */
static uint64_t qv_eisa_read(void *opaque, hwaddr addr, unsigned size)
{
    JensenQVPorts *p = opaque;
    JensenQVState *s = p->s;
    static const uint8_t id1024[] = { 0x0e, 0x11, 0x30, 0x11 };
    static const uint8_t id1280[] = { 0x0e, 0x11, 0x31, 0x12 };

    switch (addr) {
    case 0 ... 3:
        return qv_bt485(s) ? id1280[addr] : id1024[addr];
    case 4:
        return s->eisa_ctl;
    case 5:
        return s->eisa_cfg;
    default:
        return 0xff;
    }
}

static void qv_eisa_write(void *opaque, hwaddr addr, uint64_t value,
                          unsigned size)
{
    JensenQVPorts *p = opaque;
    JensenQVState *s = p->s;

    trace_jensen_qvision_io(p->base + addr, value, size, true);
    switch (addr) {
    case 4:
        s->eisa_ctl = value;
        break;
    case 5:
        s->eisa_cfg = value;
        qv_map_rom(s);
        break;
    }
}

static const MemoryRegionOps qv_eisa_ops = {
    .read = qv_eisa_read,
    .write = qv_eisa_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

/*
 * 0x46E8, the video subsystem enable of AT-bus VGAs: while bit 3 is clear
 * the card leaves ports 0x3B0-0x3DF alone. The Compaq ROM clears it to
 * look for another VGA, and sets up a monochrome mode if a CRTC answers.
 */
static uint64_t qv_setup_read(void *opaque, hwaddr addr, unsigned size)
{
    return ((JensenQVState *)opaque)->setup;
}

static void qv_setup_write(void *opaque, hwaddr addr, uint64_t value,
                           unsigned size)
{
    JensenQVState *s = opaque;

    trace_jensen_qvision_io(0x46e8, value, size, true);
    s->setup = value;
}

static const MemoryRegionOps qv_setup_ops = {
    .read = qv_setup_read,
    .write = qv_setup_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

static bool qv_vga_enabled(JensenQVState *s)
{
    return s->setup & 0x08;
}

/* VGA ports 0x3B0-0x3DF: the GC extensions, the DAC and sequencer reset. */
static uint64_t qv_vga_read(void *opaque, hwaddr addr, unsigned size)
{
    JensenQVState *s = opaque;
    unsigned port = addr + 0x3b0;

    if (!qv_vga_enabled(s)) {
        return 0xff;
    }
    switch (port) {
    case 0x3ce:
        return s->gr_index;
    case 0x3cf:
        if (s->gr_index > 8) {
            return qv_gc_read(s, s->gr_index);
        }
        break;
    }
    return vga_ioport_read(&s->vga, port);
}

static void qv_vga_write(void *opaque, hwaddr addr, uint64_t value,
                         unsigned size)
{
    JensenQVState *s = opaque;
    VGACommonState *vga = &s->vga;
    unsigned port = addr + 0x3b0;

    if (!qv_vga_enabled(s)) {
        return;
    }
    switch (port) {
    case 0x3ce:
        s->gr_index = value;
        break;
    case 0x3cf:
        if (s->gr_index > 8) {
            qv_gc_write(s, s->gr_index, value);
            return;
        }
        break;
    case 0x3c7:
    case 0x3c8:
        s->dac_addr = value;
        break;
    case 0x3c5:
        /* A sequencer reset also clears the frame buffer address. */
        if (vga->sr_index == 0 && !(value & 2)) {
            s->gr[GC_MAP_LO] = s->gr[GC_MAP_HI] = 0;
            qv_map_fb(s);
        }
        break;
    }
    vga_ioport_write(vga, port, value);
}

static const MemoryRegionOps qv_vga_ops = {
    .read = qv_vga_read,
    .write = qv_vga_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

/* ---- Device ----------------------------------------------------------- */

static void qv_reset(DeviceState *dev)
{
    JensenQVState *s = JENSEN_QVISION(dev);

    vga_common_reset(&s->vga);
    s->gr_index = 0;
    memset(s->gr, 0, sizeof(s->gr));
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->preg, 0, sizeof(s->preg));
    s->preg_high = 0;
    s->eisa_ctl = s->eisa_cfg = 0;
    s->setup = 0x0e;
    qv_map_rom(s);
    s->start_blt = s->start_line = false;
    memset(&s->host, 0, sizeof(s->host));
    s->dirty_lo = UINT32_MAX;
    s->dirty_hi = 0;
    qv_line_reset(s);
    qv_map_fb(s);
    memset(s->dac_cmd, 0, sizeof(s->dac_cmd));
    s->vga.dac_8bit = 0;
    s->dac_addr = s->cursor_addr = s->cursor_comp = 0;
    memset(s->cursor_color, 0, sizeof(s->cursor_color));
    memset(s->cursor_ram, 0, sizeof(s->cursor_ram));
    s->cursor_x = s->cursor_y = 0;
    s->cursor_last_y = s->cursor_last_h = 0;
    s->regs[G23][0x0a] = s->regs[G23][0x0e] = 0;    /* pitch 1024 */
}

static void qv_realize(DeviceState *dev, Error **errp)
{
    JensenQVState *s = JENSEN_QVISION(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    VGACommonState *vga = &s->vga;
    const MemoryRegionPortio *vga_ports, *vbe_ports;
    MemoryRegion *lowmem;
    unsigned g;

    if (s->slot < 1 || s->slot > 6) {
        error_setg(errp, "QVision requires EISA slot 1..6");
        return;
    }
    if (s->model != 1024 && s->model != 1280) {
        error_setg(errp, "QVision model must be 1024 or 1280");
        return;
    }
    s->vram_size = qv_bt485(s) ? 2 * MiB : 1 * MiB;
    vga->vram_size_mb = s->vram_size / MiB;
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
    memory_region_init_io(&s->vga_io, OBJECT(dev), &qv_vga_ops, s,
                          "jensen-qvision-vga", 0x30);
    memory_region_add_subregion(isa_address_space_io(isa), 0x3b0, &s->vga_io);
    memory_region_init_io(&s->setup_io, OBJECT(dev), &qv_setup_ops, s,
                          "jensen-qvision-setup", 1);
    memory_region_add_subregion(isa_address_space_io(isa), 0x46e8,
                                &s->setup_io);

    for (g = 0; g < QV_GROUPS; g++) {
        JensenQVPorts *p = &s->ports[g];

        p->s = s;
        p->base = qv_group_base[g];
        memory_region_init_io(&p->mr, OBJECT(dev), &qv_ports_ops, p,
                              "jensen-qvision-regs", 16);
        memory_region_add_subregion(isa_address_space_io(isa), p->base,
                                    &p->mr);
    }
    s->ports[QV_GROUPS].s = s;
    s->ports[QV_GROUPS].base = (s->slot << 12) | 0xc80;
    memory_region_init_io(&s->ports[QV_GROUPS].mr, OBJECT(dev), &qv_eisa_ops,
                          &s->ports[QV_GROUPS], "jensen-qvision-eisa", 8);
    memory_region_add_subregion(isa_address_space_io(isa),
                                s->ports[QV_GROUPS].base,
                                &s->ports[QV_GROUPS].mr);

    memory_region_init_io(&s->fb, OBJECT(dev), &qv_fb_ops, s,
                          "jensen-qvision-fb", s->vram_size);

    if (s->romfile) {
        if (!memory_region_init_rom(&s->rom, OBJECT(dev), "jensen-qvision-rom",
                                    QV_ROM_SIZE, errp)) {
            return;
        }
        if (rom_add_file_mr(s->romfile, &s->rom, -1) < 0) {
            error_setg(errp, "could not load QVision ROM '%s'", s->romfile);
            return;
        }
        memory_region_init_alias(&s->rom_window, OBJECT(dev),
                                 "jensen-qvision-rom-window", &s->rom, 0,
                                 QV_ROM_WINDOW);
        memory_region_add_subregion(isa_address_space(isa), 0xc0000,
                                    &s->rom_window);
    }

    s->vga_bpp = vga->get_bpp;
    s->vga_params = vga->get_params;
    vga->get_bpp = qv_bpp;
    vga->get_params = qv_params;
    vga->native_mode = qv_native;
    vga->cursor_invalidate = qv_cursor_invalidate;
    vga->cursor_draw_line = qv_cursor_draw_line;
    /* The cursor is drawn over the scanout; never into guest VRAM. */
    vga->force_shadow = true;
    s->hw_ops = *vga->hw_ops;
    s->hw_ops.cursor_state = qv_cursor_state;
    vga->con = qemu_graphic_console_create(dev, 0, &s->hw_ops, vga);
}

static const VMStateDescription qv_vmstate = {
    .name = TYPE_JENSEN_QVISION,
    .unmigratable = true,
};

static const Property qv_properties[] = {
    DEFINE_PROP_UINT32("slot", JensenQVState, slot, 1),
    DEFINE_PROP_UINT32("model", JensenQVState, model, 1024),
    DEFINE_PROP_STRING("romfile", JensenQVState, romfile),
};

static void qv_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = qv_realize;
    dc->vmsd = &qv_vmstate;
    device_class_set_legacy_reset(dc, qv_reset);
    dc->user_creatable = false;
    device_class_set_props(dc, qv_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo qv_info = {
    .name = TYPE_JENSEN_QVISION,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(JensenQVState),
    .class_init = qv_class_init,
};

static void qv_register_types(void)
{
    type_register_static(&qv_info);
}

type_init(qv_register_types)
