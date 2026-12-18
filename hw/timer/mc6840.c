/*
 * Motorola MC6840 programmable timer module
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * Three 16-bit down counters with a latch each, in continuous or
 * single-shot mode, 16-bit or dual 8-bit. The counters run on the
 * virtual clock: a count is worked out from the time the counter was
 * loaded, and a QEMU timer fires at each time-out. Timer 2 can count the
 * falling edges of timer 3's output instead (chain-o3-c2), as on the HP
 * 9000/300, where C2 is wired to O3. The frequency and pulse width
 * comparison modes and the gate inputs are not modelled. Behaviour as in
 * MAME's 6840ptm.cpp (BSD-3-Clause).
 *
 * Guests that keep time by counting the interrupts lose time when a host
 * timer fires late and two time-outs fall on one interrupt flag, as with
 * HP-UX on the 68040, which runs timer 3 at 0.8 ms. So a time-out while
 * the flag is still up is kept, and the flag goes up again as soon as the
 * guest clears it, up to a second of them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/timer/mc6840.h"
#include "migration/vmstate.h"

#define CR_RESET    0x01    /* CR1 */
#define CR_SELECT   0x01    /* CR2: address 0 is CR1 */
#define CR_T3_DIV8  0x01    /* CR3 */
#define CR_INTCLK   0x02
#define CR_8BIT     0x04
#define CR_NOINIT   0x10    /* latch writes do not load the counter */
#define CR_SINGLE   0x20
#define CR_IE       0x40
#define CR_OE       0x80

static bool is_reset(MC6840State *s)
{
    return s->t[0].cr & CR_RESET;
}

/* Clocked by the timeline, or by edges from another counter */
static bool time_clocked(MC6840State *s, int i)
{
    return (s->t[i].cr & CR_INTCLK) || i != 1 || !s->chain_o3_c2;
}

static int64_t tick_ns(MC6840State *s, int i)
{
    int64_t ns = NANOSECONDS_PER_SECOND / s->clock_hz;

    if (i == 2 && (s->t[2].cr & CR_T3_DIV8)) {
        ns *= 8;
    }
    return ns;
}

static int64_t period_of(MC6840State *s, int i)
{
    MC6840Timer *t = &s->t[i];

    if (t->cr & CR_8BIT) {
        return (int64_t)((t->latch & 0xff) + 1) * ((t->latch >> 8) + 1);
    }
    return (int64_t)t->latch + 1;
}

static void update_irq(MC6840State *s)
{
    bool irq = false;

    for (int i = 0; i < 3; i++) {
        if ((s->status & (1 << i)) && (s->t[i].cr & CR_IE)) {
            irq = true;
        }
    }
    if (irq) {
        s->status |= 0x80;
    } else {
        s->status &= ~0x80;
    }
    if (irq != s->irq_state) {
        s->irq_state = irq;
        qemu_set_irq(s->irq, irq);
    }
}

static void load_counter(MC6840State *s, int i)
{
    MC6840Timer *t = &s->t[i];

    t->counter = t->latch;
    t->fired = false;
    t->running = false;
    t->missed = 0;
    timer_del(t->timer);
    if (is_reset(s) || !time_clocked(s, i)) {
        return;
    }
    t->period = period_of(s, i);
    t->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    t->running = true;
    timer_mod(t->timer, t->start_ns + t->period * tick_ns(s, i));
}

static uint16_t read_counter(MC6840State *s, int i)
{
    MC6840Timer *t = &s->t[i];
    int64_t e;

    if (!t->running) {
        return t->counter;
    }
    e = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->start_ns) / tick_ns(s, i);
    if (e >= t->period) {
        e = t->period - 1;
    }
    if (e < 0) {
        e = 0;
    }
    if (t->cr & CR_8BIT) {
        int lsb = t->latch & 0xff;
        int msb = t->latch >> 8;

        return ((msb - e / (lsb + 1)) << 8) | (lsb - e % (lsb + 1));
    }
    return t->latch - e;
}

static void edge_t2(MC6840State *s);

static void time_out(MC6840State *s, int i)
{
    MC6840Timer *t = &s->t[i];
    bool was = t->output;

    if (!t->fired) {
        if ((s->status & (1 << i)) && (t->cr & CR_IE) && t->period &&
            t->missed < NANOSECONDS_PER_SECOND /
                        (t->period * tick_ns(s, i))) {
            t->missed++;
        }
        s->status |= 1 << i;
        s->status_read &= ~(1 << i);
        update_irq(s);
    }
    if (t->cr & CR_8BIT) {
        /* dual 8-bit: high for the last LSB round, low at each time-out */
        was = true;
        t->output = false;
    } else {
        t->output = !t->output;
    }
    if (t->cr & CR_SINGLE) {
        t->fired = true;
    }
    if (i == 2 && was && !t->output) {
        edge_t2(s);
    }
}

static void edge_t2(MC6840State *s)
{
    MC6840Timer *t = &s->t[1];

    if (is_reset(s) || time_clocked(s, 1)) {
        return;
    }
    if (t->counter-- == 0) {
        time_out(s, 1);
        t->counter = t->latch;
    }
}

static void timer_cb(void *opaque, int i)
{
    MC6840State *s = opaque;
    MC6840Timer *t = &s->t[i];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t len;

    if (!t->running) {
        return;
    }
    time_out(s, i);
    t->period = period_of(s, i);
    len = t->period * tick_ns(s, i);
    t->start_ns += len;
    if (t->start_ns + len < now - NANOSECONDS_PER_SECOND / 10) {
        /* far behind (the VM was stopped): don't replay every tick */
        t->start_ns = now;
    }
    timer_mod(t->timer, t->start_ns + len);
}

static void timer0_cb(void *opaque)
{
    timer_cb(opaque, 0);
}

static void timer1_cb(void *opaque)
{
    timer_cb(opaque, 1);
}

static void timer2_cb(void *opaque)
{
    timer_cb(opaque, 2);
}

static uint8_t mc6840_reg_read(MC6840State *s, int reg)
{
    int i;
    uint16_t c;

    switch (reg) {
    case 0:
        return 0;
    case 1:
        s->status_read |= s->status & 7;
        return s->status;
    case 2: case 4: case 6:
        i = (reg - 2) / 2;
        c = read_counter(s, i);
        if (s->status_read & (1 << i)) {
            s->status_read &= ~(1 << i);
            if (s->t[i].missed) {
                s->t[i].missed--;       /* the next one, at once */
            } else {
                s->status &= ~(1 << i);
            }
            update_irq(s);
        }
        s->lsb_buf = c;
        return c >> 8;
    default:
        return s->lsb_buf;
    }
}

/* Clocks from the counter value c to the time-out */
static int64_t clocks_left(MC6840Timer *t, uint16_t c)
{
    if (t->cr & CR_8BIT) {
        return (int64_t)(c >> 8) * ((t->latch & 0xff) + 1) + (c & 0xff) + 1;
    }
    return (int64_t)c + 1;
}

/*
 * The mode or the clock changed: the counter goes on from where it is,
 * as on the chip, which loads it only from the latch
 */
static void continue_counter(MC6840State *s, int i, uint16_t c)
{
    MC6840Timer *t = &s->t[i];
    int64_t left, e;

    timer_del(t->timer);
    t->running = false;
    t->counter = c;
    if (is_reset(s) || !time_clocked(s, i)) {
        return;
    }
    left = clocks_left(t, c);
    t->period = period_of(s, i);
    e = t->period - left;
    if (e < 0) {
        e = 0;
        t->period = left;
    }
    t->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - e * tick_ns(s, i);
    t->running = true;
    timer_mod(t->timer, t->start_ns + t->period * tick_ns(s, i));
}

static void write_cr(MC6840State *s, int i, uint8_t val)
{
    uint8_t diff = s->t[i].cr ^ val;
    uint16_t c = read_counter(s, i);

    s->t[i].cr = val;
    if (i == 0 && (diff & CR_RESET)) {
        s->status = 0;
        s->status_read = 0;
        for (int j = 0; j < 3; j++) {
            s->t[j].output = false;
            load_counter(s, j);
        }
        update_irq(s);
        return;
    }
    if ((diff & (CR_INTCLK | CR_8BIT)) || (i == 2 && (diff & CR_T3_DIV8))) {
        continue_counter(s, i, c);
    }
    update_irq(s);
}

static void mc6840_reg_write(MC6840State *s, int reg, uint8_t val)
{
    int i;

    switch (reg) {
    case 0:
        write_cr(s, (s->t[1].cr & CR_SELECT) ? 0 : 2, val);
        break;
    case 1:
        write_cr(s, 1, val);
        break;
    case 2: case 4: case 6:
        s->msb_buf = val;
        break;
    default:
        i = (reg - 3) / 2;
        s->t[i].latch = (s->msb_buf << 8) | val;
        s->t[i].missed = 0;
        s->status &= ~(1 << i);
        update_irq(s);
        if (!(s->t[i].cr & CR_NOINIT) || is_reset(s)) {
            load_counter(s, i);
        }
        break;
    }
}

/* The registers are on the odd bytes (D0-D7 of the 16-bit bus) */
static uint64_t mc6840_read(void *opaque, hwaddr addr, unsigned size)
{
    if (!(addr & 1)) {
        return 0xff;
    }
    return mc6840_reg_read(opaque, (addr >> 1) & 7);
}

static void mc6840_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    if (addr & 1) {
        mc6840_reg_write(opaque, (addr >> 1) & 7, val);
    }
}

static const MemoryRegionOps mc6840_ops = {
    .read = mc6840_read,
    .write = mc6840_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static void mc6840_reset(DeviceState *dev)
{
    MC6840State *s = MC6840(dev);

    for (int i = 0; i < 3; i++) {
        s->t[i].cr = 0;
        s->t[i].latch = 0xffff;
        s->t[i].counter = 0xffff;
        s->t[i].output = false;
        s->t[i].fired = false;
        s->t[i].running = false;
        timer_del(s->t[i].timer);
    }
    s->t[0].cr = CR_RESET;
    s->status = 0;
    s->status_read = 0;
    s->msb_buf = 0;
    s->lsb_buf = 0;
    s->irq_state = false;
    qemu_set_irq(s->irq, 0);
}

static void mc6840_realize(DeviceState *dev, Error **errp)
{
    MC6840State *s = MC6840(dev);
    static void (*const cbs[3])(void *) = { timer0_cb, timer1_cb, timer2_cb };

    if (!s->clock_hz) {
        error_setg(errp, "mc6840: clock-hz must be set");
        return;
    }
    memory_region_init_io(&s->mmio, OBJECT(dev), &mc6840_ops, s,
                          "mc6840", 0x10);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    for (int i = 0; i < 3; i++) {
        s->t[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cbs[i], s);
    }
}

static const VMStateDescription vmstate_mc6840_timer = {
    .name = "mc6840-timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(cr, MC6840Timer),
        VMSTATE_UINT16(latch, MC6840Timer),
        VMSTATE_UINT16(counter, MC6840Timer),
        VMSTATE_BOOL(running, MC6840Timer),
        VMSTATE_BOOL(output, MC6840Timer),
        VMSTATE_BOOL(fired, MC6840Timer),
        VMSTATE_INT64(start_ns, MC6840Timer),
        VMSTATE_INT64(period, MC6840Timer),
        VMSTATE_UINT32(missed, MC6840Timer),
        VMSTATE_TIMER_PTR(timer, MC6840Timer),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_mc6840 = {
    .name = "mc6840",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(t, MC6840State, 3, 1, vmstate_mc6840_timer,
                             MC6840Timer),
        VMSTATE_UINT8(status, MC6840State),
        VMSTATE_UINT8(status_read, MC6840State),
        VMSTATE_UINT8(msb_buf, MC6840State),
        VMSTATE_UINT8(lsb_buf, MC6840State),
        VMSTATE_BOOL(irq_state, MC6840State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property mc6840_properties[] = {
    DEFINE_PROP_UINT32("clock-hz", MC6840State, clock_hz, 0),
    DEFINE_PROP_BOOL("chain-o3-c2", MC6840State, chain_o3_c2, false),
};

static void mc6840_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = mc6840_realize;
    device_class_set_legacy_reset(dc, mc6840_reset);
    dc->vmsd = &vmstate_mc6840;
    device_class_set_props(dc, mc6840_properties);
}

static const TypeInfo mc6840_info = {
    .name = TYPE_MC6840,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MC6840State),
    .class_init = mc6840_class_init,
};

static void mc6840_register_types(void)
{
    type_register_static(&mc6840_info);
}

type_init(mc6840_register_types)
