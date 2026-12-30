/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sun386i frame buffers: the colour board (SunOS: cgthree, 8 bits a pixel)
 * and the monochrome one (bwtwo).
 *
 * Both have the same register page (the keyboard and the mouse are also
 * there, see hw/i386/sun386i.c):
 *
 *   0x00  control   bit 0 video on, bit 1 serial interrupts on,
 *                   bit 2 video interrupt on (monochrome)
 *   0x04  status
 *   0x10  Bt458 address        0x14  Bt458 colour map
 *   0x18  Bt458 control        0x1c  Bt458 overlay map
 *
 * In the monochrome memory the leftmost pixel is the lowest bit of a byte,
 * and a set bit is black.
 *
 * Reference: Sun's sundev/{cg3reg,bw2reg}.h for the Sun386i.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_SUN386I_FB "sun386i-fb"
OBJECT_DECLARE_SIMPLE_TYPE(Sun386iFBState, SUN386I_FB)

#define FB_REGS         0x20
#define CTRL_VIDEO      0x01

struct Sun386iFBState {
    SysBusDevice parent_obj;

    MemoryRegion regs, vram;
    QemuConsole *con;
    uint32_t width, height, depth, stride, vram_size;

    uint32_t control;
    uint8_t dac_addr, dac_state;
    uint8_t cmap[256][3];
    uint8_t dac_ctl[8];
    uint8_t overlay[4][3];
    uint32_t pal[256];
    bool redraw;
};

static void fb_set_pal(Sun386iFBState *s, int i)
{
    s->pal[i] = (s->cmap[i][0] << 16) | (s->cmap[i][1] << 8) | s->cmap[i][2];
}

static void fb_draw_line(Sun386iFBState *s, uint32_t *d, const uint8_t *p)
{
    uint32_t x;

    if (!(s->control & CTRL_VIDEO)) {
        memset(d, 0, s->width * 4);
    } else if (s->depth == 8) {
        uint8_t mask = s->dac_ctl[4];

        for (x = 0; x < s->width; x++) {
            d[x] = s->pal[p[x] & mask];
        }
    } else {
        for (x = 0; x < s->width; x++) {
            d[x] = p[x >> 3] & (1 << (x & 7)) ? 0 : 0xffffff;
        }
    }
}

static bool fb_update(void *opaque)
{
    Sun386iFBState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    const uint8_t *vram = memory_region_get_ram_ptr(&s->vram);
    DirtyBitmapSnapshot *snap;
    int first = -1;

    if (surface_bits_per_pixel(surface) != 32) {
        return true;
    }
    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, s->vram_size,
                                                  DIRTY_MEMORY_VGA);
    for (uint32_t y = 0; y < s->height; y++) {
        hwaddr off = (hwaddr)y * s->stride;

        if (s->redraw ||
            memory_region_snapshot_get_dirty(&s->vram, snap, off, s->stride)) {
            fb_draw_line(s, (uint32_t *)(surface_data(surface) +
                                         y * surface_stride(surface)),
                         vram + off);
            if (first < 0) {
                first = y;
            }
        } else if (first >= 0) {
            qemu_console_update(s->con, 0, first, s->width, y - first);
            first = -1;
        }
    }
    if (first >= 0) {
        qemu_console_update(s->con, 0, first, s->width, s->height - first);
    }
    s->redraw = false;
    g_free(snap);
    return true;
}

static void fb_invalidate(void *opaque)
{
    SUN386I_FB(opaque)->redraw = true;
}

static const GraphicHwOps fb_hw_ops = {
    .invalidate = fb_invalidate,
    .gfx_update = fb_update,
};

static void dac_next(Sun386iFBState *s)
{
    if (++s->dac_state == 3) {
        s->dac_state = 0;
        s->dac_addr++;
    }
}

static uint64_t fb_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun386iFBState *s = opaque;
    uint32_t v = 0;

    switch (addr & ~3) {
    case 0x00:
        v = s->control;
        break;
    case 0x10:
        v = s->dac_addr;
        break;
    case 0x14:
        v = s->cmap[s->dac_addr][s->dac_state];
        dac_next(s);
        break;
    case 0x18:
        v = s->dac_ctl[s->dac_addr & 7];
        break;
    case 0x1c:
        v = s->overlay[s->dac_addr & 3][s->dac_state];
        dac_next(s);
        break;
    default:
        break;
    }
    return addr & 3 ? 0 : v;
}

static void fb_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    Sun386iFBState *s = opaque;

    trace_sun386i_fb_write(addr, val);
    if (addr & 3) {
        return;
    }
    switch (addr) {
    case 0x00:
        if ((s->control ^ val) & CTRL_VIDEO) {
            s->redraw = true;
        }
        s->control = val & 0x0f;
        break;
    case 0x10:
        s->dac_addr = val;
        s->dac_state = 0;
        break;
    case 0x14: {
        uint8_t i = s->dac_addr;

        s->cmap[i][s->dac_state] = val;
        fb_set_pal(s, i);
        dac_next(s);
        s->redraw = true;
        break;
    }
    case 0x18:
        s->dac_ctl[s->dac_addr & 7] = val;
        s->redraw = true;
        break;
    case 0x1c:
        s->overlay[s->dac_addr & 3][s->dac_state] = val;
        dac_next(s);
        break;
    default:
        break;
    }
}

static const MemoryRegionOps fb_ops = {
    .read = fb_read,
    .write = fb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void fb_reset(DeviceState *dev)
{
    Sun386iFBState *s = SUN386I_FB(dev);

    s->control = 0;
    s->dac_addr = s->dac_state = 0;
    memset(s->dac_ctl, 0, sizeof(s->dac_ctl));
    s->dac_ctl[4] = 0xff;
    s->redraw = true;
}

static void fb_realize(DeviceState *dev, Error **errp)
{
    Sun386iFBState *s = SUN386I_FB(dev);

    if (s->depth != 1 && s->depth != 8) {
        error_setg(errp, "sun386i-fb: the depth must be 1 or 8");
        return;
    }
    s->stride = s->width * s->depth / 8;
    s->vram_size = s->depth == 8 ? 1 * MiB : 128 * KiB;
    if ((uint64_t)s->stride * s->height > s->vram_size) {
        error_setg(errp, "sun386i-fb: %u x %u does not fit in the memory",
                   s->width, s->height);
        return;
    }
    if (!memory_region_init_ram(&s->vram, OBJECT(dev), "sun386i-fb.vram",
                                s->vram_size, errp)) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->vram);
    s->con = qemu_graphic_console_create(dev, 0, &fb_hw_ops, s);
    qemu_console_resize(s->con, s->width, s->height);
}

static void fb_init(Object *obj)
{
    Sun386iFBState *s = SUN386I_FB(obj);

    memory_region_init_io(&s->regs, obj, &fb_ops, s, "sun386i-fb.regs",
                          FB_REGS);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->regs);
}

static bool fb_post_load(void *opaque, int version_id, Error **errp)
{
    Sun386iFBState *s = opaque;

    if (s->dac_state > 2) {
        error_setg(errp, "sun386i-fb: bad colour map state");
        return false;
    }
    for (int i = 0; i < 256; i++) {
        fb_set_pal(s, i);
    }
    s->redraw = true;
    return true;
}

static const VMStateDescription vmstate_fb = {
    .name = TYPE_SUN386I_FB,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load_errp = fb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(control, Sun386iFBState),
        VMSTATE_UINT8(dac_addr, Sun386iFBState),
        VMSTATE_UINT8(dac_state, Sun386iFBState),
        VMSTATE_UINT8_2DARRAY(cmap, Sun386iFBState, 256, 3),
        VMSTATE_UINT8_ARRAY(dac_ctl, Sun386iFBState, 8),
        VMSTATE_UINT8_2DARRAY(overlay, Sun386iFBState, 4, 3),
        VMSTATE_END_OF_LIST()
    }
};

static const Property fb_properties[] = {
    DEFINE_PROP_UINT32("width", Sun386iFBState, width, 1152),
    DEFINE_PROP_UINT32("height", Sun386iFBState, height, 900),
    DEFINE_PROP_UINT32("depth", Sun386iFBState, depth, 8),
};

static void fb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = fb_realize;
    device_class_set_legacy_reset(dc, fb_reset);
    device_class_set_props(dc, fb_properties);
    dc->vmsd = &vmstate_fb;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo fb_types[] = {
    {
        .name = TYPE_SUN386I_FB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Sun386iFBState),
        .instance_init = fb_init,
        .class_init = fb_class_init,
    },
};

DEFINE_TYPES(fb_types)
