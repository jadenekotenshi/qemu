/*
 * AMD Am9513 system timing controller
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_TIMER_AM9513_H
#define HW_TIMER_AM9513_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_AM9513 "am9513"
OBJECT_DECLARE_SIMPLE_TYPE(AM9513State, AM9513)

#define AM9513_COUNTERS 5

typedef struct AM9513Counter {
    AM9513State *chip;
    QEMUTimer *timer;
    qemu_irq out;

    uint16_t mode;
    uint16_t load;
    uint16_t hold;
    uint16_t count;         /* the count while the counter does not run */
    int64_t start_ns;       /* when it was COUNT, while it runs */
    bool armed;
    bool toggle;            /* the output flip-flop */
    bool from_load;         /* the next reload is not the hold register's */
    bool unused;            /* see am9513_set_output_used() */
} AM9513Counter;

struct AM9513State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    uint32_t frequency;
    bool fout_gate1;        /* the board wires FOUT to GATE 1 */

    AM9513Counter counter[AM9513_COUNTERS];
    uint16_t master_mode;
    uint16_t status;
    uint8_t pointer;        /* element << 3 | group, as in the command */
    bool pointer_off;       /* the data pointer does not advance */
    bool bus16;
    bool high_byte;         /* an 8-bit bus takes the high byte next */
    uint16_t latch;         /* and has the low one here */
};

/*
 * Tell the chip that its board ignores the output of a counter (1 to 5) for
 * now, so that it does not wake the host at each terminal count.
 */
void am9513_set_output_used(AM9513State *s, int counter, bool used);

#endif
