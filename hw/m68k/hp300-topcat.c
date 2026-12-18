/*
 * HP 9000/300 topcat graphics: 98544 (1024 x 768, monochrome) and 98543
 * (1024 x 400, 4 planes, nereid colour map)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * After MAME's topcat.cpp, nereid.cpp, hp98543.cpp and hp98544.cpp
 * (BSD-3-Clause, Sven Schnelle, R. Belmont) and NetBSD's topcatreg.h.
 * One topcat chip drives each plane; all of them answer at the same
 * addresses, and the write and read enable registers pick the ones that
 * take part.
 *
 *   0x200000  frame buffer: a byte per pixel, a bit per plane, 1024 wide
 *   0x560000  card ROM, a byte on each odd address: ID, sizes, fonts
 *   0x560003  interrupt register: 0x80 enable, 0x40 request, level in 5-3
 *   0x564000  topcat registers
 *   0x566000  nereid colour map (98543)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/timer.h"
#include "qemu/bitmap.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/m68k/hp300.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "hp300-nereid.h"
#include "system/qtest.h"

OBJECT_DECLARE_SIMPLE_TYPE(HPTopcatState, HP300_TOPCAT)

#define TC_MAX_PLANES   4
#define TC_FB_WIDTH     1024
#define TC_ROM_SIZE     0x2000

/* topcat registers, as 16-bit word numbers from 0x564000 */
enum {
    TC_VBLANK = 0x20,
    TC_WMOVE_ACTIVE = 0x22,
    TC_VBLANK_IRQ = 0x24,
    TC_WMOVE_IRQ = 0x26,
    TC_NBLANK = 0x40,
    TC_WEN = 0x44,
    TC_REN = 0x46,
    TC_FBEN = 0x48,
    TC_WMOVE_IE = 0x4a,
    TC_VBLANK_IE = 0x4c,
    TC_START_WMOVE = 0x4e,
    TC_BLINK = 0x50,
    TC_ALTFRAME = 0x54,
    TC_CURON = 0x56,
    TC_PRR = 0x75,
    TC_WRR = 0x77,
    TC_SOURCE_X = 0x79,
    TC_SOURCE_Y = 0x7b,
    TC_DEST_X = 0x7d,
    TC_DEST_Y = 0x7f,
    TC_WWIDTH = 0x81,
    TC_WHEIGHT = 0x83,
    TC_CURSOR_X = 0x85,
    TC_CURSOR_Y = 0x87,
    TC_CURSOR_W = 0x89,
};

typedef struct TopcatPlane {
    bool wen;               /* its registers take writes */
    bool ren;               /* its registers answer reads */
    uint16_t fben;          /* frame buffer write enable */
    uint16_t nblank;        /* display enable */
    uint16_t blink;
    uint16_t altframe;
    uint16_t curon;
    uint16_t prr;           /* pixel replacement rule, host writes */
    uint16_t wrr;           /* window mover replacement rule */
    uint16_t srcx, srcy, dstx, dsty, wwidth, wheight;
    uint16_t wmove_ie, vblank_ie;
    uint16_t wmove_irq, vblank_irq;
    uint16_t curx, cury, curw;
} TopcatPlane;

typedef struct TopcatModel {
    uint32_t id;
    const char *rom;
    int planes;
    int width, height;      /* what the monitor shows */
    int fb_rows;            /* rows of the frame buffer */
    int64_t frame_ns;       /* one frame */
    int64_t active_ns;      /* the part of it that is not vertical blank */
} TopcatModel;

static const TopcatModel topcat_models[] = {
    /* 64.1088 MHz, 1408 x 795 clocks a frame, 768 lines shown */
    { 98544, "98544_1818-1999.bin", 1, 1024, 768, 1024,
      17460000, 16867000 },
    /* 35.904 MHz, 1408 x 425, 400 shown */
    { 98543, "1818-3907.bin", 4, 1024, 400, 512,
      16667000, 15686000 },
};

struct HPTopcatState {
    SysBusDevice parent_obj;

    MemoryRegion vram_mr;
    MemoryRegion ctrl_mr;
    QemuConsole *con;
    qemu_irq irq[HP300_IRQ_LEVELS];
    QEMUTimer *vblank_timer;

    uint32_t model_id;
    char *romfile;
    const TopcatModel *m;
    uint8_t pmask;          /* all planes */
    uint8_t *vram;
    uint32_t vram_size;
    uint8_t rom[TC_ROM_SIZE];
    uint8_t intreg;
    TopcatPlane p[TC_MAX_PLANES];

    HPNereid nereid;

    /* display */
    unsigned long *dirty;   /* rows of the frame buffer */
    bool full_update;
    bool blink_on;
    int cursor_row[TC_MAX_PLANES];
};

/* ---- interrupts ---- */

static bool tc_irq_pending(HPTopcatState *s)
{
    for (int i = 0; i < s->m->planes; i++) {
        if (s->p[i].wmove_irq || s->p[i].vblank_irq) {
            return true;
        }
    }
    return false;
}

static void tc_update_irq(HPTopcatState *s)
{
    int line = (s->intreg >> 3) & 7;
    bool on = (s->intreg & 0x80) && tc_irq_pending(s);

    for (int i = 1; i < HP300_IRQ_LEVELS; i++) {
        qemu_set_irq(s->irq[i], on && i == line);
    }
}

static bool tc_in_vblank(HPTopcatState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    return now % s->m->frame_ns >= s->m->active_ns;
}

static void tc_vblank_timer(void *opaque)
{
    HPTopcatState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (int i = 0; i < s->m->planes; i++) {
        if (s->p[i].vblank_ie) {
            s->p[i].vblank_irq = 0x100 << i;
        }
    }
    tc_update_irq(s);
    timer_mod(s->vblank_timer, now - now % s->m->frame_ns +
              s->m->frame_ns + s->m->active_ns);
}

/* ---- pixels ---- */

static bool tc_rule(int rule, bool src, bool dst)
{
    switch (rule & 15) {
    case 0:  return false;
    case 1:  return src && dst;
    case 2:  return src && !dst;
    case 3:  return src;
    case 4:  return !src && dst;
    case 5:  return dst;
    case 6:  return src != dst;
    case 7:  return src || dst;
    case 8:  return !src && !dst;
    case 9:  return src == dst;
    case 10: return !dst;
    case 11: return src || !dst;
    case 12: return !src;
    case 13: return !src || dst;
    case 14: return !src || !dst;
    default: return true;
    }
}

static inline void tc_set_dirty(HPTopcatState *s, uint32_t addr)
{
    set_bit(addr / TC_FB_WIDTH, s->dirty);
}

/* the host writes one pixel: each plane applies its pixel rule */
static void tc_pixel_write(HPTopcatState *s, uint32_t addr, uint8_t data)
{
    uint8_t pix = s->vram[addr];
    uint8_t old = pix;

    for (int i = 0; i < s->m->planes; i++) {
        TopcatPlane *p = &s->p[i];
        uint8_t bit = 1 << i;

        if (p->fben & (bit << 8)) {
            if (tc_rule(p->prr >> 8, data & bit, pix & bit)) {
                pix |= bit;
            } else {
                pix &= ~bit;
            }
        }
    }
    if (pix != old) {
        s->vram[addr] = pix;
        tc_set_dirty(s, addr);
    }
}

static uint64_t tc_vram_read(void *opaque, hwaddr addr, unsigned size)
{
    HPTopcatState *s = opaque;

    if (size == 1) {
        return s->vram[addr] & s->pmask;
    }
    return ((s->vram[addr] & s->pmask) << 8) | (s->vram[addr + 1] & s->pmask);
}

static void tc_vram_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    HPTopcatState *s = opaque;

    if (size == 1) {
        tc_pixel_write(s, addr, val);
    } else {
        tc_pixel_write(s, addr, val >> 8);
        tc_pixel_write(s, addr + 1, val);
    }
}

static const MemoryRegionOps tc_vram_ops = {
    .read = tc_vram_read,
    .write = tc_vram_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

/* the block mover of one plane, over the whole frame buffer */
static void tc_window_move(HPTopcatState *s, int plane)
{
    TopcatPlane *p = &s->p[plane];
    uint8_t bit = 1 << plane;
    int w = p->wwidth, h = p->wheight;
    int y0, y1, dy, x0, x1, dx;

    if (!(p->fben & (bit << 8))) {
        return;
    }
    if (p->dsty > p->srcy) {
        y0 = h - 1; y1 = -1; dy = -1;
    } else {
        y0 = 0; y1 = h; dy = 1;
    }
    if (p->dstx > p->srcx) {
        x0 = w - 1; x1 = -1; dx = -1;
    } else {
        x0 = 0; x1 = w; dx = 1;
    }
    for (int y = y0; y != y1; y += dy) {
        int sy = p->srcy + y, ty = p->dsty + y;

        if (sy >= s->m->fb_rows || ty >= s->m->fb_rows) {
            continue;
        }
        for (int x = x0; x != x1; x += dx) {
            int sx = p->srcx + x, tx = p->dstx + x;
            uint32_t ta = ty * TC_FB_WIDTH + tx;
            bool src, dst;

            if (sx >= TC_FB_WIDTH || tx >= TC_FB_WIDTH) {
                continue;
            }
            src = s->vram[sy * TC_FB_WIDTH + sx] & bit;
            dst = s->vram[ta] & bit;
            if (tc_rule(p->wrr, src, dst)) {
                s->vram[ta] |= bit;
            } else {
                s->vram[ta] &= ~bit;
            }
        }
        set_bit(ty, s->dirty);
    }
}

/* ---- registers ---- */

static uint16_t tc_plane_read(HPTopcatState *s, int i, int reg, bool *ok)
{
    TopcatPlane *p = &s->p[i];
    uint8_t bit = 1 << i;
    uint16_t v;

    *ok = true;
    switch (reg) {
    case TC_VBLANK:
        return tc_in_vblank(s) ? bit << 8 : 0;
    case TC_WMOVE_ACTIVE:
        return 0;
    case TC_VBLANK_IRQ:
        v = p->vblank_irq;
        p->vblank_irq = 0;
        return v;
    case TC_WMOVE_IRQ:
        v = p->wmove_irq;
        p->wmove_irq = 0;
        return v;
    case TC_NBLANK:
        return p->nblank;
    case TC_WEN:
        return p->wen ? bit << 8 : 0;
    case TC_REN:
        return p->ren ? bit << 8 : 0;
    case TC_FBEN:
        return p->fben;
    case TC_WMOVE_IE:
        return p->wmove_ie;
    case TC_VBLANK_IE:
        return p->vblank_ie;
    case TC_START_WMOVE:
        p->wmove_irq = 0;
        return 0;
    case TC_BLINK:
        return p->blink;
    case TC_ALTFRAME:
        return p->altframe;
    case TC_CURON:
        return p->curon;
    case TC_PRR:
        return p->prr;
    case TC_WRR:
        return p->wrr;
    case TC_SOURCE_X:
        return p->srcx;
    case TC_SOURCE_Y:
        return p->srcy;
    case TC_DEST_X:
        return p->dstx;
    case TC_DEST_Y:
        return p->dsty;
    case TC_WWIDTH:
        return p->wwidth;
    case TC_WHEIGHT:
        return p->wheight;
    case TC_CURSOR_X:
        return p->curx;
    case TC_CURSOR_Y:
        return p->cury;
    case TC_CURSOR_W:
        return p->curw;
    }
    *ok = false;
    return 0xffff;
}

static uint16_t tc_ctrl_read(HPTopcatState *s, int reg)
{
    uint16_t v = 0;
    bool known = true;

    for (int i = 0; i < s->m->planes; i++) {
        if (s->p[i].ren) {
            bool ok;

            v |= tc_plane_read(s, i, reg, &ok);
            known &= ok;
        }
    }
    tc_update_irq(s);
    return known ? v : 0xffff;
}

static void tc_plane_write(HPTopcatState *s, int i, int reg, uint16_t data)
{
    TopcatPlane *p = &s->p[i];
    uint8_t bit = 1 << i;

    switch (reg) {
    case TC_WEN:
        p->wen = (data >> 8) & bit;
        return;
    case TC_REN:
        p->ren = (data >> 8) & bit;
        return;
    }
    if (!p->wen) {
        return;
    }
    switch (reg) {
    case TC_VBLANK_IRQ:
        p->vblank_irq = 0;
        break;
    case TC_WMOVE_IRQ:
        p->wmove_irq = 0;
        break;
    case TC_NBLANK:
        p->nblank = data;
        s->full_update = true;
        break;
    case TC_FBEN:
        p->fben = data;
        break;
    case TC_WMOVE_IE:
        p->wmove_ie = data;
        p->wmove_irq = 0;
        break;
    case TC_VBLANK_IE:
        p->vblank_ie = data;
        p->vblank_irq = 0;
        break;
    case TC_START_WMOVE:
        if (data & (bit << 8)) {
            tc_window_move(s, i);
            if (p->wmove_ie) {
                p->wmove_irq = bit << 8;
            }
        }
        break;
    case TC_BLINK:
        p->blink = data;
        s->full_update = true;
        break;
    case TC_ALTFRAME:
        p->altframe = data;
        break;
    case TC_CURON:
        p->curon = data;
        break;
    case TC_PRR:
        p->prr = data | (data >> 8);
        break;
    case TC_WRR:
        p->wrr = data | (data >> 8);
        break;
    case TC_SOURCE_X:
        p->srcx = data;
        break;
    case TC_SOURCE_Y:
        p->srcy = data;
        break;
    case TC_DEST_X:
        p->dstx = data;
        break;
    case TC_DEST_Y:
        p->dsty = data;
        break;
    case TC_WWIDTH:
        p->wwidth = data;
        break;
    case TC_WHEIGHT:
        p->wheight = data;
        break;
    case TC_CURSOR_X:
        p->curx = data;
        break;
    case TC_CURSOR_Y:
        p->cury = data;
        break;
    case TC_CURSOR_W:
        p->curw = data;
        break;
    }
}

static void tc_ctrl_write(HPTopcatState *s, int reg, uint16_t data)
{
    for (int i = 0; i < s->m->planes; i++) {
        tc_plane_write(s, i, reg, data);
    }
    tc_update_irq(s);
}

/* one 16-bit word of the ROM and register space */
static uint16_t tc_word_read(HPTopcatState *s, hwaddr addr)
{
    if (addr < 0x4000) {
        if ((addr >> 1) == 1) {
            return s->intreg | (tc_irq_pending(s) ? 0x40 : 0);
        }
        return 0xff00 | s->rom[addr >> 1];
    }
    if (addr >= 0x6000 && s->m->planes > 1) {
        return nereid_read(&s->nereid, (addr - 0x6000) >> 1);
    }
    return tc_ctrl_read(s, (addr - 0x4000) >> 1);
}

static void tc_word_write(HPTopcatState *s, hwaddr addr, uint16_t data)
{
    if (addr < 0x4000) {
        if ((addr >> 1) == 1) {
            s->intreg = data & ~0x40;
            tc_update_irq(s);
        }
        return;
    }
    if (addr >= 0x6000 && s->m->planes > 1) {
        nereid_write(&s->nereid, (addr - 0x6000) >> 1, data);
        return;
    }
    tc_ctrl_write(s, (addr - 0x4000) >> 1, data);
}

static uint64_t tc_ctrl_mr_read(void *opaque, hwaddr addr, unsigned size)
{
    uint16_t v = tc_word_read(opaque, addr & ~1);

    if (size == 1) {
        return (addr & 1) ? (v & 0xff) : (v >> 8);
    }
    return v;
}

/*
 * A byte write puts the byte in its half of the word and zero in the
 * other, as the DIO bus and MAME do: the byte registers sit in one half.
 */
static void tc_ctrl_mr_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    if (size == 1) {
        val = (addr & 1) ? (val & 0xff) : (val & 0xff) << 8;
    }
    tc_word_write(opaque, addr & ~1, val);
}

static const MemoryRegionOps tc_ctrl_ops = {
    .read = tc_ctrl_mr_read,
    .write = tc_ctrl_mr_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

/* ---- display ---- */

static bool tc_plane_shown(HPTopcatState *s, int i)
{
    TopcatPlane *p = &s->p[i];

    if (!((p->nblank >> 8) & (1 << i))) {
        return false;
    }
    return !((p->blink & (1 << i)) && !s->blink_on);
}

static void tc_invalidate(void *opaque)
{
    HPTopcatState *s = opaque;

    s->full_update = true;
}

static bool tc_update(void *opaque)
{
    HPTopcatState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    int w = s->m->width, h = s->m->height, planes = s->m->planes;
    bool blink = (qemu_clock_get_ms(QEMU_CLOCK_REALTIME) / 200) & 1;
    uint8_t shown = 0;
    uint32_t pal[16];
    int cur_row[TC_MAX_PLANES], cur_x0[TC_MAX_PLANES], cur_x1[TC_MAX_PLANES];
    int first = -1;

    if (surface_bits_per_pixel(surface) != 32) {
        return true;
    }
    if (blink != s->blink_on) {
        s->blink_on = blink;
        for (int i = 0; i < planes; i++) {
            if (s->p[i].blink & (1 << i)) {
                s->full_update = true;
            }
        }
    }
    for (int i = 0; i < planes; i++) {
        TopcatPlane *p = &s->p[i];

        /* the cursor: a line under the character, blinking */
        cur_row[i] = -1;
        if (s->blink_on && ((p->curon >> 8) & (1 << i)) && p->cury < h) {
            cur_row[i] = p->cury;
            cur_x0[i] = p->curx;
            cur_x1[i] = MIN(p->curx + p->curw, w - 1);
        }
        if (s->cursor_row[i] >= 0 && s->cursor_row[i] < s->m->fb_rows) {
            set_bit(s->cursor_row[i], s->dirty);
        }
        if (cur_row[i] >= 0) {
            set_bit(cur_row[i], s->dirty);
        }
        s->cursor_row[i] = cur_row[i];
        if (planes == 1 || tc_plane_shown(s, i)) {
            shown |= 1 << i;
        }
    }
    if (planes == 1) {
        pal[0] = 0;
        pal[1] = 0xffffff;
    } else {
        if (s->nereid.changed) {
            s->nereid.changed = false;
            s->full_update = true;
        }
        for (int c = 0; c < 16; c++) {
            pal[c] = nereid_colour(&s->nereid, c, 0);
        }
    }

    for (int y = 0; y <= h; y++) {
        bool draw = y < h && (s->full_update || test_bit(y, s->dirty));

        if (draw) {
            const uint8_t *src = s->vram + y * TC_FB_WIDTH;
            uint32_t *dst = (uint32_t *)(surface_data(surface) +
                                         y * surface_stride(surface));
            uint8_t cmask = 0;

            clear_bit(y, s->dirty);
            for (int i = 0; i < planes; i++) {
                if (cur_row[i] == y) {
                    cmask |= 1 << i;
                }
            }
            for (int x = 0; x < w; x++) {
                uint8_t c = src[x];

                if (cmask) {
                    for (int i = 0; i < planes; i++) {
                        if ((cmask & (1 << i)) && x >= cur_x0[i] &&
                            x <= cur_x1[i]) {
                            c |= 1 << i;
                        }
                    }
                }
                c &= shown;
                dst[x] = planes == 1 ? pal[c != 0] : pal[c & 15];
            }
            if (first < 0) {
                first = y;
            }
        } else if (first >= 0) {
            qemu_console_update(s->con, 0, first, w, y - first);
            first = -1;
        }
    }
    s->full_update = false;
    return true;
}

static const GraphicHwOps tc_gfx_ops = {
    .invalidate = tc_invalidate,
    .gfx_update = tc_update,
};

/* ---- device ---- */

static void hp_topcat_reset(DeviceState *dev)
{
    HPTopcatState *s = HP300_TOPCAT(dev);

    s->intreg = 0;
    memset(s->p, 0, sizeof(s->p));
    for (int i = 0; i < TC_MAX_PLANES; i++) {
        s->p[i].prr = 3 << 8;       /* source */
        s->cursor_row[i] = -1;
    }
    nereid_reset(&s->nereid);
    s->full_update = true;
    tc_update_irq(s);
}

static void hp_topcat_realize(DeviceState *dev, Error **errp)
{
    HPTopcatState *s = HP300_TOPCAT(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    g_autofree char *path = NULL;
    const char *rom;

    for (int i = 0; i < ARRAY_SIZE(topcat_models); i++) {
        if (topcat_models[i].id == s->model_id) {
            s->m = &topcat_models[i];
        }
    }
    if (!s->m) {
        error_setg(errp, "hp-topcat: model must be 98544 or 98543");
        return;
    }
    rom = s->romfile ? s->romfile : s->m->rom;
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, rom);
    if ((!path || load_image_size(path, s->rom, TC_ROM_SIZE) != TC_ROM_SIZE) &&
        !qtest_enabled()) {
        error_setg(errp, "hp-topcat: cannot load the card ROM %s (8 KB)",
                   rom);
        return;
    }

    s->pmask = (1 << s->m->planes) - 1;
    s->vram_size = TC_FB_WIDTH * s->m->fb_rows;
    s->vram = g_malloc0(s->vram_size);
    s->dirty = bitmap_new(s->m->fb_rows);

    memory_region_init_io(&s->vram_mr, OBJECT(dev), &tc_vram_ops, s,
                          "hp-topcat.vram", s->vram_size);
    sysbus_init_mmio(sbd, &s->vram_mr);
    memory_region_init_io(&s->ctrl_mr, OBJECT(dev), &tc_ctrl_ops, s,
                          "hp-topcat.ctrl", 0x8000);
    sysbus_init_mmio(sbd, &s->ctrl_mr);
    qdev_init_gpio_out_named(dev, s->irq, "irq", HP300_IRQ_LEVELS);

    s->vblank_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tc_vblank_timer, s);
    timer_mod(s->vblank_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              s->m->active_ns);

    s->con = qemu_graphic_console_create(dev, 0, &tc_gfx_ops, s);
    qemu_console_resize(s->con, s->m->width, s->m->height);
}

static int hp_topcat_post_load(void *opaque, int version_id)
{
    HPTopcatState *s = opaque;

    s->full_update = true;
    return 0;
}

static const VMStateDescription vmstate_topcat_plane = {
    .name = "hp-topcat/plane",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(wen, TopcatPlane),
        VMSTATE_BOOL(ren, TopcatPlane),
        VMSTATE_UINT16(fben, TopcatPlane),
        VMSTATE_UINT16(nblank, TopcatPlane),
        VMSTATE_UINT16(blink, TopcatPlane),
        VMSTATE_UINT16(altframe, TopcatPlane),
        VMSTATE_UINT16(curon, TopcatPlane),
        VMSTATE_UINT16(prr, TopcatPlane),
        VMSTATE_UINT16(wrr, TopcatPlane),
        VMSTATE_UINT16(srcx, TopcatPlane),
        VMSTATE_UINT16(srcy, TopcatPlane),
        VMSTATE_UINT16(dstx, TopcatPlane),
        VMSTATE_UINT16(dsty, TopcatPlane),
        VMSTATE_UINT16(wwidth, TopcatPlane),
        VMSTATE_UINT16(wheight, TopcatPlane),
        VMSTATE_UINT16(wmove_ie, TopcatPlane),
        VMSTATE_UINT16(vblank_ie, TopcatPlane),
        VMSTATE_UINT16(wmove_irq, TopcatPlane),
        VMSTATE_UINT16(vblank_irq, TopcatPlane),
        VMSTATE_UINT16(curx, TopcatPlane),
        VMSTATE_UINT16(cury, TopcatPlane),
        VMSTATE_UINT16(curw, TopcatPlane),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_hp_topcat = {
    .name = "hp-topcat",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = hp_topcat_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_VBUFFER_UINT32(vram, HPTopcatState, 1, NULL, vram_size),
        VMSTATE_UINT8(intreg, HPTopcatState),
        VMSTATE_STRUCT_ARRAY(p, HPTopcatState, TC_MAX_PLANES, 1,
                             vmstate_topcat_plane, TopcatPlane),
        VMSTATE_STRUCT(nereid, HPTopcatState, 1, vmstate_hp_nereid, HPNereid),
        VMSTATE_TIMER_PTR(vblank_timer, HPTopcatState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property hp_topcat_properties[] = {
    DEFINE_PROP_UINT32("model", HPTopcatState, model_id, 98544),
    DEFINE_PROP_STRING("romfile", HPTopcatState, romfile),
};

static void hp_topcat_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = hp_topcat_realize;
    device_class_set_legacy_reset(dc, hp_topcat_reset);
    device_class_set_props(dc, hp_topcat_properties);
    dc->vmsd = &vmstate_hp_topcat;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo hp_topcat_info = {
    .name = TYPE_HP300_TOPCAT,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(HPTopcatState),
    .class_init = hp_topcat_class_init,
};

static void hp_topcat_register_types(void)
{
    type_register_static(&hp_topcat_info);
}

type_init(hp_topcat_register_types)
