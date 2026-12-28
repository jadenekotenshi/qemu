/*
 * Sun Gigabit Ethernet SBus card (501-4375): a GEM with a fiber transceiver.
 * Solaris drives it with ge, the BSDs with gem. Registers and descriptors
 * are big endian, and four registers are not where the PCI version has them.
 *
 *   -device sun-gem-sbus,netdev=n1
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/sungem.h"
#include "hw/sbus/sbus_card.h"
#include "qom/object.h"

#define TYPE_SUN_GEM_SBUS "sun-gem-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(SunGEMSBusState, SUN_GEM_SBUS)

#define BANK2_OFF           0x100000
#define BANK2_SIZE          0x14
#define GEM_OFF             0x200000
#define GEM_SIZE            0x9060
#define GEM_LEVEL           4

/* the second register bank */
#define SBUS_RESET          0x00
#define SBUS_CONFIG         0x04
#define SBUS_STATUS         0x08
#define SBUS_REVISION       0x0c
#define SBUS_SOFT_RESET     0x10

struct SunGEMSBusState {
    SBusCard parent_obj;

    SunGEMState gem;
    MemoryRegion bank2;
    uint32_t config;
};

static uint64_t sun_gem_bank2_read(void *opaque, hwaddr addr, unsigned size)
{
    SunGEMSBusState *s = opaque;

    switch (addr) {
    case SBUS_CONFIG:
        return s->config;
    case SBUS_REVISION:
        return 1;
    default:
        return 0;       /* no error, and a reset is over at once */
    }
}

static void sun_gem_bank2_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    SunGEMSBusState *s = opaque;

    switch (addr) {
    case SBUS_CONFIG:
        s->config = val;
        break;
    case SBUS_SOFT_RESET:
        sungem_core_soft_reset(&s->gem, val);
        break;
    }
}

static const MemoryRegionOps sun_gem_bank2_ops = {
    .read = sun_gem_bank2_read,
    .write = sun_gem_bank2_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void sun_gem_set_irq(void *opaque, int on)
{
    sbus_card_set_irq(opaque, 0, GEM_LEVEL, on);
}

static void sun_gem_sbus_realize(SBusCard *card, Error **errp)
{
    SunGEMSBusState *s = SUN_GEM_SBUS(card);
    static const uint32_t regs[2][2] = {
        { BANK2_OFF, BANK2_SIZE }, { GEM_OFF, GEM_SIZE },
    };

    s->gem.serdes = true;
    sungem_core_realize(&s->gem, OBJECT(card), DEVICE(card), &card->dma_as,
                        true, sun_gem_set_irq, card);
    memory_region_init_io(&s->bank2, OBJECT(card), &sun_gem_bank2_ops, s,
                          "sungem.bank2", BANK2_SIZE);
    memory_region_add_subregion(&card->slot_mr, BANK2_OFF, &s->bank2);
    memory_region_add_subregion(&card->slot_mr, GEM_OFF, &s->gem.sungem);

    sbus_fcode_name(card, "network");
    sbus_fcode_str(card, "device_type", "network");
    sbus_fcode_str(card, "model", "SUNW,sbus-gem");
    sbus_fcode_str(card, "compatible", "SUNW,sbus-gem");
    sbus_fcode_reg(card, regs, ARRAY_SIZE(regs));
    sbus_fcode_interrupts(card, GEM_LEVEL);
    sbus_fcode_int(card, "burst-sizes", 0xf800f8);
    sbus_fcode_str(card, "shared-pins", "serdes");
    sbus_fcode_int(card, "gem-rev", 1);
    sbus_fcode_int(card, "address-bits", 48);
    sbus_fcode_int(card, "max-frame-size", 0x5ee);
    sbus_fcode_bytes(card, "local-mac-address", s->gem.conf.macaddr.a, 6);
}

static void sun_gem_sbus_reset(DeviceState *dev)
{
    SunGEMSBusState *s = SUN_GEM_SBUS(dev);

    s->config = 0;
    sungem_core_reset(&s->gem);
}

static const Property sun_gem_sbus_properties[] = {
    DEFINE_NIC_PROPERTIES(SunGEMSBusState, gem.conf),
};

static const VMStateDescription vmstate_sun_gem_sbus = {
    .name = TYPE_SUN_GEM_SBUS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(parent_obj.lines, SunGEMSBusState,
                             SBUS_LEVELS + 1),
        VMSTATE_SUNGEM_CORE(gem, SunGEMSBusState),
        VMSTATE_UINT32(config, SunGEMSBusState),
        VMSTATE_END_OF_LIST()
    }
};

static void sun_gem_sbus_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    SBUS_CARD_CLASS(klass)->card_realize = sun_gem_sbus_realize;
    dc->vmsd = &vmstate_sun_gem_sbus;
    device_class_set_legacy_reset(dc, sun_gem_sbus_reset);
    device_class_set_props(dc, sun_gem_sbus_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    dc->desc = "Sun Gigabit Ethernet SBus (501-4375)";
}

static const TypeInfo sun_gem_sbus_types[] = {
    {
        .name          = TYPE_SUN_GEM_SBUS,
        .parent        = TYPE_SBUS_CARD,
        .instance_size = sizeof(SunGEMSBusState),
        .class_init    = sun_gem_sbus_class_init,
    },
};

DEFINE_TYPES(sun_gem_sbus_types)
