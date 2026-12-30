/*
 * Sony NWS-3260 LCD panel: 1120x780, one bit a pixel
 *
 * 128 KiB of video RAM, 140 bytes a line, the most significant bit left;
 * a 1 is black. The timing controller (HD64646) is not modelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hw/core/sysbus.h"
#include "hw/display/news_lcd.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"

OBJECT_DECLARE_SIMPLE_TYPE(NewsLCDState, NEWS_LCD)

#define LCD_WIDTH       1120
#define LCD_HEIGHT      780
#define LCD_LINE        (LCD_WIDTH / 8)
#define LCD_VRAM_SIZE   (128 * KiB)

struct NewsLCDState {
    SysBusDevice parent_obj;

    MemoryRegion vram;
    QemuConsole *con;
    bool enable;
    bool dim;
    bool full_update;
};

void news_lcd_set_enable(DeviceState *dev, bool on)
{
    NewsLCDState *s = NEWS_LCD(dev);

    s->full_update |= s->enable != on;
    s->enable = on;
}

void news_lcd_set_dim(DeviceState *dev, bool on)
{
    NewsLCDState *s = NEWS_LCD(dev);

    s->full_update |= s->dim != on;
    s->dim = on;
}

static void lcd_invalidate(void *opaque)
{
    NewsLCDState *s = opaque;

    s->full_update = true;
}

static bool lcd_update(void *opaque)
{
    NewsLCDState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    const uint8_t *vram = memory_region_get_ram_ptr(&s->vram);
    DirtyBitmapSnapshot *snap;
    uint32_t pen[2];
    uint8_t *dst;
    bool full;
    int x, y, ymin = -1, ymax = -1;

    if (surface_width(surface) != LCD_WIDTH ||
        surface_height(surface) != LCD_HEIGHT) {
        qemu_console_resize(s->con, LCD_WIDTH, LCD_HEIGHT);
        surface = qemu_console_surface(s->con);
        s->full_update = true;
    }
    full = s->full_update;
    s->full_update = false;
    pen[0] = !s->enable ? rgb_to_pixel32(0, 0, 0)
             : s->dim ? rgb_to_pixel32(0xbf, 0xbf, 0xbf)
             : rgb_to_pixel32(0xff, 0xff, 0xff);
    pen[1] = rgb_to_pixel32(0, 0, 0);

    snap = memory_region_snapshot_and_clear_dirty(&s->vram, 0, LCD_VRAM_SIZE,
                                                  DIRTY_MEMORY_VGA);
    dst = surface_data(surface);
    for (y = 0; y < LCD_HEIGHT; y++, dst += surface_stride(surface)) {
        const uint8_t *src = vram + y * LCD_LINE;
        uint32_t *d = (uint32_t *)dst;

        if (!full && !memory_region_snapshot_get_dirty(&s->vram, snap,
                                                       y * LCD_LINE,
                                                       LCD_LINE)) {
            continue;
        }
        for (x = 0; x < LCD_WIDTH; x++) {
            d[x] = pen[(src[x >> 3] >> (7 - (x & 7))) & 1];
        }
        if (ymin < 0) {
            ymin = y;
        }
        ymax = y;
    }
    g_free(snap);
    if (ymin >= 0) {
        qemu_console_update(s->con, 0, ymin, LCD_WIDTH, ymax - ymin + 1);
    }
    return true;
}

static const GraphicHwOps lcd_ops = {
    .invalidate = lcd_invalidate,
    .gfx_update = lcd_update,
};

static void lcd_reset(DeviceState *dev)
{
    news_lcd_set_enable(dev, false);
    news_lcd_set_dim(dev, false);
}

static void lcd_realize(DeviceState *dev, Error **errp)
{
    NewsLCDState *s = NEWS_LCD(dev);

    if (!memory_region_init_ram(&s->vram, OBJECT(dev), "news-lcd.vram",
                                LCD_VRAM_SIZE, errp)) {
        return;
    }
    memory_region_set_log(&s->vram, true, DIRTY_MEMORY_VGA);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->vram);
    s->full_update = true;
    s->con = qemu_graphic_console_create(dev, 0, &lcd_ops, s);
    qemu_console_resize(s->con, LCD_WIDTH, LCD_HEIGHT);
}

static int lcd_post_load(void *opaque, int version_id)
{
    lcd_invalidate(opaque);
    return 0;
}

static const VMStateDescription vmstate_lcd = {
    .name = TYPE_NEWS_LCD,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = lcd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(enable, NewsLCDState),
        VMSTATE_BOOL(dim, NewsLCDState),
        VMSTATE_END_OF_LIST()
    }
};

static void lcd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = lcd_realize;
    dc->vmsd = &vmstate_lcd;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_legacy_reset(dc, lcd_reset);
}

static const TypeInfo lcd_info = {
    .name = TYPE_NEWS_LCD,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsLCDState),
    .class_init = lcd_class_init,
};

static void lcd_register_types(void)
{
    type_register_static(&lcd_info);
}

type_init(lcd_register_types)
