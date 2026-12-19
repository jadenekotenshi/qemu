/*
 * SEEQ 8005 Advanced Ethernet Data Link Controller.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_SEEQ8005_H
#define HW_NET_SEEQ8005_H

#include "hw/core/qdev.h"
#include "net/net.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_SEEQ8005 "seeq8005"
OBJECT_DECLARE_SIMPLE_TYPE(SEEQ8005State, SEEQ8005)

#define SEEQ8005_RAM_SIZE 0x10000

struct SEEQ8005State {
    DeviceState parent_obj;

    NICState *nic;
    NICConf conf;
    qemu_irq irq;
    QEMUTimer *tx_timer;

    uint8_t ram[SEEQ8005_RAM_SIZE];   /* the buffer memory on the board */
    uint16_t command;                 /* the last command written */
    uint16_t status;
    uint16_t config1, config2;
    uint16_t rx_end;                  /* Receive End Area, in bytes */
    uint16_t rx_ptr;                  /* where the next frame goes */
    uint16_t tx_ptr;                  /* the next transmit header */
    uint16_t dma_addr;                /* the buffer window's address */
    uint16_t tx_end;                  /* end of the transmit area */
    uint8_t station[6][6];            /* station address registers */
};

/* The eight 16-bit registers: reg is address lines A1-A3 */
uint16_t seeq8005_read(SEEQ8005State *s, unsigned reg);
void seeq8005_write(SEEQ8005State *s, unsigned reg, uint16_t val);

#endif
