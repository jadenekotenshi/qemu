/*
 * SGI IOC2 of the Indy: INT3 interrupt controller, 8254 timers, serial
 * ports, keyboard and mouse, front panel
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "chardev/char-fe.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/char/escc.h"
#include "hw/input/i8042.h"
#include "hw/mips/sgi_indy.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "system/runstate.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(SGIIOCState, SGI_IOC2)

#define IOC_SIZE            0x100

/* Byte registers, one in each 32-bit word */
#define IOC_SERIAL          0x30
#define IOC_SERIAL_END      0x3c
#define IOC_KBD_DATA        0x40
#define IOC_KBD_CMD         0x44
#define IOC_GC_SELECT       0x48
#define IOC_GEN_CNTL        0x4c
#define IOC_PANEL           0x50
#define IOC_SYS_ID          0x58
#define IOC_READ            0x60
#define IOC_DMA_SEL         0x68
#define IOC_RESET           0x70
#define IOC_WRITE           0x78
#define IOC_L0_STAT         0x80
#define IOC_L0_MASK         0x84
#define IOC_L1_STAT         0x88
#define IOC_L1_MASK         0x8c
#define IOC_MAP_STAT        0x90
#define IOC_MAP_MASK0       0x94
#define IOC_MAP_MASK1       0x98
#define IOC_MAP_POL         0x9c
#define IOC_TMR_CLR         0xa0
#define IOC_ERR_STAT        0xa4
#define IOC_TIMER           0xb0
#define IOC_TIMER_CTL       0xbc

#define IOC_SYS_ID_INDY     0x26
#define IOC_READ_VALUE      0x70

/*
 * The buttons' bits are active low.  The interrupt bits (power, volume down
 * and up) latch a press until the guest writes them as ones.  Only the power
 * button is here, for the monitor's system_powerdown.
 */
#define PANEL_POWER         (1 << 0)    /* the power supply is on */
#define PANEL_POWER_INT     (1 << 1)
#define PANEL_INTS          0x52
#define PANEL_IDLE          0xf2

#define MAP_TIMER0          (1 << 0)
#define MAP_TIMER1          (1 << 1)

#define PIT_HZ              1000000
#define SCC_RTXC_HZ         3672000

typedef struct SGIPITChannel {
    QEMUTimer *timer;
    uint16_t reload;
    uint8_t mode, rw_mode;
    bool bcd;
    bool msb_next;          /* the second byte of a pair is next */
    bool armed;
    bool fresh;             /* not looked at since it was started */
    bool count_latched, status_latched;
    uint16_t latch;
    uint8_t status;
    int64_t start_ns;       /* start of the current period */
    int64_t tick_ns;        /* one count; 0: no clock */
} SGIPITChannel;

struct SGIIOCState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq cpu_irq[5];
    ESCCState escc;
    DeviceState *kbd;
    MemoryRegion *escc_mr, *kbd_mr;
    CharFrontend chr[2];
    Notifier powerdown;

    uint32_t inputs;        /* level of each source */
    uint8_t l0_mask, l1_mask;
    uint8_t map_mask0, map_mask1, map_pol;
    uint8_t timers;         /* MAP_STAT bits 0 and 1, latched */
    uint8_t kbd_lines;
    uint8_t gc_select, gen_cntl, panel, dma_sel, reset_reg, write_reg;
    SGIPITChannel pit[3];
};

/* ---- INT3 ---- */

static uint8_t ioc_map_stat(SGIIOCState *s)
{
    return extract32(s->inputs, 16, 8) | s->timers;
}

static uint8_t ioc_l0_stat(SGIIOCState *s)
{
    uint8_t stat = extract32(s->inputs, 0, 8) & ~(1 << SGI_L0_MAP);

    /* the timers in bits 0 and 1 have lines of their own to the CPU */
    if (ioc_map_stat(s) & s->map_mask0) {
        stat |= 1 << SGI_L0_MAP;
    }
    return stat;
}

static uint8_t ioc_l1_stat(SGIIOCState *s)
{
    uint8_t stat = extract32(s->inputs, 8, 8) & ~(1 << SGI_L1_MAP);

    if (ioc_map_stat(s) & s->map_mask1) {
        stat |= 1 << SGI_L1_MAP;
    }
    return stat;
}

static void ioc_update_irq(SGIIOCState *s)
{
    s->inputs = deposit32(s->inputs, 8 + SGI_L1_PANEL, 1,
                          (~s->panel & PANEL_INTS) != 0);
    qemu_set_irq(s->cpu_irq[0], (ioc_l0_stat(s) & s->l0_mask) != 0);
    qemu_set_irq(s->cpu_irq[1], (ioc_l1_stat(s) & s->l1_mask) != 0);
    qemu_set_irq(s->cpu_irq[2], (s->timers & MAP_TIMER0) != 0);
    qemu_set_irq(s->cpu_irq[3], (s->timers & MAP_TIMER1) != 0);
}

static void ioc_set_input(void *opaque, int n, int level)
{
    SGIIOCState *s = opaque;

    if (extract32(s->inputs, n, 1) != !!level) {
        trace_sgi_ioc_irq(n < 8 ? "L0" : n < 16 ? "L1" : "MAP", n & 7, level);
        s->inputs = deposit32(s->inputs, n, 1, !!level);
        ioc_update_irq(s);
    }
}

static void ioc_set_escc(void *opaque, int n, int level)
{
    SGIIOCState *s = opaque;
    static const char *const chan[] = { "serial 1", "serial 2" };

    s->kbd_lines = deposit32(s->kbd_lines, 2 + n, 1, !!level);
    trace_sgi_ioc_line(chan[n], level);
    ioc_set_input(s, SGI_IOC_MAP(SGI_MAP_SERIAL), (s->kbd_lines & 0xc) != 0);
}

static void ioc_set_kbd(void *opaque, int n, int level)
{
    SGIIOCState *s = opaque;

    s->kbd_lines = deposit32(s->kbd_lines, n, 1, !!level);
    ioc_set_input(s, SGI_IOC_MAP(SGI_MAP_KEYBOARD), (s->kbd_lines & 3) != 0);
}

/* ---- 8254: channel 2 divides the clock of channels 0 and 1 ---- */

static bool pit_periodic(SGIPITChannel *c)
{
    return c->mode == 2 || c->mode == 3;
}

static void pit_arm(SGIIOCState *s, int n)
{
    SGIPITChannel *c = &s->pit[n];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    c->armed = c->reload && c->tick_ns;
    c->start_ns = now;
    c->fresh = true;
    if (!c->timer) {
        return;
    }
    if (c->armed) {
        timer_mod(c->timer, now + c->reload * c->tick_ns);
    } else {
        timer_del(c->timer);
    }
}

static void pit_expired(SGIIOCState *s, int n)
{
    SGIPITChannel *c = &s->pit[n];

    trace_sgi_ioc_timer(n);
    s->timers |= 1 << n;
    ioc_update_irq(s);
    if (pit_periodic(c)) {
        int64_t period = c->reload * c->tick_ns;
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        /* late by more than a few ticks: don't make them all up */
        c->start_ns += period;
        if (now - c->start_ns > 10 * period) {
            c->start_ns = now;
        }
        timer_mod(c->timer, c->start_ns + period);
    } else {
        c->armed = false;
    }
}

static void pit_timer0(void *opaque)
{
    pit_expired(opaque, 0);
}

static void pit_timer1(void *opaque)
{
    pit_expired(opaque, 1);
}

static void pit_chain(SGIIOCState *s)
{
    SGIPITChannel *c = &s->pit[2];
    int64_t tick = 0;
    int i;

    if (pit_periodic(c) && c->reload) {
        tick = c->reload * c->tick_ns;
    }
    for (i = 0; i < 2; i++) {
        if (s->pit[i].tick_ns != tick) {
            s->pit[i].tick_ns = tick;
            pit_arm(s, i);
        }
    }
    /* Last, as arming the others takes the host some of its ticks */
    pit_arm(s, 2);
}

/*
 * IRIX times a loop of 512 passes with counter 2, for its microsecond delays:
 * about 19 us on an Indy.  Here it can take less than one, and the kernel
 * divides by what it gets.  So the counter never shows less than this.
 */
#define PIT_MIN_TICKS   2

/*
 * IRIX measures the CPU's speed once, early in the boot: it starts counter 2,
 * reads Count, and goes on to read both until 100 us have passed.  A real CPU
 * reads Count within a microsecond of the start.  TCG has to translate that
 * code first, in pieces, as each access to a device ends one, which takes it
 * about 10 us, and as long again up to the first look at the counter.  Then
 * a 150 MHz CPU looks like the next slower one that IRIX knows, and its clock
 * runs 12% fast.  So when the first look comes this soon after the start,
 * count from somewhat after the middle of that time.
 */
#define PIT_COLD_NS     (100 * SCALE_US)

static uint16_t pit_count(SGIPITChannel *c)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t gone;

    if (!c->armed) {
        return c->reload;
    }
    if (c->fresh && !c->timer) {
        gone = now - c->start_ns;
        if (gone < PIT_COLD_NS) {
            c->start_ns += gone * 5 / 8;
        }
    }
    c->fresh = false;
    gone = (now - c->start_ns) / c->tick_ns;
    if (!c->timer) {
        gone = MAX(gone, PIT_MIN_TICKS) % c->reload;
    }
    return gone < c->reload ? c->reload - gone : 0;
}

static void pit_latch_count(SGIPITChannel *c)
{
    if (!c->count_latched) {
        c->latch = pit_count(c);
        c->count_latched = true;
    }
}

static uint8_t pit_read(SGIIOCState *s, int n)
{
    SGIPITChannel *c;
    uint16_t val;

    if (n == 3) {
        return 0;
    }
    c = &s->pit[n];
    if (c->status_latched) {
        c->status_latched = false;
        return c->status;
    }
    val = c->count_latched ? c->latch : pit_count(c);
    switch (c->rw_mode) {
    case 1:
        c->count_latched = false;
        return val;
    case 2:
        c->count_latched = false;
        return val >> 8;
    case 3:
        c->msb_next = !c->msb_next;
        if (c->msb_next) {
            return val;
        }
        c->count_latched = false;
        return val >> 8;
    }
    return 0;
}

static void pit_control(SGIIOCState *s, uint8_t val)
{
    int n = val >> 6;
    int rw = extract32(val, 4, 2);
    SGIPITChannel *c;

    if (n == 3) {
        /* read-back: the two latch bits are active low */
        for (n = 0; n < 3; n++) {
            c = &s->pit[n];
            if (!(val & (2 << n))) {
                continue;
            }
            if (!(val & 0x20)) {
                pit_latch_count(c);
            }
            if (!(val & 0x10) && !c->status_latched) {
                c->status = (c->armed ? 0x80 : 0) | c->rw_mode << 4 |
                            c->mode << 1 | c->bcd;
                c->status_latched = true;
            }
        }
        return;
    }
    c = &s->pit[n];
    if (rw == 0) {
        pit_latch_count(c);
        return;
    }
    c->rw_mode = rw;
    c->mode = extract32(val, 1, 3);
    if (c->mode > 5) {
        c->mode -= 4;
    }
    c->bcd = val & 1;
    c->msb_next = false;
    c->count_latched = false;
    c->status_latched = false;
    if (n == 2) {
        pit_chain(s);
    }
}

static void pit_write(SGIIOCState *s, int n, uint8_t val)
{
    SGIPITChannel *c;

    if (n == 3) {
        pit_control(s, val);
        return;
    }
    c = &s->pit[n];
    switch (c->rw_mode) {
    case 1:
        c->reload = deposit32(c->reload, 0, 8, val);
        break;
    case 2:
        c->reload = deposit32(c->reload, 8, 8, val);
        break;
    case 3:
        c->msb_next = !c->msb_next;
        if (c->msb_next) {
            c->reload = deposit32(c->reload, 0, 8, val);
            return;
        }
        c->reload = deposit32(c->reload, 8, 8, val);
        break;
    default:
        return;
    }
    if (n == 2) {
        pit_chain(s);
    } else {
        pit_arm(s, n);
    }
}

/* ---- registers ---- */

static uint8_t ioc_sub_read(MemoryRegion *mr, hwaddr addr)
{
    uint64_t val = 0;

    memory_region_dispatch_read(mr, addr, &val, MO_8, MEMTXATTRS_UNSPECIFIED);
    return val;
}

static void ioc_sub_write(MemoryRegion *mr, hwaddr addr, uint8_t val)
{
    memory_region_dispatch_write(mr, addr, val, MO_8, MEMTXATTRS_UNSPECIFIED);
}

static uint64_t ioc_read(void *opaque, hwaddr addr, unsigned size)
{
    SGIIOCState *s = opaque;
    uint8_t val = 0;

    switch (addr) {
    case IOC_SERIAL ... IOC_SERIAL_END + 3:
        return ioc_sub_read(s->escc_mr, (addr - IOC_SERIAL) >> 2);
    case IOC_KBD_DATA:
        return ioc_sub_read(s->kbd_mr, 0);
    case IOC_KBD_CMD:
        return ioc_sub_read(s->kbd_mr, 1);
    case IOC_TIMER ... IOC_TIMER_CTL + 3:
        return pit_read(s, (addr - IOC_TIMER) >> 2);
    case IOC_GC_SELECT:
        val = s->gc_select;
        break;
    case IOC_GEN_CNTL:
        val = s->gen_cntl;
        break;
    case IOC_PANEL:
        val = s->panel;
        break;
    case IOC_SYS_ID:
        val = IOC_SYS_ID_INDY;
        break;
    case IOC_READ:
        val = IOC_READ_VALUE;
        break;
    case IOC_DMA_SEL:
        val = s->dma_sel;
        break;
    case IOC_RESET:
        val = s->reset_reg;
        break;
    case IOC_WRITE:
        val = s->write_reg;
        break;
    case IOC_L0_STAT:
        val = ioc_l0_stat(s);
        break;
    case IOC_L0_MASK:
        val = s->l0_mask;
        break;
    case IOC_L1_STAT:
        val = ioc_l1_stat(s);
        break;
    case IOC_L1_MASK:
        val = s->l1_mask;
        break;
    case IOC_MAP_STAT:
        val = ioc_map_stat(s);
        break;
    case IOC_MAP_MASK0:
        val = s->map_mask0;
        break;
    case IOC_MAP_MASK1:
        val = s->map_mask1;
        break;
    case IOC_MAP_POL:
        val = s->map_pol;
        break;
    default:
        break;
    }
    trace_sgi_ioc_read((uint32_t)addr, val);
    return val;
}

static void ioc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    SGIIOCState *s = opaque;
    uint8_t val = value;

    switch (addr) {
    case IOC_SERIAL ... IOC_SERIAL_END + 3:
        ioc_sub_write(s->escc_mr, (addr - IOC_SERIAL) >> 2, val);
        return;
    case IOC_KBD_DATA:
        ioc_sub_write(s->kbd_mr, 0, val);
        return;
    case IOC_KBD_CMD:
        ioc_sub_write(s->kbd_mr, 1, val);
        return;
    case IOC_TIMER ... IOC_TIMER_CTL + 3:
        pit_write(s, (addr - IOC_TIMER) >> 2, val);
        return;
    }
    trace_sgi_ioc_write((uint32_t)addr, val);
    switch (addr) {
    case IOC_GC_SELECT:
        s->gc_select = val;
        break;
    case IOC_GEN_CNTL:
        s->gen_cntl = val;
        break;
    case IOC_PANEL:
        if ((s->panel & PANEL_POWER) && !(val & PANEL_POWER)) {
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        }
        s->panel |= val & PANEL_INTS;
        s->panel = (s->panel & ~PANEL_POWER) | (val & PANEL_POWER);
        ioc_update_irq(s);
        break;
    case IOC_DMA_SEL:
        s->dma_sel = val;
        break;
    case IOC_RESET:
        s->reset_reg = val;
        break;
    case IOC_WRITE:
        s->write_reg = val;
        break;
    case IOC_L0_MASK:
        s->l0_mask = val;
        break;
    case IOC_L1_MASK:
        s->l1_mask = val;
        break;
    case IOC_MAP_MASK0:
        s->map_mask0 = val;
        break;
    case IOC_MAP_MASK1:
        s->map_mask1 = val;
        break;
    case IOC_MAP_POL:
        s->map_pol = val;
        break;
    case IOC_TMR_CLR:
        s->timers &= ~(val & (MAP_TIMER0 | MAP_TIMER1));
        break;
    }
    ioc_update_irq(s);
}

/* The registers sit in the low byte of each word */
static uint64_t ioc_mem_read(void *opaque, hwaddr addr, unsigned size)
{
    if (size == 1 && (addr & 3) != 3) {
        return 0;
    }
    return ioc_read(opaque, addr & ~3, 1);
}

static void ioc_mem_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    if (size == 1 && (addr & 3) != 3) {
        return;
    }
    ioc_write(opaque, addr & ~3, val, 1);
}

static const MemoryRegionOps ioc_ops = {
    .read = ioc_mem_read,
    .write = ioc_mem_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void ioc_reset_hold(Object *obj, ResetType type)
{
    SGIIOCState *s = SGI_IOC2(obj);
    int i;

    s->l0_mask = 0;
    s->l1_mask = 0;
    s->map_mask0 = 0;
    s->map_mask1 = 0;
    s->map_pol = 0;
    s->timers = 0;
    s->gc_select = 0;
    s->gen_cntl = 0;
    s->panel = PANEL_POWER | PANEL_IDLE;
    s->dma_sel = 0;
    s->reset_reg = 0;
    s->write_reg = 0;
    for (i = 0; i < 3; i++) {
        SGIPITChannel *c = &s->pit[i];
        QEMUTimer *timer = c->timer;

        if (timer) {
            timer_del(timer);
        }
        memset(c, 0, sizeof(*c));
        c->timer = timer;
    }
    s->pit[2].tick_ns = NANOSECONDS_PER_SECOND / PIT_HZ;
    ioc_update_irq(s);
}

static void ioc_powerdown(Notifier *n, void *opaque)
{
    SGIIOCState *s = container_of(n, SGIIOCState, powerdown);

    s->panel &= ~PANEL_POWER_INT;
    ioc_update_irq(s);
}

static void ioc_realize(DeviceState *dev, Error **errp)
{
    SGIIOCState *s = SGI_IOC2(dev);
    DeviceState *escc = DEVICE(&s->escc);

    /* channel B is serial port 1, the console */
    qdev_prop_set_uint32(escc, "frequency", 2 * SCC_RTXC_HZ);
    qdev_prop_set_uint32(escc, "it_shift", 0);
    qdev_prop_set_uint32(escc, "chnAtype", escc_serial);
    qdev_prop_set_uint32(escc, "chnBtype", escc_serial);
    if (!sysbus_realize(SYS_BUS_DEVICE(escc), errp)) {
        return;
    }
    s->powerdown.notify = ioc_powerdown;
    qemu_register_powerdown_notifier(&s->powerdown);

    s->escc_mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(escc), 0);
    sysbus_connect_irq(SYS_BUS_DEVICE(escc), 0,
                       qdev_get_gpio_in_named(dev, "escc", 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(escc), 1,
                       qdev_get_gpio_in_named(dev, "escc", 1));

    if (!sysbus_realize(SYS_BUS_DEVICE(s->kbd), errp)) {
        return;
    }
    s->kbd_mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(s->kbd), 0);
    qdev_connect_gpio_out(s->kbd, 0, qdev_get_gpio_in_named(dev, "kbd", 0));
    qdev_connect_gpio_out(s->kbd, 1, qdev_get_gpio_in_named(dev, "kbd", 1));

    s->pit[0].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pit_timer0, s);
    s->pit[1].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pit_timer1, s);
}

static void ioc_init(Object *obj)
{
    SGIIOCState *s = SGI_IOC2(obj);
    DeviceState *dev = DEVICE(obj);
    int i;

    memory_region_init_io(&s->mmio, obj, &ioc_ops, s, "sgi-ioc2", IOC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    for (i = 0; i < ARRAY_SIZE(s->cpu_irq); i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->cpu_irq[i]);
    }
    qdev_init_gpio_in(dev, ioc_set_input, SGI_IOC_INPUTS);
    qdev_init_gpio_in_named(dev, ioc_set_escc, "escc", 2);
    qdev_init_gpio_in_named(dev, ioc_set_kbd, "kbd", 2);

    object_initialize_child(obj, "escc", &s->escc, TYPE_ESCC);
    object_property_add_alias(obj, "chrA", OBJECT(&s->escc), "chrA");
    object_property_add_alias(obj, "chrB", OBJECT(&s->escc), "chrB");
    s->kbd = DEVICE(object_new(TYPE_I8042_MMIO));
    object_property_add_child(obj, "i8042", OBJECT(s->kbd));
    object_unref(OBJECT(s->kbd));
    qdev_prop_set_uint64(s->kbd, "mask", 1);
    qdev_prop_set_uint32(s->kbd, "size", 2);
}

static const VMStateDescription vmstate_pit = {
    .name = "sgi-ioc2/pit",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(reload, SGIPITChannel),
        VMSTATE_UINT8(mode, SGIPITChannel),
        VMSTATE_UINT8(rw_mode, SGIPITChannel),
        VMSTATE_BOOL(bcd, SGIPITChannel),
        VMSTATE_BOOL(msb_next, SGIPITChannel),
        VMSTATE_BOOL(armed, SGIPITChannel),
        VMSTATE_BOOL(count_latched, SGIPITChannel),
        VMSTATE_BOOL(status_latched, SGIPITChannel),
        VMSTATE_UINT16(latch, SGIPITChannel),
        VMSTATE_UINT8(status, SGIPITChannel),
        VMSTATE_INT64(start_ns, SGIPITChannel),
        VMSTATE_INT64(tick_ns, SGIPITChannel),
        VMSTATE_END_OF_LIST()
    }
};

static int ioc_post_load(void *opaque, int version_id)
{
    SGIIOCState *s = opaque;
    int i;

    for (i = 0; i < 2; i++) {
        SGIPITChannel *c = &s->pit[i];

        if (c->armed && c->reload && c->tick_ns > 0) {
            timer_mod(c->timer, c->start_ns + c->reload * c->tick_ns);
        } else {
            c->armed = false;
            timer_del(c->timer);
        }
    }
    if (!s->pit[2].reload || s->pit[2].tick_ns <= 0) {
        s->pit[2].armed = false;
    }
    return 0;
}

static const VMStateDescription vmstate_ioc = {
    .name = "sgi-ioc2",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ioc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(inputs, SGIIOCState),
        VMSTATE_UINT8(l0_mask, SGIIOCState),
        VMSTATE_UINT8(l1_mask, SGIIOCState),
        VMSTATE_UINT8(map_mask0, SGIIOCState),
        VMSTATE_UINT8(map_mask1, SGIIOCState),
        VMSTATE_UINT8(map_pol, SGIIOCState),
        VMSTATE_UINT8(timers, SGIIOCState),
        VMSTATE_UINT8(kbd_lines, SGIIOCState),
        VMSTATE_UINT8(gc_select, SGIIOCState),
        VMSTATE_UINT8(gen_cntl, SGIIOCState),
        VMSTATE_UINT8(panel, SGIIOCState),
        VMSTATE_UINT8(dma_sel, SGIIOCState),
        VMSTATE_UINT8(reset_reg, SGIIOCState),
        VMSTATE_UINT8(write_reg, SGIIOCState),
        VMSTATE_STRUCT_ARRAY(pit, SGIIOCState, 3, 1, vmstate_pit,
                             SGIPITChannel),
        VMSTATE_END_OF_LIST()
    }
};

static void ioc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "SGI IOC2 I/O controller with INT3";
    dc->realize = ioc_realize;
    dc->vmsd = &vmstate_ioc;
    dc->user_creatable = false;
    rc->phases.hold = ioc_reset_hold;
}

static const TypeInfo ioc_info = {
    .name = TYPE_SGI_IOC2,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SGIIOCState),
    .instance_init = ioc_init,
    .class_init = ioc_class_init,
};

static void ioc_register_types(void)
{
    type_register_static(&ioc_info);
}

type_init(ioc_register_types)
