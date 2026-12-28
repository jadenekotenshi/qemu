/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Interphase V/Ethernet 4207 Eagle, an Ethernet card for the VME bus
 *
 * The host sees 2 KB of memory in the short I/O space, and the buffer
 * memory of the card in the standard (24-bit) space. It writes command
 * blocks (IOPBs) to the short I/O memory and puts them in a queue; the card
 * moves the packets itself and answers in the one command response block:
 * the next answer waits until the host has cleared the last one.
 *
 * The layout is that of Sequent's eg.h, and this does what the DYNIX/ptx
 * driver expects of a card with its firmware in ROM. The card's processor
 * is a 68020, so all numbers here have the big end first.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/vme.h"
#include "migration/vmstate.h"
#include "net/eth.h"
#include "net/net.h"
#include "qapi/error.h"
#include "trace.h"

#define TYPE_EAGLE "eagle"
OBJECT_DECLARE_SIMPLE_TYPE(EagleState, EAGLE)

#define SHIO_SIZE       2048
#define BUFFER_SIZE     (512 * KiB)
#define HOST_BUFFER     (256 * KiB)     /* from here on it is the host's */

/* Short I/O: Master Control/Status Block */
#define MSR             0x000
#define  MSR_BOK        0x0002          /* board OK */
#define MCR             0x004
#define  MCR_RESET      0x1000
#define  MCR_SQM        0x0001          /* start queue mode */
#define QHDP            0x008
/* Command queue entries: the master entry, then the queue */
#define MCE             0x010
#define CQE             0x01c
#define CQE_SIZE        12
#define CQE_MAX         33
#define  CQE_QECR       0
#define   QECR_GO       0x0001
#define  CQE_IOPB       2
#define  CQE_CTAG       4
#define  CQE_WORKQ      9
/* Command Response Block, and the IOPB that it is for */
#define CRB             0x730
#define  CRSW_CRBV      0x0001          /* the block is valid */
#define  CRSW_CC        0x0002          /* command complete */
#define  CRSW_ER        0x0004
#define  CRSW_QMS       0x0020          /* queue mode started */
#define  CRB_CTAG       4
#define  CRB_LEN        8
#define  CRB_WORKQ      9
#define RET_IOPB        0x740
/* Configuration Status Block */
#define CSTB            0x764
#define  CSTB_FREV      7
#define  CSTB_FDATE     10
#define  CSTB_BSIZE     30
#define  CSTB_HUSO      32
#define  CSTB_HUBO      44
#define  CSTB_PHY       48
#define  CSTB_FILT      54
/* Controller Statistics Block, 32 bits each */
#define CSB             0x7ac
#define  TX_ATT         0
#define  TX_DMA         1
#define  TX_GOOD        3
#define  TX_ERR         4
#define  TX_DONE        5
#define  RX_ATT         6
#define  RX_STARVE      7
#define  RX_GOOD        9
#define  RX_ERR         10
#define  RX_DMA         11
#define  RX_DONE        12

/* IOPB */
#define IOPB_SIZE       36
#define IOPB_CMD        0
#define IOPB_OPTION     2
#define  OPT_IE         0x0001
#define  OPT_SG         0x0002
#define IOPB_STATUS     4
#define IOPB_NVCT       6               /* interrupt level, vector */
#define IOPB_EVCT       8
#define IOPB_TOPT       10              /* transfer options, modifier */
#define IOPB_BUFF       12
#define IOPB_LENGTH     16
#define IOPB_SGEC       30
#define CN_PHY          20
#define CF_FILT         20

#define CMD_DIAG        0x40
#define CMD_INIT        0x41
#define CMD_INIT_WORKQ  0x42
#define CMD_DUMP_INIT   0x43
#define CMD_STATS       0x44
#define CMD_NODE        0x45
#define CMD_FILTER      0x46
#define CMD_FLUSH       0x49
#define CMD_TRANSMIT    0x50
#define CMD_RECEIVE     0x60

#define STATUS_BAD_CMD  0x0001          /* the real numbers are not known */
#define STATUS_DMA      0x0002

/* Controller Initialization Block */
#define CIB_SIZE        48
#define CIB_NCQE        1
#define CIB_IMOD        2
#define  IMOD_PROM      0x8000
#define CIB_PHY         6
#define CIB_FILT        12
#define CIB_NVECT       30

#define SG_ENTRY        8               /* address, options, count */
#define SG_MAX          16

#define RX_IOPBS        64
#define ANSWERS         128
#define PACKET_MAX      2048
#define FCS_LEN         4

typedef struct EagleCommand {
    uint8_t iopb[IOPB_SIZE];
    uint8_t ctag[4];
    uint8_t workq;
} EagleCommand;

typedef struct EagleAnswer {
    EagleCommand c;
    uint16_t crsw;
    uint8_t vect[2];                    /* level 0: no interrupt */
} EagleAnswer;

struct EagleState {
    VMEDevice parent_obj;

    MemoryRegion shio_mr;
    MemoryRegion buffer;
    uint32_t addr, memaddr;
    NICState *nic;
    NICConf conf;

    uint8_t shio[SHIO_SIZE];
    bool ready;                         /* it is in queue mode */
    uint8_t cib[CIB_SIZE];
    uint8_t phy[ETH_ALEN];
    uint8_t filter[8];
    uint32_t ncqe, head;

    EagleCommand rx[RX_IOPBS];
    uint32_t rx_head, rx_count;
    EagleAnswer answer[ANSWERS];
    uint32_t answer_head, answer_count;
};

static void eagle_count(EagleState *s, unsigned n)
{
    uint8_t *p = s->shio + CSB + n * 4;

    stl_be_p(p, ldl_be_p(p) + 1);
}

/* Show the next answer, if the host has cleared the last one */
static void eagle_post(EagleState *s)
{
    uint8_t *crb = s->shio + CRB;
    EagleAnswer *a = &s->answer[s->answer_head];

    if (!s->answer_count || lduw_be_p(crb) & CRSW_CRBV) {
        return;
    }
    s->answer_head = (s->answer_head + 1) % ANSWERS;
    s->answer_count--;
    memcpy(s->shio + RET_IOPB, a->c.iopb, IOPB_SIZE);
    memcpy(crb + CRB_CTAG, a->c.ctag, 4);
    crb[CRB_LEN] = IOPB_SIZE;
    crb[CRB_WORKQ] = a->c.workq;
    stw_be_p(crb, a->crsw);
    trace_eagle_answer(a->crsw, a->c.iopb[IOPB_CMD + 1], a->c.workq,
                       a->vect[0], a->vect[1]);
    if (a->vect[0] & 7) {
        VMEBus *bus = vme_bus(VME_DEVICE(s));

        bus->interrupt(bus, a->vect[0] & 7, a->vect[1]);
    }
}

static void eagle_answer(EagleState *s, const EagleCommand *c, uint16_t crsw,
                         const uint8_t *vect)
{
    EagleAnswer *a;

    if (s->answer_count == ANSWERS) {
        qemu_log_mask(LOG_GUEST_ERROR, "eagle: too many answers wait\n");
        return;
    }
    a = &s->answer[(s->answer_head + s->answer_count++) % ANSWERS];
    a->c = *c;
    a->crsw = crsw | CRSW_CRBV;
    memset(a->vect, 0, sizeof(a->vect));
    if (vect) {
        memcpy(a->vect, vect, sizeof(a->vect));
    }
    eagle_post(s);
}

static void eagle_done(EagleState *s, EagleCommand *c, uint16_t status)
{
    bool intr = lduw_be_p(c->iopb + IOPB_OPTION) & OPT_IE;

    stw_be_p(c->iopb + IOPB_STATUS, status);
    eagle_answer(s, c, CRSW_CC | (status ? CRSW_ER : 0),
                 intr ? c->iopb + (status ? IOPB_EVCT : IOPB_NVCT) : NULL);
}

/* Move data between BUF and what the IOPB points to */
static bool eagle_dma(EagleState *s, const EagleCommand *c, uint8_t *buf,
                      uint32_t len, bool to_memory)
{
    VMEBus *bus = vme_bus(VME_DEVICE(s));
    uint32_t addr = ldl_be_p(c->iopb + IOPB_BUFF);
    uint32_t n = lduw_be_p(c->iopb + IOPB_SGEC), i;
    const uint8_t *sg = memory_region_get_ram_ptr(&s->buffer);

    if (!(lduw_be_p(c->iopb + IOPB_OPTION) & OPT_SG)) {
        return bus->dma(bus, c->iopb[IOPB_TOPT + 1], addr, buf, len,
                        to_memory) == MEMTX_OK;
    }
    if (n > SG_MAX || addr > BUFFER_SIZE - SG_MAX * SG_ENTRY) {
        trace_eagle_list(addr, n, 0, 0, 0);
        return false;
    }
    trace_eagle_list(addr, n, ldl_be_p(sg + addr), lduw_be_p(sg + addr + 4),
                     lduw_be_p(sg + addr + 6));
    for (i = 0, sg += addr; i < n && len; i++, sg += SG_ENTRY) {
        uint32_t count = MIN(len, lduw_be_p(sg + 6));

        if (bus->dma(bus, sg[5], ldl_be_p(sg), buf, count,
                     to_memory) != MEMTX_OK) {
            return false;
        }
        buf += count;
        len -= count;
    }
    return true;
}

static void eagle_transmit(EagleState *s, EagleCommand *c)
{
    uint32_t len = ldl_be_p(c->iopb + IOPB_LENGTH);
    uint8_t buf[PACKET_MAX] = { };
    bool ok = len <= sizeof(buf);

    eagle_count(s, TX_ATT);
    ok = ok && eagle_dma(s, c, buf, len, false);
    trace_eagle_transmit(len, ok);
    if (ok) {
        eagle_count(s, TX_DMA);
        eagle_count(s, TX_GOOD);
        qemu_send_packet(qemu_get_queue(s->nic), buf, MAX(len, ETH_ZLEN));
    } else {
        eagle_count(s, TX_ERR);
    }
    eagle_count(s, TX_DONE);
    eagle_done(s, c, ok ? 0 : STATUS_DMA);
}

static void eagle_set_phy(EagleState *s, const uint8_t *phy)
{
    memcpy(s->phy, phy, ETH_ALEN);
    memcpy(s->shio + CSTB + CSTB_PHY, phy, ETH_ALEN);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->phy);
}

static void eagle_set_filter(EagleState *s, const uint8_t *filter)
{
    memcpy(s->filter, filter, sizeof(s->filter));
    memcpy(s->shio + CSTB + CSTB_FILT, filter, sizeof(s->filter));
}

static bool eagle_init_controller(EagleState *s, const EagleCommand *c)
{
    uint32_t p = ldl_be_p(c->iopb + IOPB_BUFF);

    if (p > SHIO_SIZE - CIB_SIZE) {
        return false;
    }
    memcpy(s->cib, s->shio + p, CIB_SIZE);
    s->ncqe = s->cib[CIB_NCQE];
    if (!s->ncqe || s->ncqe > CQE_MAX) {
        s->ncqe = CQE_MAX;
    }
    s->head = 0;
    s->rx_head = s->rx_count = 0;
    if (!buffer_is_zero(s->cib + CIB_PHY, ETH_ALEN)) {
        eagle_set_phy(s, s->cib + CIB_PHY);
    }
    eagle_set_filter(s, s->cib + CIB_FILT);
    return true;
}

static void eagle_command(EagleState *s, unsigned cqe)
{
    const uint8_t *q = s->shio + cqe;
    uint32_t p = lduw_be_p(q + CQE_IOPB);
    EagleCommand c;
    uint16_t status = 0;

    if (p > SHIO_SIZE - IOPB_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR, "eagle: IOPB at 0x%x\n", p);
        return;
    }
    memcpy(c.iopb, s->shio + p, IOPB_SIZE);
    memcpy(c.ctag, q + CQE_CTAG, 4);
    c.workq = q[CQE_WORKQ];
    trace_eagle_command(cqe, c.iopb[IOPB_CMD + 1], c.workq,
                        lduw_be_p(c.iopb + IOPB_OPTION));

    switch (c.iopb[IOPB_CMD + 1]) {
    case CMD_TRANSMIT:
        eagle_transmit(s, &c);
        return;
    case CMD_RECEIVE:
        if (s->rx_count == RX_IOPBS) {
            status = STATUS_BAD_CMD;
            break;
        }
        s->rx[(s->rx_head + s->rx_count++) % RX_IOPBS] = c;
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
        return;
    case CMD_INIT:
        if (!eagle_init_controller(s, &c)) {
            status = STATUS_BAD_CMD;
        }
        break;
    case CMD_NODE:
        eagle_set_phy(s, c.iopb + CN_PHY);
        break;
    case CMD_FILTER:
        eagle_set_filter(s, c.iopb + CF_FILT);
        break;
    case CMD_DIAG:
    case CMD_INIT_WORKQ:
    case CMD_DUMP_INIT:
    case CMD_STATS:
    case CMD_FLUSH:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "eagle: command 0x%02x\n",
                      c.iopb[IOPB_CMD + 1]);
        status = STATUS_BAD_CMD;
        break;
    }
    eagle_done(s, &c, status);
}

static bool eagle_go(EagleState *s, unsigned cqe)
{
    uint8_t *q = s->shio + cqe;

    if (!(lduw_be_p(q + CQE_QECR) & QECR_GO)) {
        return false;
    }
    eagle_command(s, cqe);
    stw_be_p(q + CQE_QECR, 0);
    return true;
}

static void eagle_run_queue(EagleState *s)
{
    while (s->ready && eagle_go(s, CQE + s->head * CQE_SIZE)) {
        s->head = (s->head + 1) % s->ncqe;
        stw_be_p(s->shio + QHDP, CQE + s->head * CQE_SIZE);
    }
}

static void eagle_restart(EagleState *s)
{
    uint8_t *cstb = s->shio + CSTB;

    memset(s->shio, 0, sizeof(s->shio));
    memset(s->cib, 0, sizeof(s->cib));
    memset(s->filter, 0, sizeof(s->filter));
    s->ready = false;
    s->ncqe = CQE_MAX;
    s->head = 0;
    s->rx_head = s->rx_count = 0;
    s->answer_head = s->answer_count = 0;
    memcpy(cstb + CSTB_FREV, "EMU", 3);
    memcpy(cstb + CSTB_FDATE, "        ", 8);
    stw_be_p(cstb + CSTB_BSIZE, BUFFER_SIZE / KiB);
    stl_be_p(cstb + CSTB_HUSO, CQE);
    stl_be_p(cstb + CSTB_HUBO, HOST_BUFFER);
    eagle_set_phy(s, s->conf.macaddr.a);
}

static void eagle_control(EagleState *s, uint16_t old)
{
    uint16_t mcr = lduw_be_p(s->shio + MCR);

    if (mcr & MCR_RESET) {
        /* the other bits go too, or the next MCR_SQM would be no change */
        eagle_restart(s);
        stw_be_p(s->shio + MCR, MCR_RESET);
        return;
    }
    stw_be_p(s->shio + MSR, MSR_BOK);
    if (mcr & ~old & MCR_SQM) {
        EagleCommand c = { };

        s->ready = true;
        eagle_answer(s, &c, CRSW_QMS, s->cib + CIB_NVECT);
        eagle_run_queue(s);
    }
}

static uint64_t eagle_shio_read(void *opaque, hwaddr addr, unsigned size)
{
    EagleState *s = opaque;

    return ldn_be_p(s->shio + addr, size);
}

static bool eagle_hit(hwaddr addr, unsigned size, unsigned reg, unsigned len)
{
    return addr < reg + len && addr + size > reg;
}

static void eagle_shio_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    EagleState *s = opaque;
    uint16_t mcr = lduw_be_p(s->shio + MCR), msr = lduw_be_p(s->shio + MSR);

    stn_be_p(s->shio + addr, size, val);
    stw_be_p(s->shio + MSR, msr);
    if (eagle_hit(addr, size, MCR, 2)) {
        eagle_control(s, mcr);
    }
    if (eagle_hit(addr, size, MCE, 2)) {
        eagle_go(s, MCE);
    }
    if (eagle_hit(addr, size, CQE, s->ncqe * CQE_SIZE)) {
        eagle_run_queue(s);
    }
    if (eagle_hit(addr, size, CRB, 2)) {
        eagle_post(s);
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }
}

static const MemoryRegionOps eagle_shio_ops = {
    .read = eagle_shio_read,
    .write = eagle_shio_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .valid.unaligned = true,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .impl.unaligned = true,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* The network */

static bool eagle_can_receive(NetClientState *nc)
{
    EagleState *s = qemu_get_nic_opaque(nc);

    /* without a buffer, packets wait; before queue mode, they are lost */
    return !s->ready || (s->rx_count && s->answer_count < ANSWERS / 2);
}

static bool eagle_wants(EagleState *s, const uint8_t *buf)
{
    unsigned hash;

    if (lduw_be_p(s->cib + CIB_IMOD) & IMOD_PROM ||
        is_broadcast_ether_addr(buf)) {
        return true;
    }
    if (!is_multicast_ether_addr(buf)) {
        return !memcmp(buf, s->phy, ETH_ALEN);
    }
    hash = net_crc32_le(buf, ETH_ALEN) >> 26;
    return lduw_be_p(s->filter + hash / 16 * 2) & 1 << hash % 16;
}

static ssize_t eagle_receive(NetClientState *nc, const uint8_t *buf,
                             size_t size)
{
    EagleState *s = qemu_get_nic_opaque(nc);
    uint8_t packet[PACKET_MAX] = { };
    uint32_t len = MAX(size, ETH_ZLEN);
    EagleCommand c;
    bool ok;

    if (!s->ready || size < ETH_ALEN || len > sizeof(packet) ||
        !eagle_wants(s, buf)) {
        return size;
    }
    if (!s->rx_count) {
        eagle_count(s, RX_STARVE);
        return 0;
    }
    c = s->rx[s->rx_head];
    s->rx_head = (s->rx_head + 1) % RX_IOPBS;
    s->rx_count--;

    eagle_count(s, RX_ATT);
    memcpy(packet, buf, size);
    ok = len + FCS_LEN <= ldl_be_p(c.iopb + IOPB_LENGTH) &&
         eagle_dma(s, &c, packet, len, true);
    trace_eagle_receive(len, ok);
    if (ok) {
        eagle_count(s, RX_DMA);
    }
    eagle_count(s, ok ? RX_GOOD : RX_ERR);
    eagle_count(s, RX_DONE);
    stl_be_p(c.iopb + IOPB_LENGTH, len + FCS_LEN);
    eagle_done(s, &c, ok ? 0 : STATUS_DMA);
    return size;
}

static NetClientInfo eagle_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = eagle_can_receive,
    .receive = eagle_receive,
};

/* The card */

static void eagle_reset_hold(Object *obj, ResetType type)
{
    EagleState *s = EAGLE(obj);

    eagle_restart(s);
    stw_be_p(s->shio + MSR, MSR_BOK);
}

static void eagle_realize(DeviceState *dev, Error **errp)
{
    EagleState *s = EAGLE(dev);
    VMEBus *bus = vme_bus(VME_DEVICE(dev));

    if (s->addr > 64 * KiB - SHIO_SIZE || s->addr % SHIO_SIZE ||
        s->memaddr > 16 * MiB - BUFFER_SIZE || s->memaddr % BUFFER_SIZE) {
        error_setg(errp, "eagle: addr needs to be a multiple of 0x%x below "
                   "64 KB, and memaddr one of 0x%x below 16 MB", SHIO_SIZE,
                   (unsigned)BUFFER_SIZE);
        return;
    }
    if (!memory_region_init_ram(&s->buffer, OBJECT(dev), "eagle.buffer",
                                BUFFER_SIZE, errp)) {
        return;
    }
    memory_region_init_io(&s->shio_mr, OBJECT(dev), &eagle_shio_ops, s,
                          "eagle.shortio", SHIO_SIZE);
    memory_region_add_subregion(&bus->a16, s->addr, &s->shio_mr);
    memory_region_add_subregion(&bus->a24, s->memaddr, &s->buffer);

    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&eagle_net_info, &s->conf, TYPE_EAGLE, dev->id,
                          &dev->mem_reentrancy_guard, s);
}

static const Property eagle_properties[] = {
    DEFINE_PROP_UINT32("addr", EagleState, addr, 0x5000),
    DEFINE_PROP_UINT32("memaddr", EagleState, memaddr, 0x900000),
    DEFINE_NIC_PROPERTIES(EagleState, conf),
};

static const VMStateDescription vmstate_eagle = {
    .name = TYPE_EAGLE,
    .unmigratable = 1,
};

static void eagle_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = eagle_realize;
    dc->vmsd = &vmstate_eagle;
    dc->desc = "Interphase V/Ethernet 4207 Eagle (VME)";
    dc->hotpluggable = false;
    rc->phases.hold = eagle_reset_hold;
    device_class_set_props(dc, eagle_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo eagle_types[] = {
    {
        .name = TYPE_EAGLE,
        .parent = TYPE_VME_DEVICE,
        .instance_size = sizeof(EagleState),
        .class_init = eagle_class_init,
    },
};

DEFINE_TYPES(eagle_types)
