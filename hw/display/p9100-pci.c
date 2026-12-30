/*
 * Weitek Power 9100 graphics controller: the PCI card
 *
 * Copyright (c) 2026 Ørjan Malde
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/p9100.h"
#include "hw/pci/pci_device.h"
#include "migration/vmstate.h"
#include "qom/object.h"

#define P9100_CFG64             0x40
#define P9100_CFG65             0x41
#define P9100_CFG66             0x42

#define CFG65_MODESELECT        (1 << 1)
#define CFG65_NA_ENABLE         (1 << 2)
#define CFG65_NA_SELECT         (1 << 3)

#define TYPE_P9100 "p9100"
OBJECT_DECLARE_SIMPLE_TYPE(P9100PCIState, P9100)

struct P9100PCIState {
    PCIDevice parent_obj;

    P9100State chip;
    bool intx;
};

static void p9100_reset_hold(Object *obj, ResetType type)
{
    P9100PCIState *d = P9100(obj);
    uint8_t *config = PCI_DEVICE(obj)->config;

    p9100_chip_reset(&d->chip);
    if (d->chip.pu_config & PU_CONFIG_MODESELECT) {
        config[P9100_CFG65] |= CFG65_MODESELECT;
    } else {
        config[P9100_CFG65] &= ~CFG65_MODESELECT;
    }
}

static void p9100_realize(PCIDevice *dev, Error **errp)
{
    P9100PCIState *d = P9100(dev);
    P9100State *s = &d->chip;

    if (!p9100_chip_realize(s, DEVICE(dev), errp)) {
        return;
    }
    /* Without intx the status bits still latch, for drivers that poll */
    if (d->intx) {
        s->irq = pci_allocate_irq(dev);
    }

    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar);

    pci_set_byte(&dev->config[PCI_REVISION_ID], s->silicon_rev);

    if (s->pu_config & PU_CONFIG_VGA_ABSENT) {
        pci_config_set_class(dev->config, PCI_CLASS_DISPLAY_OTHER);
    }
    dev->config[PCI_INTERRUPT_PIN] = d->intx ? 1 : 0;
    dev->config[P9100_CFG64] = (s->pu_config >> 24) & 0xfc;
    dev->wmask[P9100_CFG65] = 0xff;
    dev->wmask[P9100_CFG66] = 0xff;
}

static void p9100_exit(PCIDevice *dev)
{
    P9100PCIState *d = P9100(dev);

    p9100_chip_unrealize(&d->chip);
    if (d->intx) {
        qemu_free_irq(d->chip.irq);
    }
}

static const VMStateDescription vmstate_p9100 = {
    .name = "p9100",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, P9100PCIState),
        VMSTATE_STRUCT(chip, P9100PCIState, 1, vmstate_p9100_chip, P9100State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property p9100_properties[] = {
    DEFINE_PROP_UINT32("vram_size", P9100PCIState, chip.vram_size, 4 * MiB),
    DEFINE_PROP_UINT32("pu-config", P9100PCIState, chip.pu_config,
                       PU_CONFIG_DEFAULT),
    DEFINE_PROP_UINT8("silicon-rev", P9100PCIState, chip.silicon_rev, 4),
    /* drive PCI INTA# from the interrupt register */
    DEFINE_PROP_BOOL("intx", P9100PCIState, intx, true),
};

static void p9100_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = p9100_realize;
    k->exit = p9100_exit;
    k->vendor_id = PCI_VENDOR_ID_WEITEK;
    k->device_id = PCI_DEVICE_ID_WEITEK_P9100;
    k->class_id = PCI_CLASS_DISPLAY_VGA;

    rc->phases.hold = p9100_reset_hold;

    dc->desc = "Weitek Power 9100";
    dc->vmsd = &vmstate_p9100;
    device_class_set_props(dc, p9100_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo p9100_types[] = {
    {
        .name          = TYPE_P9100,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(P9100PCIState),
        .class_init    = p9100_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { }
        },
    },
};

DEFINE_TYPES(p9100_types)
