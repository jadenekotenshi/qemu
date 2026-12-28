/*
 * QEMU USB OHCI Emulation
 * Copyright (c) 2004 Gianni Tedesco
 * Copyright (c) 2006 CodeSourcery
 * Copyright (c) 2006 Openedhand Ltd.
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "hw/usb/usb.h"
#include "migration/vmstate.h"
#include "hw/pci/pci_device.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/southbridge/m1543.h"
#include "trace.h"
#include "hcd-ohci.h"
#include "qom/object.h"

#define TYPE_PCI_OHCI "pci-ohci"
OBJECT_DECLARE_SIMPLE_TYPE(OHCIPCIState, PCI_OHCI)

struct OHCIPCIState {
    /*< private >*/
    PCIDevice parent_obj;
    /*< public >*/

    OHCIState state;
    char *masterbus;
    uint32_t num_ports;
    uint32_t firstport;
    uint32_t portstride;
    uint8_t interrupt_pin;
};

/**
 * A typical PCI OHCI will additionally set PERR in its configspace to
 * signal that it got an error.
 */
static void ohci_pci_die(struct OHCIState *ohci)
{
    OHCIPCIState *dev = container_of(ohci, OHCIPCIState, state);

    ohci_sysbus_die(ohci);

    pci_set_word(dev->parent_obj.config + PCI_STATUS,
                 PCI_STATUS_DETECTED_PARITY);
}

static void usb_ohci_realize_pci(PCIDevice *dev, Error **errp)
{
    Error *err = NULL;
    OHCIPCIState *ohci = PCI_OHCI(dev);

    dev->config[PCI_CLASS_PROG] = 0x10; /* OHCI */
    if (ohci->interrupt_pin < 1 || ohci->interrupt_pin > PCI_NUM_PINS) {
        error_setg(errp, "interrupt-pin must be between 1 and %d",
                   PCI_NUM_PINS);
        return;
    }
    dev->config[PCI_INTERRUPT_PIN] = ohci->interrupt_pin;

    usb_ohci_init(&ohci->state, DEVICE(dev), ohci->num_ports, 0,
                  ohci->masterbus, ohci->firstport, ohci->portstride,
                  pci_get_address_space(dev), ohci_pci_die, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }

    ohci->state.irq = pci_allocate_irq(dev);
    pci_register_bar(dev, 0, 0, &ohci->state.mem);
}

static void usb_ohci_exit(PCIDevice *dev)
{
    OHCIPCIState *ohci = PCI_OHCI(dev);
    OHCIState *s = &ohci->state;

    trace_usb_ohci_exit(s->name);
    ohci_bus_stop(s);

    if (s->async_td) {
        usb_cancel_packet(&s->usb_packet);
        s->async_td = 0;
    }
    ohci_stop_endpoints(s);

    if (!ohci->masterbus) {
        usb_bus_release(&s->bus);
    }

    ohci_timers_cleanup(s);
}

static void usb_ohci_reset_pci(DeviceState *d)
{
    PCIDevice *dev = PCI_DEVICE(d);
    OHCIPCIState *ohci = PCI_OHCI(dev);
    OHCIState *s = &ohci->state;

    ohci_hard_reset(s);
}

static const Property ohci_pci_properties[] = {
    DEFINE_PROP_STRING("masterbus", OHCIPCIState, masterbus),
    DEFINE_PROP_UINT32("num-ports", OHCIPCIState, num_ports, 3),
    DEFINE_PROP_UINT32("firstport", OHCIPCIState, firstport, 0),
    DEFINE_PROP_UINT32("portstride", OHCIPCIState, portstride, 1),
    DEFINE_PROP_UINT8("interrupt-pin", OHCIPCIState, interrupt_pin, 1),
    /* the OHCI spec's suspend and resume timing, see OHCIState */
    DEFINE_PROP_BOOL("timed-resume", OHCIPCIState, state.timed_resume, false),
};

static const VMStateDescription vmstate_ohci = {
    .name = "ohci",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, OHCIPCIState),
        VMSTATE_STRUCT(state, OHCIPCIState, 1, vmstate_ohci_state, OHCIState),
        VMSTATE_END_OF_LIST()
    }
};

static void ohci_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = usb_ohci_realize_pci;
    k->exit = usb_ohci_exit;
    k->vendor_id = PCI_VENDOR_ID_APPLE;
    k->device_id = PCI_DEVICE_ID_APPLE_IPID_USB;
    k->class_id = PCI_CLASS_SERIAL_USB;
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
    dc->desc = "Apple USB Controller";
    device_class_set_props(dc, ohci_pci_properties);
    dc->hotpluggable = false;
    dc->vmsd = &vmstate_ohci;
    device_class_set_legacy_reset(dc, usb_ohci_reset_pci);
}

static const TypeInfo ohci_pci_info = {
    .name          = TYPE_PCI_OHCI,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(OHCIPCIState),
    .class_init    = ohci_pci_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

/* The OHCI function of the NEC uPD720101, which AIX has a driver for */
static void ohci_nec_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_NEC;
    k->device_id = PCI_DEVICE_ID_NEC_OHCI;
    k->revision = 0x43;
    dc->desc = "NEC USB OHCI Controller";
}

static const TypeInfo ohci_nec_pci_info = {
    .name          = "nec-usb-ohci",
    .parent        = TYPE_PCI_OHCI,
    .class_init    = ohci_nec_pci_class_init,
};

/* The OHCI function of the Philips ISP1561 on the ACube Sam440ep */
static void ohci_isp1561_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->vendor_id = 0x1131;              /* Philips */
    k->device_id = 0x1561;
    k->revision = 0x11;
    dc->desc = "Philips ISP1561 USB OHCI Controller";
}

static const TypeInfo ohci_isp1561_pci_info = {
    .name          = "isp1561-ohci",
    .parent        = TYPE_PCI_OHCI,
    .class_init    = ohci_isp1561_pci_class_init,
};

/*
 * The USB function of the ALi M1543C south bridge. Its interrupt goes to an
 * ISA IRQ inside the chip, not to a PCI pin.
 */
static void ohci_m1543_realize(PCIDevice *dev, Error **errp)
{
    OHCIPCIState *ohci = PCI_OHCI(dev);
    ERRP_GUARD();

    usb_ohci_realize_pci(dev, errp);
    if (*errp) {
        return;
    }
    pci_set_byte(dev->config + PCI_MAX_LAT, 0x50);
    qemu_free_irq(ohci->state.irq);
    qdev_init_gpio_out(DEVICE(dev), &ohci->state.irq, 1);
}

static void ohci_m1543_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = ohci_m1543_realize;
    k->vendor_id = PCI_VENDOR_ID_AL;
    k->device_id = PCI_DEVICE_ID_AL_M5237;
    k->revision = 0x03;
    dc->desc = "ALi M1543C USB OHCI Controller";
    /* Reason: part of the M1543 chipset */
    dc->user_creatable = false;
}

static const TypeInfo ohci_m1543_info = {
    .name          = TYPE_M1543_USB_OHCI,
    .parent        = TYPE_PCI_OHCI,
    .class_init    = ohci_m1543_class_init,
};

static void ohci_pci_register_types(void)
{
    type_register_static(&ohci_m1543_info);
    type_register_static(&ohci_pci_info);
    type_register_static(&ohci_nec_pci_info);
    type_register_static(&ohci_isp1561_pci_info);
}

type_init(ohci_pci_register_types)
