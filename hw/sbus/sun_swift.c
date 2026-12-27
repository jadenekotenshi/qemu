/*
 * SunSwift (X1018A): FAS366 fast/wide SCSI and HME Ethernet on one SBus card,
 * the same FEPS chip as on the board of the Ultra 1 Creator and Ultra 2.
 * Its FCode only describes it: OpenBoot does not boot from it.
 *
 *   -device sun-swift-sbus,id=swift,netdev=n1
 *   -device scsi-hd,bus=swift.0,scsi-id=0,drive=...
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/sunhme.h"
#include "hw/sbus/sbus_card.h"
#include "hw/scsi/fas366.h"
#include "migration/vmstate.h"

#define TYPE_SUN_SWIFT "sun-swift-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(SunSwiftState, SUN_SWIFT)

#define FAS_DMA_OFF         0x8800000
#define FAS_REGS_OFF        0x8810000
#define HME_REGS_OFF        0x8c00000
#define FAS_LEVEL           3
#define HME_LEVEL           4

struct SunSwiftState {
    SBusCard parent_obj;

    SunFAS366State fas;
    SunHMESBusPort port;
};

static void sun_swift_realize(SBusCard *card, Error **errp)
{
    SunSwiftState *s = SUN_SWIFT(card);
    SysBusDevice *fas = SYS_BUS_DEVICE(&s->fas);
    static const uint32_t regs[2][2] = {
        { FAS_DMA_OFF, 0x10 }, { FAS_REGS_OFF, 0x40 },
    };

    /* the SCSI bus takes its name from the ID of the card */
    DEVICE(fas)->id = g_strdup(DEVICE(card)->id);
    object_property_set_link(OBJECT(fas), "dma-mr", OBJECT(card->dma_mr),
                             &error_abort);
    if (!sysbus_realize(fas, errp)) {
        return;
    }
    memory_region_add_subregion(&card->slot_mr, FAS_DMA_OFF,
                                sysbus_mmio_get_region(fas, 0));
    memory_region_add_subregion(&card->slot_mr, FAS_REGS_OFF,
                                sysbus_mmio_get_region(fas, 1));
    sysbus_connect_irq(fas, 0, sbus_card_irq_in(card, 0, FAS_LEVEL));

    sbus_fcode_name(card, "SUNW,fas");
    sbus_fcode_str(card, "device_type", "scsi");
    sbus_fcode_str(card, "model", "SUNW,500-2739");
    sbus_fcode_reg(card, regs, ARRAY_SIZE(regs));
    sbus_fcode_interrupts(card, FAS_LEVEL);
    sbus_fcode_int(card, "clock-frequency", 40000000);
    sbus_fcode_int(card, "burst-sizes", 0x3f);
    sbus_fcode_int(card, "scsi-initiator-id", 7);
    sbus_fcode_int(card, "hm-rev", 0x22);

    sbus_fcode_sibling(card);
    sunhme_sbus_port(card, &s->port, 1, HME_LEVEL, HME_REGS_OFF, "SUNW,hme",
                     "SUNW,500-2739");
}

static void sun_swift_instance_init(Object *obj)
{
    SunSwiftState *s = SUN_SWIFT(obj);

    object_initialize_child(obj, "fas", &s->fas, TYPE_SUN_FAS366);
}

static void sun_swift_reset(DeviceState *dev)
{
    sunhme_core_reset(&SUN_SWIFT(dev)->port.hme);
}

static const Property sun_swift_properties[] = {
    DEFINE_NIC_PROPERTIES(SunSwiftState, port.hme.conf),
};

static const VMStateDescription vmstate_sun_swift = {
    .name = TYPE_SUN_SWIFT,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(parent_obj.lines, SunSwiftState, SBUS_LEVELS + 1),
        VMSTATE_SUNHME_CORE(port.hme, SunSwiftState),
        VMSTATE_END_OF_LIST()
    }
};

static void sun_swift_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    SBUS_CARD_CLASS(klass)->card_realize = sun_swift_realize;
    dc->vmsd = &vmstate_sun_swift;
    device_class_set_legacy_reset(dc, sun_swift_reset);
    device_class_set_props(dc, sun_swift_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    dc->desc = "SunSwift SBus fast/wide SCSI and FastEthernet";
}

static const TypeInfo sun_swift_types[] = {
    {
        .name          = TYPE_SUN_SWIFT,
        .parent        = TYPE_SBUS_CARD,
        .instance_size = sizeof(SunSwiftState),
        .instance_init = sun_swift_instance_init,
        .class_init    = sun_swift_class_init,
    },
};

DEFINE_TYPES(sun_swift_types)
