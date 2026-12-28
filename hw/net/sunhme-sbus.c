/*
 * QEMU Sun Happy Meal Ethernet emulation
 *
 * Copyright (c) 2017 Mark Cave-Ayland
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

/*
 * SBus cards with the HME (Happy Meal Ethernet), built on the same chip model
 * as the PCI card: the SunSwift's Ethernet half alone (sun-hme-sbus) and the
 * Quad FastEthernet with four of them (sun-qfe-sbus). The FCode PROM of the
 * card makes the nodes with the five register sets that the drivers (Solaris
 * hme and qfe, NetBSD hme, Linux sunhme) look for. Registers and descriptors
 * are big endian.
 *
 * Add with -device sun-hme-sbus,netdev=...[,slot=N][,irq-level=L] or
 * -device sun-qfe-sbus,netdev0=...,netdev1=...
 */

#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/sunhme.h"
#include "hw/sbus/sbus_card.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "system/system.h"

#define TYPE_SUN_HME_SBUS "sun-hme-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(SunHMESBusState, SUN_HME_SBUS)

#define TYPE_SUN_QFE_SBUS "sun-qfe-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(SunQFEState, SUN_QFE_SBUS)

#define HME_SBUS_REGS_OFF   0x10000
#define QFE_REGS_OFF(n)     (0x8c00000 + (n) * 0x10000)
#define QFE_PORTS           4
#define QFE_LEVEL           4

struct SunHMESBusState {
    SBusCard parent_obj;

    SunHMESBusPort port;
    uint32_t irq_level;
};

struct SunQFEState {
    SBusCard parent_obj;

    SunHMESBusPort port[QFE_PORTS];
};

static void sunhme_sbus_set_irq(void *opaque, int on)
{
    SunHMESBusPort *port = opaque;

    sbus_card_set_irq(port->card, port->source, port->level, on);
}

void sunhme_sbus_port(SBusCard *card, SunHMESBusPort *port, unsigned source,
                      unsigned level, uint32_t off, const char *name,
                      const char *model)
{
    const uint32_t regs[5][2] = {
        { off + 0x0000, HME_SEB_REG_SIZE }, { off + 0x2000, HME_ETX_REG_SIZE },
        { off + 0x4000, HME_ERX_REG_SIZE }, { off + 0x6000, HME_MAC_REG_SIZE },
        { off + 0x7000, HME_MIF_REG_SIZE },
    };

    port->card = card;
    port->source = source;
    port->level = level;
    sunhme_core_realize(&port->hme, OBJECT(card), DEVICE(card), &card->dma_as,
                        true, sunhme_sbus_set_irq, port);
    memory_region_add_subregion(&card->slot_mr, off, &port->hme.hme);

    sbus_fcode_name(card, name);
    sbus_fcode_str(card, "device_type", "network");
    sbus_fcode_str(card, "model", model);
    sbus_fcode_reg(card, regs, ARRAY_SIZE(regs));
    sbus_fcode_interrupts(card, level);
    sbus_fcode_int(card, "burst-sizes", 0x3f);
    sbus_fcode_int(card, "hm-rev", 0xa0);
    sbus_fcode_int(card, "address-bits", 48);
    sbus_fcode_int(card, "max-frame-size", 0x5ee);
    sbus_fcode_bytes(card, "local-mac-address", port->hme.conf.macaddr.a, 6);
}

static void sun_hme_sbus_realize(SBusCard *card, Error **errp)
{
    SunHMESBusState *s = SUN_HME_SBUS(card);

    if (s->irq_level < 1 || s->irq_level > SBUS_LEVELS) {
        error_setg(errp, "sun-hme-sbus: irq-level must be 1..7");
        return;
    }
    sunhme_sbus_port(card, &s->port, 0, s->irq_level, HME_SBUS_REGS_OFF,
                     "SUNW,hme", "SUNW,500-2610");
}

static void sun_hme_sbus_instance_init(Object *obj)
{
    SunHMESBusState *s = SUN_HME_SBUS(obj);

    device_add_bootindex_property(obj, &s->port.hme.conf.bootindex,
                                  "bootindex", "/ethernet-phy@0",
                                  DEVICE(obj));
}

static void sun_hme_sbus_reset(DeviceState *dev)
{
    sunhme_core_reset(&SUN_HME_SBUS(dev)->port.hme);
}

static const Property sun_hme_sbus_properties[] = {
    DEFINE_NIC_PROPERTIES(SunHMESBusState, port.hme.conf),
    DEFINE_PROP_UINT32("irq-level", SunHMESBusState, irq_level, 4),
};

static const VMStateDescription vmstate_sun_hme_sbus = {
    .name = "sun-hme-sbus",
    .version_id = 0,
    .minimum_version_id = 0,
    .fields = (const VMStateField[]) {
        VMSTATE_SUNHME_CORE(port.hme, SunHMESBusState),
        VMSTATE_END_OF_LIST()
    }
};

static void sun_hme_sbus_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    SBUS_CARD_CLASS(klass)->card_realize = sun_hme_sbus_realize;
    dc->vmsd = &vmstate_sun_hme_sbus;
    device_class_set_legacy_reset(dc, sun_hme_sbus_reset);
    device_class_set_props(dc, sun_hme_sbus_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    dc->desc = "SBus HME FastEthernet";
}

static void sun_qfe_realize(SBusCard *card, Error **errp)
{
    SunQFEState *s = SUN_QFE_SBUS(card);

    for (int i = 0; i < QFE_PORTS; i++) {
        if (i) {
            sbus_fcode_sibling(card);
        }
        sunhme_sbus_port(card, &s->port[i], i, QFE_LEVEL, QFE_REGS_OFF(i),
                         "SUNW,qfe", "SUNW,501-4366");
    }
}

static void sun_qfe_reset(DeviceState *dev)
{
    for (int i = 0; i < QFE_PORTS; i++) {
        sunhme_core_reset(&SUN_QFE_SBUS(dev)->port[i].hme);
    }
}

#define QFE_PORT_PROPERTIES(_n)                                             \
    DEFINE_PROP_NETDEV("netdev" #_n, SunQFEState,                           \
                       port[_n].hme.conf.peers),                            \
    DEFINE_PROP_MACADDR("mac" #_n, SunQFEState, port[_n].hme.conf.macaddr)

static const Property sun_qfe_properties[] = {
    QFE_PORT_PROPERTIES(0),
    QFE_PORT_PROPERTIES(1),
    QFE_PORT_PROPERTIES(2),
    QFE_PORT_PROPERTIES(3),
};

static const VMStateDescription vmstate_sun_qfe = {
    .name = TYPE_SUN_QFE_SBUS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(parent_obj.lines, SunQFEState, SBUS_LEVELS + 1),
        VMSTATE_SUNHME_CORE(port[0].hme, SunQFEState),
        VMSTATE_SUNHME_CORE(port[1].hme, SunQFEState),
        VMSTATE_SUNHME_CORE(port[2].hme, SunQFEState),
        VMSTATE_SUNHME_CORE(port[3].hme, SunQFEState),
        VMSTATE_END_OF_LIST()
    }
};

static void sun_qfe_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    SBUS_CARD_CLASS(klass)->card_realize = sun_qfe_realize;
    dc->vmsd = &vmstate_sun_qfe;
    device_class_set_legacy_reset(dc, sun_qfe_reset);
    device_class_set_props(dc, sun_qfe_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    dc->desc = "SBus Quad FastEthernet";
}

static const TypeInfo sunhme_sbus_types[] = {
    {
        .name          = TYPE_SUN_HME_SBUS,
        .parent        = TYPE_SBUS_CARD,
        .instance_size = sizeof(SunHMESBusState),
        .instance_init = sun_hme_sbus_instance_init,
        .class_init    = sun_hme_sbus_class_init,
    },
    {
        .name          = TYPE_SUN_QFE_SBUS,
        .parent        = TYPE_SBUS_CARD,
        .instance_size = sizeof(SunQFEState),
        .class_init    = sun_qfe_class_init,
    },
};

DEFINE_TYPES(sunhme_sbus_types)
