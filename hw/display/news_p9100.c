/*
 * The display of the Sony NWS-4000: a Weitek Power 9100 on the board, "xg" in
 * NEWS-OS
 *
 * Region 0, 64 MiB: all that the chip decodes, four times, each with another
 * order of the bytes in a word:
 *   +2000000  registers, for 32-bit and 16-bit words as the CPU has them
 *   +0800000, +1800000, +2800000, +3800000  picture memory
 * Region 1: the chip's port to its configuration, +3 the index, +7 the data.
 *   Of that the driver reads byte 32 alone, which the monitor sets: the size
 *   of the picture memory, as the power of two of its MiB.
 *
 * The interrupt is the chip's.
 *
 * Written from what the driver of NEWS-OS 6.1.2 does.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/display/news_p9100.h"
#include "hw/display/p9100.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(NewsP9100State, NEWS_P9100)

#define VIEWS           4
#define VIEW_REGS       2
#define CONFIG_VRAM     0x32

struct NewsP9100State {
    SysBusDevice parent_obj;

    P9100State chip;
    MemoryRegion window, config;
    MemoryRegion view[VIEWS];

    uint8_t index;
    uint8_t config_reg[256];
};

static uint64_t news_p9100_config_read(void *opaque, hwaddr addr,
                                       unsigned size)
{
    NewsP9100State *s = opaque;

    switch (addr) {
    case 3:
        return s->index;
    case 7:
        return s->config_reg[s->index];
    default:
        return 0xff;
    }
}

static void news_p9100_config_write(void *opaque, hwaddr addr, uint64_t val,
                                    unsigned size)
{
    NewsP9100State *s = opaque;

    switch (addr) {
    case 3:
        s->index = val;
        break;
    case 7:
        s->config_reg[s->index] = val;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps news_p9100_config_ops = {
    .read = news_p9100_config_read,
    .write = news_p9100_config_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void news_p9100_reset_hold(Object *obj, ResetType type)
{
    NewsP9100State *s = NEWS_P9100(obj);

    p9100_chip_reset(&s->chip);
    s->index = 0;
    memset(s->config_reg, 0, sizeof(s->config_reg));
    s->config_reg[CONFIG_VRAM] = ctz32(s->chip.vram_size / MiB);
}

static void news_p9100_realize(DeviceState *dev, Error **errp)
{
    NewsP9100State *s = NEWS_P9100(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    Object *obj = OBJECT(dev);
    unsigned i;

    s->chip.pu_config = PU_CONFIG_DAC_RGB525 | PU_CONFIG_CLOCK_50MHZ;
    s->chip.silicon_rev = 4;
    s->chip.msb_first = true;
    if (!p9100_chip_realize(&s->chip, dev, errp)) {
        return;
    }

    memory_region_init(&s->window, obj, "news-p9100", VIEWS * P9100_BAR_SIZE);
    for (i = 0; i < VIEWS; i++) {
        g_autofree char *name = g_strdup_printf("news-p9100.view[%u]", i);

        memory_region_init_alias(&s->view[i], obj, name, &s->chip.bar, 0,
                                 P9100_BAR_SIZE);
        memory_region_add_subregion(&s->window, i * P9100_BAR_SIZE,
                                    &s->view[i]);
    }
    memory_region_add_subregion_overlap(&s->window,
                                        VIEW_REGS * P9100_BAR_SIZE,
                                        &s->chip.regs_be, 1);
    memory_region_init_io(&s->config, obj, &news_p9100_config_ops, s,
                          "news-p9100.config", 8);
    sysbus_init_mmio(sbd, &s->window);
    sysbus_init_mmio(sbd, &s->config);
    sysbus_init_irq(sbd, &s->chip.irq);
}

static void news_p9100_unrealize(DeviceState *dev)
{
    p9100_chip_unrealize(&NEWS_P9100(dev)->chip);
}

static const VMStateDescription vmstate_news_p9100 = {
    .name = TYPE_NEWS_P9100,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(chip, NewsP9100State, 1, vmstate_p9100_chip,
                       P9100State),
        VMSTATE_UINT8(index, NewsP9100State),
        VMSTATE_UINT8_ARRAY(config_reg, NewsP9100State, 256),
        VMSTATE_END_OF_LIST()
    }
};

static const Property news_p9100_properties[] = {
    DEFINE_PROP_UINT32("vram_size", NewsP9100State, chip.vram_size, 4 * MiB),
};

static void news_p9100_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "Sony NWS-4000 display";
    dc->realize = news_p9100_realize;
    dc->unrealize = news_p9100_unrealize;
    dc->vmsd = &vmstate_news_p9100;
    dc->user_creatable = false;
    rc->phases.hold = news_p9100_reset_hold;
    device_class_set_props(dc, news_p9100_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo news_p9100_types[] = {
    {
        .name          = TYPE_NEWS_P9100,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(NewsP9100State),
        .class_init    = news_p9100_class_init,
    },
};

DEFINE_TYPES(news_p9100_types)
