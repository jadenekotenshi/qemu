/*
 * ICS (Ian Copestake Software) ideA IDE interface for the A3000's
 * internal expansion slot ("A3IN").
 *
 * The card's ROM holds the IDEFS filing system and IDEFiler.  RISC OS
 * reads it through the loader at the start of the ROM, in 2 KB pages
 * shown one byte per word at the start of the card's IOC space; writes
 * to offsets 0 and 4 there latch the page (two bits each).  The IDE
 * registers are in the card's MEMC space at &2000, &40 apart, with the
 * control block (alternate status, device control) at &2380.  The data
 * register is 8 bits wide (see ics_ide_regs).  Bit 0 at
 * MEMC offset 0 is the interrupt status IDEFS claims.
 *
 * Worked out from the ROM's own code (IDEFS 3.06 and 3.14); the card
 * is not in MAME.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/loader.h"
#include "hw/arm/acorn.h"
#include "hw/ide/mmio.h"
#include "migration/vmstate.h"
#include "hw/core/cpu.h"
#include "trace.h"

#define ICS_ROM_MAX     (64 * KiB)
#define ICS_PAGE        0x800

static uint64_t ics_ide_ioc_read(void *opaque, hwaddr addr, unsigned size)
{
    AcornICSIDEState *s = opaque;
    uint32_t page = (s->latch[0] & 3) | ((s->latch[1] & 3) << 2);
    uint32_t off;

    if (addr >= 0x2000) {
        return 0xffff;
    }
    off = page * ICS_PAGE + (addr >> 2);
    return off < s->rom_size ? s->rom[off] : 0xff;
}

static void ics_ide_ioc_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    AcornICSIDEState *s = opaque;

    switch (addr) {
    case 0:
        s->latch[0] = val;
        break;
    case 4:
        s->latch[1] = val;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "ics-ide: IOC write 0x%04x = 0x%x\n",
                      (unsigned)addr, (unsigned)val);
        break;
    }
}

static const MemoryRegionOps ics_ide_ioc_ops = {
    .read = ics_ide_ioc_read,
    .write = ics_ide_ioc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t ics_ide_memc_read(void *opaque, hwaddr addr, unsigned size)
{
    AcornICSIDEState *s = opaque;

    if (addr == 0) {
        return s->ide_irq ? 1 : 0;
    }
    return 0xffff;
}

static void ics_ide_memc_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    /* &1004 is written around commands; it has no visible effect here. */
}

static const MemoryRegionOps ics_ide_memc_ops = {
    .read = ics_ide_memc_read,
    .write = ics_ide_memc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * The data register is 8 bits wide on the card, on data lines D16-D23
 * (like IOC), with address bit 2 picking the byte of each IDE word.
 * Reading +0 reads the word from the drive and gives its low byte;
 * reading +4 gives the high byte.  Writing +4 holds the high byte;
 * writing +0 gives the low byte and writes the word.  IDEFS uses byte
 * accesses, and STM loops that shift each byte onto D16-D23.
 */
static MemoryRegion *ics_ide_regs(AcornICSIDEState *s)
{
    return sysbus_mmio_get_region(SYS_BUS_DEVICE(s->ide), 0);
}

static uint64_t ics_ide_data_read(void *opaque, hwaddr addr, unsigned size)
{
    AcornICSIDEState *s = opaque;
    uint64_t v = 0;

    if (addr >= 0x40) {
        /* the other task file registers */
        memory_region_dispatch_read(ics_ide_regs(s), addr, &v, MO_8,
                                    MEMTXATTRS_UNSPECIFIED);
        return v;
    }
    if (addr & 4) {
        return s->rd_hi;
    }
    memory_region_dispatch_read(ics_ide_regs(s), 0, &v, MO_16,
                                MEMTXATTRS_UNSPECIFIED);
    s->rd_hi = v >> 8;
    return v & 0xff;
}

static void ics_ide_data_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    AcornICSIDEState *s = opaque;

    if (addr >= 0x40) {
        memory_region_dispatch_write(ics_ide_regs(s), addr, val & 0xff, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
        return;
    }
    trace_acorn_ics_ide_data_write(addr, size, val,
                                   current_cpu ?
                                   current_cpu->cc->get_pc(current_cpu) : 0);
    val = (size == 4 ? val >> 16 : val) & 0xff;
    if (addr & 4) {
        s->wr_hi = val;
        return;
    }
    memory_region_dispatch_write(ics_ide_regs(s), 0, val | (s->wr_hi << 8),
                                 MO_16, MEMTXATTRS_UNSPECIFIED);
}

static const MemoryRegionOps ics_ide_data_ops = {
    .read = ics_ide_data_read,
    .write = ics_ide_data_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void ics_ide_irq(void *opaque, int n, int level)
{
    AcornICSIDEState *s = opaque;

    s->ide_irq = level;
    qemu_set_irq(s->irq, level);
}

static void ics_ide_reset(DeviceState *dev)
{
    AcornICSIDEState *s = ACORN_ICS_IDE(dev);

    s->latch[0] = s->latch[1] = 0;
}

static void ics_ide_realize(DeviceState *dev, Error **errp)
{
    AcornICSIDEState *s = ACORN_ICS_IDE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    SysBusDevice *ide;
    g_autofree char *path = NULL;
    gsize len;

    if (!s->romfile) {
        error_setg(errp, "ics-ide: needs romfile, the card's ROM");
        return;
    }
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, s->romfile);
    if (!path || !g_file_get_contents(path, (char **)&s->rom, &len, NULL)) {
        error_setg(errp, "ics-ide: cannot read the ROM '%s'", s->romfile);
        return;
    }
    if (len > ICS_ROM_MAX) {
        error_setg(errp, "ics-ide: the ROM '%s' is larger than 64 KB",
                   s->romfile);
        return;
    }
    s->rom_size = len;

    memory_region_init_io(&s->ioc, OBJECT(dev), &ics_ide_ioc_ops, s,
                          "ics-ide.ioc", ACORN_PODULE_SPACE);
    memory_region_init_io(&s->memc, OBJECT(dev), &ics_ide_memc_ops, s,
                          "ics-ide.memc", ACORN_PODULE_SPACE);
    sysbus_init_mmio(sbd, &s->ioc);
    sysbus_init_mmio(sbd, &s->memc);
    sysbus_init_irq(sbd, &s->irq);

    /* the IDE registers, &40 apart, at MEMC &2000; control at &2380 */
    s->ide = qdev_new(TYPE_MMIO_IDE);
    qdev_prop_set_uint32(s->ide, "shift", 6);
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->ide), errp)) {
        return;
    }
    ide = SYS_BUS_DEVICE(s->ide);
    memory_region_init_io(&s->data, OBJECT(dev), &ics_ide_data_ops, s,
                          "ics-ide.regs", 0x400);
    memory_region_add_subregion_overlap(&s->memc, 0x2000, &s->data, 1);
    memory_region_add_subregion_overlap(&s->memc, 0x2380,
                                        sysbus_mmio_get_region(ide, 1), 2);
    sysbus_connect_irq(ide, 0, qemu_allocate_irq(ics_ide_irq, s, 0));
}

void acorn_ics_ide_attach(AcornICSIDEState *s, DriveInfo *hd0,
                          DriveInfo *hd1)
{
    mmio_ide_init_drives(s->ide, hd0, hd1);
}

static const VMStateDescription vmstate_ics_ide = {
    .name = "acorn-ics-ide",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(latch, AcornICSIDEState, 2),
        VMSTATE_BOOL(ide_irq, AcornICSIDEState),
        VMSTATE_UINT8(rd_hi, AcornICSIDEState),
        VMSTATE_UINT8(wr_hi, AcornICSIDEState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ics_ide_properties[] = {
    DEFINE_PROP_STRING("romfile", AcornICSIDEState, romfile),
};

static void ics_ide_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ics_ide_realize;
    device_class_set_legacy_reset(dc, ics_ide_reset);
    dc->vmsd = &vmstate_ics_ide;
    device_class_set_props(dc, ics_ide_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo ics_ide_info = {
    .name = TYPE_ACORN_ICS_IDE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AcornICSIDEState),
    .class_init = ics_ide_class_init,
};

static void ics_ide_register_types(void)
{
    type_register_static(&ics_ide_info);
}

type_init(ics_ide_register_types)
