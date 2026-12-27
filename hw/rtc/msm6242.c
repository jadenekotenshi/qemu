/*
 * OKI MSM6242 real time clock
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Sixteen registers of 4 bits: the time and the date in decimal digits,
 * with two digits for the year, and three control registers.  The upper
 * four bits of a register read as 0.  STD.P has an interrupt each 1/64
 * second, second, minute or hour, at the turn of the clock.  The digit of
 * the ten years has four bits and does not stop at 9: 1900 to 2059 fit.
 *
 * The chip counts all the time.  Here the digits are taken from the host's
 * clock when the guest reads them; while HOLD or STOP is set they stand
 * still.  A write to them moves the clock when HOLD and STOP are off again.
 *
 * Reference: OKI MSM6242B data sheet.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/cutils.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/rtc/msm6242.h"
#include "migration/vmstate.h"
#include "system/rtc.h"
#include "trace.h"

enum {
    REG_S1, REG_S10, REG_MI1, REG_MI10, REG_H1, REG_H10, REG_D1, REG_D10,
    REG_MO1, REG_MO10, REG_Y1, REG_Y10, REG_W, REG_CD, REG_CE, REG_CF,
};

#define H10_PM          0x04

#define CD_HOLD         0x01
#define CD_IRQ          0x04
#define CD_ADJUST       0x08

#define CE_MASK         0x01
#define CE_INTERRUPT    0x02    /* or a pulse, which nobody sees here */

#define CF_STOP         0x02
#define CF_24H          0x04

static bool msm6242_stands(MSM6242State *s)
{
    return (s->cd & CD_HOLD) || (s->cf & CF_STOP);
}

static void msm6242_get(MSM6242State *s)
{
    struct tm tm;
    int hour;

    if (msm6242_stands(s) || s->changed) {
        return;
    }
    qemu_get_timedate(&tm, s->offset);
    hour = tm.tm_hour;
    if (!(s->cf & CF_24H)) {
        hour = hour % 12 ?: 12;
    }
    s->digit[REG_S1] = tm.tm_sec % 10;
    s->digit[REG_S10] = tm.tm_sec / 10;
    s->digit[REG_MI1] = tm.tm_min % 10;
    s->digit[REG_MI10] = tm.tm_min / 10;
    s->digit[REG_H1] = hour % 10;
    s->digit[REG_H10] = hour / 10;
    if (!(s->cf & CF_24H) && tm.tm_hour >= 12) {
        s->digit[REG_H10] |= H10_PM;
    }
    s->digit[REG_D1] = tm.tm_mday % 10;
    s->digit[REG_D10] = tm.tm_mday / 10;
    s->digit[REG_MO1] = (tm.tm_mon + 1) % 10;
    s->digit[REG_MO10] = (tm.tm_mon + 1) / 10;
    s->digit[REG_Y1] = tm.tm_year % 10;
    /*
     * After 1999 this is more than 9: the register has 4 bits, and that is
     * what a program puts there that counts the years from 1900.
     */
    s->digit[REG_Y10] = tm.tm_year / 10 & 0xf;
    s->digit[REG_W] = tm.tm_wday;
}

static void msm6242_set(MSM6242State *s)
{
    struct tm tm = { 0 };

    if (msm6242_stands(s) || !s->changed) {
        return;
    }
    s->changed = false;
    tm.tm_sec = s->digit[REG_S10] * 10 + s->digit[REG_S1];
    tm.tm_min = s->digit[REG_MI10] * 10 + s->digit[REG_MI1];
    tm.tm_hour = (s->digit[REG_H10] & 3) * 10 + s->digit[REG_H1];
    if (!(s->cf & CF_24H)) {
        tm.tm_hour = tm.tm_hour % 12 +
                     (s->digit[REG_H10] & H10_PM ? 12 : 0);
    }
    tm.tm_mday = s->digit[REG_D10] * 10 + s->digit[REG_D1];
    tm.tm_mon = s->digit[REG_MO10] * 10 + s->digit[REG_MO1] - 1;
    tm.tm_year = s->digit[REG_Y10] * 10 + s->digit[REG_Y1];
    if (tm.tm_year < 70) {
        tm.tm_year += 100;
    }
    s->offset = qemu_timedate_diff(&tm);
}

/* The next turn of the period in bits 2 and 3 of CE */
static void msm6242_arm(MSM6242State *s)
{
    static const int64_t period_ms[] = { 0, 1000, 60 * 1000, 3600 * 1000 };
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t period = period_ms[extract32(s->ce, 2, 2)] * SCALE_MS;

    if ((s->ce & CE_MASK) || !(s->ce & CE_INTERRUPT) || (s->cf & CF_STOP)) {
        timer_del(s->timer);
    } else if (!period) {
        timer_mod(s->timer, now + NANOSECONDS_PER_SECOND / 64);
    } else {
        struct tm tm;
        int64_t gone;

        qemu_get_timedate(&tm, s->offset);
        gone = ((tm.tm_min * 60 + tm.tm_sec) * NANOSECONDS_PER_SECOND) %
               period;
        timer_mod(s->timer, now + period - gone);
    }
}

static void msm6242_timer(void *opaque)
{
    MSM6242State *s = opaque;

    s->cd |= CD_IRQ;
    qemu_irq_raise(s->irq);
    msm6242_arm(s);
}

static uint64_t msm6242_read(void *opaque, hwaddr addr, unsigned size)
{
    MSM6242State *s = opaque;
    uint8_t val;

    switch (addr) {
    case REG_CD:
        val = s->cd;            /* never BUSY */
        break;
    case REG_CE:
        val = s->ce;
        break;
    case REG_CF:
        val = s->cf;
        break;
    default:
        msm6242_get(s);
        val = s->digit[addr];
        break;
    }
    trace_msm6242_read(addr, val);
    return val;
}

static void msm6242_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    MSM6242State *s = opaque;

    val &= 0x0f;
    trace_msm6242_write(addr, val);
    msm6242_get(s);
    switch (addr) {
    case REG_CD:
        if (!(val & CD_IRQ)) {
            s->cd &= ~CD_IRQ;
            qemu_irq_lower(s->irq);
        }
        s->cd = (s->cd & CD_IRQ) | (val & CD_HOLD);
        msm6242_set(s);
        if (val & CD_ADJUST) {
            /* to the nearest minute */
            msm6242_get(s);
            s->offset += s->digit[REG_S10] >= 3 ? 60 : 0;
            s->offset -= s->digit[REG_S10] * 10 + s->digit[REG_S1];
        }
        break;
    case REG_CE:
        s->ce = val;
        msm6242_arm(s);
        break;
    case REG_CF:
        s->cf = val;
        msm6242_set(s);
        msm6242_arm(s);
        break;
    default:
        s->digit[addr] = val;
        s->changed = true;
        msm6242_set(s);
        break;
    }
}

static const MemoryRegionOps msm6242_ops = {
    .read = msm6242_read,
    .write = msm6242_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void msm6242_reset(DeviceState *dev)
{
    MSM6242State *s = MSM6242(dev);

    /* a battery keeps the time */
    s->cd = 0;
    s->ce = CE_MASK;
    s->cf = CF_24H;
    s->changed = false;
    timer_del(s->timer);
    qemu_irq_lower(s->irq);
}

static void msm6242_realize(DeviceState *dev, Error **errp)
{
    MSM6242State *s = MSM6242(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->mmio, OBJECT(dev), &msm6242_ops, s,
                          TYPE_MSM6242, 16);
    sysbus_init_mmio(sbd, &s->mmio);
    sysbus_init_irq(sbd, &s->irq);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, msm6242_timer, s);
}

static const VMStateDescription vmstate_msm6242 = {
    .name = TYPE_MSM6242,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(digit, MSM6242State, MSM6242_DIGITS),
        VMSTATE_BOOL(changed, MSM6242State),
        VMSTATE_UINT8(cd, MSM6242State),
        VMSTATE_UINT8(ce, MSM6242State),
        VMSTATE_UINT8(cf, MSM6242State),
        VMSTATE_INT64(offset, MSM6242State),
        VMSTATE_TIMER_PTR(timer, MSM6242State),
        VMSTATE_END_OF_LIST()
    }
};

static void msm6242_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "OKI MSM6242 real time clock";
    dc->realize = msm6242_realize;
    dc->vmsd = &vmstate_msm6242;
    device_class_set_legacy_reset(dc, msm6242_reset);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo msm6242_types[] = {
    {
        .name = TYPE_MSM6242,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MSM6242State),
        .class_init = msm6242_class_init,
    },
};

DEFINE_TYPES(msm6242_types)
