/*
 * SEEQ 8005 Advanced Ethernet Data Link Controller.
 *
 * The chip owns a 64 KB buffer memory, split by the transmit end pointer
 * into a transmit area (from 0) and a receive ring (from there to the
 * top, wrapping back).  The host reaches the buffer through the Buffer
 * Window register, at the DMA address, which counts up as it goes.
 *
 * Registers (16-bit, A1-A3):
 *   0  read: status; write: command
 *   1  configuration 1: buffer code (what the window reaches), station
 *      address enables, address match mode
 *   2  configuration 2: CRC handling, loopback
 *   3  Receive End Area (high byte): the ring stops before it
 *   4  Buffer Window
 *   5  receive pointer, 6 transmit pointer, 7 DMA address
 *
 * Frames in the buffer start with a 4-byte header: the next header's
 * address (high byte first), a command byte and a status byte.  The
 * transmit area holds a chain of such headers, each followed by its frame;
 * the chip fills the receive ring the same way and ends it with an empty
 * header.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the SEEQ 8005 datasheet, Linux
 * (drivers/net/ethernet/seeq/ether3.c) and Arculator's model.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/seeq8005.h"
#include "migration/vmstate.h"
#include "net/eth.h"
#include "trace.h"
#include <zlib.h>

/* command register */
#define CMD_IRQ_ENABLES     0x000f      /* DMA, RX, TX, window: as status */
#define CMD_ACK_DMA         0x0010
#define CMD_ACK_RX          0x0020
#define CMD_ACK_TX          0x0040
#define CMD_ACK_WINDOW      0x0080
#define CMD_DMA_ON          0x0100
#define CMD_RX_ON           0x0200
#define CMD_TX_ON           0x0400
#define CMD_DMA_OFF         0x0800
#define CMD_RX_OFF          0x1000
#define CMD_TX_OFF          0x2000
#define CMD_FIFO_READ       0x4000
#define CMD_FIFO_WRITE      0x8000

/* status register */
#define ST_DMA_IRQ          0x0010
#define ST_RX_IRQ           0x0020
#define ST_TX_IRQ           0x0040
#define ST_WINDOW_IRQ       0x0080
#define ST_DMA_ON           0x0100
#define ST_RX_ON            0x0200
#define ST_TX_ON            0x0400
#define ST_FIFO_FULL        0x2000
#define ST_FIFO_EMPTY       0x4000
#define ST_FIFO_READ        0x8000

/* configuration 1 */
#define CFG1_BUFCODE        0x000f
#define CFG1_BUF_STATION0   0           /* to 5: station addresses */
#define CFG1_BUF_TXEND      7
#define CFG1_BUF_LOCAL      8           /* the buffer memory */
#define CFG1_STATION_EN     0x3f00      /* station address 0-5 match */
#define CFG1_MATCH          0xc000
#define CFG1_MATCH_SPECIFIC 0x0000
#define CFG1_MATCH_BROAD    0x4000
#define CFG1_MATCH_MULTI    0x8000
#define CFG1_MATCH_ALL      0xc000

/* configuration 2 */
#define CFG2_RECV_CRC       0x0200      /* keep the CRC in received frames */
#define CFG2_XMIT_NOCRC     0x0400
#define CFG2_LOOPBACK       0x0800
#define CFG2_RESET          0x8000      /* resets the chip */

/* frame headers */
#define HDR_TX_SUCCESS_IRQ  0x08
#define HDR_DATA_FOLLOWS    0x20
#define HDR_CHAIN           0x40
#define HDR_XMIT            0x80
#define HDR_DONE            0x80
#define RX_CRC_ERROR        0x02

#define MIN_FRAME           60          /* without the CRC */
#define MAX_FRAME           1518

static void seeq8005_update_irq(SEEQ8005State *s)
{
    bool level = (s->status >> 4) & s->status & 0x0f;

    qemu_set_irq(s->irq, level);
}

static uint16_t rx_start(SEEQ8005State *s)
{
    return s->tx_end + 0x100;
}

static bool seeq8005_can_receive(NetClientState *nc)
{
    SEEQ8005State *s = qemu_get_nic_opaque(nc);

    return (s->status & ST_RX_ON) && !(s->config2 & CFG2_LOOPBACK);
}

static bool seeq8005_match(SEEQ8005State *s, const uint8_t *dst)
{
    uint16_t mode = s->config1 & CFG1_MATCH;

    if (mode == CFG1_MATCH_ALL) {
        return true;
    }
    for (int i = 0; i < 6; i++) {
        if ((s->config1 & (0x100 << i)) && !memcmp(dst, s->station[i], 6)) {
            return true;
        }
    }
    if (mode >= CFG1_MATCH_BROAD && is_broadcast_ether_addr(dst)) {
        return true;
    }
    return mode >= CFG1_MATCH_MULTI && is_multicast_ether_addr(dst);
}

/* Put a byte in the receive ring; false when the ring is full */
static bool rx_put(SEEQ8005State *s, uint16_t *p, uint8_t val)
{
    uint16_t next = *p + 1;

    s->ram[*p] = val;
    *p = next ? next : rx_start(s);
    if (*p == s->rx_end) {
        /* out of room: receiving stops, as the chip does */
        s->status &= ~ST_RX_ON;
        s->status |= ST_RX_IRQ;
        seeq8005_update_irq(s);
        return false;
    }
    return true;
}

/*
 * Take a frame as it is on the wire, CRC included, into the receive ring.
 * The CRC is checked, and kept in the buffer only when configuration 2
 * asks for it.
 */
static void seeq8005_store(SEEQ8005State *s, const uint8_t *wire, size_t len)
{
    uint16_t hdr = s->rx_ptr, p = s->rx_ptr;
    size_t keep = (s->config2 & CFG2_RECV_CRC) ? len : len - 4;
    uint8_t status = HDR_DONE;
    uint32_t crc = crc32(0, wire, len - 4);

    if (crc != ldl_le_p(wire + len - 4)) {
        status |= RX_CRC_ERROR;
    }
    for (int i = 0; i < 4; i++) {
        if (!rx_put(s, &p, 0)) {
            return;
        }
    }
    for (size_t i = 0; i < keep; i++) {
        if (!rx_put(s, &p, wire[i])) {
            return;
        }
    }
    /* this frame's header, then an empty one to end the ring */
    if (!rx_put(s, &hdr, p >> 8) || !rx_put(s, &hdr, p & 0xff) ||
        !rx_put(s, &hdr, HDR_CHAIN) || !rx_put(s, &hdr, status)) {
        return;
    }
    s->rx_ptr = p;
    for (int i = 0; i < 4; i++) {
        if (!rx_put(s, &p, 0)) {
            return;
        }
    }
    trace_seeq8005_rx(keep, s->rx_ptr, status, crc, ldl_le_p(wire + len - 4));
    s->status |= ST_RX_IRQ;
    seeq8005_update_irq(s);
}

static ssize_t seeq8005_receive(NetClientState *nc, const uint8_t *buf,
                                size_t len)
{
    SEEQ8005State *s = qemu_get_nic_opaque(nc);
    uint8_t wire[MAX_FRAME];
    size_t n = MIN(len, MAX_FRAME - 4);

    if (!seeq8005_can_receive(nc)) {
        return 0;
    }
    if (len < ETH_ALEN || !seeq8005_match(s, buf)) {
        return len;
    }
    /* QEMU's frames have no CRC: pad them as the sender would, add one */
    memcpy(wire, buf, n);
    if (n < MIN_FRAME) {
        memset(wire + n, 0, MIN_FRAME - n);
        n = MIN_FRAME;
    }
    stl_le_p(wire + n, crc32(0, wire, n));
    seeq8005_store(s, wire, n + 4);
    return len;
}

static uint8_t tx_get(SEEQ8005State *s)
{
    uint8_t val = s->ram[s->tx_ptr];

    s->tx_ptr = s->tx_ptr + 1 >= s->tx_end + 0x100 ? 0 : s->tx_ptr + 1;
    return val;
}

/* Send the chain of frames in the transmit area */
static void seeq8005_tx_run(void *opaque)
{
    SEEQ8005State *s = opaque;
    uint8_t frame[MAX_FRAME + 8];

    for (int n = 0; n < 256 && (s->status & ST_TX_ON); n++) {
        uint16_t next = tx_get(s) << 8;
        uint16_t status_at;
        uint8_t cmd;
        size_t len = 0;

        next |= tx_get(s);
        cmd = tx_get(s);
        status_at = s->tx_ptr;
        tx_get(s);
        if ((cmd & (HDR_XMIT | HDR_DATA_FOLLOWS)) ==
            (HDR_XMIT | HDR_DATA_FOLLOWS)) {
            while (s->tx_ptr != next && len < MAX_FRAME) {
                frame[len++] = tx_get(s);
            }
            trace_seeq8005_tx(len, next, cmd);
            /* on the wire: padded, and with a CRC unless the host gave it */
            if (!(s->config2 & CFG2_XMIT_NOCRC)) {
                if (len < MIN_FRAME) {
                    memset(frame + len, 0, MIN_FRAME - len);
                    len = MIN_FRAME;
                }
                stl_le_p(frame + len, crc32(0, frame, len));
                len += 4;
            }
            if (len < MIN_FRAME + 4) {
                /* a runt: nothing hears it */
            } else if (s->config2 & CFG2_LOOPBACK) {
                if (s->status & ST_RX_ON) {
                    seeq8005_store(s, frame, len);
                }
            } else {
                /* QEMU's networks take frames without the CRC */
                qemu_send_packet(qemu_get_queue(s->nic), frame, len - 4);
            }
            s->ram[status_at] = HDR_DONE;
            if (cmd & HDR_TX_SUCCESS_IRQ) {
                s->status |= ST_TX_IRQ;
            }
        }
        s->tx_ptr = next;
        if (!(cmd & HDR_CHAIN)) {
            s->status &= ~ST_TX_ON;
        }
    }
    seeq8005_update_irq(s);
}

static void seeq8005_command(SEEQ8005State *s, uint16_t val)
{
    bool rx_was_on = s->status & ST_RX_ON;

    s->command = val;
    s->status = (s->status & ~CMD_IRQ_ENABLES) | (val & CMD_IRQ_ENABLES);
    s->status &= ~((val & (CMD_ACK_DMA | CMD_ACK_RX | CMD_ACK_TX |
                           CMD_ACK_WINDOW)));

    /* on and off together: the chip raises that interrupt */
    if ((val & (CMD_DMA_ON | CMD_DMA_OFF)) == (CMD_DMA_ON | CMD_DMA_OFF)) {
        s->status |= ST_DMA_IRQ;
    } else if (val & CMD_DMA_ON) {
        s->status |= ST_DMA_ON;
    } else if (val & CMD_DMA_OFF) {
        s->status &= ~ST_DMA_ON;
    }
    if ((val & (CMD_RX_ON | CMD_RX_OFF)) == (CMD_RX_ON | CMD_RX_OFF)) {
        s->status |= ST_RX_IRQ;
    } else if (val & CMD_RX_ON) {
        s->status |= ST_RX_ON;
    } else if (val & CMD_RX_OFF) {
        s->status &= ~ST_RX_ON;
    }
    if ((val & (CMD_TX_ON | CMD_TX_OFF)) == (CMD_TX_ON | CMD_TX_OFF)) {
        s->status |= ST_TX_IRQ;
    } else if (val & CMD_TX_ON) {
        s->status |= ST_TX_ON;
        timer_mod(s->tx_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_US);
    } else if (val & CMD_TX_OFF) {
        s->status &= ~ST_TX_ON;
    }

    /*
     * The FIFO between the window and the buffer: data is there at once,
     * so it is full for reading and empty for writing.
     */
    if (val & CMD_FIFO_READ) {
        s->status |= ST_FIFO_READ | ST_FIFO_FULL;
        s->status &= ~ST_FIFO_EMPTY;
    }
    if (val & CMD_FIFO_WRITE) {
        s->status &= ~(ST_FIFO_READ | ST_FIFO_FULL);
        s->status |= ST_FIFO_EMPTY;
    }
    seeq8005_update_irq(s);
    if (!rx_was_on && (s->status & ST_RX_ON)) {
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }
}

static uint8_t window_get(SEEQ8005State *s)
{
    uint8_t val = s->ram[s->dma_addr++];

    if (!s->dma_addr) {
        s->dma_addr = rx_start(s);
    }
    return val;
}

static void window_put(SEEQ8005State *s, uint8_t val)
{
    s->ram[s->dma_addr++] = val;
    if (s->dma_addr == (uint16_t)rx_start(s)) {
        s->dma_addr = 0;
    }
}

static void seeq8005_reset(DeviceState *dev);

uint16_t seeq8005_read(SEEQ8005State *s, unsigned reg)
{
    uint16_t val = 0;

    switch (reg & 7) {
    case 0:
        val = s->status;
        break;
    case 1:
        val = s->config1;
        break;
    case 2:
        val = s->config2;
        break;
    case 3:
        val = s->rx_end >> 8;
        break;
    case 4:
        if ((s->config1 & CFG1_BUFCODE) == CFG1_BUF_LOCAL) {
            val = window_get(s);
            val |= window_get(s) << 8;
        }
        break;
    case 5:
        val = s->rx_ptr;
        break;
    case 6:
        val = s->tx_ptr;
        break;
    case 7:
        val = s->dma_addr;
        break;
    }
    if ((reg & 7) != 4) {
        trace_seeq8005_read(reg & 7, val);
    }
    return val;
}

void seeq8005_write(SEEQ8005State *s, unsigned reg, uint16_t val)
{
    unsigned code;

    if ((reg & 7) != 4) {
        trace_seeq8005_write(reg & 7, val);
    }
    switch (reg & 7) {
    case 0:
        seeq8005_command(s, val);
        break;
    case 1:
        s->config1 = val;
        break;
    case 2:
        if (val & CFG2_RESET) {
            seeq8005_reset(DEVICE(s));
        }
        s->config2 = val & ~CFG2_RESET;
        break;
    case 3:
        s->rx_end = val << 8;
        break;
    case 4:
        code = s->config1 & CFG1_BUFCODE;
        if (code <= 5) {
            /* each write shifts a byte into the station address */
            memmove(s->station[code], s->station[code] + 1, 5);
            s->station[code][5] = val;
        } else if (code == CFG1_BUF_TXEND) {
            s->tx_end = (val & 0xff) << 8;
        } else if (code == CFG1_BUF_LOCAL) {
            window_put(s, val);
            window_put(s, val >> 8);
        }
        break;
    case 5:
        s->rx_ptr = val;
        break;
    case 6:
        s->tx_ptr = val;
        break;
    case 7:
        s->dma_addr = val;
        break;
    }
}

static void seeq8005_reset(DeviceState *dev)
{
    SEEQ8005State *s = SEEQ8005(dev);

    timer_del(s->tx_timer);
    s->command = 0;
    s->status = ST_FIFO_EMPTY;
    s->config1 = s->config2 = 0;
    s->rx_end = s->rx_ptr = s->tx_ptr = s->dma_addr = 0;
    s->tx_end = 0;
    seeq8005_update_irq(s);
}

static NetClientInfo seeq8005_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = seeq8005_can_receive,
    .receive = seeq8005_receive,
};

static void seeq8005_realize(DeviceState *dev, Error **errp)
{
    SEEQ8005State *s = SEEQ8005(dev);

    qdev_init_gpio_out(dev, &s->irq, 1);
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, seeq8005_tx_run, s);
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&seeq8005_net_info, &s->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static const VMStateDescription vmstate_seeq8005 = {
    .name = "seeq8005",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(ram, SEEQ8005State, SEEQ8005_RAM_SIZE),
        VMSTATE_UINT16(command, SEEQ8005State),
        VMSTATE_UINT16(status, SEEQ8005State),
        VMSTATE_UINT16(config1, SEEQ8005State),
        VMSTATE_UINT16(config2, SEEQ8005State),
        VMSTATE_UINT16(rx_end, SEEQ8005State),
        VMSTATE_UINT16(rx_ptr, SEEQ8005State),
        VMSTATE_UINT16(tx_ptr, SEEQ8005State),
        VMSTATE_UINT16(dma_addr, SEEQ8005State),
        VMSTATE_UINT16(tx_end, SEEQ8005State),
        VMSTATE_UINT8_2DARRAY(station, SEEQ8005State, 6, 6),
        VMSTATE_TIMER_PTR(tx_timer, SEEQ8005State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property seeq8005_properties[] = {
    DEFINE_NIC_PROPERTIES(SEEQ8005State, conf),
};

static void seeq8005_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = seeq8005_realize;
    device_class_set_legacy_reset(dc, seeq8005_reset);
    dc->vmsd = &vmstate_seeq8005;
    device_class_set_props(dc, seeq8005_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo seeq8005_info = {
    .name = TYPE_SEEQ8005,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(SEEQ8005State),
    .class_init = seeq8005_class_init,
};

static void seeq8005_register_types(void)
{
    type_register_static(&seeq8005_info);
}

type_init(seeq8005_register_types)
