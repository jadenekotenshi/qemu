/*
 * Winchester and tape interface of the Stride 400 series
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_STRIDE_WD_H
#define HW_BLOCK_STRIDE_WD_H

#include "hw/core/sysbus.h"
#include "hw/block/block.h"
#include "hw/block/qic02.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_STRIDE_WD "stride-wd"
OBJECT_DECLARE_SIMPLE_TYPE(StrideWDState, STRIDE_WD)

#define STRIDE_WD_DRIVES    4
#define STRIDE_WD_BUFFER    10240
/* a track in the image: the buffer, then a sector for the controller */
#define STRIDE_WD_TRACK     (STRIDE_WD_BUFFER + 512)

/* The interrupts, as sysbus IRQs */
enum {
    STRIDE_WD_IRQ_TAPE_READY,
    STRIDE_WD_IRQ_TAPE_EXCEPTION,
    STRIDE_WD_IRQ_SEEK,
    STRIDE_WD_IRQ_DONE,
    STRIDE_WD_IRQS,
};

typedef struct StrideWDDrive {
    BlockConf conf;
    uint16_t cylinders, heads;
    uint16_t cylinder;      /* where the heads are */
} StrideWDDrive;

struct StrideWDState {
    SysBusDevice parent_obj;

    MemoryRegion mmio, tape_mmio;
    qemu_irq irq[STRIDE_WD_IRQS];
    StrideWDDrive drive[STRIDE_WD_DRIVES];
    QIC02State tape;
    bool has_tape;
    QEMUTimer *timer;       /* a transfer that waits for the index */
    QEMUTimer *seek_timer;

    uint8_t select, control, tape_control;
    uint16_t address;       /* of the next byte in the buffer */
    uint16_t count;         /* goes up to 0xffff: bytes or steps */
    bool crc_bad;
    bool seeking;
    uint8_t buffer[STRIDE_WD_BUFFER];

    uint8_t tape_out, tape_in;
    bool tape_ready_latch, tape_exception_latch;
    bool tape_timeout;
    bool tape_was_ready, tape_was_exception;
};

#endif
