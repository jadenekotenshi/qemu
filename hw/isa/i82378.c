/*
 * QEMU Intel i82378 emulation (PCI to ISA bridge)
 *
 * Copyright (c) 2010-2011 Hervé Poussineau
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
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "hw/pci/pci_device.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/intc/i8259.h"
#include "hw/timer/i8254.h"
#include "migration/vmstate.h"
#include "hw/audio/pcspk.h"
#include "qom/object.h"

#define TYPE_I82378 "i82378"
OBJECT_DECLARE_SIMPLE_TYPE(I82378State, I82378)

/*
 * The BIOS timer is a 16 bit down counter at I/O 0x78-0x7B. A write
 * loads the count and starts it, it counts down at 1.04 MHz (the
 * 8.33 MHz ISA clock divided by 8) and it stops at zero.
 */
#define I82378_BIOS_TIMER_BASE  0x78
#define I82378_BIOS_TIMER_HZ    1040000

struct I82378State {
    PCIDevice parent_obj;

    qemu_irq cpu_intr;
    qemu_irq *isa_irqs_in;

    MemoryRegion bios_timer;
    uint16_t bios_timer_count;
    int64_t bios_timer_start;
    bool bios_timer_running;

    /* End the acknowledged request, for boards whose ack line does it */
    bool ack_eoi;
};

static uint16_t i82378_bios_timer_value(I82378State *s)
{
    int64_t elapsed, ticks;

    if (!s->bios_timer_running) {
        return 0;
    }
    elapsed = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->bios_timer_start;
    ticks = muldiv64(elapsed, I82378_BIOS_TIMER_HZ, NANOSECONDS_PER_SECOND);
    if (ticks >= s->bios_timer_count) {
        return 0;
    }
    return s->bios_timer_count - ticks;
}

static uint64_t i82378_bios_timer_read(void *opaque, hwaddr addr, unsigned size)
{
    I82378State *s = opaque;

    return extract64(i82378_bios_timer_value(s), addr * 8, size * 8);
}

static void i82378_bios_timer_write(void *opaque, hwaddr addr, uint64_t val,
                                    unsigned size)
{
    I82378State *s = opaque;
    uint16_t count = i82378_bios_timer_value(s);

    s->bios_timer_count = deposit64(count, addr * 8, size * 8, val);
    s->bios_timer_start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->bios_timer_running = true;
}

static const MemoryRegionOps i82378_bios_timer_ops = {
    .read = i82378_bios_timer_read,
    .write = i82378_bios_timer_write,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static bool i82378_bios_timer_needed(void *opaque)
{
    I82378State *s = opaque;

    return s->bios_timer_running || s->bios_timer_count != 0;
}

/*
 * Optional subsection, so snapshots of machines without the BIOS timer
 * (40p, BeBox) stay at version 0 and load both ways. ack-eoi is a
 * property and is not saved.
 */
static const VMStateDescription vmstate_i82378_bios_timer = {
    .name = "pci-i82378/bios-timer",
    .version_id = 0,
    .minimum_version_id = 0,
    .needed = i82378_bios_timer_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(bios_timer_count, I82378State),
        VMSTATE_INT64(bios_timer_start, I82378State),
        VMSTATE_BOOL(bios_timer_running, I82378State),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_i82378 = {
    .name = "pci-i82378",
    .version_id = 0,
    .minimum_version_id = 0,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, I82378State),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_i82378_bios_timer,
        NULL
    },
};

static void i82378_request_out0_irq(void *opaque, int irq, int level)
{
    I82378State *s = opaque;
    qemu_set_irq(s->cpu_intr, level);
}

/*
 * Interrupt acknowledge. The CPU pulses this line when it takes the
 * external interrupt, and the 8259s move the request to their in-service
 * register, as they do on an INTA cycle.
 */
static void i82378_ext_int_ack(void *opaque, int irq, int level)
{
    I82378State *s = opaque;
    int intno;

    if (!level || !isa_pic) {
        return;
    }
    intno = pic_read_irq(isa_pic);
    if (s->ack_eoi) {
        i8259_end_of_interrupt(isa_pic, intno);
    }
}

static void i82378_request_pic_irq(void *opaque, int irq, int level)
{
    DeviceState *dev = opaque;
    I82378State *s = I82378(dev);

    qemu_set_irq(s->isa_irqs_in[irq], level);
}

static void i82378_realize(PCIDevice *pci, Error **errp)
{
    DeviceState *dev = DEVICE(pci);
    I82378State *s = I82378(dev);
    uint8_t *pci_conf;
    ISABus *isabus;
    ISADevice *pit;
    ISADevice *pcspk;

    pci_conf = pci->config;
    pci_set_word(pci_conf + PCI_COMMAND,
                 PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);
    pci_set_word(pci_conf + PCI_STATUS,
                 PCI_STATUS_DEVSEL_MEDIUM);

    pci_config_set_interrupt_pin(pci_conf, 1); /* interrupt pin 0 */

    isabus = isa_bus_new(dev, get_system_memory(),
                         pci_address_space_io(pci), errp);
    if (!isabus) {
        return;
    }

    /* This device has:
       2 82C59 (irq)
       1 82C54 (pit)
       2 82C37 (dma)
       NMI
       Utility Bus Support Registers

       All devices accept byte access only, except timer
     */

    /* 2 82C59 (irq) */
    s->isa_irqs_in = i8259_init(isabus,
                                qemu_allocate_irq(i82378_request_out0_irq,
                                                  s, 0));
    if (s->ack_eoi) {
        /*
         * The acknowledge ends the request, so the slave may raise its
         * cascade line again before its handler clears the source. Do
         * not keep that short pulse latched in the master.
         */
        i8259_set_cascade_drop(isa_pic, true);
    }
    isa_bus_register_input_irqs(isabus, s->isa_irqs_in);

    /* 1 82C54 (pit) */
    pit = i8254_pit_init(isabus, 0x40, 0, NULL);

    /* speaker */
    pcspk = isa_new(TYPE_PC_SPEAKER);
    object_property_set_link(OBJECT(pcspk), "pit", OBJECT(pit), &error_fatal);
    if (!isa_realize_and_unref(pcspk, isabus, errp)) {
        return;
    }

    /* 2 82C37 (dma) */
    isa_create_simple(isabus, "i82374");

    /*
     * BIOS timer. The base address register at PCI configuration offset
     * 0x80 defaults to 0x78 and its enable bit is not modelled: the
     * timer always answers at 0x78.
     */
    memory_region_init_io(&s->bios_timer, OBJECT(dev),
                          &i82378_bios_timer_ops, s, "i82378-bios-timer", 4);
    memory_region_add_subregion(pci_address_space_io(pci),
                                I82378_BIOS_TIMER_BASE, &s->bios_timer);
}

static void i82378_init(Object *obj)
{
    DeviceState *dev = DEVICE(obj);
    I82378State *s = I82378(obj);

    qdev_init_gpio_out(dev, &s->cpu_intr, 1);
    qdev_init_gpio_in(dev, i82378_request_pic_irq, 16);
    qdev_init_gpio_in_named(dev, i82378_ext_int_ack, "ext-ack", 1);
}

static const Property i82378_properties[] = {
    /*
     * Some boards take the acknowledge cycle as the end of interrupt
     * too, because their firmware never writes one to the 8259s.
     */
    DEFINE_PROP_BOOL("ack-eoi", I82378State, ack_eoi, false),
};

static void i82378_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);

    k->realize = i82378_realize;
    k->vendor_id = PCI_VENDOR_ID_INTEL;
    k->device_id = PCI_DEVICE_ID_INTEL_82378;
    k->revision = 0x03;
    k->class_id = PCI_CLASS_BRIDGE_ISA;
    dc->vmsd = &vmstate_i82378;
    device_class_set_props(dc, i82378_properties);
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
}

static const TypeInfo i82378_type_info = {
    .name = TYPE_I82378,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(I82378State),
    .instance_init = i82378_init,
    .class_init = i82378_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void i82378_register_types(void)
{
    type_register_static(&i82378_type_info);
}

type_init(i82378_register_types)
