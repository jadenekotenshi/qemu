/*
 * QEMU Simba PCI bridge
 *
 * Copyright (c) 2006 Fabrice Bellard
 * Copyright (c) 2012,2013 Artyom Tarasenko
 * Copyright (c) 2018 Mark Cave-Ayland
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
#include "hw/pci/pci.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_bus.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/range.h"
#include "qemu/host-utils.h"
#include "hw/pci-bridge/simba.h"

/*
 * Chipset docs:
 * APB: "Advanced PCI Bridge (APB) User's Manual",
 * http://www.sun.com/processors/manuals/805-1251.pdf
 */

/*
 * The APB does not decode its secondary bus by the PCI-to-PCI bridge's base
 * and limit registers but by two maps (APB manual, Linux apb_fake_ranges):
 * each bit of the I/O map (config 0xde) passes on a 2 MB block of I/O space,
 * each bit of the memory map (0xdf) a 512 MB block of memory space. Sun's
 * OpenBoot sets only these. Give the bridge base and limit the range from the
 * first block to the last, so QEMU forwards it, and so a saved VM keeps it.
 */
#define SIMBA_IO_MAP        0xde
#define SIMBA_MEM_MAP       0xdf
#define SIMBA_IO_BLOCK      21
#define SIMBA_MEM_BLOCK     29

static void simba_apb_maps(PCIDevice *d)
{
    uint8_t *c = d->config;
    uint8_t io = c[SIMBA_IO_MAP], mem = c[SIMBA_MEM_MAP];
    uint32_t base, limit;

    if (io) {
        base = ctz32(io) << SIMBA_IO_BLOCK;
        limit = ((32 - clz32(io)) << SIMBA_IO_BLOCK) - 1;
    } else {
        base = 0xf000;
        limit = 0;
    }
    c[PCI_IO_BASE] = ((base >> 8) & PCI_IO_RANGE_MASK) | PCI_IO_RANGE_TYPE_32;
    c[PCI_IO_LIMIT] = ((limit >> 8) & PCI_IO_RANGE_MASK) |
                      PCI_IO_RANGE_TYPE_32;
    pci_set_word(c + PCI_IO_BASE_UPPER16, base >> 16);
    pci_set_word(c + PCI_IO_LIMIT_UPPER16, limit >> 16);

    if (mem) {
        base = (uint32_t)ctz32(mem) << SIMBA_MEM_BLOCK;
        limit = ((uint64_t)(32 - clz32(mem)) << SIMBA_MEM_BLOCK) - 1;
    } else {
        base = 0xfff00000;
        limit = 0;
    }
    pci_set_word(c + PCI_MEMORY_BASE, (base >> 16) & PCI_MEMORY_RANGE_MASK);
    pci_set_word(c + PCI_MEMORY_LIMIT, (limit >> 16) & PCI_MEMORY_RANGE_MASK);

    /*
     * the maps cover prefetchable memory too; the range's type bits are
     * read-only (64-bit), and a saved VM must load with them
     */
    pci_set_word(c + PCI_PREF_MEMORY_BASE, (PCI_PREF_RANGE_MASK & 0xffff) |
                 (pci_get_word(c + PCI_PREF_MEMORY_BASE) &
                  PCI_PREF_RANGE_TYPE_MASK));
    pci_set_word(c + PCI_PREF_MEMORY_LIMIT,
                 pci_get_word(c + PCI_PREF_MEMORY_LIMIT) &
                 PCI_PREF_RANGE_TYPE_MASK);
    pci_set_long(c + PCI_PREF_BASE_UPPER32, 0);
    pci_set_long(c + PCI_PREF_LIMIT_UPPER32, 0);

    pci_bridge_update_mappings(PCI_BRIDGE(d));
}

static void simba_pci_bridge_realize(PCIDevice *dev, Error **errp)
{
    /*
     * command register:
     * According to PCI bridge spec, after reset
     *   bus master bit is off
     *   memory space enable bit is off
     * According to manual (805-1251.pdf).
     *   the reset value should be zero unless the boot pin is tied high
     *   (which is true) and thus it should be PCI_COMMAND_MEMORY.
     */
    SimbaPCIBridge *br = SIMBA_PCI_BRIDGE(dev);

    pci_bridge_initfn(dev, TYPE_PCI_BUS);

    pci_set_word(dev->config + PCI_COMMAND, PCI_COMMAND_MEMORY);
    pci_set_word(dev->config + PCI_STATUS,
                 PCI_STATUS_FAST_BACK | PCI_STATUS_66MHZ |
                 PCI_STATUS_DEVSEL_MEDIUM);

    /* Allow 32-bit IO addresses */
    pci_set_word(dev->config + PCI_IO_BASE, PCI_IO_RANGE_TYPE_32);
    pci_set_word(dev->config + PCI_IO_LIMIT, PCI_IO_RANGE_TYPE_32);
    pci_set_word(dev->wmask + PCI_IO_BASE_UPPER16, 0xffff);
    pci_set_word(dev->wmask + PCI_IO_LIMIT_UPPER16, 0xffff);

    dev->wmask[SIMBA_IO_MAP] = 0xff;
    dev->wmask[SIMBA_MEM_MAP] = 0xff;

    pci_bridge_update_mappings(PCI_BRIDGE(br));
}

/*
 * The tick register at config 0xb0: a 64-bit count of the 66.667 MHz PCI
 * clock that the software can set. Sun's OpenBoot zeroes it and times
 * its waits with it, such as one second for a key at power-on.
 */
#define SIMBA_TICK_REG  0xb0
#define SIMBA_TICK_HZ   66667000

/* a guest that reads it this long after an interrupt did not wait for it */
#define SIMBA_IRQ_LATE_MAX_NS   (20 * SCALE_MS)

void simba_set_irq_due(SimbaPCIBridge *br, int64_t (*irq_due)(void *opaque),
                       void *opaque)
{
    br->irq_due = irq_due;
    br->irq_due_opaque = opaque;
}

static uint64_t simba_tick(SimbaPCIBridge *br)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    /*
     * The first read after an interrupt reads the time it was due: the
     * host delivers it late, by a few ms on a busy one, and OpenBoot took
     * a 360 MHz CPU for 321 MHz. Never earlier than the last read.
     */
    if (br->irq_due) {
        int64_t due = br->irq_due(br->irq_due_opaque);

        if (due > br->last_due) {
            int64_t late = now - MAX(due, br->last_read_ns);

            br->last_due = due;
            if (late > 0 && late < SIMBA_IRQ_LATE_MAX_NS) {
                br->tick_base_ns += late;
            }
        }
    }
    br->last_read_ns = now;

    return muldiv64(now - br->tick_base_ns, SIMBA_TICK_HZ,
                    NANOSECONDS_PER_SECOND);
}

static uint32_t simba_config_read(PCIDevice *d, uint32_t addr, int len)
{
    SimbaPCIBridge *br = SIMBA_PCI_BRIDGE(d);

    if (addr >= SIMBA_TICK_REG && addr + len <= SIMBA_TICK_REG + 8) {
        uint64_t tick = simba_tick(br);

        /* the config space is little endian */
        tick >>= (addr - SIMBA_TICK_REG) * 8;
        return len == 4 ? (uint32_t)tick : tick & ((1U << (len * 8)) - 1);
    }
    return pci_default_read_config(d, addr, len);
}

static void simba_config_write(PCIDevice *d, uint32_t addr, uint32_t val,
                               int len)
{
    SimbaPCIBridge *br = SIMBA_PCI_BRIDGE(d);

    if (addr >= SIMBA_TICK_REG && addr + len <= SIMBA_TICK_REG + 8) {
        /* set the part written, keep the rest */
        uint64_t tick = simba_tick(br);
        int shift = (addr - SIMBA_TICK_REG) * 8;
        uint64_t mask = (len == 4 ? 0xffffffffULL : (1ULL << (len * 8)) - 1)
                        << shift;

        tick = (tick & ~mask) | (((uint64_t)val << shift) & mask);
        br->tick_base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) -
                           muldiv64(tick, NANOSECONDS_PER_SECOND,
                                    SIMBA_TICK_HZ);
        return;
    }
    pci_bridge_write_config(d, addr, val, len);
    if (ranges_overlap(addr, len, SIMBA_IO_MAP, 2)) {
        simba_apb_maps(d);
    }
}

static void simba_reset(DeviceState *dev)
{
    PCIDevice *d = PCI_DEVICE(dev);

    pci_bridge_reset(dev);
    d->config[SIMBA_IO_MAP] = 0;
    d->config[SIMBA_MEM_MAP] = 0;
}

static void simba_pci_bridge_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = simba_pci_bridge_realize;
    k->exit = pci_bridge_exitfn;
    k->vendor_id = PCI_VENDOR_ID_SUN;
    k->device_id = PCI_DEVICE_ID_SUN_SIMBA;
    k->revision = 0x11;
    k->config_read = simba_config_read;
    k->config_write = simba_config_write;
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    device_class_set_legacy_reset(dc, simba_reset);
    dc->vmsd = &vmstate_pci_device;
}

static const TypeInfo simba_pci_bridge_info = {
    .name          = TYPE_SIMBA_PCI_BRIDGE,
    .parent        = TYPE_PCI_BRIDGE,
    .class_init    = simba_pci_bridge_class_init,
    .instance_size = sizeof(SimbaPCIBridge),
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void simba_register_types(void)
{
    type_register_static(&simba_pci_bridge_info);
}

type_init(simba_register_types)
