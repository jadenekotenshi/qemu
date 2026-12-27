/*
 * Corvus Omninet transporter with a buffer, bridged to Ethernet
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Omninet was a network of 1 Mbit/s over a twisted pair for up to 64
 * computers, with node numbers from 0 to 63.  The transporter is a small
 * computer of its own, a 6801.  The host puts a command into the 4 KB
 * buffer, and sends its address.  The transporter puts the result code into
 * the buffer, and gives an interrupt.
 *
 * Registers, at odd addresses, as on the Stride 440:
 *
 *   1  write: the buffer address, high   read: bit 7, ready for a command
 *   3  write: a command's address, three bytes, the high one first
 *   5  write: the buffer address, low    read: the buffer
 *   7  read and write the buffer, then add 1 to the address
 *   9  write: the node number; the transporter reads it after a reset
 *
 * There is no Omninet on the other side, but an Ethernet.  UNIX sends its IP
 * packets without a header of the network, to the node with the number in
 * the last byte of the IP address.  The bridge finds the Ethernet address
 * with ARP, answers ARP for the guest, and cuts packets that are too long
 * for the guest into fragments.  It gets the guest's IP address from the
 * packets the guest sends.  Other messages than IP go nowhere.
 *
 * References: Corvus, Omninet Local Area Network General Technical
 * Information, 7100-06614-01, 1984; the circuit diagram of the Stride 440's
 * CPU board by Tony Duell; the driver if_om.c of UniStride 2.1.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/net/omninet.h"
#include "migration/vmstate.h"
#include "net/checksum.h"
#include "net/eth.h"
#include "trace.h"

#define REG_WINDOW          0x40
#define REG_ADDRESS_HIGH    1               /* read: the status */
#define REG_COMMAND         3
#define REG_ADDRESS_LOW     5
#define REG_DATA            7
#define REG_NODE            9

#define STATUS_READY        0x80

#define CMD_WHO_AM_I        0x01
#define CMD_ECHO            0x02
#define CMD_PEEK_POKE       0x08
#define CMD_END_RECEIVE     0x10
#define CMD_INITIALIZE      0x20
#define CMD_SEND            0x40
#define CMD_SETUP_RECEIVE   0xf0

#define CODE_OK             0x00
#define CODE_NO_ANSWER      0x80
#define CODE_TOO_LONG       0x81
#define CODE_BAD_SOCKET     0x84
#define CODE_SOCKET_IN_USE  0x85
#define CODE_BAD_NODE       0x86
#define CODE_ECHO_OK        0xc0
#define CODE_SOCKET_READY   0xfe

#define NODE_ALL            0xff
#define VERSION_ADDRESS     0xf800
#define VERSION             0x9b

enum { SOCKET_INACTIVE, SOCKET_READY, SOCKET_FILLED };

#define ETHERNET_MTU        1500
#define IP_HEADER           20
#define IP_MORE_FRAGMENTS   0x2000
#define ARP_SIZE            28
#define ARP_REQUEST         1
#define ARP_REPLY           2

/* UniStride tries ten times, with a pause of 1/60 s */
#define WAIT_NS             (20 * SCALE_MS)
#define NODE_KNOWN_NS       (300 * NANOSECONDS_PER_SECOND)

/* -------- the buffer -------- */

static uint8_t omninet_byte(OmninetState *s, uint32_t addr)
{
    return s->ram[addr % OMNINET_RAM_SIZE];
}

static uint16_t omninet_word(OmninetState *s, uint32_t addr)
{
    return omninet_byte(s, addr) << 8 | omninet_byte(s, addr + 1);
}

/* An address has three bytes, but the buffer is small */
static uint16_t omninet_pointer(OmninetState *s, uint32_t addr)
{
    return omninet_word(s, addr + 1) % OMNINET_RAM_SIZE;
}

static void omninet_store(OmninetState *s, uint32_t addr, const uint8_t *buf,
                          size_t size)
{
    for (size_t i = 0; i < size; i++) {
        s->ram[(addr + i) % OMNINET_RAM_SIZE] = buf[i];
    }
}

static void omninet_store_word(OmninetState *s, uint32_t addr, uint16_t val)
{
    uint8_t buf[2];

    stw_be_p(buf, val);
    omninet_store(s, addr, buf, sizeof(buf));
}

/* -------- the transporter -------- */

/*
 * A flip-flop holds the interrupt.  The host reads the result codes first,
 * and then clears the flip-flop with a line that goes to 0 and back to 1.
 * UNIX would not see a code that changes in between.  So what comes from
 * the network has to wait until the flip-flop is ready for it.
 */
static bool omninet_host_busy(OmninetState *s)
{
    return s->irq_on || !s->irq_enabled;
}

static void omninet_result(OmninetState *s, uint16_t result, uint8_t code)
{
    trace_omninet_result(result, code);
    omninet_store(s, result, &code, 1);
    if (s->irq_enabled) {
        s->irq_on = true;
        qemu_irq_raise(s->irq);
    }
}

static void omninet_finish(OmninetState *s, uint8_t code)
{
    s->waiting = false;
    timer_del(s->wait_timer);
    omninet_result(s, omninet_pointer(s, s->wait_command + 1), code);
}

static void omninet_forget_command(OmninetState *s)
{
    s->waiting = false;
    timer_del(s->wait_timer);
    s->address_bytes = 0;
}

static void omninet_clear_sockets(OmninetState *s)
{
    for (int i = 0; i < OMNINET_SOCKETS; i++) {
        s->socket[i].state = SOCKET_INACTIVE;
    }
    s->part_offset = 0;
}

static OmninetSocket *omninet_socket(OmninetState *s, uint8_t number)
{
    switch (number) {
    case 0x80:
    case 0x90:
    case 0xa0:
    case 0xb0:
        return &s->socket[number >> 4 & 3];
    default:
        return NULL;
    }
}

/* -------- the bridge -------- */

static void omninet_send_frame(OmninetState *s, const uint8_t *to,
                               uint16_t type, uint8_t *frame, size_t size)
{
    memcpy(frame, to, ETH_ALEN);
    memcpy(frame + ETH_ALEN, s->conf.macaddr.a, ETH_ALEN);
    stw_be_p(frame + 2 * ETH_ALEN, type);
    qemu_send_packet(qemu_get_queue(s->nic), frame, MAX(size, ETH_ZLEN));
}

static void omninet_send_arp(OmninetState *s, int op, const uint8_t *to,
                             const uint8_t *target_mac, uint32_t target_ip)
{
    uint8_t frame[ETH_ZLEN] = {};
    uint8_t *arp = frame + ETH_HLEN;

    trace_omninet_arp(op, target_ip);
    stw_be_p(arp, 1);
    stw_be_p(arp + 2, ETH_P_IP);
    arp[4] = ETH_ALEN;
    arp[5] = 4;
    stw_be_p(arp + 6, op);
    memcpy(arp + 8, s->conf.macaddr.a, ETH_ALEN);
    stl_be_p(arp + 14, s->ip);
    memcpy(arp + 18, target_mac, ETH_ALEN);
    stl_be_p(arp + 24, target_ip);
    omninet_send_frame(s, to, ETH_P_ARP, frame, sizeof(frame));
}

/* The guest's network, as far as its node numbers go */
static bool omninet_is_neighbour(OmninetState *s, uint32_t ip)
{
    return s->ip && ip / OMNINET_NODES == s->ip / OMNINET_NODES;
}

static void omninet_learn_ip(OmninetState *s, uint32_t ip)
{
    /* a packet that the guest forwards has the address of another computer */
    if (ip == s->ip || (ip & 0xff) != s->node) {
        return;
    }
    trace_omninet_ip(ip);
    s->ip = ip;
    memset(s->nodes, 0, sizeof(s->nodes));
}

/* Send the message of the command at s->wait_command to a known node */
static void omninet_send_message(OmninetState *s)
{
    static const uint8_t all[ETH_ALEN] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff
    };
    uint8_t frame[ETH_HLEN + ETHERNET_MTU] = {};
    uint16_t data = omninet_pointer(s, s->wait_command + 5);
    uint16_t size = omninet_word(s, s->wait_command + 8);

    for (int i = 0; i < size; i++) {
        frame[ETH_HLEN + i] = omninet_byte(s, data + i);
    }
    trace_omninet_send(s->wait_node, size);
    omninet_send_frame(s, s->wait_node == NODE_ALL ? all :
                       s->nodes[s->wait_node].mac, ETH_P_IP, frame,
                       ETH_HLEN + size);
}

/* The node of the command that waits is there */
static void omninet_node_answers(OmninetState *s)
{
    if (omninet_byte(s, s->wait_command) == CMD_ECHO) {
        omninet_finish(s, CODE_ECHO_OK);
        return;
    }
    omninet_send_message(s);
    omninet_finish(s, CODE_OK);
}

static void omninet_wait_over(void *opaque)
{
    OmninetState *s = opaque;

    if (!s->waiting) {
        return;
    }
    if (omninet_host_busy(s)) {
        timer_mod(s->wait_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
        return;
    }
    omninet_finish(s, CODE_NO_ANSWER);
}

/* Reach a node for the command at s->wait_command */
static void omninet_reach_node(OmninetState *s)
{
    static const uint8_t all[ETH_ALEN] = {
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff
    };
    static const uint8_t nobody[ETH_ALEN];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    OmninetNode *node = &s->nodes[s->wait_node % OMNINET_NODES];
    uint32_t ip = QEMU_ALIGN_DOWN(s->ip, OMNINET_NODES) + s->wait_node;

    if (s->wait_node >= OMNINET_NODES || !s->ip) {
        omninet_finish(s, CODE_NO_ANSWER);
        return;
    }
    if (node->known) {
        omninet_node_answers(s);
        if (now >= node->until) {
            /* ask again now and then: the node can have a new card */
            node->until = now + NODE_KNOWN_NS;
            omninet_send_arp(s, ARP_REQUEST, all, nobody, ip);
        }
        return;
    }
    /* the answer can come before omninet_send_arp returns */
    s->waiting = true;
    timer_mod(s->wait_timer, now + WAIT_NS);
    omninet_send_arp(s, ARP_REQUEST, all, nobody, ip);
}

static void omninet_receive_arp(OmninetState *s, const uint8_t *arp,
                                size_t size)
{
    uint32_t from, to;
    uint16_t op;
    int node;

    if (size < ARP_SIZE || lduw_be_p(arp) != 1 ||
        lduw_be_p(arp + 2) != ETH_P_IP || arp[4] != ETH_ALEN || arp[5] != 4) {
        return;
    }
    op = lduw_be_p(arp + 6);
    from = ldl_be_p(arp + 14);
    to = ldl_be_p(arp + 24);
    if (!s->ip || to != s->ip) {
        return;
    }
    if (omninet_is_neighbour(s, from) && from != s->ip) {
        node = from % OMNINET_NODES;
        s->nodes[node].known = true;
        s->nodes[node].until = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                               NODE_KNOWN_NS;
        memcpy(s->nodes[node].mac, arp + 8, ETH_ALEN);
        if (s->waiting && s->wait_node == node) {
            omninet_node_answers(s);
        }
    }
    if (op == ARP_REQUEST) {
        omninet_send_arp(s, ARP_REPLY, arp + 8, arp + 8, from);
    }
}

static uint8_t omninet_source_node(OmninetState *s, const uint8_t *mac)
{
    for (int i = 0; i < OMNINET_NODES; i++) {
        if (s->nodes[i].known && !memcmp(s->nodes[i].mac, mac, ETH_ALEN)) {
            return i;
        }
    }
    return 0;
}

/* Returns false if the packet, or the rest of it, has to come again */
static bool omninet_receive_ip(OmninetState *s, const uint8_t *mac,
                               const uint8_t *ip, size_t size)
{
    OmninetSocket *sock = &s->socket[0];
    uint8_t node = omninet_source_node(s, mac);
    uint8_t header[60];
    uint16_t total, id, flags, part, left;
    int header_size;
    bool last;

    if (size < IP_HEADER || ip[0] >> 4 != 4) {
        return true;
    }
    header_size = (ip[0] & 0xf) * 4;
    total = lduw_be_p(ip + 2);
    id = lduw_be_p(ip + 4);
    if (header_size < IP_HEADER || total < header_size || total > size ||
        sock->state == SOCKET_INACTIVE || sock->control) {
        return true;
    }
    if (sock->state == SOCKET_FILLED) {
        return false;
    }

    if (total <= sock->length) {
        s->part_offset = 0;
        part = total - header_size;
        memcpy(header, ip, header_size);
        last = true;
    } else {
        if (sock->length < header_size + 8) {
            return true;
        }
        if (s->part_id != id || s->part_offset >= total - header_size) {
            s->part_offset = 0;
        }
        left = total - header_size - s->part_offset;
        part = MIN(left, QEMU_ALIGN_DOWN(sock->length - header_size, 8));
        last = part == left;
        flags = lduw_be_p(ip + 6);
        memcpy(header, ip, header_size);
        stw_be_p(header + 2, header_size + part);
        stw_be_p(header + 6, (flags & (IP_MORE_FRAGMENTS | 0x1fff)) +
                             s->part_offset / 8);
        if (!last) {
            stw_be_p(header + 6, lduw_be_p(header + 6) | IP_MORE_FRAGMENTS);
        }
        stw_be_p(header + 10, 0);
        stw_be_p(header + 10, net_raw_checksum(header, header_size));
    }
    omninet_store(s, sock->data, header, header_size);
    omninet_store(s, sock->data + header_size,
                  ip + header_size + s->part_offset, part);
    s->part_offset = last ? 0 : s->part_offset + part;
    s->part_id = id;

    trace_omninet_receive(node, header_size + part);
    omninet_store(s, sock->result + 1, &node, 1);
    omninet_store_word(s, sock->result + 2, header_size + part);
    sock->state = SOCKET_FILLED;
    omninet_result(s, sock->result, CODE_OK);
    return last;
}

static ssize_t omninet_receive(NetClientState *nc, const uint8_t *buf,
                               size_t size)
{
    OmninetState *s = qemu_get_nic_opaque(nc);
    uint16_t type;

    if (!s->running || size < ETH_HLEN ||
        (!is_broadcast_ether_addr(buf) &&
         memcmp(buf, s->conf.macaddr.a, ETH_ALEN))) {
        return size;
    }
    type = lduw_be_p(buf + 2 * ETH_ALEN);
    if (type != ETH_P_ARP && type != ETH_P_IP) {
        return size;
    }
    if (omninet_host_busy(s)) {
        return 0;
    }
    if (type == ETH_P_ARP) {
        omninet_receive_arp(s, buf + ETH_HLEN, size - ETH_HLEN);
    } else if (!omninet_receive_ip(s, buf + ETH_ALEN, buf + ETH_HLEN,
                                   size - ETH_HLEN)) {
        return 0;
    }
    return size;
}

/* -------- the commands -------- */

static void omninet_send(OmninetState *s)
{
    uint32_t cmd = s->wait_command;
    uint16_t data = omninet_pointer(s, cmd + 5);
    uint16_t size = omninet_word(s, cmd + 8);
    uint8_t node = s->wait_node = omninet_byte(s, cmd + 11);

    if (!omninet_socket(s, omninet_byte(s, cmd + 4))) {
        omninet_finish(s, CODE_BAD_SOCKET);
    } else if (node != NODE_ALL && node >= 0x80) {
        omninet_finish(s, CODE_BAD_NODE);
    } else if (omninet_byte(s, cmd + 4) != 0x80 || omninet_byte(s, cmd + 10) ||
               size < IP_HEADER || omninet_byte(s, data) >> 4 != 4) {
        qemu_log_mask(LOG_UNIMP, "omninet: a message that is not IP\n");
        omninet_finish(s, node == NODE_ALL ? CODE_OK : CODE_NO_ANSWER);
    } else if (size > ETHERNET_MTU) {
        omninet_finish(s, CODE_TOO_LONG);
    } else {
        omninet_learn_ip(s, (uint32_t)omninet_word(s, data + 12) << 16 |
                            omninet_word(s, data + 14));
        if (node == NODE_ALL) {
            omninet_send_message(s);
            omninet_finish(s, CODE_OK);
        } else {
            omninet_reach_node(s);
        }
    }
}

static void omninet_setup_receive(OmninetState *s)
{
    uint32_t cmd = s->wait_command;
    OmninetSocket *sock = omninet_socket(s, omninet_byte(s, cmd + 4));

    if (!sock) {
        omninet_finish(s, CODE_BAD_SOCKET);
    } else if (sock->state == SOCKET_READY) {
        omninet_finish(s, CODE_SOCKET_IN_USE);
    } else {
        sock->state = SOCKET_READY;
        sock->result = omninet_pointer(s, cmd + 1);
        sock->data = omninet_pointer(s, cmd + 5);
        sock->length = omninet_word(s, cmd + 8);
        sock->control = omninet_byte(s, cmd + 10);
        omninet_finish(s, CODE_SOCKET_READY);
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }
}

static void omninet_command(OmninetState *s, uint32_t cmd)
{
    OmninetSocket *sock;
    uint8_t code = omninet_byte(s, cmd);

    trace_omninet_command(cmd, code);
    s->wait_command = cmd % OMNINET_RAM_SIZE;
    switch (code) {
    case CMD_SEND:
        omninet_send(s);
        break;
    case CMD_SETUP_RECEIVE:
        omninet_setup_receive(s);
        break;
    case CMD_END_RECEIVE:
        sock = omninet_socket(s, omninet_byte(s, cmd + 4));
        if (sock) {
            sock->state = SOCKET_INACTIVE;
        }
        omninet_finish(s, sock ? CODE_OK : CODE_BAD_SOCKET);
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
        break;
    case CMD_INITIALIZE:
        omninet_clear_sockets(s);
        s->node = s->node_latch;
        omninet_finish(s, s->node);
        break;
    case CMD_WHO_AM_I:
        omninet_finish(s, s->node);
        break;
    case CMD_ECHO:
        s->wait_node = omninet_byte(s, cmd + 4);
        if (s->wait_node >= 0x80) {
            omninet_finish(s, CODE_BAD_NODE);
        } else {
            omninet_reach_node(s);
        }
        break;
    case CMD_PEEK_POKE:
        omninet_finish(s, !omninet_byte(s, cmd + 6) &&
                          omninet_word(s, cmd + 4) == VERSION_ADDRESS ?
                          VERSION : 0);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "omninet: command 0x%02x\n", code);
        break;
    }
}

void omninet_set_lines(OmninetState *s, bool run, bool irq_enable)
{
    bool clear = irq_enable && !s->irq_enabled;

    s->irq_enabled = irq_enable;
    if (!irq_enable && s->irq_on) {
        s->irq_on = false;
        qemu_irq_lower(s->irq);
    }
    if (run != s->running) {
        trace_omninet_run(run, s->node_latch);
        s->running = run;
        s->node = s->node_latch;
        omninet_forget_command(s);
        omninet_clear_sockets(s);
    }
    if (clear) {
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
    }
}

/* -------- the registers -------- */

static uint64_t omninet_read(void *opaque, hwaddr addr, unsigned size)
{
    OmninetState *s = opaque;
    uint8_t val;

    switch (addr & 0xf) {
    case REG_ADDRESS_HIGH:
        return s->running && !s->waiting ? STATUS_READY : 0;
    case REG_ADDRESS_LOW:
        return omninet_byte(s, s->counter);
    case REG_DATA:
        val = omninet_byte(s, s->counter);
        s->counter = (s->counter + 1) % OMNINET_RAM_SIZE;
        return val;
    default:
        return 0xff;
    }
}

static void omninet_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    OmninetState *s = opaque;

    switch (addr & 0xf) {
    case REG_ADDRESS_HIGH:
        s->counter = deposit32(s->counter, 8, 4, val);
        break;
    case REG_ADDRESS_LOW:
        s->counter = deposit32(s->counter, 0, 8, val);
        break;
    case REG_DATA:
        s->ram[s->counter] = val;
        s->counter = (s->counter + 1) % OMNINET_RAM_SIZE;
        break;
    case REG_COMMAND:
        if (!s->running || s->waiting) {
            qemu_log_mask(LOG_GUEST_ERROR, "omninet: not ready\n");
            break;
        }
        s->address = s->address << 8 | val;
        if (++s->address_bytes == 3) {
            s->address_bytes = 0;
            omninet_command(s, s->address & 0xffffff);
        }
        break;
    case REG_NODE:
        s->node_latch = val % OMNINET_NODES;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps omninet_ops = {
    .read = omninet_read,
    .write = omninet_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- the device -------- */

static NetClientInfo net_omninet_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = omninet_receive,
};

static void omninet_reset_hold(Object *obj, ResetType type)
{
    OmninetState *s = OMNINET(obj);

    omninet_forget_command(s);
    omninet_clear_sockets(s);
    s->running = false;
    s->counter = 0;
    s->node_latch = 0;
    s->node = 0;
    s->ip = 0;
    memset(s->nodes, 0, sizeof(s->nodes));
    s->irq_enabled = false;
    s->irq_on = false;
    qemu_irq_lower(s->irq);
}

static void omninet_realize(DeviceState *dev, Error **errp)
{
    OmninetState *s = OMNINET(dev);

    memory_region_init_io(&s->mmio, OBJECT(dev), &omninet_ops, s,
                          TYPE_OMNINET, REG_WINDOW);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    s->wait_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, omninet_wait_over, s);

    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&net_omninet_info, &s->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static int omninet_post_load(void *opaque, int version_id)
{
    OmninetState *s = opaque;

    if (s->counter >= OMNINET_RAM_SIZE || s->address_bytes > 2 ||
        s->node >= OMNINET_NODES) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_omninet_socket = {
    .name = "omninet-socket",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(state, OmninetSocket),
        VMSTATE_UINT8(control, OmninetSocket),
        VMSTATE_UINT16(result, OmninetSocket),
        VMSTATE_UINT16(data, OmninetSocket),
        VMSTATE_UINT16(length, OmninetSocket),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_omninet_node = {
    .name = "omninet-node",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(known, OmninetNode),
        VMSTATE_UINT8_ARRAY(mac, OmninetNode, 6),
        VMSTATE_INT64(until, OmninetNode),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_omninet = {
    .name = TYPE_OMNINET,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = omninet_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(ram, OmninetState, OMNINET_RAM_SIZE),
        VMSTATE_UINT16(counter, OmninetState),
        VMSTATE_UINT8(node_latch, OmninetState),
        VMSTATE_BOOL(irq_enabled, OmninetState),
        VMSTATE_BOOL(irq_on, OmninetState),
        VMSTATE_BOOL(running, OmninetState),
        VMSTATE_UINT8(node, OmninetState),
        VMSTATE_UINT8(address_bytes, OmninetState),
        VMSTATE_UINT32(address, OmninetState),
        VMSTATE_STRUCT_ARRAY(socket, OmninetState, OMNINET_SOCKETS, 1,
                             vmstate_omninet_socket, OmninetSocket),
        VMSTATE_BOOL(waiting, OmninetState),
        VMSTATE_UINT8(wait_node, OmninetState),
        VMSTATE_UINT16(wait_command, OmninetState),
        VMSTATE_TIMER_PTR(wait_timer, OmninetState),
        VMSTATE_UINT32(ip, OmninetState),
        VMSTATE_STRUCT_ARRAY(nodes, OmninetState, OMNINET_NODES, 1,
                             vmstate_omninet_node, OmninetNode),
        VMSTATE_UINT16(part_offset, OmninetState),
        VMSTATE_UINT16(part_id, OmninetState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property omninet_properties[] = {
    DEFINE_NIC_PROPERTIES(OmninetState, conf),
};

static void omninet_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "Corvus Omninet transporter, bridged to Ethernet";
    dc->realize = omninet_realize;
    dc->vmsd = &vmstate_omninet;
    rc->phases.hold = omninet_reset_hold;
    device_class_set_props(dc, omninet_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo omninet_types[] = {
    {
        .name = TYPE_OMNINET,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(OmninetState),
        .class_init = omninet_class_init,
    },
};

DEFINE_TYPES(omninet_types)
