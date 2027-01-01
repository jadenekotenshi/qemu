/*
 * Frame buffer of the OMRON LUNA-88K
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * 1, 4 or 8 planes of 2048x1024 pixels, of which the monitor shows 1280x1024.
 * 32 pixels of one plane are in a longword, and the most significant bit is
 * the leftmost pixel. Each plane has a raster operation, with a mask of the
 * bits which can change, and applies it to everything that is written to it.
 *
 *   b1000000  the position of the visible part
 *   b1040000  which planes the two common areas below write to
 *   b1080000  write to all these planes
 *   b10c0000  plane 0, and the others from there, each with 256 KiB
 *   b12c0000  set the raster operation of all these planes: the address
 *             selects the operation, and the data is the mask
 *   b1300000  set that of plane 0, and so on
 *
 * The palette chip is a Bt458 with 8 planes, or else a Bt454. That one has 16
 * colours with 4 bits for each component.
 *
 * Written with MAME's luna_88k.cpp, which is Copyright (c) Patrick Mackinlay,
 * BSD-3-Clause, as the reference.
 */

#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/m88k/luna88k-fb.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "trace.h"

#define FB_WIDTH        1280
#define FB_HEIGHT       1024
#define FB_LINES        1024
#define FB_LINE_BYTES   256
#define FB_PLANES       8
#define FB_PLANE_SIZE   (256 * KiB)

/* Offsets in the board's region */
#define FB_RFCNT        0x000000
#define FB_BMSEL        0x040000
#define FB_COMMON       0x080000
#define FB_PLANE0       0x0c0000
#define FB_COMMON_ROP   0x2c0000
#define FB_PLANE0_ROP   0x300000
#define FB_SIZE         0x500000

#define ROP_COPY        5

struct Luna88kFBState {
    SysBusDevice parent_obj;

    MemoryRegion container;
    MemoryRegion regs;
    MemoryRegion vram_mr;       /* reads are direct */
    MemoryRegion palette;
    uint8_t *vram;              /* big endian, like the bus */
    QemuConsole *con;

    uint8_t planes;

    uint32_t rfcnt;
    uint8_t bmsel;
    uint8_t rop[FB_PLANES];
    uint32_t mask[FB_PLANES];

    uint8_t pal_addr;
    uint8_t pal_comp;           /* red, green, blue */
    uint8_t pal[256][3];
    uint8_t pal_ovl[16][3];     /* overlay and cursor colours of the Bt458 */
    uint8_t pal_ctl[16];

    uint32_t colour[256];       /* as on the screen */
    bool redraw;
    DECLARE_BITMAP(dirty, FB_LINES);
};

/* -------- planes -------- */

static uint32_t fb_rop(unsigned rop, uint32_t d, uint32_t m)
{
    switch (rop) {
    case 0x0:
        return 0;
    case 0x1:
        return d & m;
    case 0x2:
        return ~d & m;
    case 0x3:
        return m;               /* not an operation: for the serial mode */
    case 0x4:
        return d & ~m;
    case 0x5:
        return d;
    case 0x6:
        return d ^ m;
    case 0x7:
        return d | m;
    case 0x8:
        return ~(d | m);
    case 0x9:
        return ~(d ^ m);
    case 0xa:
        return ~d;
    case 0xb:
        return ~d | m;
    case 0xc:
        return ~m;
    case 0xd:
        return d | ~m;
    case 0xe:
        return ~(d & m);
    default:
        return 0xffffffff;
    }
}

/* "offset" is that of a longword in the plane, and "lanes" selects its bytes */
static void fb_plane_write(Luna88kFBState *s, unsigned plane, uint32_t offset,
                           uint32_t data, uint32_t lanes)
{
    uint8_t *p = s->vram + plane * FB_PLANE_SIZE + offset;
    uint32_t mask = s->mask[plane] & lanes;
    uint32_t old = ldl_be_p(p);
    uint32_t val = (old & ~mask) | (fb_rop(s->rop[plane], data, old) & mask);

    if (val != old) {
        stl_be_p(p, val);
        set_bit(offset / FB_LINE_BYTES, s->dirty);
    }
}

/* Put the bytes of an access where they are in the longword */
static void fb_lanes(hwaddr addr, unsigned size, uint64_t val,
                     uint32_t *data, uint32_t *lanes)
{
    int shift = (4 - size - (addr & 3)) * 8;

    *lanes = MAKE_64BIT_MASK(0, size * 8) << shift;
    *data = (uint32_t)val << shift;
}

static uint64_t fb_vram_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna88kFBState *s = opaque;

    return ldn_be_p(s->vram + addr, size);
}

static void fb_vram_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    uint32_t data, lanes;

    fb_lanes(addr, size, val, &data, &lanes);
    fb_plane_write(opaque, addr / FB_PLANE_SIZE,
                   addr & (FB_PLANE_SIZE - 4), data, lanes);
}

static const MemoryRegionOps fb_vram_ops = {
    .read = fb_vram_read,
    .write = fb_vram_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* -------- registers -------- */

static uint64_t fb_read(void *opaque, hwaddr addr, unsigned size)
{
    /* The registers are write-only, and planes which are missing read as 1 */
    return MAKE_64BIT_MASK(0, size * 8);
}

static void fb_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Luna88kFBState *s = opaque;
    uint32_t data, lanes;
    unsigned plane;

    fb_lanes(addr, size, val, &data, &lanes);

    switch (addr) {
    case FB_RFCNT ... FB_BMSEL - 1:
        data = (s->rfcnt & ~lanes) | (data & lanes);
        trace_luna88k_fb_rfcnt(data);
        if (data != s->rfcnt) {
            s->rfcnt = data;
            s->redraw = true;
        }
        break;

    case FB_BMSEL ... FB_COMMON - 1:
        s->bmsel = val & MAKE_64BIT_MASK(0, s->planes);
        break;

    case FB_COMMON ... FB_PLANE0 - 1:
        for (plane = 0; plane < s->planes; plane++) {
            if (s->bmsel & (1 << plane)) {
                fb_plane_write(s, plane, addr & (FB_PLANE_SIZE - 4), data,
                               lanes);
            }
        }
        break;

    case FB_COMMON_ROP ... FB_PLANE0_ROP - 1:
        for (plane = 0; plane < s->planes; plane++) {
            if (s->bmsel & (1 << plane)) {
                s->rop[plane] = extract32(addr, 2, 4);
                s->mask[plane] = data;
            }
        }
        break;

    case FB_PLANE0_ROP ... FB_SIZE - 1:
        plane = (addr - FB_PLANE0_ROP) / FB_PLANE_SIZE;
        if (plane < s->planes) {
            s->rop[plane] = extract32(addr, 2, 4);
            s->mask[plane] = data;
        }
        break;
    }
}

static const MemoryRegionOps fb_ops = {
    .read = fb_read,
    .write = fb_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* -------- palette -------- */

static void fb_update_colours(Luna88kFBState *s)
{
    for (int i = 0; i < 1 << s->planes; i++) {
        if (s->planes == 1) {
            /*
             * The address lines for the missing planes are high, and the
             * monitor is at the green output.
             */
            uint8_t v = s->pal[0x0e | i][1] & 0x80 ? 0xff : 0;

            s->colour[i] = rgb_to_pixel32(v, v, v);
        } else {
            s->colour[i] = rgb_to_pixel32(s->pal[i][0], s->pal[i][1],
                                          s->pal[i][2]);
        }
    }
    s->redraw = true;
}

static void fb_palette_next(Luna88kFBState *s)
{
    if (++s->pal_comp == 3) {
        s->pal_comp = 0;
        s->pal_addr++;
    }
}

static uint64_t fb_palette_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna88kFBState *s = opaque;
    uint8_t val;

    if (s->planes == 8) {
        if (addr & 3) {
            return 0xff;
        }
        switch ((addr >> 2) & 3) {
        case 0:
            return s->pal_addr;
        case 1:
            val = s->pal[s->pal_addr][s->pal_comp];
            fb_palette_next(s);
            return val;
        case 2:
            return s->pal_ctl[s->pal_addr & 15];
        default:
            val = s->pal_ovl[s->pal_addr & 15][s->pal_comp];
            fb_palette_next(s);
            return val;
        }
    }

    /* Only the upper half of the data bus is connected */
    switch (addr & 15) {
    case 0:
        return s->pal_addr << 4 | 0x0f;
    case 1:
        val = s->pal[s->pal_addr & 15][s->pal_comp] | 0x0f;
        fb_palette_next(s);
        return val;
    }
    return 0xff;
}

static void fb_palette_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    Luna88kFBState *s = opaque;

    if (s->planes == 8) {
        if (addr & 3) {
            return;
        }
        switch ((addr >> 2) & 3) {
        case 0:
            s->pal_addr = val;
            s->pal_comp = 0;
            break;
        case 1:
            s->pal[s->pal_addr][s->pal_comp] = val;
            fb_palette_next(s);
            fb_update_colours(s);
            break;
        case 2:
            s->pal_ctl[s->pal_addr & 15] = val;
            break;
        case 3:
            s->pal_ovl[s->pal_addr & 15][s->pal_comp] = val;
            fb_palette_next(s);
            break;
        }
        return;
    }

    switch (addr & 15) {
    case 0:
        s->pal_addr = val >> 4;
        s->pal_comp = 0;
        break;
    case 1:
        s->pal[s->pal_addr & 15][s->pal_comp] = (val >> 4) * 0x11;
        fb_palette_next(s);
        fb_update_colours(s);
        break;
    }
}

static const MemoryRegionOps fb_palette_ops = {
    .read = fb_palette_read,
    .write = fb_palette_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/* -------- screen -------- */

/* A byte of a plane as eight bytes, 0 or 1, the leftmost pixel first */
static uint64_t fb_spread[256];

static void fb_init_spread(void)
{
    for (int i = 0; i < 256; i++) {
        uint64_t v = 0;

        for (int bit = 0; bit < 8; bit++) {
            v = v << 8 | extract32(i, 7 - bit, 1);
        }
        fb_spread[i] = cpu_to_be64(v);
    }
}

static void fb_draw_line(Luna88kFBState *s, uint32_t *dst, unsigned line,
                         unsigned x0)
{
    uint64_t pixels[FB_LINE_BYTES];
    uint8_t *index = (uint8_t *)pixels;

    for (unsigned i = 0; i < FB_LINE_BYTES; i++) {
        uint64_t v = 0;

        for (unsigned plane = 0; plane < s->planes; plane++) {
            v |= fb_spread[s->vram[plane * FB_PLANE_SIZE +
                                   line * FB_LINE_BYTES + i]] << plane;
        }
        pixels[i] = v;
    }
    for (unsigned x = 0; x < FB_WIDTH; x++) {
        dst[x] = s->colour[index[(x0 + x) & (FB_LINE_BYTES * 8 - 1)]];
    }
}

static bool fb_update(void *opaque)
{
    Luna88kFBState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    /* The CRT controller starts 36 pixels and 26 lines after the counters */
    unsigned x0 = (extract32(s->rfcnt, 16, 8) + 9) * 4;
    unsigned y0 = s->rfcnt + 26;
    int first = -1;

    for (int y = 0; y <= FB_HEIGHT; y++) {
        unsigned line = (y0 + y) % FB_LINES;
        bool draw = y < FB_HEIGHT && (s->redraw || test_bit(line, s->dirty));

        if (draw) {
            fb_draw_line(s, (uint32_t *)((uint8_t *)surface_data(surface) +
                                         y * surface_stride(surface)),
                         line, x0);
            if (first < 0) {
                first = y;
            }
        } else if (first >= 0) {
            qemu_console_update(s->con, 0, first, FB_WIDTH, y - first);
            first = -1;
        }
    }
    bitmap_zero(s->dirty, FB_LINES);
    s->redraw = false;
    return true;
}

static void fb_invalidate(void *opaque)
{
    Luna88kFBState *s = opaque;

    s->redraw = true;
}

static const GraphicHwOps fb_hw_ops = {
    .invalidate = fb_invalidate,
    .gfx_update = fb_update,
};

/* -------- device -------- */

static void fb_reset_hold(Object *obj, ResetType type)
{
    Luna88kFBState *s = LUNA88K_FB(obj);

    s->rfcnt = 0x0007ffe6;      /* the top left corner, if there is no scroll */
    s->bmsel = 0;
    for (int i = 0; i < FB_PLANES; i++) {
        s->rop[i] = ROP_COPY;
        s->mask[i] = 0xffffffff;
    }
    s->pal_addr = s->pal_comp = 0;
    fb_update_colours(s);
}

static void fb_realize(DeviceState *dev, Error **errp)
{
    Luna88kFBState *s = LUNA88K_FB(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    Object *obj = OBJECT(dev);

    if (s->planes != 1 && s->planes != 4 && s->planes != 8) {
        error_setg(errp, "the frame buffer has 1, 4 or 8 planes, not %u",
                   s->planes);
        return;
    }

    memory_region_init(&s->container, obj, "luna88k-fb", FB_SIZE);
    memory_region_init_io(&s->regs, obj, &fb_ops, s, "luna88k-fb.regs",
                          FB_SIZE);
    memory_region_add_subregion(&s->container, 0, &s->regs);
    if (!memory_region_init_rom_device(&s->vram_mr, obj, &fb_vram_ops, s,
                                       "luna88k-fb.vram",
                                       s->planes * FB_PLANE_SIZE, errp)) {
        return;
    }
    s->vram = memory_region_get_ram_ptr(&s->vram_mr);
    memory_region_add_subregion_overlap(&s->container, FB_PLANE0, &s->vram_mr,
                                        1);
    memory_region_init_io(&s->palette, obj, &fb_palette_ops, s,
                          "luna88k-fb.palette", 0x10);
    sysbus_init_mmio(sbd, &s->container);
    sysbus_init_mmio(sbd, &s->palette);

    fb_init_spread();
    s->con = qemu_graphic_console_create(dev, 0, &fb_hw_ops, s);
    qemu_console_resize(s->con, FB_WIDTH, FB_HEIGHT);
}

static int fb_post_load(void *opaque, int version_id)
{
    Luna88kFBState *s = opaque;

    if (s->pal_comp > 2) {
        return -EINVAL;
    }
    fb_update_colours(s);
    return 0;
}

static const VMStateDescription vmstate_fb = {
    .name = TYPE_LUNA88K_FB,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = fb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(rfcnt, Luna88kFBState),
        VMSTATE_UINT8(bmsel, Luna88kFBState),
        VMSTATE_UINT8_ARRAY(rop, Luna88kFBState, FB_PLANES),
        VMSTATE_UINT32_ARRAY(mask, Luna88kFBState, FB_PLANES),
        VMSTATE_UINT8(pal_addr, Luna88kFBState),
        VMSTATE_UINT8(pal_comp, Luna88kFBState),
        VMSTATE_UINT8_2DARRAY(pal, Luna88kFBState, 256, 3),
        VMSTATE_UINT8_2DARRAY(pal_ovl, Luna88kFBState, 16, 3),
        VMSTATE_UINT8_ARRAY(pal_ctl, Luna88kFBState, 16),
        VMSTATE_END_OF_LIST()
    }
};

static const Property fb_properties[] = {
    DEFINE_PROP_UINT8("planes", Luna88kFBState, planes, 1),
};

static void fb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "OMRON LUNA-88K frame buffer";
    dc->realize = fb_realize;
    dc->vmsd = &vmstate_fb;
    dc->user_creatable = false;
    device_class_set_props(dc, fb_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    RESETTABLE_CLASS(oc)->phases.hold = fb_reset_hold;
}

static const TypeInfo fb_types[] = {
    {
        .name = TYPE_LUNA88K_FB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Luna88kFBState),
        .class_init = fb_class_init,
    },
};

DEFINE_TYPES(fb_types)
