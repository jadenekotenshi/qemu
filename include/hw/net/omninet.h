/*
 * Corvus Omninet transporter with a buffer, bridged to Ethernet
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_OMNINET_H
#define HW_NET_OMNINET_H

#include "hw/core/sysbus.h"
#include "net/net.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_OMNINET "omninet"
OBJECT_DECLARE_SIMPLE_TYPE(OmninetState, OMNINET)

#define OMNINET_RAM_SIZE    4096
#define OMNINET_SOCKETS     4
#define OMNINET_NODES       64

typedef struct OmninetSocket {
    uint8_t state;
    uint8_t control;                /* bytes of control information */
    uint16_t result, data, length;
} OmninetSocket;

/* A computer on the Ethernet, seen as a node of the Omninet */
typedef struct OmninetNode {
    bool known;
    uint8_t mac[6];
    int64_t until;
} OmninetNode;

/*
 * Sysbus MMIO region 0 is the registers as the Stride 440 has them, sysbus
 * IRQ 0 is the flip-flop that holds the interrupt.
 */
struct OmninetState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    NICState *nic;
    NICConf conf;

    /* the host's side */
    uint8_t ram[OMNINET_RAM_SIZE];
    uint16_t counter;
    uint8_t node_latch;
    bool irq_enabled, irq_on;

    /* the transporter */
    bool running;
    uint8_t node;
    uint8_t address_bytes;          /* of the next command, so far */
    uint32_t address;
    OmninetSocket socket[OMNINET_SOCKETS];
    bool waiting;                   /* for a node to answer */
    uint8_t wait_node;
    uint16_t wait_command;
    QEMUTimer *wait_timer;

    /* the bridge */
    uint32_t ip;                    /* of the guest; 0: not known yet */
    OmninetNode nodes[OMNINET_NODES];
    uint16_t part_offset;           /* how much of a long packet is over */
    uint16_t part_id;
};

/*
 * The two lines from the board: run is the reset line, 0 in reset;
 * irq_enable is 0 to clear the interrupt.
 */
void omninet_set_lines(OmninetState *s, bool run, bool irq_enable);

#endif
