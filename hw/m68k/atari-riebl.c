/*
 * Riebl Ethernet card for the VME bus of the Atari TT and Mega STE
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * An Am7990 LANCE (QEMU's PCnet core) with 64 KB of RAM on the card,
 * which the CPU and the LANCE share; the LANCE reaches only that RAM.
 * After Hatari's riebl.c (GPLv2+) and NetBSD's if_le_vme.c. The board
 * maps region 0 at the card's address - 16 in the VME A24 space:
 *
 *   0x00  word  LANCE RDP (data port)
 *   0x02  word  LANCE RAP (address port)
 *   0x10  64 KB the RAM, the LANCE's addresses 0 to 0xffff
 *
 * The RAM has a battery and keeps the card's setup:
 *   0xee8a  long  0x09051990, the battery is good
 *   0xee8e  6     the Ethernet address
 * The card interrupts on VME IRQ 5 (GPIO out "irq"); its vector is the
 * last byte of the RAM, which the driver writes.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/m68k/atari.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "../net/pcnet.h"

OBJECT_DECLARE_SIMPLE_TYPE(AtariRieblState, ATARI_RIEBL)

#define RIEBL_RAM_SIZE      0x10000
#define RIEBL_RAM_OFFSET    0x10
#define RIEBL_MAGIC_ADDR    0xee8a
#define RIEBL_MAC_ADDR      0xee8e
#define RIEBL_IVEC_ADDR     0xffff

struct AtariRieblState {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    PCNetState lance;
    qemu_irq irq;
    uint8_t ram[RIEBL_RAM_SIZE];
};

uint8_t atari_riebl_vector(DeviceState *dev)
{
    return ATARI_RIEBL(dev)->ram[RIEBL_IVEC_ADDR];
}

static void riebl_lance_irq(void *opaque, int n, int level)
{
    AtariRieblState *s = opaque;

    qemu_set_irq(s->irq, level);
}

/*
 * The LANCE's DMA. Descriptors go as little-endian words to the PCnet
 * core (do_bswap 0): the card's RAM is big-endian, so swap each word.
 * Frame data with BSWP set is in memory order.
 */
static bool riebl_dma_read(void *opaque, hwaddr addr, uint8_t *buf, int len,
                           int do_bswap)
{
    AtariRieblState *s = ATARI_RIEBL(opaque);

    if (!do_bswap) {
        addr &= ~1;
        len &= ~1;
    }
    for (int i = 0; i < len; i++) {
        buf[i] = s->ram[(addr + i) & (RIEBL_RAM_SIZE - 1)];
    }
    if (!do_bswap) {
        for (int i = 0; i < len; i += 2) {
            uint8_t t = buf[i];

            buf[i] = buf[i + 1];
            buf[i + 1] = t;
        }
    }
    return true;
}

static bool riebl_dma_write(void *opaque, hwaddr addr, uint8_t *buf, int len,
                            int do_bswap)
{
    AtariRieblState *s = ATARI_RIEBL(opaque);

    if (!do_bswap) {
        addr &= ~1;
        len &= ~1;
        for (int i = 0; i < len; i += 2) {
            s->ram[(addr + i) & (RIEBL_RAM_SIZE - 1)] = buf[i + 1];
            s->ram[(addr + i + 1) & (RIEBL_RAM_SIZE - 1)] = buf[i];
        }
        return true;
    }
    for (int i = 0; i < len; i++) {
        s->ram[(addr + i) & (RIEBL_RAM_SIZE - 1)] = buf[i];
    }
    return true;
}

static void riebl_setup(AtariRieblState *s)
{
    static const uint8_t magic[4] = { 0x09, 0x05, 0x19, 0x90 };

    memcpy(&s->ram[RIEBL_MAGIC_ADDR], magic, 4);
    memcpy(&s->ram[RIEBL_MAC_ADDR], s->lance.conf.macaddr.a, 6);
}

static uint64_t riebl_read(void *opaque, hwaddr addr, unsigned size)
{
    AtariRieblState *s = opaque;
    uint64_t v = 0;

    if (addr >= RIEBL_RAM_OFFSET) {
        uint32_t a = addr - RIEBL_RAM_OFFSET;

        for (unsigned i = 0; i < size; i++) {
            v = (v << 8) | s->ram[(a + i) & (RIEBL_RAM_SIZE - 1)];
        }
        return v;
    }
    if (addr < 4) {
        uint16_t w = pcnet_ioport_readw(&s->lance, addr & 2);

        if (size == 1) {
            return (addr & 1) ? (w & 0xff) : (w >> 8);
        }
        return w;
    }
    return size == 1 ? 0xff : 0xffff;
}

static void riebl_write(void *opaque, hwaddr addr, uint64_t val,
                        unsigned size)
{
    AtariRieblState *s = opaque;

    if (addr >= RIEBL_RAM_OFFSET) {
        uint32_t a = addr - RIEBL_RAM_OFFSET;

        for (unsigned i = 0; i < size; i++) {
            s->ram[(a + i) & (RIEBL_RAM_SIZE - 1)] =
                val >> (8 * (size - 1 - i));
        }
        return;
    }
    if (addr < 4) {
        if (size == 1) {
            /* the LANCE's registers are 16 bits wide: a byte is the low half */
            val &= 0xff;
        }
        pcnet_ioport_writew(&s->lance, addr & 2, val);
    }
}

static const MemoryRegionOps riebl_ops = {
    .read = riebl_read,
    .write = riebl_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

static NetClientInfo riebl_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = pcnet_receive,
    .link_status_changed = pcnet_set_link_status,
};

static void riebl_reset(DeviceState *dev)
{
    AtariRieblState *s = ATARI_RIEBL(dev);

    pcnet_h_reset(&s->lance);
    riebl_setup(s);
}

static void riebl_realize(DeviceState *dev, Error **errp)
{
    AtariRieblState *s = ATARI_RIEBL(dev);

    memory_region_init_io(&s->mr, OBJECT(dev), &riebl_ops, s, "atari-riebl",
                          RIEBL_RAM_OFFSET + RIEBL_RAM_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    qdev_init_gpio_out_named(dev, &s->irq, "irq", 1);

    s->lance.irq = qemu_allocate_irq(riebl_lance_irq, s, 0);
    s->lance.phys_mem_read = riebl_dma_read;
    s->lance.phys_mem_write = riebl_dma_write;
    s->lance.dma_opaque = dev;
    s->lance.lance_loop = true;
    s->lance.stop_clears_txon = true;
    s->lance.stop_wins = true;
    qemu_macaddr_default_if_unset(&s->lance.conf.macaddr);
    /* 00:00:36 is Atari's, 04 the Riebl cards' */
    s->lance.conf.macaddr.a[0] = 0x00;
    s->lance.conf.macaddr.a[1] = 0x00;
    s->lance.conf.macaddr.a[2] = 0x36;
    pcnet_common_init(dev, &s->lance, &riebl_net_info);
    memset(s->ram, 0, sizeof(s->ram));
    riebl_setup(s);
}

static const VMStateDescription vmstate_riebl = {
    .name = "atari-riebl",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(lance, AtariRieblState, 0, vmstate_pcnet, PCNetState),
        VMSTATE_UINT8_ARRAY(ram, AtariRieblState, RIEBL_RAM_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static const Property riebl_properties[] = {
    DEFINE_NIC_PROPERTIES(AtariRieblState, lance.conf),
};

static void riebl_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = riebl_realize;
    device_class_set_legacy_reset(dc, riebl_reset);
    device_class_set_props(dc, riebl_properties);
    dc->vmsd = &vmstate_riebl;
    dc->desc = "Riebl VME Ethernet card (Am7990)";
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo riebl_info = {
    .name = TYPE_ATARI_RIEBL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AtariRieblState),
    .class_init = riebl_class_init,
};

static void riebl_register_types(void)
{
    type_register_static(&riebl_info);
}

type_init(riebl_register_types)
