/*
 * QEMU model of SUN GEM ethernet controller: the PCI version
 *
 * As found in Apple ASICs among others
 *
 * Copyright 2016 Ben Herrenschmidt
 * Copyright 2017 Mark Cave-Ayland
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/sungem.h"
#include "qemu/module.h"
#include "system/system.h"
#include "qom/object.h"

#define TYPE_SUNGEM "sungem"
OBJECT_DECLARE_SIMPLE_TYPE(SunGEMPCIState, SUNGEM)

struct SunGEMPCIState {
    PCIDevice pdev;

    SunGEMState gem;
};

static void sungem_pci_set_irq(void *opaque, int level)
{
    pci_set_irq(PCI_DEVICE(opaque), level);
}

static void sungem_pci_realize(PCIDevice *pci_dev, Error **errp)
{
    SunGEMPCIState *s = SUNGEM(pci_dev);
    uint8_t *pci_conf = pci_dev->config;

    pci_set_word(pci_conf + PCI_STATUS,
                 PCI_STATUS_FAST_BACK |
                 PCI_STATUS_DEVSEL_MEDIUM |
                 PCI_STATUS_66MHZ);

    pci_set_word(pci_conf + PCI_SUBSYSTEM_VENDOR_ID, 0x0);
    pci_set_word(pci_conf + PCI_SUBSYSTEM_ID, 0x0);

    pci_conf[PCI_INTERRUPT_PIN] = 1; /* interrupt pin A */
    pci_conf[PCI_MIN_GNT] = 0x40;
    pci_conf[PCI_MAX_LAT] = 0x40;

    sungem_core_realize(&s->gem, OBJECT(pci_dev), DEVICE(pci_dev),
                        pci_get_address_space(pci_dev), false,
                        sungem_pci_set_irq, pci_dev);
    pci_register_bar(pci_dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY,
                     &s->gem.sungem);
}

static void sungem_pci_uninit(PCIDevice *dev)
{
    qemu_del_nic(SUNGEM(dev)->gem.nic);
}

static void sungem_pci_reset(DeviceState *dev)
{
    sungem_core_reset(&SUNGEM(dev)->gem);
}

static void sungem_pci_instance_init(Object *obj)
{
    SunGEMPCIState *s = SUNGEM(obj);

    device_add_bootindex_property(obj, &s->gem.conf.bootindex,
                                  "bootindex", "/ethernet-phy@0",
                                  DEVICE(obj));
}

static const Property sungem_pci_properties[] = {
    DEFINE_NIC_PROPERTIES(SunGEMPCIState, gem.conf),
    /*
     * Phy address should be 0 for most Apple machines except
     * for K2 in which case it's 1. Will be set by a machine
     * override.
     */
    DEFINE_PROP_UINT32("phy_addr", SunGEMPCIState, gem.phy_addr, 0),
};

static const VMStateDescription vmstate_sungem = {
    .name = "sungem",
    .version_id = 0,
    .minimum_version_id = 0,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(pdev, SunGEMPCIState),
        VMSTATE_SUNGEM_CORE(gem, SunGEMPCIState),
        VMSTATE_END_OF_LIST()
    }
};

static void sungem_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = sungem_pci_realize;
    k->exit = sungem_pci_uninit;
    k->vendor_id = PCI_VENDOR_ID_APPLE;
    k->device_id = PCI_DEVICE_ID_APPLE_UNI_N_GMAC;
    k->revision = 0x01;
    k->class_id = PCI_CLASS_NETWORK_ETHERNET;
    dc->vmsd = &vmstate_sungem;
    device_class_set_legacy_reset(dc, sungem_pci_reset);
    device_class_set_props(dc, sungem_pci_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo sungem_pci_info = {
    .name          = TYPE_SUNGEM,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(SunGEMPCIState),
    .class_init    = sungem_pci_class_init,
    .instance_init = sungem_pci_instance_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    }
};

static void sungem_pci_register_types(void)
{
    type_register_static(&sungem_pci_info);
}

type_init(sungem_pci_register_types)
