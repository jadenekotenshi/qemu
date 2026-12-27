/*
 * Sun Quad Ethernet Controller SBus card (SQEC, 501-2062): the QEC, a DMA
 * engine with 64 KB of buffer memory, and four 10 Mbit/s channels, each an
 * AMD Am79C940 MACE.
 *
 *   -device sun-qe-sbus,netdev0=n1,netdev1=n2,netdev2=n3,netdev3=n4
 *
 * The packets go straight from and to the descriptor rings in main memory;
 * the buffer memory is there, but its pointers do nothing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/qdev-properties.h"
#include "hw/sbus/sbus_card.h"
#include "migration/vmstate.h"
#include "net/checksum.h"
#include "net/eth.h"
#include "net/net.h"
#include "qom/object.h"
#include "system/dma.h"
#include <zlib.h>

#define TYPE_SUN_QE_SBUS "sun-qe-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(SunQECState, SUN_QE_SBUS)

#define QE_CHANNELS         4
#define QEC_LEVEL           4

/* the card */
#define QEC_REGS_OFF        0x20000
#define QEC_REGS_SIZE       0x18
#define QEC_MEM_OFF         0x40000
#define QEC_MEM_SIZE        0x10000
#define QE_CREGS_OFF(n)     (0x80000 + (n) * 0x10000)
#define QE_CREGS_SIZE       0x38
#define QE_MACE_OFF(n)      (QE_CREGS_OFF(n) + 0x8000)
#define QE_MACE_SIZE        0x20

/* the QEC's global registers */
#define QEC_CTRL            0
#define   QEC_CTRL_MODE     0xf0000000
#define   QEC_CTRL_MACE     0x40000000
#define   QEC_CTRL_RESET    0x00000001
#define QEC_STAT            1
#define   QEC_STAT_TX       8
#define   QEC_STAT_RX       4
#define   QEC_STAT_MACE     2
#define   QEC_STAT_ERROR    1

/* the registers of a channel */
#define QE_CTRL             0
#define   QE_CTRL_RXOFF     0x00000004
#define   QE_CTRL_RESET     0x00000002
#define   QE_CTRL_TWAKEUP   0x00000001
#define QE_STAT             1
#define   QE_STAT_TXIRQ     0x00200000
#define   QE_STAT_RXIRQ     0x00000020
#define   QE_STAT_RXSMALL   0x00000008
#define QE_RXDS             2
#define QE_TXDS             3
#define QE_RIMASK           4
#define QE_TIMASK           5
#define QE_QMASK            6

/* descriptors: flags and address, in rings of 256 */
#define QE_RING_SIZE        (256 * 8)
#define QE_XD_OWN           0x80000000
#define QE_XD_EOP           0x20000000
#define QE_XD_LENGTH        0x00001fff

/* the MACE */
#define MACE_XMTFC          0x02
#define MACE_XMTFS          0x03
#define   MACE_XMTFS_VALID  0x80
#define MACE_IR             0x08
#define MACE_BIUCC          0x0b
#define   MACE_BIUCC_RESET  0x01
#define MACE_FIFOCC         0x0c
#define   MACE_FIFOCC_WU    0x0c
#define MACE_MACCC          0x0d
#define   MACE_MACCC_PROM   0x80
#define   MACE_MACCC_DRCVPA 0x08
#define   MACE_MACCC_DRCVBC 0x04
#define   MACE_MACCC_ENXMT  0x02
#define   MACE_MACCC_ENRCV  0x01
#define MACE_PHYCC          0x0f
#define   MACE_PHYCC_LNKFL  0x80
#define MACE_CHIPID1        0x10
#define MACE_CHIPID2        0x11
#define MACE_IAC            0x12
#define   MACE_IAC_ADDRCHG  0x80
#define   MACE_IAC_PHYADDR  0x04
#define   MACE_IAC_LOGADDR  0x02
#define MACE_LADRF          0x14
#define MACE_PADR           0x15

/* how often to look for a free receive descriptor: nothing announces one */
#define QE_RX_RETRY_NS      (500 * 1000)

typedef struct SunQEChannel {
    SunQECState *qec;
    unsigned index;
    NICState *nic;
    NICConf conf;
    QEMUTimer *rx_retry;
    MemoryRegion cregs_mr;
    MemoryRegion mace_mr;

    uint32_t cregs[QE_CREGS_SIZE / 4];
    uint8_t mace[QE_MACE_SIZE];
    uint8_t padr[6];
    uint8_t ladrf[8];
    uint8_t addr_index;
} SunQEChannel;

struct SunQECState {
    SBusCard parent_obj;

    MemoryRegion regs_mr;
    MemoryRegion mem;
    uint32_t regs[QEC_REGS_SIZE / 4];
    SunQEChannel ch[QE_CHANNELS];
};

/* what the channel shows in its four bits of the QEC's status */
static uint32_t sun_qe_pending(SunQEChannel *c)
{
    uint32_t stat = c->cregs[QE_STAT], bits = 0;

    if ((stat & QE_STAT_TXIRQ) && !(c->cregs[QE_TIMASK] & 1)) {
        bits |= QEC_STAT_TX;
    }
    if ((stat & QE_STAT_RXIRQ) && !(c->cregs[QE_RIMASK] & 1)) {
        bits |= QEC_STAT_RX;
    }
    if (stat & QE_STAT_RXSMALL & ~c->cregs[QE_QMASK]) {
        bits |= QEC_STAT_ERROR;
    }
    return bits;
}

static void sun_qe_update_irq(SunQEChannel *c)
{
    sbus_card_set_irq(SBUS_CARD(c->qec), c->index, QEC_LEVEL,
                      sun_qe_pending(c) != 0);
}

static bool sun_qe_xd_read(SunQEChannel *c, uint32_t ptr, uint32_t *flags,
                           uint32_t *addr)
{
    uint32_t xd[2];

    if (dma_memory_read(&SBUS_CARD(c->qec)->dma_as, ptr, xd, sizeof(xd),
                        MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "sun-qe: descriptor at 0x%08x is not readable\n", ptr);
        return false;
    }
    *flags = be32_to_cpu(xd[0]);
    *addr = be32_to_cpu(xd[1]);
    return true;
}

/* hand the descriptor back and go to the next one */
static void sun_qe_xd_done(SunQEChannel *c, unsigned reg, uint32_t flags)
{
    uint32_t ptr = c->cregs[reg];

    stl_be_dma(&SBUS_CARD(c->qec)->dma_as, ptr, flags,
               MEMTXATTRS_UNSPECIFIED);
    c->cregs[reg] = (ptr & ~(QE_RING_SIZE - 1)) |
                    ((ptr + 8) & (QE_RING_SIZE - 1));
}

static void sun_qe_transmit(SunQEChannel *c)
{
    AddressSpace *as = &SBUS_CARD(c->qec)->dma_as;
    uint8_t buf[2048];
    size_t len = 0;
    bool sent = false;

    if (!(c->mace[MACE_MACCC] & MACE_MACCC_ENXMT)) {
        return;
    }
    for (int i = 0; i < QE_RING_SIZE / 8; i++) {
        uint32_t flags, addr, n;

        if (!sun_qe_xd_read(c, c->cregs[QE_TXDS], &flags, &addr) ||
            !(flags & QE_XD_OWN)) {
            break;
        }
        n = MIN(flags & QE_XD_LENGTH, sizeof(buf) - len);
        dma_memory_read(as, addr, buf + len, n, MEMTXATTRS_UNSPECIFIED);
        len += n;
        sun_qe_xd_done(c, QE_TXDS, flags & ~QE_XD_OWN);
        if (flags & QE_XD_EOP) {
            if (len < ETH_ZLEN) {
                memset(buf + len, 0, ETH_ZLEN - len);
                len = ETH_ZLEN;
            }
            qemu_send_packet(qemu_get_queue(c->nic), buf, len);
            len = 0;
            sent = true;
        }
    }
    if (sent) {
        c->mace[MACE_XMTFS] = MACE_XMTFS_VALID;
        c->cregs[QE_STAT] |= QE_STAT_TXIRQ;
        sun_qe_update_irq(c);
    }
}

static bool sun_qe_can_receive(NetClientState *nc)
{
    SunQEChannel *c = qemu_get_nic_opaque(nc);

    return (c->mace[MACE_MACCC] & MACE_MACCC_ENRCV) &&
           !(c->cregs[QE_CTRL] & QE_CTRL_RXOFF);
}

static bool sun_qe_wants(SunQEChannel *c, const uint8_t *buf)
{
    uint8_t maccc = c->mace[MACE_MACCC];
    unsigned bit;

    if (maccc & MACE_MACCC_PROM) {
        return true;
    }
    if (is_broadcast_ether_addr(buf)) {
        return !(maccc & MACE_MACCC_DRCVBC);
    }
    if (is_multicast_ether_addr(buf)) {
        bit = net_crc32_le(buf, 6) >> 26;
        return c->ladrf[bit >> 3] & (1 << (bit & 7));
    }
    return !(maccc & MACE_MACCC_DRCVPA) && !memcmp(buf, c->padr, 6);
}

static ssize_t sun_qe_receive(NetClientState *nc, const uint8_t *buf,
                              size_t size)
{
    SunQEChannel *c = qemu_get_nic_opaque(nc);
    AddressSpace *as = &SBUS_CARD(c->qec)->dma_as;
    uint32_t flags, addr;
    uint8_t frame[2048];
    size_t len = MAX(size, ETH_ZLEN);

    if (size < 14 || len + 4 > sizeof(frame) || !sun_qe_wants(c, buf)) {
        return size;
    }
    if (!sun_qe_xd_read(c, c->cregs[QE_RXDS], &flags, &addr)) {
        return size;
    }
    if (!(flags & QE_XD_OWN)) {
        timer_mod(c->rx_retry, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  QE_RX_RETRY_NS);
        return 0;
    }
    if (len + 4 > (flags & QE_XD_LENGTH)) {
        c->cregs[QE_STAT] |= QE_STAT_RXSMALL;
        sun_qe_update_irq(c);
        return size;
    }

    memcpy(frame, buf, size);
    memset(frame + size, 0, len - size);
    stl_le_p(frame + len, crc32(0, frame, len));
    len += 4;
    dma_memory_write(as, addr, frame, len, MEMTXATTRS_UNSPECIFIED);
    sun_qe_xd_done(c, QE_RXDS, len);
    c->cregs[QE_STAT] |= QE_STAT_RXIRQ;
    sun_qe_update_irq(c);
    return size;
}

static void sun_qe_rx_retry(void *opaque)
{
    SunQEChannel *c = opaque;

    qemu_flush_queued_packets(qemu_get_queue(c->nic));
}

static void sun_qe_link_status(NetClientState *nc)
{
    SunQEChannel *c = qemu_get_nic_opaque(nc);

    if (nc->link_down) {
        c->mace[MACE_PHYCC] |= MACE_PHYCC_LNKFL;
    } else {
        c->mace[MACE_PHYCC] &= ~MACE_PHYCC_LNKFL;
    }
}

static void sun_qe_mace_reset(SunQEChannel *c)
{
    memset(c->mace, 0, sizeof(c->mace));
    c->mace[MACE_CHIPID1] = 0x40;
    c->mace[MACE_CHIPID2] = 0x39;
    c->addr_index = 0;
    if (c->nic) {
        sun_qe_link_status(qemu_get_queue(c->nic));
    }
}

static void sun_qe_channel_reset(SunQEChannel *c)
{
    memset(c->cregs, 0, sizeof(c->cregs));
    timer_del(c->rx_retry);
    sun_qe_update_irq(c);
}

static uint64_t sun_qe_mace_read(void *opaque, hwaddr addr, unsigned size)
{
    SunQEChannel *c = opaque;
    uint8_t val = c->mace[addr];

    switch (addr) {
    case MACE_XMTFS:
    case MACE_IR:
        c->mace[addr] = 0;
        break;
    case MACE_PADR:
        val = c->padr[c->addr_index++ % sizeof(c->padr)];
        break;
    case MACE_LADRF:
        val = c->ladrf[c->addr_index++ % sizeof(c->ladrf)];
        break;
    }
    return val;
}

static void sun_qe_mace_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    SunQEChannel *c = opaque;

    switch (addr) {
    case MACE_BIUCC:
        if (val & MACE_BIUCC_RESET) {
            sun_qe_mace_reset(c);
        } else {
            c->mace[addr] = val;
        }
        break;
    case MACE_FIFOCC:
        /* the watermark updates take effect at once */
        c->mace[addr] = val & ~MACE_FIFOCC_WU;
        break;
    case MACE_IAC:
        c->mace[addr] = val & ~MACE_IAC_ADDRCHG;
        c->addr_index = 0;
        break;
    case MACE_PADR:
        c->padr[c->addr_index++ % sizeof(c->padr)] = val;
        break;
    case MACE_LADRF:
        c->ladrf[c->addr_index++ % sizeof(c->ladrf)] = val;
        break;
    case MACE_PHYCC:
        c->mace[addr] = (val & ~MACE_PHYCC_LNKFL) |
                        (c->mace[addr] & MACE_PHYCC_LNKFL);
        break;
    case MACE_MACCC:
        c->mace[addr] = val;
        if (val & MACE_MACCC_ENRCV) {
            qemu_flush_queued_packets(qemu_get_queue(c->nic));
        }
        break;
    case MACE_XMTFS:
    case MACE_IR:
    case MACE_CHIPID1:
    case MACE_CHIPID2:
        break;
    default:
        c->mace[addr] = val;
        break;
    }
}

static const MemoryRegionOps sun_qe_mace_ops = {
    .read = sun_qe_mace_read,
    .write = sun_qe_mace_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static uint64_t sun_qe_cregs_read(void *opaque, hwaddr addr, unsigned size)
{
    SunQEChannel *c = opaque;
    uint32_t val = c->cregs[addr / 4];

    if (addr / 4 == QE_STAT) {
        /* reading clears it */
        c->cregs[QE_STAT] = 0;
        sun_qe_update_irq(c);
    }
    return val;
}

static void sun_qe_cregs_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    SunQEChannel *c = opaque;

    switch (addr / 4) {
    case QE_CTRL:
        if (val & QE_CTRL_RESET) {
            sun_qe_channel_reset(c);
            break;
        }
        c->cregs[QE_CTRL] = val & QE_CTRL_RXOFF;
        if (val & QE_CTRL_TWAKEUP) {
            sun_qe_transmit(c);
        }
        if (!(val & QE_CTRL_RXOFF)) {
            qemu_flush_queued_packets(qemu_get_queue(c->nic));
        }
        break;
    case QE_STAT:
        break;
    case QE_RXDS:
    case QE_TXDS:
        c->cregs[addr / 4] = val & ~7;
        break;
    default:
        c->cregs[addr / 4] = val;
        sun_qe_update_irq(c);
        break;
    }
}

static const MemoryRegionOps sun_qe_cregs_ops = {
    .read = sun_qe_cregs_read,
    .write = sun_qe_cregs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void sun_qec_do_reset(SunQECState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[QEC_CTRL] = QEC_CTRL_MACE;
    for (int i = 0; i < QE_CHANNELS; i++) {
        sun_qe_mace_reset(&s->ch[i]);
        sun_qe_channel_reset(&s->ch[i]);
    }
}

static uint64_t sun_qec_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    SunQECState *s = opaque;
    uint32_t val = 0;

    if (addr / 4 != QEC_STAT) {
        return s->regs[addr / 4];
    }
    for (int i = 0; i < QE_CHANNELS; i++) {
        val |= sun_qe_pending(&s->ch[i]) << (i * 4);
    }
    return val;
}

static void sun_qec_regs_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    SunQECState *s = opaque;

    switch (addr / 4) {
    case QEC_CTRL:
        if (val & QEC_CTRL_RESET) {
            sun_qec_do_reset(s);
        } else {
            /* the mode is what the card is wired for */
            s->regs[QEC_CTRL] = (val & ~QEC_CTRL_MODE) | QEC_CTRL_MACE;
        }
        break;
    case QEC_STAT:
        break;
    default:
        s->regs[addr / 4] = val;
        break;
    }
}

static const MemoryRegionOps sun_qec_regs_ops = {
    .read = sun_qec_regs_read,
    .write = sun_qec_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static NetClientInfo net_sun_qe_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = sun_qe_can_receive,
    .receive = sun_qe_receive,
    .link_status_changed = sun_qe_link_status,
};

static void sun_qec_realize(SBusCard *card, Error **errp)
{
    SunQECState *s = SUN_QE_SBUS(card);
    DeviceState *dev = DEVICE(card);
    g_autofree char *name = g_strdup_printf("sun-qe-sbus.mem%u", card->slot);
    static const uint32_t regs[2][2] = {
        { QEC_REGS_OFF, QEC_REGS_SIZE }, { QEC_MEM_OFF, QEC_MEM_SIZE },
    };

    if (!memory_region_init_ram(&s->mem, OBJECT(card), name, QEC_MEM_SIZE,
                                errp)) {
        return;
    }
    memory_region_add_subregion(&card->slot_mr, QEC_MEM_OFF, &s->mem);
    memory_region_init_io(&s->regs_mr, OBJECT(card), &sun_qec_regs_ops, s,
                          "sun-qec.regs", QEC_REGS_SIZE);
    memory_region_add_subregion(&card->slot_mr, QEC_REGS_OFF, &s->regs_mr);

    sbus_fcode_name(card, "qec");
    sbus_fcode_reg(card, regs, ARRAY_SIZE(regs));
    sbus_fcode_ranges(card);
    sbus_fcode_interrupts(card, QEC_LEVEL);
    sbus_fcode_int(card, "#channels", QE_CHANNELS);
    sbus_fcode_int(card, "burst-sizes", 0x3f);

    for (int i = 0; i < QE_CHANNELS; i++) {
        SunQEChannel *c = &s->ch[i];
        const uint32_t ch_regs[2][2] = {
            { QE_CREGS_OFF(i), QE_CREGS_SIZE },
            { QE_MACE_OFF(i), QE_MACE_SIZE },
        };

        c->qec = s;
        c->index = i;
        c->rx_retry = timer_new_ns(QEMU_CLOCK_VIRTUAL, sun_qe_rx_retry, c);
        memory_region_init_io(&c->cregs_mr, OBJECT(card), &sun_qe_cregs_ops, c,
                              "sun-qe.channel", QE_CREGS_SIZE);
        memory_region_add_subregion(&card->slot_mr, QE_CREGS_OFF(i),
                                    &c->cregs_mr);
        memory_region_init_io(&c->mace_mr, OBJECT(card), &sun_qe_mace_ops, c,
                              "sun-qe.mace", QE_MACE_SIZE);
        memory_region_add_subregion(&card->slot_mr, QE_MACE_OFF(i),
                                    &c->mace_mr);

        qemu_macaddr_default_if_unset(&c->conf.macaddr);
        c->nic = qemu_new_nic(&net_sun_qe_info, &c->conf, TYPE_SUN_QE_SBUS,
                              dev->id, &dev->mem_reentrancy_guard, c);
        qemu_format_nic_info_str(qemu_get_queue(c->nic), c->conf.macaddr.a);

        sbus_fcode_child(card);
        sbus_fcode_name(card, "qe");
        sbus_fcode_str(card, "device_type", "network");
        sbus_fcode_reg(card, ch_regs, ARRAY_SIZE(ch_regs));
        sbus_fcode_int(card, "channel#", i);
        sbus_fcode_int(card, "mace-version", 1);
        sbus_fcode_int(card, "address-bits", 48);
        sbus_fcode_int(card, "max-frame-size", 0x5ee);
        sbus_fcode_bytes(card, "local-mac-address", c->conf.macaddr.a, 6);
        sbus_fcode_end_child(card);
    }
}

static void sun_qec_reset(DeviceState *dev)
{
    sun_qec_do_reset(SUN_QE_SBUS(dev));
}

#define QE_CHANNEL_PROPERTIES(_n)                                           \
    DEFINE_PROP_NETDEV("netdev" #_n, SunQECState, ch[_n].conf.peers),       \
    DEFINE_PROP_MACADDR("mac" #_n, SunQECState, ch[_n].conf.macaddr)

static const Property sun_qec_properties[] = {
    QE_CHANNEL_PROPERTIES(0),
    QE_CHANNEL_PROPERTIES(1),
    QE_CHANNEL_PROPERTIES(2),
    QE_CHANNEL_PROPERTIES(3),
};

static const VMStateDescription vmstate_sun_qe_channel = {
    .name = "sun-qe-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(cregs, SunQEChannel, QE_CREGS_SIZE / 4),
        VMSTATE_UINT8_ARRAY(mace, SunQEChannel, QE_MACE_SIZE),
        VMSTATE_UINT8_ARRAY(padr, SunQEChannel, 6),
        VMSTATE_UINT8_ARRAY(ladrf, SunQEChannel, 8),
        VMSTATE_UINT8(addr_index, SunQEChannel),
        VMSTATE_TIMER_PTR(rx_retry, SunQEChannel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_sun_qec = {
    .name = TYPE_SUN_QE_SBUS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(parent_obj.lines, SunQECState, SBUS_LEVELS + 1),
        VMSTATE_UINT32_ARRAY(regs, SunQECState, QEC_REGS_SIZE / 4),
        VMSTATE_STRUCT_ARRAY(ch, SunQECState, QE_CHANNELS, 1,
                             vmstate_sun_qe_channel, SunQEChannel),
        VMSTATE_END_OF_LIST()
    }
};

static void sun_qec_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    SBUS_CARD_CLASS(klass)->card_realize = sun_qec_realize;
    dc->vmsd = &vmstate_sun_qec;
    device_class_set_legacy_reset(dc, sun_qec_reset);
    device_class_set_props(dc, sun_qec_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    dc->desc = "SBus QuadEthernet";
}

static const TypeInfo sun_qec_types[] = {
    {
        .name          = TYPE_SUN_QE_SBUS,
        .parent        = TYPE_SBUS_CARD,
        .instance_size = sizeof(SunQECState),
        .class_init    = sun_qec_class_init,
    },
};

DEFINE_TYPES(sun_qec_types)
