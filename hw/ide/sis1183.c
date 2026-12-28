/*
 * SiS 966/968 SATA controller in IDE mode (SiS 1183)
 *
 * The Dell OptiPlex 160 and FX160 BIOS ("SATA Operation: ATA") puts the
 * SiS968 SATA function in this mode: class 0x0101, programming interface
 * 0x85, both channels fixed in PCI native mode, one PCI interrupt (INTA)
 * for both. BAR0-3 are the task file and control blocks of the two
 * channels, BAR4 is bus master DMA, BAR5 holds the SATA status and control
 * registers of the two ports. SATA port 0 is channel 0 master, port 1 is
 * channel 1 master.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/pci/pci.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "system/dma.h"
#include "system/block-backend.h"
#include "hw/ide/pci.h"
#include "ide-internal.h"

#define TYPE_SIS1183_IDE "sis1183-ide"

#define SIS1183_SCR_SIZE 128

static uint64_t sis1183_bmdma_read(void *opaque, hwaddr addr, unsigned size)
{
    BMDMAState *bm = opaque;

    if (size != 1) {
        return ((uint64_t)1 << (size * 8)) - 1;
    }
    switch (addr & 3) {
    case 0:
        return bm->cmd;
    case 2:
        return bm->status;
    default:
        return 0xff;
    }
}

static void sis1183_bmdma_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    BMDMAState *bm = opaque;

    if (size != 1) {
        return;
    }
    switch (addr & 3) {
    case 0:
        bmdma_cmd_writeb(bm, val);
        break;
    case 2:
        bmdma_status_writeb(bm, val);
        break;
    }
}

static const MemoryRegionOps sis1183_bmdma_ops = {
    .read = sis1183_bmdma_read,
    .write = sis1183_bmdma_write,
};

/*
 * SATA status registers, 16 bytes a port: SStatus, SError, SControl.
 * SStatus says "device present, link up at 1.5 Gb/s" for a port with a
 * drive, "no device" for an empty one. The other registers read 0 and
 * ignore writes.
 */
static uint64_t sis1183_scr_read(void *opaque, hwaddr addr, unsigned size)
{
    PCIIDEState *d = opaque;
    int port = (addr >> 4) & 1;

    if ((addr & 0xf) == 0 && addr < 0x20) {
        return d->bus[port].ifs[0].blk &&
               blk_is_inserted(d->bus[port].ifs[0].blk) ? 0x113 : 0;
    }
    return 0;
}

static void sis1183_scr_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
}

static const MemoryRegionOps sis1183_scr_ops = {
    .read = sis1183_scr_read,
    .write = sis1183_scr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

/* The PCI interrupt is the OR of the two channels' INTRQ */
static void sis1183_set_irq(void *opaque, int channel, int level)
{
    PCIIDEState *d = opaque;

    if (level) {
        d->intrq |= 1 << channel;
    } else {
        d->intrq &= ~(1 << channel);
    }
    pci_set_irq(PCI_DEVICE(d), d->intrq != 0);
}

static void sis1183_reset(DeviceState *dev)
{
    PCIIDEState *d = PCI_IDE(dev);
    int i;

    for (i = 0; i < 2; i++) {
        ide_bus_reset(&d->bus[i], IDE_RESET_HARDWARE);
    }
    d->intrq = 0;
    pci_set_irq(PCI_DEVICE(d), 0);
}

static void sis1183_realize(PCIDevice *dev, Error **errp)
{
    PCIIDEState *d = PCI_IDE(dev);
    DeviceState *ds = DEVICE(dev);
    MemoryRegion *scr = g_new(MemoryRegion, 1);
    BMDMAState *bm;
    int i;

    dev->config[PCI_CLASS_PROG] = 0x85;
    dev->config[PCI_INTERRUPT_PIN] = 1;

    for (i = 0; i < 2; i++) {
        memory_region_init_io(&d->data_bar[i], OBJECT(d),
                              &pci_ide_data_le_ops, &d->bus[i],
                              i ? "sis1183-data1" : "sis1183-data0", 8);
        pci_register_bar(dev, 2 * i, PCI_BASE_ADDRESS_SPACE_IO,
                         &d->data_bar[i]);
        memory_region_init_io(&d->cmd_bar[i], OBJECT(d),
                              &pci_ide_cmd_le_ops, &d->bus[i],
                              i ? "sis1183-cmd1" : "sis1183-cmd0", 4);
        pci_register_bar(dev, 2 * i + 1, PCI_BASE_ADDRESS_SPACE_IO,
                         &d->cmd_bar[i]);
    }

    memory_region_init(&d->bmdma_bar, OBJECT(d), "sis1183-bmdma", 16);
    for (i = 0; i < 2; i++) {
        bm = &d->bmdma[i];
        memory_region_init_io(&bm->extra_io, OBJECT(d), &sis1183_bmdma_ops,
                              bm, "sis1183-bmdma-bus", 4);
        memory_region_add_subregion(&d->bmdma_bar, i * 8, &bm->extra_io);
        memory_region_init_io(&bm->addr_ioport, OBJECT(d),
                              &bmdma_addr_ioport_ops, bm,
                              "sis1183-bmdma-ioport", 4);
        memory_region_add_subregion(&d->bmdma_bar, i * 8 + 4,
                                    &bm->addr_ioport);
    }
    pci_register_bar(dev, 4, PCI_BASE_ADDRESS_SPACE_IO, &d->bmdma_bar);

    memory_region_init_io(scr, OBJECT(d), &sis1183_scr_ops, d,
                          "sis1183-scr", SIS1183_SCR_SIZE);
    pci_register_bar(dev, 5, PCI_BASE_ADDRESS_SPACE_IO, scr);

    qdev_init_gpio_in(ds, sis1183_set_irq, 2);
    for (i = 0; i < 2; i++) {
        ide_bus_init(&d->bus[i], sizeof(d->bus[i]), ds, i, 2);
        ide_bus_init_output_irq(&d->bus[i], qdev_get_gpio_in(ds, i));
        bmdma_init(&d->bus[i], &d->bmdma[i], d);
        ide_bus_register_restart_cb(&d->bus[i]);
    }
}

static void sis1183_exit(PCIDevice *dev)
{
    PCIIDEState *d = PCI_IDE(dev);
    int i;

    for (i = 0; i < 2; i++) {
        memory_region_del_subregion(&d->bmdma_bar, &d->bmdma[i].extra_io);
        memory_region_del_subregion(&d->bmdma_bar, &d->bmdma[i].addr_ioport);
    }
}

static void sis1183_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, sis1183_reset);
    dc->vmsd = &vmstate_ide_pci;
    dc->desc = "SiS 968 SATA controller in IDE mode";
    k->realize = sis1183_realize;
    k->exit = sis1183_exit;
    k->vendor_id = 0x1039;
    k->device_id = 0x1183;
    k->revision = 0x03;
    k->subsystem_vendor_id = 0x1028;  /* Dell, as on the OptiPlex 160 */
    k->subsystem_id = 0x02c3;
    k->class_id = PCI_CLASS_STORAGE_IDE;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo sis1183_info = {
    .name = TYPE_SIS1183_IDE,
    .parent = TYPE_PCI_IDE,
    .class_init = sis1183_class_init,
};

static void sis1183_register_types(void)
{
    type_register_static(&sis1183_info);
}

type_init(sis1183_register_types)
