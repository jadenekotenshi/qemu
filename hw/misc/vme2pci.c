/*
 * Motorola VME2PCI ASIC, the PCI to VMEchip2 bridge of the MVME1603 and
 * MVMEPPC (V1600-1A/PGX, chapter 3).
 *
 * The chip presents its control and status registers in two 64 KB BARs,
 * one in I/O space and one in memory space, with the same layout:
 *
 *   0x0000-0xefff  VMEchip2 local CSR window
 *   0xf000-0xf7ff  pseudo IACK registers, one per VMEbus interrupt level
 *   0xf800-0xffff  the PCI configuration registers, mirrored
 *
 * The PCI configuration registers from 0x40 to 0x4f are the two slave
 * map decoders and the interrupt control and status register.
 *
 * Only the VMEchip2 identification, location monitor and general
 * purpose registers, and the uninitialized IACK vector are modelled.
 * The VMEbus and the VMEchip2 DMA controller are not: no cycle ever
 * reaches the bus and the chip never asserts its interrupt, so the
 * slave map decoders only hold what software writes to them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_bus.h"
#include "hw/core/qdev-properties.h"
#include "qom/object.h"

#define TYPE_VME2PCI "vme2pci"
OBJECT_DECLARE_SIMPLE_TYPE(VME2PCIState, VME2PCI)

#define VME2PCI_VENDOR_ID     0x1057
#define VME2PCI_DEVICE_ID     0x4800
#define VME2PCI_REVISION      0x01

#define VME2PCI_BAR_SIZE      0x10000
#define VME2PCI_LCSR_SIZE     0xf000
#define VME2PCI_LCSR_WORDS    (VME2PCI_LCSR_SIZE / 4)
#define VME2PCI_IACK_OFFSET   0xf000
#define VME2PCI_CONFIG_OFFSET 0xf800

/* VMEchip2 GCSR, at local bus 0xfff40100 and at LCSR base + 0x100 */
#define VME2PCI_GCSR_ID       0x100
#define VME2PCI_GCSR_LMSIG    0x104
#define VME2PCI_GCSR_ICR      0x108
#define VME2PCI_GCSR_BCR      0x10c
#define VME2PCI_GCSR_GP       0x110
#define VME2PCI_GCSR_GP_LAST  0x124

#define VME2PCI_CHIP_ID       0x10
#define VME2PCI_CHIP_REV      0x01

/* The location monitor bits idle high; SCON says system controller */
#define VME2PCI_LMSIG_LM      0x0000f000
#define VME2PCI_BCR_SCON      0x00000010

/* The interrupter vector resets to the uninitialized vector */
#define VME2PCI_IACK_VECTOR   0x0f

struct VME2PCIState {
    PCIDevice parent_obj;

    MemoryRegion bar_io;
    MemoryRegion bar_mem;

    uint32_t lcsr[VME2PCI_LCSR_WORDS];
    uint8_t cfg_extra[0x50 - 0x40];
};

static uint32_t vme2pci_lcsr_read(VME2PCIState *s, hwaddr off)
{
    uint32_t val;

    if (off >= VME2PCI_LCSR_SIZE) {
        return 0;
    }
    val = s->lcsr[off >> 2];
    switch (off & ~3) {
    case VME2PCI_GCSR_ID:
        return VME2PCI_CHIP_REV << 8 | VME2PCI_CHIP_ID;
    case VME2PCI_GCSR_LMSIG:
        return val | VME2PCI_LMSIG_LM;
    case VME2PCI_GCSR_BCR:
        return val | VME2PCI_BCR_SCON;
    default:
        return val;
    }
}

static void vme2pci_lcsr_write(VME2PCIState *s, hwaddr off, uint32_t val)
{
    if (off >= VME2PCI_LCSR_SIZE) {
        qemu_log_mask(LOG_UNIMP, "vme2pci: write to reserved CSR 0x%"
                      HWADDR_PRIx "\n", off);
        return;
    }
    /* The GCSR identification register is read-only */
    if ((off & ~3) == VME2PCI_GCSR_ID) {
        return;
    }
    qemu_log_mask(LOG_UNIMP, "vme2pci: VMEchip2 register 0x%" HWADDR_PRIx
                  " is not modelled, stored as written\n", off);
    s->lcsr[off >> 2] = val;
}

static uint64_t vme2pci_csr_read(void *opaque, hwaddr addr, unsigned size)
{
    VME2PCIState *s = opaque;
    uint32_t val;

    if (addr < VME2PCI_LCSR_SIZE) {
        val = vme2pci_lcsr_read(s, addr);
    } else if (addr < VME2PCI_CONFIG_OFFSET) {
        val = VME2PCI_IACK_VECTOR;
    } else {
        val = pci_default_read_config(&s->parent_obj,
                                      addr - VME2PCI_CONFIG_OFFSET, size);
        return val;
    }
    return extract32(val, (4 - (addr & 3) - size) * 8, size * 8);
}

static void vme2pci_csr_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    VME2PCIState *s = opaque;

    if (addr < VME2PCI_LCSR_SIZE) {
        vme2pci_lcsr_write(s, addr & ~3,
                           deposit32(vme2pci_lcsr_read(s, addr & ~3),
                                     (4 - (addr & 3) - size) * 8,
                                     size * 8, val));
    } else if (addr < VME2PCI_CONFIG_OFFSET) {
        /* The IACK registers are read-only */
    } else {
        pci_default_write_config(&s->parent_obj,
                                 addr - VME2PCI_CONFIG_OFFSET, val, size);
    }
}

static const MemoryRegionOps vme2pci_csr_ops = {
    .read = vme2pci_csr_read,
    .write = vme2pci_csr_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl.max_access_size = 4,
    .valid.max_access_size = 4,
    .impl.unaligned = true,
    .valid.unaligned = true,
};

static uint32_t vme2pci_config_read(PCIDevice *d, uint32_t addr, int len)
{
    VME2PCIState *s = VME2PCI(d);
    uint32_t val = pci_default_read_config(d, addr, len);
    int i;

    for (i = 0; i < len; i++) {
        uint32_t a = addr + i;

        if (a >= 0x40 && a < 0x50) {
            val = deposit32(val, i * 8, 8, s->cfg_extra[a - 0x40]);
        }
    }
    return val;
}

static void vme2pci_config_write(PCIDevice *d, uint32_t addr, uint32_t val,
                                 int len)
{
    VME2PCIState *s = VME2PCI(d);
    int i;

    for (i = 0; i < len; i++) {
        uint32_t a = addr + i;

        if (a >= 0x40 && a < 0x50) {
            s->cfg_extra[a - 0x40] = extract32(val, i * 8, 8);
        }
    }
    pci_default_write_config(d, addr, val, len);
}

static void vme2pci_reset(DeviceState *dev)
{
    VME2PCIState *s = VME2PCI(dev);

    memset(s->lcsr, 0, sizeof(s->lcsr));
    memset(s->cfg_extra, 0, sizeof(s->cfg_extra));
}

static void vme2pci_realize(PCIDevice *d, Error **errp)
{
    VME2PCIState *s = VME2PCI(d);

    memory_region_init_io(&s->bar_io, OBJECT(d), &vme2pci_csr_ops, s,
                          "vme2pci-io", VME2PCI_BAR_SIZE);
    pci_register_bar(d, 0, PCI_BASE_ADDRESS_SPACE_IO, &s->bar_io);

    memory_region_init_io(&s->bar_mem, OBJECT(d), &vme2pci_csr_ops, s,
                          "vme2pci-mem", VME2PCI_BAR_SIZE);
    pci_register_bar(d, 1, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar_mem);

    pci_set_word(d->config + PCI_INTERRUPT_PIN, 1);
}

static void vme2pci_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);

    k->realize = vme2pci_realize;
    k->config_read = vme2pci_config_read;
    k->config_write = vme2pci_config_write;
    k->vendor_id = VME2PCI_VENDOR_ID;
    k->device_id = VME2PCI_DEVICE_ID;
    k->revision = VME2PCI_REVISION;
    k->class_id = PCI_CLASS_BRIDGE_OTHER;
    device_class_set_legacy_reset(dc, vme2pci_reset);
    dc->desc = "Motorola VME2PCI PCI to VMEchip2 bridge";
    dc->user_creatable = false;
}

static const TypeInfo vme2pci_types[] = {
    {
        .name = TYPE_VME2PCI,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(VME2PCIState),
        .class_init = vme2pci_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(vme2pci_types)
