/*
 * Apple Macintosh Display Card 8*24 (MDC 1.2) for NuBus
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * The card of the Macintosh II family: 1 MB of VRAM, the JMFB frame
 * buffer controller, a CRTC, a clock synthesizer and a RAMDAC with a
 * 256-entry colour table. It shows 1, 2, 4 and 8 bits with the colour
 * table on every monitor, and 24-bit direct colour up to 640x480. Apple's
 * own Declaration ROM (341-0868, given as romfile) carries the Mac OS
 * driver; the card senses the monitor through three sense lines and the
 * driver programs the CRTC for it.
 *
 * Slot space: VRAM at offset 0 (in 24-bit mode only the first 1 MB of a
 * slot is seen, which holds it), the registers at 0x200000, the ROM on
 * byte lane 3 at the top. With the RGB bit of the control register set,
 * the VRAM is seen as one long per pixel, 0x00RRGGBB, which the card
 * packs into three bytes.
 *
 * After MAME's src/devices/bus/nubus/nubus_48gc.cpp (BSD-3-Clause,
 * copyright-holders: R. Belmont, Vas Crabb): the register map, the
 * monitor sense table and the CRTC's geometry come from there.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "hw/core/loader.h"
#include "hw/nubus/nubus.h"
#include "hw/core/qdev-properties.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "migration/vmstate.h"
#include "system/qtest.h"

#define TYPE_NUBUS_MDC824 "nubus-mdc824"
OBJECT_DECLARE_SIMPLE_TYPE(NubusMdc824State, NUBUS_MDC824)

#define MDC_VRAM_SIZE   (1 * MiB)
#define MDC_REGS_OFS    0x200000
#define MDC_ROM_MAX     (32 * KiB)

/* control register */
#define CTRL_RGB        (1 << 2)
#define CTRL_INTERLACE  (1 << 4)
#define CTRL_CONV       (1 << 5)
#define CTRL_TRANSFER   (1 << 6)

/* RAMDAC modes */
#define MODE_1BPP       0x0
#define MODE_2BPP       0x4
#define MODE_4BPP       0x8
#define MODE_8BPP       0xc
#define MODE_24BPP      0xd

typedef struct {
    bool mono;
    uint8_t sense[4];
    uint16_t hz100;         /* refresh, in 1/100 Hz */
} MdcMonitor;

/* The monitors and what they put on the sense lines (from MAME) */
static const MdcMonitor mdc_monitors[] = {
    { false, { 0, 0, 0, 0 }, 7508 },    /*  0: 21" colour, 1152x870 */
    { true,  { 1, 1, 1, 0 }, 7508 },    /*  1: Portrait B&W, 640x870 */
    { false, { 2, 2, 0, 2 }, 6015 },    /*  2: 12" RGB, 512x384 */
    { true,  { 3, 3, 1, 2 }, 7508 },    /*  3: Two-Page B&W, 1152x870 */
    { false, { 4, 0, 4, 4 }, 5994 },    /*  4: NTSC monitor */
    { false, { 5, 1, 5, 4 }, 7508 },    /*  5: 15" RGB portrait */
    { false, { 6, 2, 4, 6 }, 6667 },    /*  6: Hi-Res 12-14", 640x480 */
    { false, { 6, 0, 0, 6 }, 6667 },    /*  7: Multiple Scan 14" */
    { false, { 6, 0, 4, 6 }, 6667 },    /*  8: Multiple Scan 16" */
    { false, { 6, 2, 0, 6 }, 6667 },    /*  9: Multiple Scan 21" */
    { false, { 7, 0, 0, 0 }, 5000 },    /* 10: PAL encoder */
    { false, { 7, 1, 1, 0 }, 5994 },    /* 11: NTSC encoder */
    { false, { 7, 1, 1, 6 }, 5994 },    /* 12: VGA */
    { false, { 7, 2, 5, 2 }, 7455 },    /* 13: 16" RGB, 832x624 */
    { false, { 7, 3, 0, 0 }, 5000 },    /* 14: PAL monitor */
    { false, { 7, 3, 4, 4 }, 7500 },    /* 15: 19" RGB */
};

struct NubusMdc824State {
    NubusDevice parent_obj;

    MemoryRegion vram;
    MemoryRegion rgb;
    MemoryRegion regs;
    MemoryRegion rom;
    QemuConsole *con;
    QEMUTimer *vbl_timer;
    uint8_t *vram_ptr;

    uint8_t monitor;
    bool clut_addr_read;

    uint16_t control;
    uint16_t preload;
    uint32_t base;
    uint32_t stride;

    uint8_t colors[3];
    uint8_t clutcnt;
    uint8_t clutoffs;
    uint8_t ramdac_mode;
    uint8_t ramdac_conv;
    uint32_t palette[256];

    uint16_t hhalf, hactive, hbporch, hsync, hfporch;
    uint16_t vactive, vbporch, vsync, vfporch;
    uint32_t vbl_disable;
    bool irq_on;

    /* the screen as last drawn */
    int width, height;
    bool invalidate;
};

static bool mdc_mono(NubusMdc824State *s)
{
    return mdc_monitors[s->monitor].mono;
}

static int64_t mdc_frame_ns(NubusMdc824State *s)
{
    return 100 * NANOSECONDS_PER_SECOND / mdc_monitors[s->monitor].hz100;
}

static void mdc_set_irq(NubusMdc824State *s, bool on)
{
    if (s->irq_on != on) {
        s->irq_on = on;
        nubus_set_irq(NUBUS_DEVICE(s), on);
    }
}

static void mdc_vbl(void *opaque)
{
    NubusMdc824State *s = opaque;

    if (!s->vbl_disable) {
        mdc_set_irq(s, true);
    }
    timer_mod(s->vbl_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + mdc_frame_ns(s));
}

/* ---- geometry, as the CRTC is programmed ---- */

static int mdc_scale(NubusMdc824State *s)
{
    switch (s->ramdac_mode) {
    case MODE_1BPP:
        return 5;
    case MODE_2BPP:
        return 4;
    case MODE_4BPP:
        return 3;
    case MODE_8BPP:
        return 2;
    default:
        return 0;
    }
}

static int mdc_bpp(NubusMdc824State *s)
{
    switch (s->ramdac_mode) {
    case MODE_1BPP:
        return 1;
    case MODE_2BPP:
        return 2;
    case MODE_4BPP:
        return 4;
    case MODE_8BPP:
        return 8;
    default:
        return 24;
    }
}

static void mdc_geometry(NubusMdc824State *s, int *w, int *h)
{
    int divider = 256 - s->preload;
    int conv = (s->control & CTRL_CONV) ? 2 : 0;
    int vtotal = s->vactive + s->vbporch + s->vsync + s->vfporch;

    if (divider <= 0) {
        divider = 1;
    }
    *w = (((s->hactive + 2) << mdc_scale(s)) >> conv) / divider;
    *h = (vtotal & 1) ? s->vactive : s->vactive >> 1;
    *w = MAX(1, MIN(*w, 2048));
    *h = MAX(1, MIN(*h, 2048));
}

/* ---- the registers ---- */

static uint32_t mdc_beam(NubusMdc824State *s)
{
    int64_t frame = mdc_frame_ns(s);
    int64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) % frame;
    int vtotal = s->vactive + s->vbporch + s->vsync + s->vfporch;
    int htotal = s->hactive + s->hbporch + s->hsync + s->hfporch + 8;
    uint32_t result = 0x0f;
    int64_t halfline, line_ns, hpos;

    if (vtotal <= 0 || htotal <= 0) {
        return result;
    }
    line_ns = frame * 2 / vtotal;
    halfline = t * vtotal / frame;
    hpos = (t % line_ns) * htotal / line_ns;
    if (hpos < s->hbporch + s->hsync + 4 ||
        hpos >= s->hbporch + s->hsync + 4 + s->hactive + 2) {
        result |= 0x20;     /* horizontal blanking */
    }
    if (halfline < s->vsync) {
        result &= ~0x04;    /* sync pulse */
    } else if (halfline < s->vsync + s->vbporch) {
        result &= ~0x02;    /* back porch */
    } else if (halfline < s->vsync + s->vbporch + s->vactive) {
        result &= ~0x01;    /* active */
    } else {
        result &= ~0x08;    /* front porch */
    }
    return result;
}

static uint32_t mdc_reg_read(NubusMdc824State *s, hwaddr reg)
{
    const MdcMonitor *m = &mdc_monitors[s->monitor];
    uint16_t sense;

    switch (reg) {
    /* JMFB */
    case 0x000:
        sense = m->sense[0];
        if (s->control & (1 << 11)) {
            sense &= m->sense[1];
        }
        if (s->control & (1 << 10)) {
            sense &= m->sense[2];
        }
        if (s->control & (1 << 9)) {
            sense &= m->sense[3];
        }
        return (s->control & 0xf1ff) | (sense << 9);
    case 0x004:
        return s->preload;
    case 0x008:
        return s->base;
    case 0x00c:
        return s->stride;
    /* CRTC */
    case 0x108:
        return s->hhalf;
    case 0x10c:
        return s->hactive;
    case 0x110:
        return s->hbporch;
    case 0x114:
        return s->hsync;
    case 0x118:
        return s->hfporch;
    case 0x124:
        return s->vactive;
    case 0x128:
        return s->vbporch;
    case 0x12c:
        return s->vsync;
    case 0x130:
        return s->vfporch;
    case 0x1c0:
        return mdc_beam(s);
    case 0x1cc:
        return 0;
    /* RAMDAC */
    case 0x200:
        return s->clut_addr_read ? s->clutoffs : 0;
    }
    qemu_log_mask(LOG_UNIMP, "nubus-mdc824: read of register 0x%"
                  HWADDR_PRIx "\n", reg);
    return 0;
}

static void mdc_reg_write(NubusMdc824State *s, hwaddr reg, uint32_t data)
{
    uint16_t *crtc = NULL;

    switch (reg) {
    /* JMFB: 16 bits */
    case 0x000:
        s->control = data & 0x7fff;     /* the reset bit reads as zero */
        memory_region_set_enabled(&s->rgb, s->control & CTRL_RGB);
        s->invalidate = true;
        return;
    case 0x004:
        s->preload = data & 0xff;
        s->invalidate = true;
        return;
    case 0x008:
        s->base = data & 0xffff;
        s->invalidate = true;
        return;
    case 0x00c:
        s->stride = data & 0xffff;
        s->invalidate = true;
        return;
    /* CRTC */
    case 0x108:
        crtc = &s->hhalf;
        break;
    case 0x10c:
        crtc = &s->hactive;
        break;
    case 0x110:
        crtc = &s->hbporch;
        break;
    case 0x114:
        crtc = &s->hsync;
        break;
    case 0x118:
        crtc = &s->hfporch;
        break;
    case 0x124:
        crtc = &s->vactive;
        break;
    case 0x128:
        crtc = &s->vbporch;
        break;
    case 0x12c:
        crtc = &s->vsync;
        break;
    case 0x130:
        crtc = &s->vfporch;
        break;
    case 0x13c:
        s->vbl_disable = (data & 2) ? 1 : 0;
        if (s->vbl_disable) {
            mdc_set_irq(s, false);
        }
        return;
    case 0x148:
        mdc_set_irq(s, false);
        return;
    /* RAMDAC: 8 bits */
    case 0x200:
        s->clutoffs = data & 0xff;
        s->clutcnt = 0;
        return;
    case 0x204:
        s->colors[s->clutcnt++] = data & 0xff;
        if (s->clutcnt == 3) {
            s->palette[s->clutoffs] = rgb_to_pixel32(s->colors[0],
                                                     s->colors[1],
                                                     s->colors[2]);
            s->clutoffs++;
            s->clutcnt = 0;
            s->invalidate = true;
        }
        return;
    case 0x208:
        s->ramdac_mode = (data >> 1) & 0xf;
        s->ramdac_conv = data & 1;
        s->invalidate = true;
        return;
    default:
        if (reg >= 0x300 && reg < 0x340) {
            return;     /* clock synthesizer: the pixel clock */
        }
        qemu_log_mask(LOG_UNIMP, "nubus-mdc824: write 0x%x to register 0x%"
                      HWADDR_PRIx "\n", data, reg);
        return;
    }
    *crtc = data & 0x0fff;
    s->invalidate = true;
}

/*
 * The registers are 16 bits (the RAMDAC's 8) on the low byte lanes. The
 * CPU smears a byte or word write over all four lanes, and the firmware
 * relies on that.
 */
static uint64_t mdc_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    NubusMdc824State *s = opaque;
    uint32_t v = mdc_reg_read(s, addr & ~3);
    int shift = (4 - size - (addr & 3)) * 8;

    if (shift < 0) {
        shift = 0;
    }
    return size == 4 ? v : (v >> shift) & ((1u << (size * 8)) - 1);
}

static void mdc_regs_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    NubusMdc824State *s = opaque;
    uint32_t data;

    switch (size) {
    case 1:
        data = (val & 0xff) * 0x01010101u;
        break;
    case 2:
        data = (val & 0xffff) * 0x00010001u;
        break;
    default:
        data = val;
        break;
    }
    mdc_reg_write(s, addr & ~3, data);
}

static const MemoryRegionOps mdc_regs_ops = {
    .read = mdc_regs_read,
    .write = mdc_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- the VRAM as one long per pixel (24-bit mode) ---- */

static uint64_t mdc_rgb_read(void *opaque, hwaddr addr, unsigned size)
{
    NubusMdc824State *s = opaque;
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        hwaddr a = addr + i;
        unsigned lane = a & 3;
        hwaddr ofs = (a >> 2) * 3 + lane - 1;

        v <<= 8;
        if (lane && ofs < MDC_VRAM_SIZE) {
            v |= s->vram_ptr[ofs];
        }
    }
    return v;
}

static void mdc_rgb_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    NubusMdc824State *s = opaque;

    for (unsigned i = 0; i < size; i++) {
        hwaddr a = addr + i;
        unsigned lane = a & 3;
        hwaddr ofs = (a >> 2) * 3 + lane - 1;

        if (lane && ofs < MDC_VRAM_SIZE) {
            s->vram_ptr[ofs] = val >> ((size - 1 - i) * 8);
            memory_region_set_dirty(&s->vram, ofs, 1);
        }
    }
}

static const MemoryRegionOps mdc_rgb_ops = {
    .read = mdc_rgb_read,
    .write = mdc_rgb_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- the display ---- */

static void mdc_invalidate(void *opaque)
{
    NubusMdc824State *s = opaque;

    s->invalidate = true;
}

static inline uint32_t mdc_pen(NubusMdc824State *s, int idx)
{
    uint32_t c = s->palette[idx];

    if (mdc_mono(s)) {
        c &= 0xff;
        c = rgb_to_pixel32(c, c, c);
    }
    return c;
}

static bool mdc_update_display(void *opaque)
{
    NubusMdc824State *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    DirtyBitmapSnapshot *snap;
    int w, h, bpp = mdc_bpp(s);
    bool conv = s->control & CTRL_CONV;
    uint32_t baseofs, stride;
    int y, ymin = -1;

    mdc_geometry(s, &w, &h);
    if (w != s->width || h != s->height ||
        surface_width(surface) != w || surface_height(surface) != h) {
        s->width = w;
        s->height = h;
        qemu_console_resize(s->con, w, h);
        surface = qemu_console_surface(s->con);
        s->invalidate = true;
    }

    baseofs = s->base << ((bpp == 24 ? 6 : 5) + (conv ? 1 : 0));
    stride = s->stride << (bpp == 24 ? 3 : 2);

    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, MDC_VRAM_SIZE,
                                                  DIRTY_MEMORY_VGA);
    for (y = 0; y < h; y++) {
        uint32_t ofs = baseofs + y * stride * (conv ? 2 : 1) +
                       (conv ? stride : 0);
        uint32_t len = (w * bpp + 7) / 8;
        uint32_t *d = (uint32_t *)(surface_data(surface) +
                                   y * surface_stride(surface));
        const uint8_t *src = s->vram_ptr + ofs;
        int x;

        if (!s->invalidate &&
            !memory_region_snapshot_get_dirty(&s->vram, snap, ofs, len)) {
            if (ymin >= 0) {
                qemu_console_update(s->con, 0, ymin, w, y - ymin);
                ymin = -1;
            }
            continue;
        }
        if (ymin < 0) {
            ymin = y;
        }
        if (!(s->control & CTRL_TRANSFER) || ofs + len > MDC_VRAM_SIZE) {
            memset(d, 0, w * 4);
            continue;
        }
        if (bpp == 24) {
            for (x = 0; x < w; x++) {
                const uint8_t *p = src + x * 3;

                d[x] = mdc_mono(s) ? rgb_to_pixel32(p[2], p[2], p[2])
                                   : rgb_to_pixel32(p[0], p[1], p[2]);
            }
        } else {
            for (x = 0; x < w; x++) {
                int bit = x * bpp;
                int idx = (src[bit >> 3] >> (8 - bpp - (bit & 7))) &
                          ((1 << bpp) - 1);

                d[x] = mdc_pen(s, idx);
            }
        }
    }
    if (ymin >= 0) {
        qemu_console_update(s->con, 0, ymin, w, h - ymin);
    }
    s->invalidate = false;
    g_free(snap);
    return true;
}

static const GraphicHwOps mdc_gfx_ops = {
    .invalidate = mdc_invalidate,
    .gfx_update = mdc_update_display,
};

/* ---- the device ---- */

static DeviceRealize mdc_parent_realize;

static void mdc_realize(DeviceState *dev, Error **errp)
{
    ERRP_GUARD();
    NubusMdc824State *s = NUBUS_MDC824(dev);
    NubusDevice *nd = NUBUS_DEVICE(dev);
    g_autofree char *path = NULL;
    g_autofree uint8_t *image = NULL;
    uint8_t *rom;
    int64_t size;
    uint32_t rom_span;

    if (s->monitor >= ARRAY_SIZE(mdc_monitors)) {
        error_setg(errp, "nubus-mdc824: monitor must be 0 to %zu",
                   ARRAY_SIZE(mdc_monitors) - 1);
        return;
    }
    path = nd->romfile ? qemu_find_file(QEMU_FILE_TYPE_BIOS, nd->romfile)
                       : NULL;
    size = path ? get_image_size(path, NULL) : -1;
    if (size > 0 && size <= MDC_ROM_MAX) {
        image = g_malloc(size);
        if (load_image_size(path, image, size) != size) {
            error_setg(errp, "nubus-mdc824: cannot read the ROM %s",
                       nd->romfile);
            return;
        }
    } else if (qtest_enabled()) {
        size = 32 * KiB;            /* tests run without Apple's ROM */
        image = g_malloc(size);
        memset(image, 0xff, size);
    } else {
        error_setg(errp, "nubus-mdc824: cannot load the ROM %s (32 KB, "
                   "341-0868)", nd->romfile ?: "(no romfile)");
        return;
    }

    /*
     * The NuBus device would load romfile as is, on all four byte lanes;
     * this card's ROM is on one lane, so it is mapped here.
     */
    {
        char *romfile = nd->romfile;

        nd->romfile = NULL;
        mdc_parent_realize(dev, errp);
        nd->romfile = romfile;
    }
    if (*errp) {
        return;
    }

    memory_region_init_ram(&s->vram, OBJECT(dev), "nubus-mdc824-vram",
                           MDC_VRAM_SIZE, errp);
    if (*errp) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    s->vram_ptr = memory_region_get_ram_ptr(&s->vram);
    memory_region_add_subregion(&nd->slot_mem, 0, &s->vram);

    memory_region_init_io(&s->rgb, OBJECT(dev), &mdc_rgb_ops, s,
                          "nubus-mdc824-rgb", ROUND_UP(MDC_VRAM_SIZE / 3 * 4,
                                                       4 * KiB));
    memory_region_set_enabled(&s->rgb, false);
    memory_region_add_subregion_overlap(&nd->slot_mem, 0, &s->rgb, 1);

    memory_region_init_io(&s->regs, OBJECT(dev), &mdc_regs_ops, s,
                          "nubus-mdc824-regs", 0x400);
    memory_region_add_subregion(&nd->slot_mem, MDC_REGS_OFS, &s->regs);

    /* the ROM, one byte in each long, on lane 3 */
    rom_span = size * 4;
    memory_region_init_rom(&s->rom, OBJECT(dev), "nubus-mdc824-rom",
                           ROUND_UP(rom_span, 4 * KiB), errp);
    if (*errp) {
        return;
    }
    rom = memory_region_get_ram_ptr(&s->rom);
    memset(rom, 0xff, ROUND_UP(rom_span, 4 * KiB));
    rom += ROUND_UP(rom_span, 4 * KiB) - rom_span;
    for (int64_t i = 0; i < size; i++) {
        rom[i * 4 + 3] = image[i];
    }
    memory_region_add_subregion(&nd->slot_mem,
                                NUBUS_SLOT_SIZE - ROUND_UP(rom_span, 4 * KiB),
                                &s->rom);

    s->con = qemu_graphic_console_create(dev, 0, &mdc_gfx_ops, s);
    s->width = 640;
    s->height = 480;
    qemu_console_resize(s->con, s->width, s->height);

    s->vbl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mdc_vbl, s);
    timer_mod(s->vbl_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + mdc_frame_ns(s));
}

static void mdc_reset(DeviceState *dev)
{
    NubusMdc824State *s = NUBUS_MDC824(dev);

    if (s->vram_ptr) {
        memset(s->vram_ptr, 0, MDC_VRAM_SIZE);
    }
    s->vbl_disable = 1;
    mdc_set_irq(s, false);
    s->control = 0x0002;
    if (s->vram_ptr) {
        memory_region_set_enabled(&s->rgb, false);
    }
    s->preload = 256 - 8;
    s->base = 0;
    s->stride = 80 / 4;
    s->clutoffs = 0;
    s->clutcnt = 0;
    s->ramdac_mode = 0;
    s->ramdac_conv = 0;
    s->hhalf = 0;
    s->hactive = 286;
    s->hbporch = 22;
    s->hsync = 30;
    s->hfporch = 18;
    s->vactive = 1740;
    s->vbporch = 78;
    s->vsync = 6;
    s->vfporch = 6;
    for (int i = 0; i < 256; i++) {
        s->palette[i] = rgb_to_pixel32(255 - i, 255 - i, 255 - i);
    }
    s->invalidate = true;
}

static int mdc_post_load(void *opaque, int version_id)
{
    NubusMdc824State *s = opaque;

    memory_region_set_enabled(&s->rgb, s->control & CTRL_RGB);
    s->invalidate = true;
    return 0;
}

static const VMStateDescription vmstate_mdc = {
    .name = "nubus-mdc824",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mdc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(control, NubusMdc824State),
        VMSTATE_UINT16(preload, NubusMdc824State),
        VMSTATE_UINT32(base, NubusMdc824State),
        VMSTATE_UINT32(stride, NubusMdc824State),
        VMSTATE_UINT8_ARRAY(colors, NubusMdc824State, 3),
        VMSTATE_UINT8(clutcnt, NubusMdc824State),
        VMSTATE_UINT8(clutoffs, NubusMdc824State),
        VMSTATE_UINT8(ramdac_mode, NubusMdc824State),
        VMSTATE_UINT8(ramdac_conv, NubusMdc824State),
        VMSTATE_UINT32_ARRAY(palette, NubusMdc824State, 256),
        VMSTATE_UINT16(hhalf, NubusMdc824State),
        VMSTATE_UINT16(hactive, NubusMdc824State),
        VMSTATE_UINT16(hbporch, NubusMdc824State),
        VMSTATE_UINT16(hsync, NubusMdc824State),
        VMSTATE_UINT16(hfporch, NubusMdc824State),
        VMSTATE_UINT16(vactive, NubusMdc824State),
        VMSTATE_UINT16(vbporch, NubusMdc824State),
        VMSTATE_UINT16(vsync, NubusMdc824State),
        VMSTATE_UINT16(vfporch, NubusMdc824State),
        VMSTATE_UINT32(vbl_disable, NubusMdc824State),
        VMSTATE_BOOL(irq_on, NubusMdc824State),
        VMSTATE_TIMER_PTR(vbl_timer, NubusMdc824State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property mdc_properties[] = {
    DEFINE_PROP_UINT8("monitor", NubusMdc824State, monitor, 6),
    DEFINE_PROP_BOOL("clut-addr-read", NubusMdc824State, clut_addr_read,
                     false),
};

static void mdc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    mdc_parent_realize = dc->realize;
    dc->realize = mdc_realize;
    dc->desc = "Apple Macintosh Display Card 8*24";
    device_class_set_legacy_reset(dc, mdc_reset);
    dc->vmsd = &vmstate_mdc;
    device_class_set_props(dc, mdc_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo mdc_type_info = {
    .name = TYPE_NUBUS_MDC824,
    .parent = TYPE_NUBUS_DEVICE,
    .instance_size = sizeof(NubusMdc824State),
    .class_init = mdc_class_init,
};

static void mdc_register_types(void)
{
    type_register_static(&mdc_type_info);
}

type_init(mdc_register_types)
