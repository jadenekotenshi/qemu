/*
 * Cartridge tape drive with the QIC-02 interface
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_QIC02_H
#define HW_BLOCK_QIC02_H

#include "hw/core/qdev.h"
#include "hw/block/block.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_QIC02_TAPE "qic02-tape"
OBJECT_DECLARE_SIMPLE_TYPE(QIC02State, QIC02_TAPE)

#define QIC02_BLOCK     512
#define QIC02_STATUS    6

/*
 * The host has the lines ONLINE, REQUEST and RESET, and the bus.  The drive
 * has READY, EXCEPTION and DIRECTION, true here when they are asserted.
 * XFER and ACK are one call for each byte.
 */
struct QIC02State {
    DeviceState parent_obj;

    BlockConf conf;
    void (*changed)(void *opaque);  /* after READY or EXCEPTION changed */
    void *opaque;
    QEMUTimer *timer;

    bool ready, exception, direction;
    bool online, request, in_reset;
    uint8_t phase;
    uint8_t command;
    uint8_t mode;           /* 0, or the READ or WRITE command that is on */
    uint8_t status[QIC02_STATUS];
    uint8_t status_pos;

    uint64_t pos;           /* in the .tap image */
    uint8_t buf[QIC02_BLOCK];
    uint32_t buf_pos;
    bool buf_full;
};

void qic02_set_lines(QIC02State *s, uint8_t bus, bool online, bool request,
                     bool reset);
/* The byte on the bus while the drive has the direction line */
uint8_t qic02_bus(QIC02State *s);
/* One byte with XFER and ACK; false if the drive does not answer */
bool qic02_read_byte(QIC02State *s, uint8_t *val);
bool qic02_write_byte(QIC02State *s, uint8_t val);
bool qic02_can_transfer(QIC02State *s);

#endif
