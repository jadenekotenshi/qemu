/*
 * National Semiconductor MM58167 real time clock
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_RTC_MM58167_H
#define HW_RTC_MM58167_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_MM58167 "mm58167"
OBJECT_DECLARE_SIMPLE_TYPE(MM58167State, MM58167)

#define MM58167_COUNTERS    8

struct MM58167State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *timer;       /* the next interrupt that can come */
    uint8_t reg_shift;

    /* the counters, in binary, as they were at base_ns */
    uint8_t counter[MM58167_COUNTERS];
    int64_t base_ns;
    uint8_t latch[MM58167_COUNTERS];
    uint8_t irq_control;
    uint8_t irq_status;
    int64_t read_second;    /* the second of the last counter read */
    int64_t due_ns;         /* when the timer's interrupt is due */
    /* the counters at the last interrupt */
    uint8_t seen[MM58167_COUNTERS];
    int64_t seen_ns;
};

#endif
