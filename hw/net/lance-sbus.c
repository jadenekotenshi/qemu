/*
 * SBus card with an Am7990 Lance and 128 KB of buffer memory, the Ethernet
 * half of Sun's SBE/S and FSBE/S. The Lance only sees that memory ("lebuffer"),
 * so there is no DMA engine: the driver copies the packets.
 *
 *   -device sun-le-sbus,netdev=n1
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "hw/core/qdev-properties.h"
#include "hw/sbus/sbus_card.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "pcnet.h"
#include "qom/object.h"

#define TYPE_SUN_LE_SBUS "sun-le-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(SunLEState, SUN_LE_SBUS)

#define BUFFER_OFF          0x40000
#define BUFFER_SIZE         0x20000
#define LANCE_OFF           0x60000
#define LANCE_SIZE          4
#define LANCE_RAP           2
#define LANCE_LEVEL         4

struct SunLEState {
    SBusCard parent_obj;

    PCNetState lance;
    MemoryRegion buffer;
};

/* the Lance's bus is byte swapped, except for packet data */
static bool sun_le_mem_read(void *opaque, hwaddr addr, uint8_t *buf, int len,
                            int do_bswap)
{
    SunLEState *s = SUN_LE_SBUS(opaque);
    const uint8_t *ram = memory_region_get_ram_ptr(&s->buffer);

    if (!do_bswap) {
        addr &= ~1;
        len &= ~1;
    }
    for (int i = 0; i < len; i++) {
        buf[do_bswap ? i : i ^ 1] = ram[(addr + i) & (BUFFER_SIZE - 1)];
    }
    return true;
}

static bool sun_le_mem_write(void *opaque, hwaddr addr, uint8_t *buf, int len,
                             int do_bswap)
{
    SunLEState *s = SUN_LE_SBUS(opaque);
    uint8_t *ram = memory_region_get_ram_ptr(&s->buffer);

    if (!do_bswap) {
        addr &= ~1;
        len &= ~1;
    }
    for (int i = 0; i < len; i++) {
        ram[(addr + i) & (BUFFER_SIZE - 1)] = buf[do_bswap ? i : i ^ 1];
    }
    return true;
}

static uint64_t sun_le_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    SunLEState *s = opaque;

    return pcnet_ioport_readw(&s->lance, addr) & 0xffff;
}

static void sun_le_regs_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    SunLEState *s = opaque;

    /* the Am7990 has four CSRs */
    pcnet_ioport_writew(&s->lance, addr, addr == LANCE_RAP ? val & 3 : val);
}

static const MemoryRegionOps sun_le_regs_ops = {
    .read = sun_le_regs_read,
    .write = sun_le_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 2,
    .valid.max_access_size = 2,
};

static NetClientInfo net_sun_le_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = pcnet_receive,
    .link_status_changed = pcnet_set_link_status,
};

static void sun_le_realize(SBusCard *card, Error **errp)
{
    SunLEState *s = SUN_LE_SBUS(card);
    PCNetState *lance = &s->lance;
    g_autofree char *name = g_strdup_printf("sun-le-sbus.buffer%u",
                                            card->slot);
    static const uint32_t buffer[1][2] = { { BUFFER_OFF, BUFFER_SIZE } };
    static const uint32_t regs[1][2] = { { LANCE_OFF, LANCE_SIZE } };

    if (!memory_region_init_ram(&s->buffer, OBJECT(card), name, BUFFER_SIZE,
                                errp)) {
        return;
    }
    memory_region_add_subregion(&card->slot_mr, BUFFER_OFF, &s->buffer);
    memory_region_init_io(&lance->mmio, OBJECT(card), &sun_le_regs_ops, s,
                          "sun-le-sbus.regs", LANCE_SIZE);
    memory_region_add_subregion(&card->slot_mr, LANCE_OFF, &lance->mmio);

    lance->irq = sbus_card_irq_in(card, 0, LANCE_LEVEL);
    lance->phys_mem_read = sun_le_mem_read;
    lance->phys_mem_write = sun_le_mem_write;
    lance->dma_opaque = DEVICE(card);
    lance->lance_compat = true;
    lance->am7990 = true;
    pcnet_common_init(DEVICE(card), lance, &net_sun_le_info);

    sbus_fcode_name(card, "lebuffer");
    sbus_fcode_reg(card, buffer, ARRAY_SIZE(buffer));
    sbus_fcode_int(card, "burst-sizes", 0x3f);
    sbus_fcode_child(card);
    sbus_fcode_name(card, "le");
    sbus_fcode_str(card, "device_type", "network");
    sbus_fcode_reg(card, regs, ARRAY_SIZE(regs));
    sbus_fcode_interrupts(card, LANCE_LEVEL);
    sbus_fcode_int(card, "busmaster-regval", 7);
    sbus_fcode_int(card, "address-bits", 48);
    sbus_fcode_int(card, "max-frame-size", 0x5ee);
    sbus_fcode_bytes(card, "local-mac-address", lance->conf.macaddr.a, 6);
    sbus_fcode_end_child(card);
}

static void sun_le_reset(DeviceState *dev)
{
    pcnet_h_reset(&SUN_LE_SBUS(dev)->lance);
}

static const Property sun_le_properties[] = {
    DEFINE_NIC_PROPERTIES(SunLEState, lance.conf),
};

static const VMStateDescription vmstate_sun_le = {
    .name = TYPE_SUN_LE_SBUS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(parent_obj.lines, SunLEState, SBUS_LEVELS + 1),
        VMSTATE_STRUCT(lance, SunLEState, 0, vmstate_pcnet, PCNetState),
        VMSTATE_END_OF_LIST()
    }
};

static void sun_le_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    SBUS_CARD_CLASS(klass)->card_realize = sun_le_realize;
    dc->vmsd = &vmstate_sun_le;
    device_class_set_legacy_reset(dc, sun_le_reset);
    device_class_set_props(dc, sun_le_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    dc->desc = "SBus Lance Ethernet with a buffer";
}

static const TypeInfo sun_le_types[] = {
    {
        .name          = TYPE_SUN_LE_SBUS,
        .parent        = TYPE_SBUS_CARD,
        .instance_size = sizeof(SunLEState),
        .class_init    = sun_le_class_init,
    },
};

DEFINE_TYPES(sun_le_types)
