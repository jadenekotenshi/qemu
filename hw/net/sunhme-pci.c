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

#include "qemu/osdep.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/sunhme.h"
#include "qemu/module.h"
#include "net/eth.h"
#include "system/system.h"
#include "qom/object.h"
#include "qemu/bswap.h"

#define TYPE_SUNHME "sunhme"
OBJECT_DECLARE_SIMPLE_TYPE(SunHMEPCIState, SUNHME)

struct SunHMEPCIState {
    /*< private >*/
    PCIDevice parent_obj;

    SunHMEState hme;
};

static const Property sunhme_pci_properties[] = {
    DEFINE_NIC_PROPERTIES(SunHMEPCIState, hme.conf),
};

static void sunhme_pci_set_irq(void *opaque, int level)
{
    pci_set_irq(PCI_DEVICE(opaque), level);
}

/*
 * A card in a PCI slot has its Ethernet address in the Vital Product Data
 * of its expansion ROM, where its FCode, and the drivers of systems without
 * Open Firmware, find it. The ROM's file is the same for every card, so put
 * the data past its image, and their offset into the PCI Data Structure:
 * one resource (0x90) with the keyword NA, whose length is big-endian on
 * Sun's cards. A ROM with VPD of its own is left alone.
 */
#define SUNHME_VPD_OFFSET 0x800

static void sunhme_pci_write_vpd(SunHMEPCIState *s)
{
    PCIDevice *pci_dev = PCI_DEVICE(s);
    uint8_t vpd[] = { 0x90, 0x00, 0x09, 'N', 'A', 6, 0, 0, 0, 0, 0, 0, 0x79 };
    uint8_t *rom, *pcir;
    uint32_t size, off, len;

    if (!pci_dev->has_rom) {
        return;
    }
    rom = memory_region_get_ram_ptr(&pci_dev->rom);
    size = memory_region_size(&pci_dev->rom);
    off = lduw_le_p(rom + 0x18);
    if (lduw_le_p(rom) != 0xaa55 || off + 0x18 > size ||
        size < SUNHME_VPD_OFFSET + sizeof(vpd)) {
        return;
    }
    pcir = rom + off;
    len = lduw_le_p(pcir + 0x10) * 512;
    off = lduw_le_p(pcir + 0x08);
    if (memcmp(pcir, "PCIR", 4) || len > SUNHME_VPD_OFFSET ||
        (off && off != SUNHME_VPD_OFFSET)) {
        return;
    }

    memcpy(vpd + 6, s->hme.conf.macaddr.a, ETH_ALEN);
    if (memcmp(rom + SUNHME_VPD_OFFSET, vpd, sizeof(vpd)) || !off) {
        stw_le_p(pcir + 0x08, SUNHME_VPD_OFFSET);
        memcpy(rom + SUNHME_VPD_OFFSET, vpd, sizeof(vpd));
        memory_region_set_dirty(&pci_dev->rom, 0, size);
    }
}

static void sunhme_pci_realize(PCIDevice *pci_dev, Error **errp)
{
    SunHMEPCIState *s = SUNHME(pci_dev);

    pci_dev->config[PCI_INTERRUPT_PIN] = 1;    /* interrupt pin A */

    sunhme_core_realize(&s->hme, OBJECT(pci_dev), DEVICE(pci_dev),
                        pci_get_address_space(pci_dev), false,
                        sunhme_pci_set_irq, pci_dev);
    pci_register_bar(pci_dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->hme.hme);
}

static void sunhme_pci_instance_init(Object *obj)
{
    SunHMEPCIState *s = SUNHME(obj);

    device_add_bootindex_property(obj, &s->hme.conf.bootindex,
                                  "bootindex", "/ethernet-phy@0",
                                  DEVICE(obj));
}

static void sunhme_pci_reset(DeviceState *ds)
{
    SunHMEPCIState *s = SUNHME(ds);

    sunhme_core_reset(&s->hme);
    /* for OpenBIOS: without a ROM the card has its address nowhere else */
    sunhme_core_load_macaddr(&s->hme);
    /* the ROM's file is loaded after realize */
    sunhme_pci_write_vpd(s);
}

static const VMStateDescription vmstate_hme = {
    .name = "sunhme",
    .version_id = 0,
    .minimum_version_id = 0,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, SunHMEPCIState),
        VMSTATE_SUNHME_CORE(hme, SunHMEPCIState),
        VMSTATE_END_OF_LIST()
    }
};

static void sunhme_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = sunhme_pci_realize;
    k->vendor_id = PCI_VENDOR_ID_SUN;
    k->device_id = PCI_DEVICE_ID_SUN_HME;
    k->class_id = PCI_CLASS_NETWORK_ETHERNET;
    dc->vmsd = &vmstate_hme;
    device_class_set_legacy_reset(dc, sunhme_pci_reset);
    device_class_set_props(dc, sunhme_pci_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo sunhme_pci_info = {
    .name          = TYPE_SUNHME,
    .parent        = TYPE_PCI_DEVICE,
    .class_init    = sunhme_pci_class_init,
    .instance_size = sizeof(SunHMEPCIState),
    .instance_init = sunhme_pci_instance_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    }
};

static void sunhme_pci_register_types(void)
{
    type_register_static(&sunhme_pci_info);
}

type_init(sunhme_pci_register_types)
