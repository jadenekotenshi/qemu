/*
 * AMD Am9513 system timing controller
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Five 16-bit counters, each with a mode, a load and a hold register, that
 * count the chip's clock (F1), divisions of it (F2 to F5), or signals from
 * its pins.  The host writes a command to the control port, and reads and
 * writes the registers through the data port, where the data pointer of
 * the last "load data pointer" command goes on to the next register after
 * each access.
 *
 * Modelled are the counters with an internal clock that reload from the
 * load register (modes A, D and the like) or from the hold and the load
 * register in turn (modes G and J), once or again and again, up or down,
 * binary, with the outputs they drive.  Gates, BCD counting and the alarm
 * comparators are not: such modes are logged.  FOUT is only there as the
 * clock of counters with GATE 1 as their source, on boards that wire the
 * two pins together (property "fout-gate1").
 *
 * A counter has a timer of the host only while something listens to its
 * output.  The others, such as baud rates and memory refresh, are worked
 * out when the program looks at them.
 *
 * The output follows CM2-CM0 of the mode: off, a pulse at the terminal
 * count (too short to see here: it is off at once), or a flip-flop that
 * changes at each terminal count.  Commands set and clear the flip-flop,
 * so that boards can take the output as an interrupt request that lasts
 * until the program sets it back.
 *
 * Reference: AMD Am9513A data sheet and "The Am9513A/Am9513 System Timing
 * Controller" technical manual.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/timer/am9513.h"
#include "migration/vmstate.h"
#include "trace.h"

/* the counter mode register */
#define CM_OUTPUT           0x0007
#define   CM_OUT_LOW        0
#define   CM_OUT_PULSE_HIGH 1
#define   CM_OUT_TOGGLE     2
#define   CM_OUT_HIGH_Z     4
#define   CM_OUT_PULSE_LOW  5
#define CM_COUNT_UP         0x0008
#define CM_BCD              0x0010
#define CM_REPEAT           0x0020
#define CM_RELOAD_HOLD      0x0040
#define CM_SPECIAL_GATE     0x0080
#define CM_SOURCE(m)        (((m) >> 8) & 15)
#define CM_GATE             0xe000

/* sources of counters and FOUT */
#define SOURCE_GATE1        6
#define SOURCE_F1           11

#define CM_RESET            0x0b00  /* F1, count down once, output low */

/* the master mode register */
#define MM_SCALER_BCD       0x8000
#define MM_POINTER_OFF      0x4000
#define MM_BUS16            0x2000
#define MM_FOUT_OFF         0x1000
#define MM_FOUT_DIVIDER(m)  (((m) >> 8) & 15)
#define MM_FOUT_SOURCE(m)   (((m) >> 4) & 15)

/* data pointer groups and elements */
#define GROUP_CONTROL       7
enum { ELEMENT_MODE, ELEMENT_LOAD, ELEMENT_HOLD, ELEMENT_HOLD_CYCLE };

/* F1 to F5 */
static uint32_t am9513_f_hz(AM9513State *s, unsigned n)
{
    uint32_t scale = s->master_mode & MM_SCALER_BCD ? 10 : 16;
    uint32_t hz = s->frequency;

    while (n-- > 1) {
        hz /= scale;
    }
    return hz;
}

static uint32_t am9513_fout_hz(AM9513State *s)
{
    unsigned source = MM_FOUT_SOURCE(s->master_mode);
    unsigned divider = MM_FOUT_DIVIDER(s->master_mode);

    if (s->master_mode & MM_FOUT_OFF || (source && source < SOURCE_F1)) {
        return 0;
    }
    return am9513_f_hz(s, source ? source - SOURCE_F1 + 1 : 1) /
           (divider ? divider : 16);
}

/* The clock of a counter, 0 if it is not one that we have */
static uint32_t am9513_source_hz(AM9513Counter *c)
{
    AM9513State *s = c->chip;
    unsigned source = CM_SOURCE(c->mode);

    if (source == SOURCE_GATE1 && s->fout_gate1) {
        return am9513_fout_hz(s);
    }
    return source < SOURCE_F1 ? 0 : am9513_f_hz(s, source - SOURCE_F1 + 1);
}

static bool am9513_output(AM9513Counter *c)
{
    switch (c->mode & CM_OUTPUT) {
    case CM_OUT_TOGGLE:
        return c->toggle;
    case CM_OUT_HIGH_Z:         /* pulled up */
    case CM_OUT_PULSE_LOW:
        return true;
    default:
        return false;
    }
}

static void am9513_update_output(AM9513Counter *c)
{
    qemu_set_irq(c->out, am9513_output(c));
}

/* The counts left until the terminal count */
static uint32_t am9513_left(AM9513Counter *c, uint16_t count)
{
    uint32_t left = c->mode & CM_COUNT_UP ? 0x10000 - count : count;

    return left ? left : 0x10000;
}

/* The terminal count: the next round begins */
static void am9513_reload(AM9513Counter *c)
{
    bool hold = c->mode & CM_RELOAD_HOLD && !c->from_load;

    c->toggle = !c->toggle;
    c->count = hold ? c->hold : c->load;
    c->from_load = hold;
    if (!(c->mode & CM_REPEAT) && !hold) {
        c->armed = false;
    }
}

static bool am9513_has_listener(AM9513Counter *c)
{
    return c->out && !c->unused;
}

static void am9513_run(AM9513Counter *c, int64_t start_ns)
{
    uint32_t hz = am9513_source_hz(c);

    c->start_ns = start_ns;
    if (!hz || !am9513_has_listener(c)) {
        timer_del(c->timer);
        return;
    }
    timer_mod(c->timer, start_ns +
              muldiv64_round_up(am9513_left(c, c->count),
                                NANOSECONDS_PER_SECOND, hz));
}

/* Bring a counter without a timer up to date */
static void am9513_sync(AM9513Counter *c)
{
    uint32_t hz = am9513_source_hz(c);
    uint64_t gone, done = 0;
    bool first = true;

    if (!c->armed || !hz || am9513_has_listener(c)) {
        return;
    }
    gone = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - c->start_ns, hz,
                    NANOSECONDS_PER_SECOND);
    while (c->armed && gone - done >= am9513_left(c, c->count)) {
        done += am9513_left(c, c->count);
        am9513_reload(c);
        if (first && c->armed && c->mode & CM_REPEAT) {
            /* two rounds leave everything as it was: skip all such pairs */
            bool hold = c->mode & CM_RELOAD_HOLD && !c->from_load;
            uint32_t two = am9513_left(c, c->count) +
                           am9513_left(c, hold ? c->hold : c->load);

            done += (gone - done) / two * two;
            first = false;
        }
    }
    c->start_ns += muldiv64(done, NANOSECONDS_PER_SECOND, hz);
}

/* The count now */
static uint16_t am9513_count(AM9513Counter *c)
{
    uint32_t hz = am9513_source_hz(c);
    int64_t gone;

    am9513_sync(c);
    if (!c->armed || !hz) {
        return c->count;
    }
    gone = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - c->start_ns, hz,
                    NANOSECONDS_PER_SECOND);
    return c->mode & CM_COUNT_UP ? c->count + gone : c->count - gone;
}

static void am9513_stop(AM9513Counter *c)
{
    c->count = am9513_count(c);
    c->armed = false;
    timer_del(c->timer);
}

/* Go on from here with the count as it is now */
static void am9513_rerun(AM9513Counter *c)
{
    if (c->armed) {
        am9513_run(c, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static void am9513_terminal_count(void *opaque)
{
    AM9513Counter *c = opaque;
    AM9513State *s = c->chip;
    uint32_t hz = am9513_source_hz(c);
    int64_t when;

    if (!hz) {
        return;
    }
    when = c->start_ns + muldiv64(am9513_left(c, c->count),
                                  NANOSECONDS_PER_SECOND, hz);
    trace_am9513_terminal_count((int)(c - s->counter) + 1);

    am9513_reload(c);
    if (c->armed) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        int64_t period = muldiv64(am9513_left(c, c->count),
                                  NANOSECONDS_PER_SECOND, hz);

        /* a host that slept does not owe the guest all the ticks */
        if (now - when > period) {
            when = now;
        }
        am9513_run(c, when);
    }
    am9513_update_output(c);
}

void am9513_set_output_used(AM9513State *s, int counter, bool used)
{
    AM9513Counter *c = &s->counter[counter - 1];

    if (c->unused == used) {
        c->count = am9513_count(c);
        c->unused = !used;
        am9513_rerun(c);
    }
}

static void am9513_set_mode(AM9513Counter *c, uint16_t val)
{
    int n = c - c->chip->counter + 1;

    trace_am9513_mode(n, val);
    if (val & (CM_BCD | CM_SPECIAL_GATE | CM_GATE)) {
        qemu_log_mask(LOG_UNIMP, "am9513: mode 0x%04x of counter %d\n", val,
                      n);
    }
    c->count = am9513_count(c);
    c->mode = val;
    c->from_load = false;
    am9513_rerun(c);
    am9513_update_output(c);
}

/* -------- the data port -------- */

static void am9513_advance(AM9513State *s)
{
    int group = s->pointer & 7;
    int element = s->pointer >> 3;

    if (s->pointer_off) {
        return;
    }
    if (group == GROUP_CONTROL) {
        /* alarm 1, alarm 2, master mode, status */
        element = (element + 1) & 3;
    } else if (element == ELEMENT_HOLD_CYCLE) {
        /* the hold registers of all counters */
        group = group == AM9513_COUNTERS ? 1 : group + 1;
    } else if (++element > ELEMENT_HOLD) {
        element = ELEMENT_MODE;
        group = group == AM9513_COUNTERS ? 1 : group + 1;
    }
    s->pointer = element << 3 | group;
}

static uint16_t am9513_data_read(AM9513State *s)
{
    int group = s->pointer & 7;
    int element = s->pointer >> 3;
    uint16_t val = 0;

    if (group >= 1 && group <= AM9513_COUNTERS) {
        AM9513Counter *c = &s->counter[group - 1];

        switch (element) {
        case ELEMENT_MODE:
            val = c->mode;
            break;
        case ELEMENT_LOAD:
            val = c->load;
            break;
        default:
            val = c->hold;
            break;
        }
    } else if (group == GROUP_CONTROL && element == 2) {
        val = s->master_mode;
    } else {
        qemu_log_mask(LOG_UNIMP, "am9513: read of register 0x%02x\n",
                      s->pointer);
    }
    am9513_advance(s);
    return val;
}

static void am9513_data_write(AM9513State *s, uint16_t val)
{
    int group = s->pointer & 7;
    int element = s->pointer >> 3;

    trace_am9513_data(s->pointer, val);
    if (group >= 1 && group <= AM9513_COUNTERS) {
        AM9513Counter *c = &s->counter[group - 1];

        switch (element) {
        case ELEMENT_MODE:
            am9513_set_mode(c, val);
            break;
        case ELEMENT_LOAD:
            am9513_sync(c);
            c->load = val;
            break;
        default:
            am9513_sync(c);
            c->hold = val;
            break;
        }
    } else if (group == GROUP_CONTROL && element == 2) {
        for (int i = 0; i < AM9513_COUNTERS; i++) {
            s->counter[i].count = am9513_count(&s->counter[i]);
        }
        s->master_mode = val;
        for (int i = 0; i < AM9513_COUNTERS; i++) {
            am9513_rerun(&s->counter[i]);
        }
        s->pointer_off = val & MM_POINTER_OFF;
        s->bus16 = val & MM_BUS16;
    } else {
        qemu_log_mask(LOG_UNIMP, "am9513: write of register 0x%02x\n",
                      s->pointer);
    }
    am9513_advance(s);
}

/* -------- the control port -------- */

static void am9513_master_reset(AM9513State *s)
{
    for (int i = 0; i < AM9513_COUNTERS; i++) {
        AM9513Counter *c = &s->counter[i];

        timer_del(c->timer);
        c->mode = CM_RESET;
        c->load = c->hold = c->count = 0;
        c->armed = false;
        c->toggle = false;
        c->from_load = false;
        am9513_update_output(c);
    }
    s->master_mode = 0;
    s->status = 0;
    s->pointer = 0x1f;
    s->pointer_off = false;
    s->bus16 = false;
    s->high_byte = false;
}

static void am9513_command(AM9513State *s, uint8_t cmd)
{
    bool disarm = (cmd & 0xe0) == 0x80 || (cmd & 0xe0) == 0xc0;
    bool load = (cmd & 0xe0) == 0x40 || (cmd & 0xe0) == 0x60;
    bool arm = (cmd & 0xe0) == 0x20 || (cmd & 0xe0) == 0x60;
    bool save = (cmd & 0xe0) == 0x80 || (cmd & 0xe0) == 0xa0;

    trace_am9513_command(cmd);

    if ((cmd & 0xe0) == 0x00) {
        s->pointer = cmd & 0x1f;
        s->high_byte = false;
        return;
    }

    if (cmd >= 0xe0) {
        int n = cmd & 7;

        if ((cmd >= 0xe0 && cmd < 0xf0) && n >= 1 && n <= AM9513_COUNTERS) {
            /* clear (E1-E5) or set (E9-ED) the output flip-flop */
            am9513_sync(&s->counter[n - 1]);
            s->counter[n - 1].toggle = cmd & 8;
            am9513_update_output(&s->counter[n - 1]);
        } else if (cmd >= 0xf1 && cmd <= 0xf5) {
            /* step */
            AM9513Counter *c = &s->counter[n - 1];

            c->count = am9513_count(c) + (c->mode & CM_COUNT_UP ? 1 : -1);
            am9513_rerun(c);
        } else if (cmd == 0xe0 || cmd == 0xe8) {
            s->pointer_off = cmd == 0xe8;
        } else if (cmd == 0xe7 || cmd == 0xef) {
            s->bus16 = cmd == 0xef;
        } else if (cmd == 0xff) {
            am9513_master_reset(s);
        }
        /* else FOUT gating and write prefetch */
        return;
    }

    /* the commands with a bit for each counter */
    for (int i = 0; i < AM9513_COUNTERS; i++) {
        AM9513Counter *c = &s->counter[i];

        if (!(cmd & (1 << i))) {
            continue;
        }
        if (save) {
            c->hold = am9513_count(c);
        }
        if (disarm) {
            am9513_stop(c);
        }
        if (load) {
            am9513_sync(c);
            c->count = c->load;
            c->from_load = false;
            am9513_rerun(c);
        }
        if (arm && !c->armed) {
            c->armed = true;
            am9513_rerun(c);
        }
    }
}

/* -------- the bus: the data port at 0, the control port at 1 -------- */

static uint64_t am9513_read(void *opaque, hwaddr addr, unsigned size)
{
    AM9513State *s = opaque;

    if (addr >> 1) {
        uint16_t val = 0xff00;

        for (int i = 0; i < AM9513_COUNTERS; i++) {
            am9513_sync(&s->counter[i]);
            val |= am9513_output(&s->counter[i]) << (i + 1);
        }
        return val | s->high_byte;
    }
    if (s->bus16) {
        return am9513_data_read(s);
    }
    s->high_byte = !s->high_byte;
    if (s->high_byte) {
        s->latch = am9513_data_read(s);
        return s->latch & 0xff;
    }
    return s->latch >> 8;
}

static void am9513_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    AM9513State *s = opaque;

    if (addr >> 1) {
        am9513_command(s, val);
    } else if (s->bus16) {
        am9513_data_write(s, val);
    } else {
        s->high_byte = !s->high_byte;
        if (s->high_byte) {
            s->latch = val & 0xff;
        } else {
            am9513_data_write(s, (val & 0xff) << 8 | s->latch);
        }
    }
}

static const MemoryRegionOps am9513_ops = {
    .read = am9513_read,
    .write = am9513_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 2,
        .max_access_size = 2,
    },
};

static void am9513_reset_hold(Object *obj, ResetType type)
{
    am9513_master_reset(AM9513(obj));
}

static void am9513_realize(DeviceState *dev, Error **errp)
{
    AM9513State *s = AM9513(dev);

    for (int i = 0; i < AM9513_COUNTERS; i++) {
        s->counter[i].chip = s;
        s->counter[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                           am9513_terminal_count,
                                           &s->counter[i]);
    }
}

static void am9513_init(Object *obj)
{
    AM9513State *s = AM9513(obj);

    memory_region_init_io(&s->mmio, obj, &am9513_ops, s, TYPE_AM9513, 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    for (int i = 0; i < AM9513_COUNTERS; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->counter[i].out);
    }
}

static bool am9513_from_load_needed(void *opaque)
{
    AM9513Counter *c = opaque;

    return c->from_load;
}

static const VMStateDescription vmstate_am9513_from_load = {
    .name = "am9513-counter/from-load",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = am9513_from_load_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(from_load, AM9513Counter),
        VMSTATE_END_OF_LIST()
    }
};

static bool am9513_unused_needed(void *opaque)
{
    AM9513Counter *c = opaque;

    return c->unused;
}

static const VMStateDescription vmstate_am9513_unused = {
    .name = "am9513-counter/unused",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = am9513_unused_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(unused, AM9513Counter),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_am9513_counter = {
    .name = "am9513-counter",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(timer, AM9513Counter),
        VMSTATE_UINT16(mode, AM9513Counter),
        VMSTATE_UINT16(load, AM9513Counter),
        VMSTATE_UINT16(hold, AM9513Counter),
        VMSTATE_UINT16(count, AM9513Counter),
        VMSTATE_INT64(start_ns, AM9513Counter),
        VMSTATE_BOOL(armed, AM9513Counter),
        VMSTATE_BOOL(toggle, AM9513Counter),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_am9513_from_load,
        &vmstate_am9513_unused,
        NULL
    }
};

static const VMStateDescription vmstate_am9513 = {
    .name = TYPE_AM9513,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(counter, AM9513State, AM9513_COUNTERS, 1,
                             vmstate_am9513_counter, AM9513Counter),
        VMSTATE_UINT16(master_mode, AM9513State),
        VMSTATE_UINT16(status, AM9513State),
        VMSTATE_UINT8(pointer, AM9513State),
        VMSTATE_BOOL(pointer_off, AM9513State),
        VMSTATE_BOOL(bus16, AM9513State),
        VMSTATE_BOOL(high_byte, AM9513State),
        VMSTATE_UINT16(latch, AM9513State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property am9513_properties[] = {
    DEFINE_PROP_UINT32("frequency", AM9513State, frequency, 4915200),
    DEFINE_PROP_BOOL("fout-gate1", AM9513State, fout_gate1, false),
};

static void am9513_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "AMD Am9513 system timing controller";
    dc->realize = am9513_realize;
    dc->vmsd = &vmstate_am9513;
    rc->phases.hold = am9513_reset_hold;
    device_class_set_props(dc, am9513_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo am9513_types[] = {
    {
        .name = TYPE_AM9513,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(AM9513State),
        .instance_init = am9513_init,
        .class_init = am9513_class_init,
    },
};

DEFINE_TYPES(am9513_types)
