/*
 * Acorn AKA25 Ethernet expansion card ("Ether1") for the Archimedes.
 *
 * An Intel 82586 with 64 KB of RAM on the card, which is all the chip
 * sees (its 24-bit addresses wrap every 64 KB, so the SCP at 0xfffff6 is
 * at 0xfff6).  The host reaches the RAM through a 4 KB window.
 *
 * IOC space:
 *   0x0000-0x1fff  read: the ID PROM, 16 bytes one a word; address line
 *                  4 of the PROM is the 82586's interrupt
 *   0x0000         write: RAM page (4 KB pages, 0 to 15)
 *   0x0004         write: control: bit 0 reset, bit 2 channel attention,
 *                  bit 3 clear the interrupt
 *   0x2000-0x3fff  the RAM window, one halfword a word, read on data
 *                  lines 0-15 and written from lines 16-31
 *
 * The 32-byte PROM holds the expansion card ID (product 3), the station
 * address at bytes 9-14 and a CRC-32 of bytes 0-27 in bytes 28-31; the
 * card makes it from the MAC address given to QEMU.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: MAME (ether1.cpp, and the card's PROM there) and Linux
 * (drivers/net/ethernet/i825xx/ether1.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/acorn.h"
#include "hw/net/i82586.h"
#include "migration/vmstate.h"
#include "trace.h"

#define ETHER1_RAM_SIZE (64 * KiB)

#define CTRL_RST        0x01
#define CTRL_CA         0x04
#define CTRL_ACK        0x08

OBJECT_DECLARE_SIMPLE_TYPE(AcornEther1State, ACORN_ETHER1)

struct AcornEther1State {
    SysBusDevice parent_obj;

    MemoryRegion ioc, memc, ram;
    AddressSpace ram_as;
    qemu_irq irq;
    I82586State *chip;
    uint8_t prom[32];
    uint8_t page;
    uint8_t ctrl;
    bool int_line;      /* the 82586's INT */
    bool irq_latch;     /* the card's interrupt to the host */
};

static void ether1_update_irq(AcornEther1State *s)
{
    qemu_set_irq(s->irq, s->irq_latch);
}

static void ether1_chip_irq(void *opaque, int n, int level)
{
    AcornEther1State *s = opaque;

    if (level && !s->int_line) {
        s->irq_latch = true;
    }
    s->int_line = level;
    ether1_update_irq(s);
}

static uint32_t ether1_ram_off(AcornEther1State *s, hwaddr addr)
{
    return ((s->page << 12) | ((addr & 0x1ffc) >> 1)) &
           (ETHER1_RAM_SIZE - 2);
}

static uint64_t ether1_ioc_read(void *opaque, hwaddr addr, unsigned size)
{
    AcornEther1State *s = opaque;
    uint8_t *ram = memory_region_get_ram_ptr(&s->ram);
    uint32_t off;

    if (addr < 0x2000) {
        return s->prom[((addr >> 2) & 0x0f) | (s->int_line ? 0x10 : 0)];
    }
    off = ether1_ram_off(s, addr);
    return lduw_le_p(ram + off);
}

static void ether1_ioc_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    AcornEther1State *s = opaque;
    uint8_t *ram = memory_region_get_ram_ptr(&s->ram);
    /* like all I/O, reads come on data lines 0-15, writes on 16-31 */
    if (size == 4) {
        val >>= 16;
    }
    if (addr >= 0x2000) {
        stw_le_p(ram + ether1_ram_off(s, addr), val);
        return;
    }
    switch (addr & 0x1ffc) {
    case 0x0000:
        s->page = val & 0x0f;
        break;
    case 0x0004:
        s->ctrl = val;
        trace_acorn_ether1_ctrl(val);
        i82586_set_reset(s->chip, val & CTRL_RST);
        /* each write with CA set strobes it, held or not */
        if ((val & CTRL_CA) && !(val & CTRL_RST)) {
            i82586_ca(s->chip);
        }
        if (val & CTRL_ACK) {
            s->irq_latch = false;
            ether1_update_irq(s);
        }
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "ether1: IOC write 0x%04x = 0x%x\n",
                      (unsigned)addr, (unsigned)val);
        break;
    }
}

static const MemoryRegionOps ether1_ioc_ops = {
    .read = ether1_ioc_read,
    .write = ether1_ioc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t ether1_memc_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0xffffffff;
}

static void ether1_memc_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
}

static const MemoryRegionOps ether1_memc_ops = {
    .read = ether1_memc_read,
    .write = ether1_memc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* The PROM as Acorn programmed it, with this card's station address */
static void ether1_make_prom(AcornEther1State *s)
{
    static const uint8_t base[28] = {
        0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0xa4, 0x00, 0x09, 0x48, 0x00,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
    };
    uint32_t chk = 0xffffffff;

    memcpy(s->prom, base, sizeof(base));
    memcpy(&s->prom[9], s->chip->conf.macaddr.a, 6);
    for (int i = 0; i < 28; i++) {
        uint8_t b = s->prom[i];

        for (int j = 0; j < 8; j++) {
            chk = (((b & 1) ^ (chk >> 31)) ? (chk << 1) ^ 0x04c11db7
                                           : chk << 1);
            b >>= 1;
        }
    }
    stl_le_p(&s->prom[28], chk);
}

static void ether1_reset(DeviceState *dev)
{
    AcornEther1State *s = ACORN_ETHER1(dev);

    s->page = 0;
    s->ctrl = 0;
    s->irq_latch = false;
    ether1_update_irq(s);
}

/* The chip's mac and netdev are the card's */
static void ether1_instance_init(Object *obj)
{
    AcornEther1State *s = ACORN_ETHER1(obj);

    s->chip = I82586(object_new(TYPE_I82586));
    object_property_add_child(obj, "i82586", OBJECT(s->chip));
    object_unref(OBJECT(s->chip));
    object_property_add_alias(obj, "mac", OBJECT(s->chip), "mac");
    object_property_add_alias(obj, "netdev", OBJECT(s->chip), "netdev");
}

static void ether1_realize(DeviceState *dev, Error **errp)
{
    AcornEther1State *s = ACORN_ETHER1(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    DeviceState *chip;

    memory_region_init_io(&s->ioc, OBJECT(dev), &ether1_ioc_ops, s,
                          "ether1.ioc", ACORN_PODULE_SPACE);
    memory_region_init_io(&s->memc, OBJECT(dev), &ether1_memc_ops, s,
                          "ether1.memc", ACORN_PODULE_SPACE);
    if (!memory_region_init_ram(&s->ram, OBJECT(dev), "ether1.ram",
                                ETHER1_RAM_SIZE, errp)) {
        return;
    }
    address_space_init(&s->ram_as, &s->ram, "ether1.bus");
    sysbus_init_mmio(sbd, &s->ioc);
    sysbus_init_mmio(sbd, &s->memc);
    sysbus_init_irq(sbd, &s->irq);

    chip = DEVICE(s->chip);
    s->chip->as = &s->ram_as;
    qdev_prop_set_uint32(chip, "addr-mask", ETHER1_RAM_SIZE - 1);
    if (!qdev_realize(chip, NULL, errp)) {
        return;
    }
    ether1_make_prom(s);
    qdev_connect_gpio_out(chip, 0, qemu_allocate_irq(ether1_chip_irq, s, 0));
}

static const VMStateDescription vmstate_ether1 = {
    .name = "acorn-ether1",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(page, AcornEther1State),
        VMSTATE_UINT8(ctrl, AcornEther1State),
        VMSTATE_BOOL(int_line, AcornEther1State),
        VMSTATE_BOOL(irq_latch, AcornEther1State),
        VMSTATE_END_OF_LIST()
    }
};

static void ether1_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ether1_realize;
    device_class_set_legacy_reset(dc, ether1_reset);
    dc->vmsd = &vmstate_ether1;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo ether1_info = {
    .name = TYPE_ACORN_ETHER1,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AcornEther1State),
    .instance_init = ether1_instance_init,
    .class_init = ether1_class_init,
};

static void ether1_register_types(void)
{
    type_register_static(&ether1_info);
}

type_init(ether1_register_types)
