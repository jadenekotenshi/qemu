/*
 * EtherNEC: an NE2000 on the Atari cartridge port
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or
 * (at your option) any later version. See the COPYING file in the
 * top-level directory.
 *
 * The cartridge port has no write line and no interrupt line, so the
 * card works like this (Hatari's netusbee.c is the model):
 *
 * - A register read is a read in /ROM4, 0xfa0000 + reg * 512.
 * - A register write is a read in /ROM3, 0xfb0000 + reg * 512, with the
 *   data byte in address lines A1-A8.
 * - The chip's data lines are on D8-D15: only the even byte of a read
 *   holds its value. A word read is one bus cycle: the chip sees it once.
 * - The drivers poll the chip (STinG ENEC.STX, MiNTNet ethernec.xif).
 *
 * The NetUSBee has the same Ethernet part at the same addresses.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "qom/object.h"
#include "ne2000.h"
#include "hw/net/atari-ethernec.h"

OBJECT_DECLARE_SIMPLE_TYPE(AtariEthernecState, ATARI_ETHERNEC)

#define ENEC_SIZE       (128 * KiB)     /* the whole cartridge port */
#define ENEC_READ       0x00000         /* /ROM4 */
#define ENEC_WRITE      0x10000         /* /ROM3 */
#define ENEC_SPAN       (32 * 512)      /* 32 registers, 512 bytes apart */

struct AtariEthernecState {
    SysBusDevice parent_obj;

    MemoryRegion cart;
    NE2000State ne2000;
};

/*
 * The chip's ports are called directly: a dispatch through its own
 * MemoryRegion from here would be a re-entrant access to this device.
 */
static uint8_t enec_chip_read(AtariEthernecState *s, unsigned reg)
{
    if (reg < 0x10) {
        return ne2000_ioport_read(&s->ne2000, reg);
    } else if (reg == 0x10) {
        return ne2000_asic_ioport_read(&s->ne2000, reg);
    } else if (reg == 0x1f) {
        return ne2000_reset_ioport_read(&s->ne2000, reg);
    }
    return 0xff;
}

static void enec_chip_write(AtariEthernecState *s, unsigned reg, uint8_t v)
{
    if (reg < 0x10) {
        ne2000_ioport_write(&s->ne2000, reg, v);
    } else if (reg == 0x10) {
        ne2000_asic_ioport_write(&s->ne2000, reg, v);
    }
}

/*
 * One bus cycle of 1 or 2 bytes. The chip answers on the even byte; a read
 * of an odd byte alone is the second half of a cycle and does not touch it.
 */
static uint64_t enec_read(void *opaque, hwaddr addr, unsigned size)
{
    AtariEthernecState *s = opaque;
    uint8_t v = 0xff;

    if (size == 1 && (addr & 1)) {
        return 0xff;
    }
    if (addr >= ENEC_READ && addr < ENEC_READ + ENEC_SPAN) {
        v = enec_chip_read(s, (addr - ENEC_READ) >> 9);
    } else if (addr >= ENEC_WRITE && addr < ENEC_WRITE + ENEC_SPAN) {
        hwaddr off = addr - ENEC_WRITE;

        enec_chip_write(s, off >> 9, (off >> 1) & 0xff);
    }
    return size == 2 ? (v << 8) | 0xff : v;
}

static void enec_write(void *opaque, hwaddr addr, uint64_t val,
                       unsigned size)
{
    /* the cartridge port has no write line */
}

static const MemoryRegionOps enec_ops = {
    .read = enec_read,
    .write = enec_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 2,
    },
};

static NetClientInfo net_enec_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = ne2000_receive,
};

static void enec_reset(DeviceState *dev)
{
    ne2000_reset(&ATARI_ETHERNEC(dev)->ne2000);
}

static void enec_realize(DeviceState *dev, Error **errp)
{
    AtariEthernecState *s = ATARI_ETHERNEC(dev);
    NE2000State *ne = &s->ne2000;

    memory_region_init_io(&s->cart, OBJECT(dev), &enec_ops, s,
                          "atari-ethernec", ENEC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->cart);

    qemu_macaddr_default_if_unset(&ne->c.macaddr);
    ne2000_reset(ne);
    ne->nic = qemu_new_nic(&net_enec_info, &ne->c,
                           object_get_typename(OBJECT(dev)), dev->id,
                           &dev->mem_reentrancy_guard, ne);
    qemu_format_nic_info_str(qemu_get_queue(ne->nic), ne->c.macaddr.a);
}

static const VMStateDescription vmstate_enec = {
    .name = TYPE_ATARI_ETHERNEC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(ne2000, AtariEthernecState, 0, vmstate_ne2000,
                       NE2000State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property enec_properties[] = {
    DEFINE_NIC_PROPERTIES(AtariEthernecState, ne2000.c),
    DEFINE_PROP_BOOL("dp8390-rx", AtariEthernecState, ne2000.dp8390_rx, true),
};

static void enec_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = enec_realize;
    dc->desc = "EtherNEC (NE2000 on the Atari cartridge port)";
    device_class_set_legacy_reset(dc, enec_reset);
    device_class_set_props(dc, enec_properties);
    dc->vmsd = &vmstate_enec;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo enec_info = {
    .name = TYPE_ATARI_ETHERNEC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AtariEthernecState),
    .class_init = enec_class_init,
};

static void enec_register_types(void)
{
    type_register_static(&enec_info);
}

type_init(enec_register_types)
