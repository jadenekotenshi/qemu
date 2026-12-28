/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * AMD Am79C965 PCnet-32: the VESA local bus member of the PCnet family
 *
 * It has the 32-bit rings and registers of the PCI chips, but sits at a
 * fixed I/O address like an ISA card, and the driver picks its interrupt.
 * NEXTSTEP 3.3's AMDPCnet32 driver takes no other chip: it checks the
 * part ID in CSR88/89, which is 0x2430 here.
 *
 * QEMU has no VESA local bus, so this is an ISA device that masters the
 * bus with 32-bit addresses. BCR21 (INTSEL) picks one of the chip's four
 * interrupt pins. They are wired to IRQ 10, 5, 3 and 15 here, which is
 * what the NEXTSTEP driver takes them to be.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/isa/isa.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "qom/object.h"
#include "trace.h"
#include "pcnet.h"

#define TYPE_PCNET_VL "am79c965"
OBJECT_DECLARE_SIMPLE_TYPE(PCNetVLState, PCNET_VL)

struct PCNetVLState {
    ISADevice parent_obj;

    PCNetState state;
    MemoryRegion io;
    uint32_t iobase;
    uint8_t pin;        /* the interrupt pin in use, from BCR21 */
    bool level;
};

static const uint8_t pcnet_vl_irqs[4] = { 10, 5, 3, 15 };

static void pcnet_vl_set_pin(PCNetVLState *d, bool level)
{
    trace_pcnet_vl_irq(pcnet_vl_irqs[d->pin], level);
    qemu_set_irq(isa_get_irq(ISA_DEVICE(d), pcnet_vl_irqs[d->pin]), level);
}

static void pcnet_vl_set_irq(void *opaque, int n, int level)
{
    PCNetVLState *d = opaque;

    d->level = level;
    pcnet_vl_set_pin(d, level);
}

/* Move the interrupt to the pin that BCR21 names */
static void pcnet_vl_update_pin(PCNetVLState *d)
{
    uint8_t pin = d->state.bcr[BCR_INTSEL] & 3;

    if (pin != d->pin) {
        if (d->level) {
            pcnet_vl_set_pin(d, false);
        }
        d->pin = pin;
        if (d->level) {
            pcnet_vl_set_pin(d, true);
        }
    }
}

static uint64_t pcnet_vl_read(void *opaque, hwaddr addr, unsigned size)
{
    PCNetVLState *d = opaque;
    uint64_t val = 0;

    if (addr < 0x10) {
        for (unsigned i = 0; i < size; i++) {
            val |= (uint64_t)d->state.prom[(addr + i) & 15] << (i * 8);
        }
    } else if (size == 2) {
        val = pcnet_ioport_readw(&d->state, addr);
    } else if (size == 4) {
        val = pcnet_ioport_readl(&d->state, addr);
    } else {
        val = 0xff;
    }
    trace_pcnet_vl_read(addr, val, size);
    return val;
}

static void pcnet_vl_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    PCNetVLState *d = opaque;

    trace_pcnet_vl_write(addr, val, size);
    if (addr < 0x10) {
        if (BCR_APROMWE(&d->state)) {
            for (unsigned i = 0; i < size; i++) {
                d->state.prom[(addr + i) & 15] = val >> (i * 8);
            }
        }
        return;
    }
    if (size == 2) {
        pcnet_ioport_writew(&d->state, addr, val);
    } else if (size == 4) {
        pcnet_ioport_writel(&d->state, addr, val);
    }
    pcnet_vl_update_pin(d);
}

static const MemoryRegionOps pcnet_vl_ops = {
    .read = pcnet_vl_read,
    .write = pcnet_vl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static bool pcnet_vl_mem_read(void *opaque, hwaddr addr, uint8_t *buf,
                              int len, int do_bswap)
{
    return dma_memory_read(&address_space_memory, addr, buf, len,
                           MEMTXATTRS_UNSPECIFIED) == MEMTX_OK;
}

static bool pcnet_vl_mem_write(void *opaque, hwaddr addr, uint8_t *buf,
                               int len, int do_bswap)
{
    return dma_memory_write(&address_space_memory, addr, buf, len,
                            MEMTXATTRS_UNSPECIFIED) == MEMTX_OK;
}

static NetClientInfo net_pcnet_vl_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = pcnet_receive,
    .link_status_changed = pcnet_set_link_status,
};

static void pcnet_vl_realize(DeviceState *dev, Error **errp)
{
    PCNetVLState *d = PCNET_VL(dev);
    PCNetState *s = &d->state;

    if (d->iobase & (PCNET_IOPORT_SIZE - 1) || d->iobase > 0xffe0) {
        error_setg(errp, "iobase must be a multiple of 0x20 below 0x10000");
        return;
    }

    s->vl = true;
    s->irq = qemu_allocate_irq(pcnet_vl_set_irq, d, 0);
    s->phys_mem_read = pcnet_vl_mem_read;
    s->phys_mem_write = pcnet_vl_mem_write;
    s->dma_opaque = dev;
    pcnet_common_init(dev, s, &net_pcnet_vl_info);

    memory_region_init_io(&d->io, OBJECT(d), &pcnet_vl_ops, d, TYPE_PCNET_VL,
                          PCNET_IOPORT_SIZE);
    isa_register_ioport(ISA_DEVICE(dev), &d->io, d->iobase);
}

static void pcnet_vl_reset(DeviceState *dev)
{
    PCNetVLState *d = PCNET_VL(dev);

    pcnet_h_reset(&d->state);
    pcnet_vl_update_pin(d);
}

static const VMStateDescription vmstate_pcnet_vl = {
    .name = TYPE_PCNET_VL,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(state, PCNetVLState, 0, vmstate_pcnet, PCNetState),
        VMSTATE_UINT8(pin, PCNetVLState),
        VMSTATE_BOOL(level, PCNetVLState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property pcnet_vl_properties[] = {
    DEFINE_PROP_UINT32("iobase", PCNetVLState, iobase, 0x300),
    DEFINE_NIC_PROPERTIES(PCNetVLState, state.conf),
};

static void pcnet_vl_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = pcnet_vl_realize;
    dc->desc = "AMD Am79C965 PCnet-32 Ethernet (VESA local bus)";
    dc->vmsd = &vmstate_pcnet_vl;
    device_class_set_legacy_reset(dc, pcnet_vl_reset);
    device_class_set_props(dc, pcnet_vl_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo pcnet_vl_info = {
    .name = TYPE_PCNET_VL,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(PCNetVLState),
    .class_init = pcnet_vl_class_init,
};

static void pcnet_vl_register_types(void)
{
    type_register_static(&pcnet_vl_info);
}

type_init(pcnet_vl_register_types)
