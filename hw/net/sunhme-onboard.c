/*
 * The HME Ethernet on the board of an SBus sun4u machine
 *
 * Unlike the SunSwift card (sunhme-sbus.c) it has no FCode PROM: the
 * machine's OpenBoot makes the SUNW,hme node.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "hw/net/sunhme.h"
#include "system/address-spaces.h"
#include "qom/object.h"

#define TYPE_SUN_HME_ONBOARD "sun-hme-onboard"
OBJECT_DECLARE_SIMPLE_TYPE(SunHMEOnboardState, SUN_HME_ONBOARD)

struct SunHMEOnboardState {
    SysBusDevice parent_obj;

    SunHMEState hme;
    MemoryRegion *dma_mr;       /* what DMA addresses refer to */
    AddressSpace dma_as;
    qemu_irq irq;
};

static void sun_hme_onboard_set_irq(void *opaque, int level)
{
    SunHMEOnboardState *s = opaque;

    qemu_set_irq(s->irq, level);
}

static void sun_hme_onboard_realize(DeviceState *dev, Error **errp)
{
    SunHMEOnboardState *s = SUN_HME_ONBOARD(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!s->dma_mr) {
        error_setg(errp, TYPE_SUN_HME_ONBOARD ": 'dma-mr' link must be set");
        return;
    }
    address_space_init(&s->dma_as, s->dma_mr, "sun-hme-dma");
    sunhme_core_realize(&s->hme, OBJECT(dev), dev, &s->dma_as, true,
                        sun_hme_onboard_set_irq, s);
    sysbus_init_mmio(sbd, &s->hme.hme);
    sysbus_init_irq(sbd, &s->irq);
}

static void sun_hme_onboard_reset_hold(Object *obj, ResetType type)
{
    sunhme_core_reset(&SUN_HME_ONBOARD(obj)->hme);
}

static const Property sun_hme_onboard_properties[] = {
    DEFINE_NIC_PROPERTIES(SunHMEOnboardState, hme.conf),
    DEFINE_PROP_LINK("dma-mr", SunHMEOnboardState, dma_mr,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static const VMStateDescription vmstate_sun_hme_onboard = {
    .name = TYPE_SUN_HME_ONBOARD,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_SUNHME_CORE(hme, SunHMEOnboardState),
        VMSTATE_END_OF_LIST()
    }
};

static void sun_hme_onboard_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = sun_hme_onboard_realize;
    dc->vmsd = &vmstate_sun_hme_onboard;
    dc->desc = "On-board HME FastEthernet";
    dc->user_creatable = false;
    device_class_set_props(dc, sun_hme_onboard_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    rc->phases.hold = sun_hme_onboard_reset_hold;
}

static const TypeInfo sun_hme_onboard_info = {
    .name          = TYPE_SUN_HME_ONBOARD,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SunHMEOnboardState),
    .class_init    = sun_hme_onboard_class_init,
};

static void sun_hme_onboard_register_types(void)
{
    type_register_static(&sun_hme_onboard_info);
}

type_init(sun_hme_onboard_register_types)
