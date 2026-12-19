/*
 * Intel 82586 IEEE 802.3 Ethernet LAN coprocessor.
 *
 * The chip shares memory with the host.  After a reset, the first
 * channel attention makes it read the SCP at 0xfffff6, which points to
 * the ISCP, which gives the base and offset of the SCB.  From then on a
 * channel attention makes it read the SCB command: acknowledge status
 * bits, start or stop the command unit (a list of command blocks) and the
 * receive unit (a list of frame descriptors with a chain of buffer
 * descriptors).  Everything in those structures is a 16-bit offset from
 * the SCB base, except buffer addresses, which are 24-bit.
 *
 * Modelled: initialisation, NOP, IA setup, configure, MC setup (all
 * multicast is taken), transmit, TDR, dump and diagnose; reception with
 * address filtering and the address/length fields in the descriptor or
 * in the buffers (AL-LOC).  No collisions, no CRC errors, no loopback.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the Intel 82586 data sheet, MAME (i82586.cpp) and Linux
 * (drivers/net/ethernet/i825xx/ether1.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/i82586.h"
#include "net/eth.h"
#include "migration/vmstate.h"
#include "trace.h"

#define SCP_ADDR        0xfffff6
#define NIL             0xffff

/* SCB status */
#define ST_CX           0x8000
#define ST_FR           0x4000
#define ST_CNA          0x2000
#define ST_RNR          0x1000
#define ST_ACK_MASK     0xf000
#define CUS_SHIFT       8
#define CUS_MASK        (7 << CUS_SHIFT)
#define CUS_IDLE        0
#define CUS_SUSPENDED   1
#define CUS_ACTIVE      2
#define RUS_SHIFT       4
#define RUS_MASK        (7 << RUS_SHIFT)
#define RUS_IDLE        0
#define RUS_SUSPENDED   1
#define RUS_NORES       2
#define RUS_READY       4

/* SCB command */
#define SC_RESET        0x0080

/* command and frame descriptor bits */
#define CB_C            0x8000
#define CB_B            0x4000
#define CB_OK           0x2000
#define TX_HEARTBEAT    0x0040
#define CB_EL           0x8000
#define CB_S            0x4000
#define CB_I            0x2000

#define RBD_EOF         0x8000
#define RBD_F           0x4000
#define RBD_EL          0x8000
#define RBD_COUNT       0x3fff

#define CFG_ALLOC(s)    ((s)->config[3] & 0x08)
#define CFG_PROMISC(s)  ((s)->config[8] & 0x01)
#define CFG_NOBCAST(s)  ((s)->config[8] & 0x02)

#define CU_DELAY_NS     20000

/* ---- the chip's bus ---- */

static void mem_rw(I82586State *s, uint32_t addr, void *buf, int len,
                   bool write)
{
    uint8_t *p = buf;

    /* byte by byte where the board's decoding makes the address wrap */
    while (len > 0) {
        uint32_t a = addr & s->addr_mask;
        int n = MIN(len, (int)(s->addr_mask - a + 1));

        address_space_rw(s->as, a, MEMTXATTRS_UNSPECIFIED, p, n, write);
        addr += n;
        p += n;
        len -= n;
    }
}

static uint16_t rd16(I82586State *s, uint32_t addr)
{
    uint8_t b[2];

    mem_rw(s, addr, b, 2, false);
    return lduw_le_p(b);
}

static void wr16(I82586State *s, uint32_t addr, uint16_t val)
{
    uint8_t b[2];

    stw_le_p(b, val);
    mem_rw(s, addr, b, 2, true);
}

static uint32_t rd24(I82586State *s, uint32_t addr)
{
    return rd16(s, addr) | ((rd16(s, addr + 2) & 0xff) << 16);
}

static uint32_t ptr(I82586State *s, uint16_t off)
{
    return (s->scb_base + off) & 0xffffff;
}

/* ---- SCB and interrupt ---- */

static void update_irq(I82586State *s)
{
    bool level = s->initialised && (s->status & ST_ACK_MASK);

    if (level != s->irq_level) {
        s->irq_level = level;
        qemu_set_irq(s->irq, level);
    }
}

static void write_status(I82586State *s)
{
    wr16(s, ptr(s, s->scb), s->status);
    update_irq(s);
}

static int cus(I82586State *s)
{
    return (s->status & CUS_MASK) >> CUS_SHIFT;
}

static int rus(I82586State *s)
{
    return (s->status & RUS_MASK) >> RUS_SHIFT;
}

static void set_cus(I82586State *s, int v)
{
    s->status = (s->status & ~CUS_MASK) | (v << CUS_SHIFT);
}

static void set_rus(I82586State *s, int v)
{
    if (rus(s) == RUS_READY && v != RUS_READY) {
        s->status |= ST_RNR;
    }
    s->status = (s->status & ~RUS_MASK) | (v << RUS_SHIFT);
}

/* ---- command unit ---- */

static bool cu_transmit(I82586State *s, uint32_t blk)
{
    uint8_t frame[2048];
    int len = 0;
    uint16_t tbd = rd16(s, blk + 6);

    if (!CFG_ALLOC(s)) {
        mem_rw(s, blk + 8, frame, 6, false);        /* destination */
        memcpy(frame + 6, s->ia, 6);                /* source */
        mem_rw(s, blk + 14, frame + 12, 2, false);  /* length or type */
        len = 14;
    }
    /*
     * The buffer list is the guest's: stop when the frame is full or after
     * as many buffers as could hold one, so a list that loops ends too.
     */
    for (int guard = 0; tbd != NIL && len < (int)sizeof(frame) &&
                        guard < (int)sizeof(frame); guard++) {
        uint32_t bd = ptr(s, tbd);
        uint16_t cnt = rd16(s, bd);
        int n = MIN(cnt & RBD_COUNT, (int)sizeof(frame) - len);

        mem_rw(s, rd24(s, bd + 4), frame + len, n, false);
        len += n;
        if (cnt & RBD_EOF) {
            break;
        }
        tbd = rd16(s, bd + 2);
    }
    if (len < 60) {
        memset(frame + len, 0, 60 - len);
        len = 60;
    }
    trace_i82586_transmit(len);
    qemu_send_packet(qemu_get_queue(s->nic), frame, len);
    return true;
}

static bool cu_execute(I82586State *s, uint32_t blk, uint16_t cmd)
{
    uint8_t buf[170];

    trace_i82586_command(cmd & 7, blk);
    switch (cmd & 7) {
    case 0:     /* NOP */
        return true;
    case 1:     /* IA setup */
        mem_rw(s, blk + 6, s->ia, 6, false);
        return true;
    case 2: {   /* configure */
        uint8_t n = (rd16(s, blk + 6) & 0x0f) ?: 12;

        memset(s->config, 0, sizeof(s->config));
        mem_rw(s, blk + 6, s->config, MIN(n, sizeof(s->config)), false);
        return true;
    }
    case 3:     /* MC setup: all multicast is accepted anyway */
        return true;
    case 4:
        return cu_transmit(s, blk);
    case 5:     /* TDR: the link is fine */
        wr16(s, blk + 6, 0x8000);
        return true;
    case 6:     /* dump */
        memset(buf, 0, sizeof(buf));
        memcpy(buf, s->config, sizeof(s->config));
        memcpy(buf + 12, s->ia, 6);
        mem_rw(s, ptr(s, rd16(s, blk + 6)), buf, sizeof(buf), true);
        return true;
    case 7:     /* diagnose: passes */
        return true;
    }
    return false;
}

static void cu_run(void *opaque)
{
    I82586State *s = opaque;
    int guard = 0;

    while (cus(s) == CUS_ACTIVE && guard++ < 1024) {
        uint32_t blk = ptr(s, s->cbl);
        uint16_t cmd = rd16(s, blk + 2);
        bool ok;

        wr16(s, blk, CB_B);
        ok = cu_execute(s, blk, cmd);
        /* a transmission also reports the transceiver's heartbeat (SQE) */
        wr16(s, blk, CB_C | (ok ? CB_OK : 0) |
                     ((cmd & 7) == 4 ? TX_HEARTBEAT : 0));
        if (cmd & CB_I) {
            s->status |= ST_CX;
        }
        if (cmd & CB_EL) {
            set_cus(s, CUS_IDLE);
            s->status |= ST_CNA;
        } else if (cmd & CB_S) {
            set_cus(s, CUS_SUSPENDED);
            s->status |= ST_CNA;
        } else {
            s->cbl = rd16(s, blk + 4);
        }
    }
    write_status(s);
}

/* ---- receive unit ---- */

static bool ru_can_take(I82586State *s)
{
    return s->initialised && rus(s) == RUS_READY && s->rfd != NIL;
}

static bool i82586_can_receive(NetClientState *nc)
{
    return ru_can_take(qemu_get_nic_opaque(nc));
}

static bool ru_accepts(I82586State *s, const uint8_t *dest)
{
    static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

    if (CFG_PROMISC(s)) {
        return true;
    }
    if (!memcmp(dest, bcast, 6)) {
        return !CFG_NOBCAST(s);
    }
    if (dest[0] & 1) {
        return true;
    }
    return !memcmp(dest, s->ia, 6);
}

static ssize_t i82586_receive(NetClientState *nc, const uint8_t *buf,
                              size_t size)
{
    I82586State *s = qemu_get_nic_opaque(nc);
    uint32_t fd;
    uint16_t fdcmd, first = NIL;
    const uint8_t *data = buf;
    size_t rem = size;
    bool fits = true;

    if (!ru_can_take(s)) {
        return 0;
    }
    if (size < 14 || !ru_accepts(s, buf)) {
        return size;
    }
    trace_i82586_receive(size, s->rfd);

    fd = ptr(s, s->rfd);
    fdcmd = rd16(s, fd + 2);
    wr16(s, fd, CB_B);
    if (!CFG_ALLOC(s)) {
        mem_rw(s, fd + 8, (void *)buf, 6, true);
        mem_rw(s, fd + 14, (void *)(buf + 6), 6, true);
        mem_rw(s, fd + 20, (void *)(buf + 12), 2, true);
        data += 14;
        rem -= 14;
    }

    /*
     * The data goes into the free buffers, in their order.  The list is
     * the guest's: give up after as many buffers as the frame has bytes,
     * so a loop of empty buffers ends too.
     */
    for (size_t guard = 0; rem > 0; guard++) {
        uint32_t bd;
        uint16_t bsize;
        size_t n;

        if (s->rbd == NIL || guard > size) {
            fits = false;
            break;
        }
        bd = ptr(s, s->rbd);
        bsize = rd16(s, bd + 8);
        n = MIN(rem, (size_t)(bsize & RBD_COUNT));
        mem_rw(s, rd24(s, bd + 4), (void *)data, n, true);
        data += n;
        rem -= n;
        wr16(s, bd, n | RBD_F | (rem == 0 ? RBD_EOF : 0));
        if (first == NIL) {
            first = s->rbd;
        }
        if (bsize & RBD_EL) {
            s->rbd = NIL;
            if (rem > 0) {
                fits = false;
            }
            break;
        }
        s->rbd = rd16(s, bd + 2);
    }
    wr16(s, fd + 6, first);
    wr16(s, fd, CB_C | (fits ? CB_OK : 0) | (fits ? 0 : 0x0200));
    s->status |= ST_FR;

    if (fdcmd & CB_EL || !fits || s->rbd == NIL) {
        set_rus(s, RUS_NORES);
    } else if (fdcmd & CB_S) {
        set_rus(s, RUS_SUSPENDED);
    }
    s->rfd = rd16(s, fd + 4);
    write_status(s);
    return size;
}

/* ---- channel attention ---- */

static void i82586_init_from_scp(I82586State *s)
{
    uint32_t iscp = rd24(s, SCP_ADDR + 6);

    s->scb = rd16(s, iscp + 2);
    s->scb_base = rd24(s, iscp + 4);
    trace_i82586_init(rd16(s, SCP_ADDR), iscp, s->scb_base, s->scb);
    wr16(s, iscp, rd16(s, iscp) & 0xff00);  /* BUSY cleared */
    s->initialised = true;
    s->status = ST_CX | ST_CNA;
    wr16(s, ptr(s, s->scb) + 2, 0);
    write_status(s);
}

void i82586_ca(I82586State *s)
{
    uint32_t scb;
    uint16_t cmd;
    int cuc, ruc;

    if (!s->initialised) {
        i82586_init_from_scp(s);
        return;
    }
    scb = ptr(s, s->scb);
    cmd = rd16(s, scb + 2);
    trace_i82586_ca(cmd, s->status);
    if (cmd & SC_RESET) {
        i82586_set_reset(s, true);
        i82586_set_reset(s, false);
        return;
    }
    s->status &= ~(cmd & ST_ACK_MASK);
    wr16(s, scb + 2, 0);
    cuc = (cmd >> 8) & 7;
    ruc = (cmd >> 4) & 7;

    switch (ruc) {
    case 1:     /* start */
        s->rfd = rd16(s, scb + 6);
        s->rbd = s->rfd == NIL ? NIL : rd16(s, ptr(s, s->rfd) + 6);
        set_rus(s, RUS_READY);
        break;
    case 2:     /* resume */
        if (rus(s) == RUS_SUSPENDED) {
            set_rus(s, RUS_READY);
        }
        break;
    case 3:
        set_rus(s, RUS_SUSPENDED);
        break;
    case 4:
        set_rus(s, RUS_IDLE);
        break;
    }

    switch (cuc) {
    case 1:     /* start */
        s->cbl = rd16(s, scb + 4);
        set_cus(s, CUS_ACTIVE);
        break;
    case 2:     /* resume */
        if (cus(s) == CUS_SUSPENDED) {
            s->cbl = rd16(s, ptr(s, s->cbl) + 4);
            set_cus(s, CUS_ACTIVE);
        }
        break;
    case 3:
        set_cus(s, CUS_SUSPENDED);
        break;
    case 4:
        set_cus(s, CUS_IDLE);
        break;
    }
    write_status(s);

    if (cus(s) == CUS_ACTIVE) {
        timer_mod(s->cu_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CU_DELAY_NS);
    }
    if (ru_can_take(s)) {
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }
}

void i82586_set_reset(I82586State *s, bool active)
{
    if (!active) {
        return;
    }
    timer_del(s->cu_timer);
    s->initialised = false;
    s->status = 0;
    s->rfd = s->rbd = s->cbl = NIL;
    memset(s->config, 0, sizeof(s->config));
    update_irq(s);
}

static void i82586_reset(DeviceState *dev)
{
    i82586_set_reset(I82586(dev), true);
}

static NetClientInfo i82586_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = i82586_can_receive,
    .receive = i82586_receive,
};

static void i82586_realize(DeviceState *dev, Error **errp)
{
    I82586State *s = I82586(dev);

    if (!s->as) {
        error_setg(errp, "i82586: the board gives no address space");
        return;
    }
    qdev_init_gpio_out(dev, &s->irq, 1);
    s->cu_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cu_run, s);
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&i82586_net_info, &s->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static const VMStateDescription vmstate_i82586 = {
    .name = "i82586",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(initialised, I82586State),
        VMSTATE_UINT32(scb_base, I82586State),
        VMSTATE_UINT16(scb, I82586State),
        VMSTATE_UINT16(status, I82586State),
        VMSTATE_UINT16(cbl, I82586State),
        VMSTATE_UINT16(rfd, I82586State),
        VMSTATE_UINT16(rbd, I82586State),
        VMSTATE_UINT8_ARRAY(config, I82586State, 12),
        VMSTATE_UINT8_ARRAY(ia, I82586State, 6),
        VMSTATE_BOOL(irq_level, I82586State),
        VMSTATE_TIMER_PTR(cu_timer, I82586State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property i82586_properties[] = {
    DEFINE_NIC_PROPERTIES(I82586State, conf),
    DEFINE_PROP_UINT32("addr-mask", I82586State, addr_mask, 0xffffff),
};

static void i82586_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = i82586_realize;
    device_class_set_legacy_reset(dc, i82586_reset);
    dc->vmsd = &vmstate_i82586;
    device_class_set_props(dc, i82586_properties);
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo i82586_info = {
    .name = TYPE_I82586,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(I82586State),
    .class_init = i82586_class_init,
};

static void i82586_register_types(void)
{
    type_register_static(&i82586_info);
}

type_init(i82586_register_types)
