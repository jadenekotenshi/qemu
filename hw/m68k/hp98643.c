/*
 * HP 98643A LANIC Ethernet card (DIO)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * An AM7990 LANCE (QEMU's PCnet core) with 16 KB of RAM on the card: the
 * LANCE reaches only that RAM, and the driver copies frames in and out.
 * After MAME's hp98643.cpp (BSD-3-Clause, Sven Schnelle).
 *
 *   0x0001  ID 0x15 (0x80: remote); a write resets the card
 *   0x0003  control: 0x80 IE, 0x40 interrupt, 0x30 level, 0x08 lock,
 *           0x04 ack, 0x01 revision
 *   0x4000  LANCE RDP, 0x4002 RAP
 *   0x8000  RAM, 16 KB, as the LANCE's addresses 0 to 0x3fff
 *   0xc000  NOVRAM (X2210, 64 x 4): 64 words, data in the low 4 bits;
 *           the kernel tests all of them. Words 4-15 hold the
 *           MAC address, a nibble each, words 30-31 the low byte of the
 *           sum of its 6 bytes. A card reset recalls them
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/m68k/hp300.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "../net/pcnet.h"

OBJECT_DECLARE_SIMPLE_TYPE(HP98643State, HP300_LAN)

#define LAN_ID          0x15
#define SC_REV          0x01
#define SC_ACK          0x04
#define SC_LOCK         0x08
#define SC_IP           0x40
#define SC_IE           0x80

#define LAN_RAM_SIZE    0x4000

struct HP98643State {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    PCNetState lance;
    qemu_irq irq[HP300_IRQ_LEVELS];
    uint8_t level;
    bool remote;
    uint8_t sc;
    bool lance_irq;
    uint8_t novram[64];
    uint8_t ram[LAN_RAM_SIZE];
};

static void lan_update(HP98643State *s)
{
    bool on = (s->sc & SC_IE) && s->lance_irq;

    for (int i = 3; i <= 6; i++) {
        qemu_set_irq(s->irq[i], on && i == s->level);
    }
}

static void lan_lance_irq(void *opaque, int n, int level)
{
    HP98643State *s = opaque;

    s->lance_irq = level;
    lan_update(s);
}

/*
 * The LANCE's DMA. Descriptors go as little-endian words to the PCnet
 * core (do_bswap 0): the card's RAM is big-endian, so swap each word.
 * Frame data with BSWP set is in memory order.
 */
static bool lan_dma_read(void *opaque, hwaddr addr, uint8_t *buf, int len,
                         int do_bswap)
{
    HP98643State *s = HP300_LAN(opaque);

    if (!do_bswap) {
        addr &= ~1;
        len &= ~1;
    }
    for (int i = 0; i < len; i++) {
        buf[i] = s->ram[(addr + i) & (LAN_RAM_SIZE - 1)];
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

static bool lan_dma_write(void *opaque, hwaddr addr, uint8_t *buf, int len,
                          int do_bswap)
{
    HP98643State *s = HP300_LAN(opaque);

    if (!do_bswap) {
        addr &= ~1;
        len &= ~1;
        for (int i = 0; i < len; i += 2) {
            s->ram[(addr + i) & (LAN_RAM_SIZE - 1)] = buf[i + 1];
            s->ram[(addr + i + 1) & (LAN_RAM_SIZE - 1)] = buf[i];
        }
        return true;
    }
    for (int i = 0; i < len; i++) {
        s->ram[(addr + i) & (LAN_RAM_SIZE - 1)] = buf[i];
    }
    return true;
}

static void lan_novram_init(HP98643State *s)
{
    const uint8_t *mac = s->lance.conf.macaddr.a;
    uint8_t sum = 0;

    memset(s->novram, 0, sizeof(s->novram));
    for (int i = 0; i < 6; i++) {
        s->novram[4 + 2 * i] = mac[i] >> 4;
        s->novram[5 + 2 * i] = mac[i] & 15;
        sum += mac[i];
    }
    s->novram[30] = sum >> 4;
    s->novram[31] = sum & 15;
}

/*
 * A reset of the card also recalls the NOVRAM from its EEPROM. The HP-UX 7
 * driver's self-test writes patterns to all 64 words, clears them, resets
 * the card and then checks the MAC address's sum: without the recall the
 * card keeps the test pattern as its address and takes no frames.
 */
static void lan_reset_card(HP98643State *s)
{
    lan_novram_init(s);
    s->sc = SC_REV | ((s->level - 3) << 4);
    pcnet_h_reset(&s->lance);
    lan_update(s);
}

static uint64_t lan_read(void *opaque, hwaddr addr, unsigned size)
{
    HP98643State *s = opaque;

    if (addr >= 0x8000 && addr < 0xc000) {
        uint32_t a = addr & (LAN_RAM_SIZE - 1);

        if (size == 1) {
            return s->ram[a];
        }
        return (s->ram[a] << 8) | s->ram[(a + 1) & (LAN_RAM_SIZE - 1)];
    }
    if (addr >= 0xc000) {
        uint16_t w = 0xfff0 | s->novram[((addr - 0xc000) >> 1) & 63];

        if (size == 1) {
            return (addr & 1) ? (w & 0xff) : (w >> 8);
        }
        return w;
    }
    if (addr >= 0x4000 && addr < 0x4004) {
        uint16_t w;

        s->sc |= SC_ACK;
        w = pcnet_ioport_readw(&s->lance, addr & 2);
        if (size == 1) {
            return (addr & 1) ? (w & 0xff) : (w >> 8);
        }
        return w;
    }
    switch (addr) {
    case 0x00:
    case 0x01:
        return LAN_ID | (s->remote ? 0x80 : 0);
    case 0x02:
    case 0x03:
        return s->sc | (s->lance_irq ? SC_IP : 0);
    }
    return 0xff;
}

static void lan_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HP98643State *s = opaque;

    if (addr >= 0x8000 && addr < 0xc000) {
        uint32_t a = addr & (LAN_RAM_SIZE - 1);

        if (size == 1) {
            s->ram[a] = val;
        } else {
            s->ram[a] = val >> 8;
            s->ram[(a + 1) & (LAN_RAM_SIZE - 1)] = val;
        }
        return;
    }
    if (addr >= 0xc000) {
        if (size == 2 || (addr & 1)) {
            s->novram[((addr - 0xc000) >> 1) & 63] = val & 15;
        }
        return;
    }
    if (addr >= 0x4000 && addr < 0x4004) {
        s->sc |= SC_ACK;
        if (size == 1) {
            /* the LANCE's registers are 16 bits wide: a byte is the low half */
            val &= 0xff;
        }
        pcnet_ioport_writew(&s->lance, addr & 2, val);
        return;
    }
    switch (addr) {
    case 0x00:
    case 0x01:
        lan_reset_card(s);
        break;
    case 0x02:
    case 0x03:
        val &= SC_LOCK | SC_IE;
        if (val & SC_LOCK) {
            val |= SC_ACK;
        }
        s->sc = (s->sc & ~(SC_LOCK | SC_IE | SC_ACK)) | val;
        lan_update(s);
        break;
    }
}

static const MemoryRegionOps lan_ops = {
    .read = lan_read,
    .write = lan_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

static NetClientInfo hp98643_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = pcnet_receive,
    .link_status_changed = pcnet_set_link_status,
};

static void hp98643_reset(DeviceState *dev)
{
    HP98643State *s = HP300_LAN(dev);

    memset(s->ram, 0, sizeof(s->ram));
    lan_reset_card(s);
}

static void hp98643_realize(DeviceState *dev, Error **errp)
{
    HP98643State *s = HP300_LAN(dev);

    if (s->level < 3 || s->level > 6) {
        error_setg(errp, "hp98643: level must be 3 to 6");
        return;
    }
    memory_region_init_io(&s->mr, OBJECT(dev), &lan_ops, s, "hp98643",
                          0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    qdev_init_gpio_out_named(dev, s->irq, "irq", HP300_IRQ_LEVELS);

    s->lance.irq = qemu_allocate_irq(lan_lance_irq, s, 0);
    s->lance.phys_mem_read = lan_dma_read;
    s->lance.phys_mem_write = lan_dma_write;
    s->lance.dma_opaque = dev;
    s->lance.lance_loop = true;
    s->lance.stop_clears_txon = true;
    qemu_macaddr_default_if_unset(&s->lance.conf.macaddr);
    pcnet_common_init(dev, &s->lance, &hp98643_net_info);
    lan_novram_init(s);
}

static const VMStateDescription vmstate_hp98643 = {
    .name = "hp98643",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(lance, HP98643State, 0, vmstate_pcnet, PCNetState),
        VMSTATE_UINT8(sc, HP98643State),
        VMSTATE_BOOL(lance_irq, HP98643State),
        VMSTATE_UINT8_ARRAY(novram, HP98643State, 64),
        VMSTATE_UINT8_ARRAY(ram, HP98643State, LAN_RAM_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static const Property hp98643_properties[] = {
    DEFINE_PROP_UINT8("level", HP98643State, level, 5),
    DEFINE_PROP_BOOL("remote", HP98643State, remote, false),
    DEFINE_NIC_PROPERTIES(HP98643State, lance.conf),
};

static void hp98643_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = hp98643_realize;
    device_class_set_legacy_reset(dc, hp98643_reset);
    device_class_set_props(dc, hp98643_properties);
    dc->vmsd = &vmstate_hp98643;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo hp98643_info = {
    .name = TYPE_HP300_LAN,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(HP98643State),
    .class_init = hp98643_class_init,
};

static void hp98643_register_types(void)
{
    type_register_static(&hp98643_info);
}

type_init(hp98643_register_types)
