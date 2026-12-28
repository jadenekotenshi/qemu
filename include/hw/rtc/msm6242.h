/*
 * OKI MSM6242 real time clock
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_RTC_MSM6242_H
#define HW_RTC_MSM6242_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MSM6242 "msm6242"
OBJECT_DECLARE_SIMPLE_TYPE(MSM6242State, MSM6242)

#define MSM6242_DIGITS  13

struct MSM6242State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    QEMUTimer *timer;

    uint8_t digit[MSM6242_DIGITS];  /* what the host reads */
    bool changed;                   /* the host wrote to the digits */
    uint8_t cd, ce, cf;
    int64_t offset;                 /* seconds, against the host's clock */
};

#endif
