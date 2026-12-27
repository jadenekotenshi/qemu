/*
 * National Semiconductor MM58167 real time clock
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Eight counters in BCD, from milliseconds to months, and as many latches.
 * The chip has no year and its February always has 28 days: the system
 * software keeps the year.  Read and write of the counters and latches are
 * modelled, the status bit that says that a counter changed during a read,
 * and the interrupts: when the latches equal the counters, and each 1/10 s,
 * second, minute, hour, day, week and month.
 *
 * Reference: National Semiconductor MM58167A data sheet.
 */

#include "qemu/osdep.h"
#include "qemu/bcd.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/rtc/mm58167.h"
#include "migration/vmstate.h"
#include "system/rtc.h"
#include "trace.h"

enum {
    CNT_MSEC,           /* tens of the 1/1000 s in the high digit */
    CNT_HUNDREDTHS,
    CNT_SEC,
    CNT_MIN,
    CNT_HOUR,
    CNT_WDAY,           /* 1 to 7 */
    CNT_MDAY,
    CNT_MONTH,
};

#define REG_LATCH       0x08
#define REG_IRQ_STATUS  0x10
#define REG_IRQ_CONTROL 0x11
#define REG_CNT_RESET   0x12
#define REG_RAM_RESET   0x13
#define REG_STATUS      0x14
#define REG_GO          0x15
#define REG_STANDBY     0x16

#define IRQ_COMPARE     0x01
#define IRQ_TENTH       0x02
#define IRQ_SECOND      0x04
#define IRQ_MINUTE      0x08
#define IRQ_HOUR        0x10
#define IRQ_DAY         0x20
#define IRQ_WEEK        0x40
#define IRQ_MONTH       0x80

static int mm58167_month_days(int month)
{
    static const uint8_t days[] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };

    return days[(month - 1) % 12];
}

/* Bring the counters up to the time now */
static void mm58167_advance(MM58167State *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t secs = (now - s->base_ns) / NANOSECONDS_PER_SECOND;
    int64_t t;

    if (secs <= 0) {
        return;
    }
    s->base_ns += secs * NANOSECONDS_PER_SECOND;
    t = s->counter[CNT_SEC] + secs;
    s->counter[CNT_SEC] = t % 60;
    t = s->counter[CNT_MIN] + t / 60;
    s->counter[CNT_MIN] = t % 60;
    t = s->counter[CNT_HOUR] + t / 60;
    s->counter[CNT_HOUR] = t % 24;
    for (t /= 24; t; t--) {
        s->counter[CNT_WDAY] = s->counter[CNT_WDAY] % 7 + 1;
        if (++s->counter[CNT_MDAY] >
            mm58167_month_days(s->counter[CNT_MONTH])) {
            s->counter[CNT_MDAY] = 1;
            s->counter[CNT_MONTH] = s->counter[CNT_MONTH] % 12 + 1;
        }
    }
}

/* -------- the interrupts -------- */

/* A digit of a latch with both high bits set equals any digit */
static bool mm58167_digits_match(uint8_t latch, uint8_t counter)
{
    uint8_t diff = latch ^ counter;

    return ((latch & 0xc0) == 0xc0 || !(diff & 0xf0)) &&
           ((latch & 0x0c) == 0x0c || !(diff & 0x0f));
}

static bool mm58167_compare(MM58167State *s, int ms)
{
    /* the counter of the 1/1000 s has a high digit only */
    if (!mm58167_digits_match(s->latch[CNT_MSEC] | 0x0c, (ms % 10) << 4) ||
        !mm58167_digits_match(s->latch[CNT_HUNDREDTHS], to_bcd(ms / 10))) {
        return false;
    }
    for (int i = CNT_SEC; i <= CNT_MONTH; i++) {
        if (!mm58167_digits_match(s->latch[i], to_bcd(s->counter[i]))) {
            return false;
        }
    }
    return true;
}

/* The next millisecond after the given time that can raise an interrupt */
static void mm58167_rearm(MM58167State *s, int64_t after)
{
    /* the time can be before base_ns if the host was late: stay above 0 */
    const int bias = 10000;
    int64_t ms = (after - s->base_ns) / SCALE_MS + 1 + bias;
    int step = 1000;

    if (!s->irq_control) {
        timer_del(s->timer);
        return;
    }
    if (s->irq_control & IRQ_COMPARE) {
        /* each 1 ms, or each 10 ms if the latch has a digit for 1/1000 s */
        step = 1;
        if ((s->latch[CNT_MSEC] & 0xc0) != 0xc0) {
            int digit = s->latch[CNT_MSEC] >> 4;

            ms += (digit - ms % 10 + 10) % 10;
        }
    } else if (s->irq_control & IRQ_TENTH) {
        step = 100;
    }
    s->due_ns = s->base_ns + (QEMU_ALIGN_UP(ms, step) - bias) * SCALE_MS;
    timer_mod(s->timer, s->due_ns);
}

/*
 * The host can be late.  What counts is the time the tick was due, and the
 * one after it follows as soon as the guest has read the status: a guest
 * that counts the interrupts keeps the right time.
 */
static void mm58167_tick(void *opaque)
{
    MM58167State *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint8_t old[MM58167_COUNTERS];
    int ms;

    if (now - s->due_ns > NANOSECONDS_PER_SECOND) {
        s->due_ns = s->base_ns + (now - s->base_ns) / SCALE_MS * SCALE_MS;
    }
    ms = (s->due_ns - s->base_ns) / SCALE_MS % 1000;
    if (ms < 0) {
        ms += 1000;
    }
    mm58167_advance(s);
    if (mm58167_compare(s, ms)) {
        s->irq_status |= IRQ_COMPARE;
    }
    if (ms % 100 == 0) {
        s->irq_status |= IRQ_TENTH;
    }
    memcpy(old, s->seen, sizeof(old));
    memcpy(s->seen, s->counter, sizeof(old));
    if (s->seen_ns != s->base_ns) {
        s->seen_ns = s->base_ns;
        s->irq_status |= IRQ_SECOND;
        if (s->counter[CNT_MIN] != old[CNT_MIN]) {
            s->irq_status |= IRQ_MINUTE;
        }
        if (s->counter[CNT_HOUR] != old[CNT_HOUR]) {
            s->irq_status |= IRQ_HOUR;
        }
        if (s->counter[CNT_MDAY] != old[CNT_MDAY]) {
            s->irq_status |= IRQ_DAY;
        }
        if (s->counter[CNT_WDAY] < old[CNT_WDAY]) {
            s->irq_status |= IRQ_WEEK;
        }
        if (s->counter[CNT_MONTH] != old[CNT_MONTH]) {
            s->irq_status |= IRQ_MONTH;
        }
    }
    s->irq_status &= s->irq_control;
    if (s->irq_status) {
        /* mm58167_read() goes on */
        qemu_irq_raise(s->irq);
    } else {
        mm58167_rearm(s, s->due_ns);
    }
}

/* The guest wants other interrupts: from now on */
static void mm58167_restart(MM58167State *s)
{
    memcpy(s->seen, s->counter, sizeof(s->seen));
    s->seen_ns = s->base_ns;
    s->irq_status &= s->irq_control;
    qemu_set_irq(s->irq, s->irq_status != 0);
    if (!s->irq_status) {
        mm58167_rearm(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static uint64_t mm58167_read(void *opaque, hwaddr addr, unsigned size)
{
    MM58167State *s = opaque;
    int reg = addr >> s->reg_shift;
    uint8_t val = 0;
    int64_t ms;

    mm58167_advance(s);
    ms = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->base_ns) / SCALE_MS;

    switch (reg) {
    case CNT_MSEC:
        val = (ms % 10) << 4;
        s->read_second = s->base_ns;
        break;
    case CNT_HUNDREDTHS:
        val = to_bcd(ms / 10 % 100);
        s->read_second = s->base_ns;
        break;
    case CNT_SEC ... CNT_MONTH:
        val = to_bcd(s->counter[reg]);
        s->read_second = s->base_ns;
        break;
    case REG_LATCH ... REG_LATCH + MM58167_COUNTERS - 1:
        val = s->latch[reg - REG_LATCH];
        break;
    case REG_IRQ_STATUS:
        val = s->irq_status;
        if (val) {
            s->irq_status = 0;
            qemu_irq_lower(s->irq);
            mm58167_rearm(s, s->due_ns);
        }
        break;
    case REG_STATUS:
        val = s->read_second != s->base_ns;
        s->read_second = s->base_ns;
        break;
    default:
        break;
    }
    trace_mm58167_read(reg, val);
    return val;
}

static void mm58167_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    static const uint8_t min[MM58167_COUNTERS] = { 0, 0, 0, 0, 0, 1, 1, 1 };
    static const uint8_t max[MM58167_COUNTERS] = {
        99, 99, 59, 59, 23, 7, 31, 12
    };
    MM58167State *s = opaque;
    int reg = addr >> s->reg_shift;

    trace_mm58167_write(reg, val);
    mm58167_advance(s);
    switch (reg) {
    case CNT_MSEC:
    case CNT_HUNDREDTHS:
        break;
    case CNT_SEC ... CNT_MONTH:
        s->counter[reg] = MAX(min[reg], MIN(from_bcd(val), max[reg]));
        s->read_second = s->base_ns;
        break;
    case REG_LATCH ... REG_LATCH + MM58167_COUNTERS - 1:
        s->latch[reg - REG_LATCH] = val;
        mm58167_restart(s);
        break;
    case REG_IRQ_CONTROL:
        s->irq_control = val;
        mm58167_restart(s);
        break;
    case REG_CNT_RESET:
        for (int i = 0; i < MM58167_COUNTERS; i++) {
            if (val & (1 << i)) {
                s->counter[i] = i >= CNT_WDAY;
            }
        }
        break;
    case REG_RAM_RESET:
        for (int i = 0; i < MM58167_COUNTERS; i++) {
            if (val & (1 << i)) {
                s->latch[i] = 0;
            }
        }
        mm58167_restart(s);
        break;
    case REG_GO:
        /* starts the second again */
        s->base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->read_second = s->base_ns;
        mm58167_restart(s);
        break;
    default:
        break;
    }
}

static const MemoryRegionOps mm58167_ops = {
    .read = mm58167_read,
    .write = mm58167_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* A battery keeps the chip going: it is set once, not at each reset. */
static void mm58167_realize(DeviceState *dev, Error **errp)
{
    MM58167State *s = MM58167(dev);
    struct tm tm;

    memory_region_init_io(&s->mmio, OBJECT(dev), &mm58167_ops, s,
                          TYPE_MM58167, 32 << s->reg_shift);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mm58167_tick, s);

    qemu_get_timedate(&tm, 0);
    s->counter[CNT_SEC] = MIN(tm.tm_sec, 59);
    s->counter[CNT_MIN] = tm.tm_min;
    s->counter[CNT_HOUR] = tm.tm_hour;
    s->counter[CNT_WDAY] = tm.tm_wday + 1;
    s->counter[CNT_MDAY] = tm.tm_mday;
    s->counter[CNT_MONTH] = tm.tm_mon + 1;
    s->base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->read_second = s->base_ns;
}

static const VMStateDescription vmstate_mm58167 = {
    .name = TYPE_MM58167,
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(counter, MM58167State, MM58167_COUNTERS),
        VMSTATE_INT64(base_ns, MM58167State),
        VMSTATE_UINT8_ARRAY(latch, MM58167State, MM58167_COUNTERS),
        VMSTATE_UINT8(irq_control, MM58167State),
        VMSTATE_INT64(read_second, MM58167State),
        VMSTATE_UINT8_V(irq_status, MM58167State, 2),
        VMSTATE_TIMER_PTR_V(timer, MM58167State, 2),
        VMSTATE_INT64_V(due_ns, MM58167State, 2),
        VMSTATE_UINT8_ARRAY_V(seen, MM58167State, MM58167_COUNTERS, 2),
        VMSTATE_INT64_V(seen_ns, MM58167State, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const Property mm58167_properties[] = {
    /* the registers are 1 << reg-shift bytes apart */
    DEFINE_PROP_UINT8("reg-shift", MM58167State, reg_shift, 0),
};

static void mm58167_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "National Semiconductor MM58167 real time clock";
    dc->realize = mm58167_realize;
    dc->vmsd = &vmstate_mm58167;
    device_class_set_props(dc, mm58167_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo mm58167_types[] = {
    {
        .name = TYPE_MM58167,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MM58167State),
        .class_init = mm58167_class_init,
    },
};

DEFINE_TYPES(mm58167_types)
