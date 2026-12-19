/*
 * Acorn AEH54 Ethernet expansion card ("Ether3", made by Atomwide), for
 * the Archimedes and the Risc PC.
 *
 * A SEEQ 8005 on a 16-bit bus, and a 128 KB ROM: the expansion card
 * header and RISC OS's Ether3 driver.
 *
 * IOC space:
 *   read:  the ROM, a byte a word, in 4 KB pages
 *   write: the ROM page (0 to 31)
 * MEMC space:
 *   the SEEQ 8005's registers, its A1-A3 on address lines 6-8, 16 bits
 *   wide; a byte written goes to both halves (drivers find the bus width
 *   that way)
 *
 * The card's station address is in the ROM, in the description string
 * "Acorn Ether3 (00:02:07:00:da:98)", where drivers read it: the card
 * writes the MAC address given to QEMU there.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: Linux (drivers/net/ethernet/seeq/ether3.c), Arculator's
 * model and MAME (ether3.cpp).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/acorn.h"
#include "hw/net/seeq8005.h"
#include "migration/vmstate.h"

#define ETHER3_ROM_SIZE (128 * KiB)

OBJECT_DECLARE_SIMPLE_TYPE(AcornEther3State, ACORN_ETHER3)

struct AcornEther3State {
    SysBusDevice parent_obj;

    MemoryRegion ioc, memc;
    qemu_irq irq;
    SEEQ8005State *chip;
    char *romfile;
    uint8_t *rom;
    uint8_t page;
    uint8_t write_shift;    /* where 32-bit writes carry the data */
};

static uint64_t ether3_ioc_read(void *opaque, hwaddr addr, unsigned size)
{
    AcornEther3State *s = opaque;

    return s->rom[((addr >> 2) & 0xfff) | (s->page << 12)];
}

static void ether3_ioc_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    AcornEther3State *s = opaque;

    if (size == 4) {
        val >>= s->write_shift;
    }
    s->page = val & 0x1f;
}

static const MemoryRegionOps ether3_ioc_ops = {
    .read = ether3_ioc_read,
    .write = ether3_ioc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t ether3_memc_read(void *opaque, hwaddr addr, unsigned size)
{
    AcornEther3State *s = opaque;
    uint16_t val = seeq8005_read(s->chip, (addr >> 6) & 7);

    if (size == 1) {
        return (addr & 4) ? val >> 8 : val & 0xff;
    }
    return val;
}

static void ether3_memc_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    AcornEther3State *s = opaque;

    if (size == 1) {
        val = (val & 0xff) * 0x0101;
    } else if (size == 4) {
        val >>= s->write_shift;
    }
    seeq8005_write(s->chip, (addr >> 6) & 7, val);
}

static const MemoryRegionOps ether3_memc_ops = {
    .read = ether3_memc_read,
    .write = ether3_memc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void ether3_chip_irq(void *opaque, int n, int level)
{
    AcornEther3State *s = opaque;

    qemu_set_irq(s->irq, level);
}

/* Write the station address into the ROM's "(xx:xx:xx:xx:xx:xx)" */
static void ether3_set_rom_mac(AcornEther3State *s)
{
    const uint8_t *mac = s->chip->conf.macaddr.a;
    char text[19];

    for (unsigned i = 0; i + 19 <= 0x200; i++) {
        uint8_t *p = s->rom + i;

        if (p[0] == '(' && p[18] == ')' && p[3] == ':' && p[6] == ':' &&
            p[9] == ':' && p[12] == ':' && p[15] == ':') {
            snprintf(text, sizeof(text), "(%02x:%02x:%02x:%02x:%02x:%02x",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
            memcpy(p, text, 18);
            return;
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR,
                  "ether3: no station address in the ROM to set\n");
}

static void ether3_reset(DeviceState *dev)
{
    AcornEther3State *s = ACORN_ETHER3(dev);

    s->page = 0;
    /* the chip is not on a bus, so the card resets it */
    device_cold_reset(DEVICE(s->chip));
}

/* The chip's mac and netdev are the card's */
static void ether3_instance_init(Object *obj)
{
    AcornEther3State *s = ACORN_ETHER3(obj);

    s->chip = SEEQ8005(object_new(TYPE_SEEQ8005));
    object_property_add_child(obj, "seeq8005", OBJECT(s->chip));
    object_unref(OBJECT(s->chip));
    object_property_add_alias(obj, "mac", OBJECT(s->chip), "mac");
    object_property_add_alias(obj, "netdev", OBJECT(s->chip), "netdev");
}

static void ether3_realize(DeviceState *dev, Error **errp)
{
    AcornEther3State *s = ACORN_ETHER3(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    g_autofree char *filename = NULL;
    g_autofree uint8_t *data = NULL;
    gsize size = 0;

    filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, s->romfile);
    if (!filename ||
        !g_file_get_contents(filename, (char **)&data, &size, NULL)) {
        error_setg(errp, "ether3: cannot load the card's ROM '%s'",
                   s->romfile);
        return;
    }
    s->rom = g_malloc0(ETHER3_ROM_SIZE);
    memcpy(s->rom, data, MIN(size, ETHER3_ROM_SIZE));

    if (!qdev_realize(DEVICE(s->chip), NULL, errp)) {
        return;
    }
    ether3_set_rom_mac(s);
    qdev_connect_gpio_out(DEVICE(s->chip), 0,
                          qemu_allocate_irq(ether3_chip_irq, s, 0));

    memory_region_init_io(&s->ioc, OBJECT(dev), &ether3_ioc_ops, s,
                          "ether3.ioc", ACORN_PODULE_SPACE);
    memory_region_init_io(&s->memc, OBJECT(dev), &ether3_memc_ops, s,
                          "ether3.memc", ACORN_PODULE_SPACE);
    sysbus_init_mmio(sbd, &s->ioc);
    sysbus_init_mmio(sbd, &s->memc);
    sysbus_init_irq(sbd, &s->irq);
}

static void ether3_unrealize(DeviceState *dev)
{
    AcornEther3State *s = ACORN_ETHER3(dev);

    g_free(s->rom);
}

/* A saved state is the guest's to shape: keep its indices in range */
static int ether3_post_load(void *opaque, int version_id)
{
    AcornEther3State *s = opaque;

    if (s->page >= ETHER3_ROM_SIZE / 4096) {
        return -EINVAL;
    }

    return 0;
}

static const VMStateDescription vmstate_ether3 = {
    .name = "acorn-ether3",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ether3_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(page, AcornEther3State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ether3_properties[] = {
    DEFINE_PROP_STRING("romfile", AcornEther3State, romfile),
    /* expansion cards take 32-bit writes from data lines 16-31 */
    DEFINE_PROP_UINT8("write-shift", AcornEther3State, write_shift, 16),
};

static void ether3_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ether3_realize;
    dc->unrealize = ether3_unrealize;
    device_class_set_legacy_reset(dc, ether3_reset);
    dc->vmsd = &vmstate_ether3;
    device_class_set_props(dc, ether3_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo ether3_info = {
    .name = TYPE_ACORN_ETHER3,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AcornEther3State),
    .instance_init = ether3_instance_init,
    .class_init = ether3_class_init,
};

static void ether3_register_types(void)
{
    type_register_static(&ether3_info);
}

type_init(ether3_register_types)
