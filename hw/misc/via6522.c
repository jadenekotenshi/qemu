/*
 * 6522 Versatile Interface Adapter, after the datasheet
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Time is counted in phase 2 clock cycles of the virtual clock.  Timer 1
 * times out N + 1 cycles after N is loaded into its counter and, when it
 * runs free, every N + 2 cycles after that, reloading from the latch each
 * time.  Timer 2 times out once, N + 1 cycles after it is loaded, and then
 * keeps counting down.  Under timer 2 the shift register moves one bit
 * every 2 * (N + 2) cycles, N being the low byte of the timer 2 latch;
 * under phase 2 every 2 cycles.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/via6522.h"
#include "migration/vmstate.h"
#include "exec/icount.h"
#include "hw/core/cpu.h"
#include "trace.h"

/* ACR bits */
#define ACR_PA_LATCH    0x01
#define ACR_PB_LATCH    0x02
#define ACR_SR_SHIFT    2
#define ACR_SR_MASK     (7 << ACR_SR_SHIFT)
#define ACR_T2_PULSES   0x20
#define ACR_T1_FREE     0x40
#define ACR_T1_PB7      0x80

/* PCR: CA2 and CB2 modes */
#define PCR_CA1_POS     0x01
#define PCR_CB1_POS     0x10
enum {
    C2_IN_NEG = 0,
    C2_IN_NEG_INDEP = 1,
    C2_IN_POS = 2,
    C2_IN_POS_INDEP = 3,
    C2_HANDSHAKE = 4,
    C2_PULSE = 5,
    C2_LOW = 6,
    C2_HIGH = 7,
};

static inline int ca2_mode(VIA6522State *s)
{
    return (s->pcr >> 1) & 7;
}

static inline int cb2_mode(VIA6522State *s)
{
    return (s->pcr >> 5) & 7;
}

static inline int sr_mode(VIA6522State *s)
{
    return (s->acr & ACR_SR_MASK) >> ACR_SR_SHIFT;
}

static int64_t via_ticks(VIA6522State *s)
{
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), s->frequency,
                    NANOSECONDS_PER_SECOND);
}

static int64_t via_tick_ns(VIA6522State *s, int64_t tick)
{
    /* the first nanosecond at which via_ticks() reaches tick */
    return muldiv64(tick, NANOSECONDS_PER_SECOND, s->frequency) + 1;
}

static void via_update_irq(VIA6522State *s)
{
    qemu_set_irq(s->irq, (s->ifr & s->ier & 0x7f) != 0);
}

static void via_set_ifr(VIA6522State *s, uint8_t bits)
{
    s->ifr |= bits;
    via_update_irq(s);
}

static void via_clear_ifr(VIA6522State *s, uint8_t bits)
{
    s->ifr &= ~bits;
    via_update_irq(s);
}

/* The pins of port B, with the output register on the output pins */
static uint8_t via_pb_out(VIA6522State *s)
{
    uint8_t val = s->orb | ~s->ddrb;

    if (s->acr & ACR_T1_PB7) {
        val = (val & 0x7f) | (s->t1_pb7 ? 0x80 : 0);
    }
    return val;
}

static void via_write_pb(VIA6522State *s)
{
    if (s->ports && s->ports->write_pb) {
        uint8_t ddr = s->ddrb | ((s->acr & ACR_T1_PB7) ? 0x80 : 0);

        s->ports->write_pb(s->opaque, via_pb_out(s), ddr);
    }
}

static void via_write_pa(VIA6522State *s)
{
    if (s->ports && s->ports->write_pa) {
        s->ports->write_pa(s->opaque, s->ora | ~s->ddra, s->ddra);
    }
}

static uint8_t via_read_pa_pins(VIA6522State *s)
{
    uint8_t pins = 0xff;

    if (s->ports && s->ports->read_pa) {
        pins = s->ports->read_pa(s->opaque);
    }
    return (s->ora & s->ddra) | (pins & ~s->ddra);
}

static uint8_t via_read_pb_pins(VIA6522State *s)
{
    uint8_t pins = 0xff;

    if (s->ports && s->ports->read_pb) {
        pins = s->ports->read_pb(s->opaque);
    }
    return pins;
}

static void via_set_ca2_out(VIA6522State *s, bool level)
{
    if (s->ca2_out != level) {
        s->ca2_out = level;
        if (s->ports && s->ports->ca2) {
            s->ports->ca2(s->opaque, level);
        }
    }
}

static void via_set_cb2_out(VIA6522State *s, bool level)
{
    if (s->cb2_out != level) {
        s->cb2_out = level;
        if (s->ports && s->ports->cb2) {
            s->ports->cb2(s->opaque, level);
        }
    }
}

/* The CA2 and CB2 outputs after a PCR change */
static void via_update_c2(VIA6522State *s)
{
    switch (ca2_mode(s)) {
    case C2_LOW:
        via_set_ca2_out(s, false);
        break;
    case C2_HIGH:
    case C2_HANDSHAKE:
    case C2_PULSE:
        if (ca2_mode(s) == C2_HIGH) {
            via_set_ca2_out(s, true);
        }
        break;
    default:
        break;
    }
    switch (cb2_mode(s)) {
    case C2_LOW:
        via_set_cb2_out(s, false);
        break;
    case C2_HIGH:
        via_set_cb2_out(s, true);
        break;
    default:
        break;
    }
}

/* -------- timer 1 -------- */

/*
 * t1_load is the tick at which t1_start was in the counter; t1_latch may
 * have changed since, and is used at the next reload.
 */
static int64_t via_t1_next_timeout(VIA6522State *s)
{
    return s->t1_load + s->t1_start + 1;
}

static void via_t1_schedule(VIA6522State *s)
{
    if (s->t1_armed || (s->acr & ACR_T1_FREE)) {
        timer_mod(s->t1_timer, via_tick_ns(s, via_t1_next_timeout(s)));
    } else {
        timer_del(s->t1_timer);
    }
}

static uint16_t via_t1_counter(VIA6522State *s)
{
    int64_t e = via_ticks(s) - s->t1_load;

    if (e <= s->t1_start) {
        return s->t1_start - e;
    }
    if (s->acr & ACR_T1_FREE) {
        /* past a timeout the timer callback has not handled yet */
        int64_t p = (e - (s->t1_start + 1)) % ((int64_t)s->t1_latch + 2);

        return p == 0 ? 0xffff : s->t1_latch - (p - 1);
    }
    return (s->t1_start - e) & 0xffff;
}

static void via_t1_expire(void *opaque)
{
    VIA6522State *s = opaque;
    int64_t now = via_ticks(s);
    bool pb7_changed = false;

    if ((s->acr & ACR_T1_FREE) && now >= via_t1_next_timeout(s)) {
        /* many periods late (the host stalled): skip the whole ones */
        int64_t period = (int64_t)s->t1_latch + 2;
        int64_t late = (now - via_t1_next_timeout(s)) / period;

        if (late > 1) {
            late--;
            s->t1_load = via_t1_next_timeout(s) + 1 + (late - 1) * period;
            s->t1_start = s->t1_latch;
            if (late & 1) {
                s->t1_pb7 = !s->t1_pb7;
                pb7_changed = true;
            }
        }
    }
    while (now >= via_t1_next_timeout(s)) {
        int64_t timeout = via_t1_next_timeout(s);

        if (s->acr & ACR_T1_FREE) {
            via_set_ifr(s, VIA6522_IRQ_T1);
            s->t1_pb7 = !s->t1_pb7;
            pb7_changed = true;
            /* the counter reloads from the latch one cycle later */
            s->t1_load = timeout + 1;
            s->t1_start = s->t1_latch;
        } else {
            if (s->t1_armed) {
                via_set_ifr(s, VIA6522_IRQ_T1);
                s->t1_armed = false;
                if (!s->t1_pb7) {
                    s->t1_pb7 = true;
                    pb7_changed = true;
                }
            }
            /* keeps counting down from 0xffff */
            s->t1_load = timeout + 1;
            s->t1_start = 0xffff;
            break;
        }
    }
    if (pb7_changed && (s->acr & ACR_T1_PB7)) {
        via_write_pb(s);
    }
    via_t1_schedule(s);
}

static void via_t1_load(VIA6522State *s)
{
    s->t1_load = via_ticks(s);
    s->t1_start = s->t1_latch;
    s->t1_armed = true;
    via_clear_ifr(s, VIA6522_IRQ_T1);
    if (s->acr & ACR_T1_PB7) {
        s->t1_pb7 = false;
        via_write_pb(s);
    }
    via_t1_schedule(s);
}

/* -------- timer 2 -------- */

static uint16_t via_t2_counter(VIA6522State *s)
{
    if (s->acr & ACR_T2_PULSES) {
        /* counting PB6 pulses: nothing drives them here */
        return s->t2_start;
    }
    return (s->t2_start - (via_ticks(s) - s->t2_load)) & 0xffff;
}

static void via_t2_expire(void *opaque)
{
    VIA6522State *s = opaque;

    if (s->t2_armed) {
        s->t2_armed = false;
        via_set_ifr(s, VIA6522_IRQ_T2);
    }
}

/* -------- shift register -------- */

/* phase 2 cycles per shifted bit, 0 for an external clock */
static uint32_t via_sr_bit_cycles(VIA6522State *s)
{
    switch (sr_mode(s)) {
    case 1:
    case 4:
    case 5:
        return 2 * ((s->t2_latch_low & 0xff) + 2);
    case 2:
    case 6:
        return 2;
    default:
        return 0;
    }
}

/*
 * Tell the board what a free-running shift register sends out: its byte
 * and the cycles of each bit, or 0 cycles once it stops
 */
static void via_sr_report(VIA6522State *s)
{
    if (s->ports && s->ports->sr_out) {
        bool running = sr_mode(s) == 4;

        s->ports->sr_out(s->opaque, s->sr,
                         running ? via_sr_bit_cycles(s) : 0, running);
    }
}

static void via_sr_start(VIA6522State *s)
{
    int mode = sr_mode(s);
    uint32_t cycles = via_sr_bit_cycles(s);

    via_clear_ifr(s, VIA6522_IRQ_SR);
    timer_del(s->sr_timer);
    s->sr_count = 0;
    if (mode == 0 || cycles == 0) {
        return;
    }
    if (mode >= 4 && s->ports && s->ports->sr_out) {
        s->ports->sr_out(s->opaque, s->sr, cycles, mode == 4);
    }
    if (mode == 4) {
        /* free running: recirculates forever, no interrupt */
        if (s->ports && s->ports->cb2) {
            via_set_cb2_out(s, s->sr & 1);
        }
        return;
    }
    s->sr_count = 8;
    timer_mod(s->sr_timer, via_tick_ns(s, via_ticks(s) + 8 * cycles));
}

static void via_sr_expire(void *opaque)
{
    VIA6522State *s = opaque;

    if (s->sr_count) {
        s->sr_count = 0;
        if (sr_mode(s) >= 4) {
            via_set_cb2_out(s, s->sr & 1);
        } else {
            /* shifting in: nothing drives CB2, so in come 1s */
            s->sr = 0xff;
        }
        via_set_ifr(s, VIA6522_IRQ_SR);
    }
}

/* -------- control lines -------- */

void via6522_set_ca1(VIA6522State *s, int level)
{
    bool active;

    level = !!level;
    if (s->ca1 == level) {
        return;
    }
    s->ca1 = level;
    active = (s->pcr & PCR_CA1_POS) ? level : !level;
    if (active) {
        if (s->acr & ACR_PA_LATCH) {
            s->ira_latch = via_read_pa_pins(s);
        }
        if (ca2_mode(s) == C2_HANDSHAKE) {
            via_set_ca2_out(s, true);
        }
        via_set_ifr(s, VIA6522_IRQ_CA1);
    }
}

void via6522_set_ca2(VIA6522State *s, int level)
{
    int mode = ca2_mode(s);
    bool active;

    level = !!level;
    if (s->ca2_in == level) {
        return;
    }
    s->ca2_in = level;
    if (mode >= C2_HANDSHAKE) {
        return;
    }
    active = (mode & 2) ? level : !level;
    if (active) {
        via_set_ifr(s, VIA6522_IRQ_CA2);
    }
}

void via6522_set_cb1(VIA6522State *s, int level)
{
    bool active;

    level = !!level;
    if (s->cb1 == level) {
        return;
    }
    s->cb1 = level;
    active = (s->pcr & PCR_CB1_POS) ? level : !level;
    if (active) {
        if (s->acr & ACR_PB_LATCH) {
            s->irb_latch = via_read_pb_pins(s);
        }
        if (cb2_mode(s) == C2_HANDSHAKE) {
            via_set_cb2_out(s, true);
        }
        via_set_ifr(s, VIA6522_IRQ_CB1);
    }
}

void via6522_set_cb2(VIA6522State *s, int level)
{
    int mode = cb2_mode(s);
    bool active;

    level = !!level;
    if (s->cb2_in == level) {
        return;
    }
    s->cb2_in = level;
    if (mode >= C2_HANDSHAKE) {
        return;
    }
    active = (mode & 2) ? level : !level;
    if (active) {
        via_set_ifr(s, VIA6522_IRQ_CB2);
    }
}

void via6522_update_pb7(VIA6522State *s)
{
    via_write_pb(s);
}

/* An access to ORA (with handshake) */
static void via_ora_access(VIA6522State *s)
{
    int mode = ca2_mode(s);

    via_clear_ifr(s, VIA6522_IRQ_CA1 |
                  ((mode == C2_IN_NEG_INDEP || mode == C2_IN_POS_INDEP) ?
                   0 : VIA6522_IRQ_CA2));
    if (mode == C2_HANDSHAKE) {
        via_set_ca2_out(s, false);
    } else if (mode == C2_PULSE) {
        via_set_ca2_out(s, false);
        via_set_ca2_out(s, true);
    }
}

/* An access to ORB */
static void via_orb_access(VIA6522State *s, bool write)
{
    int mode = cb2_mode(s);

    via_clear_ifr(s, VIA6522_IRQ_CB1 |
                  ((mode == C2_IN_NEG_INDEP || mode == C2_IN_POS_INDEP) ?
                   0 : VIA6522_IRQ_CB2));
    if (write && mode == C2_HANDSHAKE) {
        via_set_cb2_out(s, false);
    } else if (write && mode == C2_PULSE) {
        via_set_cb2_out(s, false);
        via_set_cb2_out(s, true);
    }
}

/* -------- registers -------- */

static uint8_t via_reg_read(VIA6522State *s, int reg)
{
    uint8_t val;

    switch (reg) {
    case VIA6522_ORB:
        if (s->acr & ACR_PB_LATCH) {
            val = s->irb_latch;
        } else {
            val = via_read_pb_pins(s);
        }
        val = (s->orb & s->ddrb) | (val & ~s->ddrb);
        if (s->acr & ACR_T1_PB7) {
            val = (val & 0x7f) | (s->t1_pb7 ? 0x80 : 0);
        }
        via_orb_access(s, false);
        return val;
    case VIA6522_ORA:
    case VIA6522_ORA_NH:
        if (s->acr & ACR_PA_LATCH) {
            val = s->ira_latch;
        } else {
            val = via_read_pa_pins(s);
        }
        if (reg == VIA6522_ORA) {
            via_ora_access(s);
        }
        return val;
    case VIA6522_DDRB:
        return s->ddrb;
    case VIA6522_DDRA:
        return s->ddra;
    case VIA6522_T1CL:
        via_clear_ifr(s, VIA6522_IRQ_T1);
        return via_t1_counter(s) & 0xff;
    case VIA6522_T1CH:
        return via_t1_counter(s) >> 8;
    case VIA6522_T1LL:
        return s->t1_latch & 0xff;
    case VIA6522_T1LH:
        return s->t1_latch >> 8;
    case VIA6522_T2CL:
        via_clear_ifr(s, VIA6522_IRQ_T2);
        return via_t2_counter(s) & 0xff;
    case VIA6522_T2CH:
        return via_t2_counter(s) >> 8;
    case VIA6522_SR:
        val = s->sr;
        via_sr_start(s);
        return val;
    case VIA6522_ACR:
        return s->acr;
    case VIA6522_PCR:
        return s->pcr;
    case VIA6522_IFR:
        return s->ifr | ((s->ifr & s->ier & 0x7f) ? 0x80 : 0);
    case VIA6522_IER:
        return s->ier | 0x80;
    }
    return 0xff;
}

static void via_reg_write(VIA6522State *s, int reg, uint8_t val)
{
    uint8_t old;

    switch (reg) {
    case VIA6522_ORB:
        s->orb = val;
        via_write_pb(s);
        via_orb_access(s, true);
        break;
    case VIA6522_ORA:
    case VIA6522_ORA_NH:
        s->ora = val;
        via_write_pa(s);
        if (reg == VIA6522_ORA) {
            via_ora_access(s);
        }
        break;
    case VIA6522_DDRB:
        s->ddrb = val;
        via_write_pb(s);
        break;
    case VIA6522_DDRA:
        s->ddra = val;
        via_write_pa(s);
        break;
    case VIA6522_T1CL:
    case VIA6522_T1LL:
        s->t1_latch = (s->t1_latch & 0xff00) | val;
        break;
    case VIA6522_T1CH:
        s->t1_latch = (s->t1_latch & 0x00ff) | (val << 8);
        via_t1_load(s);
        break;
    case VIA6522_T1LH:
        s->t1_latch = (s->t1_latch & 0x00ff) | (val << 8);
        via_clear_ifr(s, VIA6522_IRQ_T1);
        break;
    case VIA6522_T2CL:
        s->t2_latch_low = val;
        if (sr_mode(s) == 4) {
            /* the shift register's rate changes as it runs */
            via_sr_report(s);
        }
        break;
    case VIA6522_T2CH:
        s->t2_start = (val << 8) | s->t2_latch_low;
        s->t2_load = via_ticks(s);
        s->t2_armed = true;
        via_clear_ifr(s, VIA6522_IRQ_T2);
        if (!(s->acr & ACR_T2_PULSES)) {
            timer_mod(s->t2_timer,
                      via_tick_ns(s, s->t2_load + s->t2_start + 1));
        } else {
            timer_del(s->t2_timer);
        }
        break;
    case VIA6522_SR:
        s->sr = val;
        via_sr_start(s);
        break;
    case VIA6522_ACR:
        old = s->acr;
        s->acr = val;
        if ((old ^ val) & ACR_T1_FREE) {
            via_t1_schedule(s);
        }
        if ((old ^ val) & ACR_T1_PB7) {
            via_write_pb(s);
        }
        if ((old ^ val) & ACR_SR_MASK) {
            timer_del(s->sr_timer);
            s->sr_count = 0;
            if (((old & ACR_SR_MASK) >> ACR_SR_SHIFT) == 4) {
                via_sr_report(s);   /* it no longer runs free */
            }
        }
        break;
    case VIA6522_PCR:
        s->pcr = val;
        via_update_c2(s);
        break;
    case VIA6522_IFR:
        via_clear_ifr(s, val & 0x7f);
        break;
    case VIA6522_IER:
        if (val & 0x80) {
            s->ier |= val & 0x7f;
        } else {
            s->ier &= ~val;
        }
        via_update_irq(s);
        break;
    }
}

/*
 * A 68000 reaches a 6522 through VPA: the access waits for the next edge
 * of the E clock, which is the VIA's clock.  A loop that reads a VIA so
 * runs in whole VIA cycles, as the Lisa's LisaTest measures.
 */
static void via_e_sync(VIA6522State *s)
{
    /* only the CPU waits: not the monitor, nor a device */
    if (s->e_sync && current_cpu) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        icount_add_wait(via_tick_ns(s, via_ticks(s) + 1) - now);
    }
}

static uint64_t via6522_read(void *opaque, hwaddr addr, unsigned size)
{
    VIA6522State *s = opaque;
    uint8_t val;
    int reg;

    /* the even byte has no VIA on it, but the access waits all the same */
    via_e_sync(s);
    if (s->odd_only && !(addr & 1)) {
        return 0xff;
    }
    reg = (addr >> s->reg_shift) & 15;
    val = via_reg_read(s, reg);
    trace_via6522_read(object_get_canonical_path_component(OBJECT(s)),
                       reg, val);
    return val;
}

static void via6522_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    VIA6522State *s = opaque;
    int reg;

    via_e_sync(s);
    if (s->odd_only && !(addr & 1)) {
        return;
    }
    reg = (addr >> s->reg_shift) & 15;
    trace_via6522_write(object_get_canonical_path_component(OBJECT(s)),
                        reg, val);
    via_reg_write(s, reg, val);
}

static const MemoryRegionOps via6522_ops = {
    .read = via6522_read,
    .write = via6522_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

void via6522_set_ports(VIA6522State *s, const VIA6522Ports *ports,
                       void *opaque)
{
    s->ports = ports;
    s->opaque = opaque;
}

static void via6522_reset_hold(Object *obj, ResetType type)
{
    VIA6522State *s = VIA6522(obj);

    /* A reset clears all the registers but the timers and the SR. */
    s->orb = s->ora = 0;
    s->ddrb = s->ddra = 0;
    s->acr = s->pcr = 0;
    s->ifr = s->ier = 0;
    s->sr_count = 0;
    s->t1_armed = false;
    s->t2_armed = false;
    s->t1_pb7 = true;
    s->ca2_out = s->cb2_out = true;
    timer_del(s->t1_timer);
    timer_del(s->t2_timer);
    timer_del(s->sr_timer);
    via_update_irq(s);
    via_write_pa(s);
    via_write_pb(s);
}

static void via6522_realize(DeviceState *dev, Error **errp)
{
    VIA6522State *s = VIA6522(dev);

    memory_region_init_io(&s->mem, OBJECT(s), &via6522_ops, s, "via6522",
                          16 << s->reg_shift);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mem);
}

static void via6522_init(Object *obj)
{
    VIA6522State *s = VIA6522(obj);

    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->t1_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, via_t1_expire, s);
    s->t2_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, via_t2_expire, s);
    s->sr_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, via_sr_expire, s);
    s->ca1 = s->ca2_in = s->cb1 = s->cb2_in = true;
}

static int via6522_post_load(void *opaque, int version_id)
{
    VIA6522State *s = opaque;
    int64_t now = via_ticks(s);

    /* the timers count from ticks that have been, at most one ahead */
    if (s->t1_load > now + 1 || s->t2_load > now + 1 ||
        s->sr_count < 0 || s->sr_count > 8) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_via6522 = {
    .name = "via6522",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = via6522_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(orb, VIA6522State),
        VMSTATE_UINT8(ora, VIA6522State),
        VMSTATE_UINT8(ddrb, VIA6522State),
        VMSTATE_UINT8(ddra, VIA6522State),
        VMSTATE_UINT8(ira_latch, VIA6522State),
        VMSTATE_UINT8(irb_latch, VIA6522State),
        VMSTATE_UINT8(acr, VIA6522State),
        VMSTATE_UINT8(pcr, VIA6522State),
        VMSTATE_UINT8(ifr, VIA6522State),
        VMSTATE_UINT8(ier, VIA6522State),
        VMSTATE_UINT8(sr, VIA6522State),
        VMSTATE_INT32(sr_count, VIA6522State),
        VMSTATE_UINT16(t1_latch, VIA6522State),
        VMSTATE_UINT16(t1_start, VIA6522State),
        VMSTATE_INT64(t1_load, VIA6522State),
        VMSTATE_BOOL(t1_armed, VIA6522State),
        VMSTATE_BOOL(t1_pb7, VIA6522State),
        VMSTATE_UINT16(t2_latch_low, VIA6522State),
        VMSTATE_INT64(t2_load, VIA6522State),
        VMSTATE_UINT16(t2_start, VIA6522State),
        VMSTATE_BOOL(t2_armed, VIA6522State),
        VMSTATE_BOOL(ca1, VIA6522State),
        VMSTATE_BOOL(ca2_in, VIA6522State),
        VMSTATE_BOOL(cb1, VIA6522State),
        VMSTATE_BOOL(cb2_in, VIA6522State),
        VMSTATE_BOOL(ca2_out, VIA6522State),
        VMSTATE_BOOL(cb2_out, VIA6522State),
        VMSTATE_TIMER_PTR(t1_timer, VIA6522State),
        VMSTATE_TIMER_PTR(t2_timer, VIA6522State),
        VMSTATE_TIMER_PTR(sr_timer, VIA6522State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property via6522_properties[] = {
    DEFINE_PROP_UINT32("frequency", VIA6522State, frequency, 500000),
    DEFINE_PROP_UINT8("reg-shift", VIA6522State, reg_shift, 0),
    DEFINE_PROP_BOOL("odd-only", VIA6522State, odd_only, false),
    DEFINE_PROP_BOOL("e-sync", VIA6522State, e_sync, false),
};

static void via6522_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->realize = via6522_realize;
    dc->vmsd = &vmstate_via6522;
    rc->phases.hold = via6522_reset_hold;
    device_class_set_props(dc, via6522_properties);
}

static const TypeInfo via6522_type_info = {
    .name = TYPE_VIA6522,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(VIA6522State),
    .instance_init = via6522_init,
    .class_init = via6522_class_init,
};

static void via6522_register_types(void)
{
    type_register_static(&via6522_type_info);
}

type_init(via6522_register_types)
