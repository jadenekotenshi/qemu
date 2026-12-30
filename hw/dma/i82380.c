/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Intel 82380: DMA controller, interrupt controller and timers for the 386.
 *
 * The part of the chip that the Sun386i uses:
 *
 *   - Three banks of 8259A-like interrupt controllers, 20 pins and some
 *     inputs from inside the chip.  Each input has its own vector register,
 *     so ICW2 does nothing, but reading it back clears IRQ 1.5.
 *   - Four 8254-like timers.  Timer 3 is IRQ 0, timer 2 is IRQ 3 and
 *     timer 0 is IRQ 8.
 *   - Eight DMA channels with 32-bit addresses and 24-bit counts.  With
 *     buffer chaining the guest loads the next buffer into the base
 *     registers while the channel works on the current one; IRQ 1 asks for
 *     it.  The write of address bits 31-24 is what loads it.
 *
 * All registers are bytes, in one 256-byte window.  A reset puts it at the
 * start of I/O space; the boot PROM then moves it where the machine wants it.
 *
 * Reference: Intel 82380 data sheet (290128); Sun's sun386/{pic,pit,dma}.h
 * and i386/380.h, which come with the SunOS 4.0.1 Developer's Toolkit.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/dma/i82380.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "system/runstate.h"
#include "trace.h"

#define TIMER_HZ        1193182

#define IRQ_TIMER3      0
#define IRQ_CHAIN       1
#define IRQ_TIMER2      3
#define IRQ_SOFT_TC     4
#define IRQ_TIMER0      8
#define CASCADE         2       /* of banks A and B: the next bank */

#define ICW4_AEOI       0x02

#define CMD_DISABLE     0x04    /* DMA command register 1 */
#define MODE1_VERIFY    0
#define MODE1_WRITE     1       /* to the channel's address */
#define MODE1_READ      2
#define MODE2_MEMORY    0x80    /* the requester is in memory */

/* registers */
#define REFRESH         0x1c
#define WAIT_STATES     0x72    /* 0x72-0x75 */
#define RELOCATION      0x7f
#define DIAG_1          0x80    /* two bytes for the boot PROM's own use */
#define DIAG_2          0x88

/* ---- interrupt controller ---- */

static bool bank_pending(I82380State *s, int b, int *line)
{
    I82380Bank *k = &s->bank[b];
    uint8_t req = k->irr;
    int n;

    if (b < 2) {
        req &= ~(1 << CASCADE);
        if (bank_pending(s, b + 1, NULL)) {
            req |= 1 << CASCADE;
        }
    }
    req &= ~k->imr;
    if (!req || k->init) {
        return false;
    }
    n = ctz32(req);
    if (k->isr && ctz32(k->isr) <= n) {
        return false;
    }
    if (line) {
        *line = n;
    }
    return true;
}

static void pic_update(I82380State *s)
{
    qemu_set_irq(s->cpu_irq, bank_pending(s, 0, NULL));
}

static void i82380_set_irq(void *opaque, int n, int level)
{
    I82380State *s = opaque;
    I82380Bank *k = &s->bank[n >> 3];
    uint8_t bit = 1 << (n & 7);

    if (level) {
        if (!(k->line & bit)) {
            trace_i82380_irq(n);
            k->irr |= bit;
        }
        k->line |= bit;
    } else {
        k->line &= ~bit;
        if (k->icw1 & 0x08) {           /* level triggered */
            k->irr &= ~bit;
        }
    }
    pic_update(s);
}

static void pulse_irq(I82380State *s, int n)
{
    i82380_set_irq(s, n, 1);
    i82380_set_irq(s, n, 0);
}

int i82380_intack(I82380State *s)
{
    int b = 0, n = 7, vec;

    for (b = 0; bank_pending(s, b, &n); b++) {
        I82380Bank *k = &s->bank[b];

        if (!(k->icw4 & ICW4_AEOI)) {
            k->isr |= 1 << n;
        }
        if (b < 2 && n == CASCADE) {
            continue;
        }
        if (!(k->icw1 & 0x08)) {
            k->irr &= ~(1 << n);
        }
        vec = k->vect[n];
        pic_update(s);
        trace_i82380_intack(b * 8 + n, vec);
        return vec;
    }
    /* the request went away: the default, IRQ 7 */
    pic_update(s);
    return s->bank[0].vect[7];
}

static void pic_ocw(I82380State *s, I82380Bank *k, uint8_t val)
{
    if (val & 0x10) {                   /* ICW1 */
        k->icw1 = val;
        k->icw4 = 0;
        k->imr = k->irr = k->isr = 0;
        k->read_isr = false;
        k->init = 2;
    } else if (val & 0x08) {            /* OCW3 */
        if (val & 0x02) {
            k->read_isr = val & 0x01;
        }
    } else if (val & 0x20) {            /* OCW2: end of interrupt */
        if (val & 0x40) {
            k->isr &= ~(1 << (val & 7));
        } else {
            k->isr &= k->isr - 1;
        }
    }
}

static void pic_data(I82380State *s, I82380Bank *k, uint8_t val)
{
    switch (k->init) {
    case 2:
        k->icw2 = val;
        k->init = !(k->icw1 & 0x02) ? 3 : (k->icw1 & 0x01) ? 4 : 0;
        break;
    case 3:
        k->init = (k->icw1 & 0x01) ? 4 : 0;
        break;
    case 4:
        k->icw4 = val;
        k->init = 0;
        break;
    default:
        k->imr = val;
        break;
    }
}

/* ---- timers ---- */

static int64_t ticks_to_ns(int64_t t)
{
    return muldiv64(t, NANOSECONDS_PER_SECOND, TIMER_HZ);
}

static uint64_t timer_elapsed(I82380Timer *t)
{
    int64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->start;

    return ns <= 0 ? 0 : muldiv64(ns, TIMER_HZ, NANOSECONDS_PER_SECOND);
}

static uint16_t timer_count(I82380Timer *t)
{
    uint64_t e = timer_elapsed(t);

    if (!t->gate) {
        return t->count;
    }
    /*
     * SunOS writes a mode and only the first byte of the count, and
     * divides by how far the timer got.  A real 386 is slow enough.
     */
    if (!t->loaded) {
        e = MAX(e, 1);
    }
    switch (t->mode) {
    case 2:
        return t->count - e % t->count;
    case 3:
        return t->count - (2 * e) % t->count;
    default:
        return t->count - e;
    }
}

static bool timer_out(I82380Timer *t)
{
    uint64_t e = timer_elapsed(t);

    switch (t->mode) {
    case 2:
        return e % t->count != t->count - 1;
    case 3:
        return e % t->count < (t->count + 1) / 2;
    default:
        return e >= t->count;
    }
}

static void timer_arm(I82380State *s, int n, bool first)
{
    static const int irqs[I82380_TIMERS] = {
        IRQ_TIMER0, -1, IRQ_TIMER2, IRQ_TIMER3
    };
    I82380Timer *t = &s->tmr[n];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (irqs[n] < 0 || !t->loaded || !t->gate) {
        timer_del(t->timer);
        return;
    }
    if (t->mode == 2 || t->mode == 3) {
        uint64_t p = first ? 1 : timer_elapsed(t) / t->count + 1;

        t->next = t->start + ticks_to_ns(p * t->count) + 1;
        if (t->next <= now) {
            t->next = now + 1;
        }
    } else if (first) {
        t->next = t->start + ticks_to_ns(t->count) + 1;
    } else {
        return;
    }
    timer_mod(t->timer, t->next);
}

static void timer_fire(I82380State *s, int n)
{
    static const int irqs[I82380_TIMERS] = {
        IRQ_TIMER0, 0, IRQ_TIMER2, IRQ_TIMER3
    };

    pulse_irq(s, irqs[n]);
    timer_arm(s, n, false);
}

static void timer0_cb(void *opaque)
{
    timer_fire(opaque, 0);
}

static void timer2_cb(void *opaque)
{
    timer_fire(opaque, 2);
}

static void timer3_cb(void *opaque)
{
    timer_fire(opaque, 3);
}

static void timer_load(I82380State *s, int n, uint32_t count)
{
    I82380Timer *t = &s->tmr[n];

    t->count = count ? count : 0x10000;
    t->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    t->loaded = true;
    trace_i82380_timer(n, t->mode, t->count);
    timer_arm(s, n, true);
}

/*
 * A boot PROM polls a timer that runs once, and counts its own polls: for a
 * time limit, and to find the speed of the processor.  poll-ns is how long
 * a poll takes at least on the real machine.
 */
static void timer_polled(I82380State *s, int n)
{
    I82380Timer *t = &s->tmr[n];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t missing = s->poll_ns - (now - t->polled);

    t->polled = now;
    if (missing > 0 && t->mode == 0 && t->loaded && t->gate &&
        !timer_out(t)) {
        t->start -= MIN(missing, s->poll_ns);
        timer_arm(s, n, true);
    }
}

static void timer_latch(I82380State *s, int n, bool count, bool status)
{
    I82380Timer *t = &s->tmr[n];

    timer_polled(s, n);
    if (status && !t->status_latched) {
        t->status = timer_out(t) << 7 | !t->loaded << 6 | t->rw << 4 |
                    t->mode << 1 | t->bcd;
        t->status_latched = true;
    }
    if (count && !t->latched) {
        t->latch = timer_count(t);
        t->latched = true;
        t->rd_msb = false;
    }
}

/* first: the timer of select bits 0; count: how many this register has */
static void timer_control(I82380State *s, int first, int count, uint8_t val)
{
    int n = first + (val >> 6);
    I82380Timer *t;

    if ((val >> 6) == 3) {
        for (int i = 0; i < count; i++) {
            if (val & (2 << i)) {
                timer_latch(s, first + i, !(val & 0x20), !(val & 0x10));
            }
        }
        return;
    }
    if ((val >> 6) >= count) {
        return;
    }
    t = &s->tmr[n];
    if (!(val & 0x30)) {
        timer_latch(s, n, true, false);
        return;
    }
    t->rw = (val >> 4) & 3;
    t->mode = (val >> 1) & 7;
    if (t->mode > 5) {
        t->mode -= 4;
    }
    t->bcd = val & 1;
    t->wr_msb = t->rd_msb = t->latched = t->loaded = false;
    t->status_latched = false;
    t->count = 0x10000;
    t->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_del(t->timer);
}

static void timer_write(I82380State *s, int n, uint8_t val)
{
    I82380Timer *t = &s->tmr[n];

    switch (t->rw) {
    case 1:
        timer_load(s, n, val);
        break;
    case 2:
        timer_load(s, n, val << 8);
        break;
    default:
        if (!t->wr_msb) {
            t->lsb = val;
            t->wr_msb = true;
        } else {
            t->wr_msb = false;
            timer_load(s, n, t->lsb | (val << 8));
        }
        break;
    }
}

static uint8_t timer_read(I82380State *s, int n)
{
    I82380Timer *t = &s->tmr[n];
    uint16_t v;

    if (t->status_latched) {
        t->status_latched = false;
        return t->status;
    }
    if (!t->latched) {
        /* both bytes come from one moment, so that they fit together */
        if (t->rw == 3 && t->rd_msb) {
            v = t->latch;
        } else {
            v = t->latch = timer_count(t);
        }
    } else {
        v = t->latch;
    }
    switch (t->rw) {
    case 1:
        t->latched = false;
        return v;
    case 2:
        t->latched = false;
        return v >> 8;
    default:
        t->rd_msb = !t->rd_msb;
        if (t->rd_msb) {
            return v;
        }
        t->latched = false;
        return v >> 8;
    }
}

static void timer_gate(I82380State *s, int n, bool on)
{
    I82380Timer *t = &s->tmr[n];

    if (on == t->gate) {
        return;
    }
    t->gate = on;
    if (on) {
        t->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    timer_arm(s, n, true);
}

/* ---- DMA ---- */

static void dma_update_irq(I82380State *s)
{
    i82380_set_irq(s, IRQ_CHAIN, s->dma_irq != 0);
}

/* The base registers are empty: ask for the next buffer */
static void dma_want_buffer(I82380State *s, int n)
{
    s->dma_irq |= 1 << n;
    /* a new edge, also when another channel has the line up */
    i82380_set_irq(s, IRQ_CHAIN, 0);
    dma_update_irq(s);
}

static void dma_base_to_current(I82380Channel *c)
{
    c->addr = c->base_addr;
    c->count = c->base_count;
    c->active = true;
    c->base_full = false;
}

/* The current buffer is done */
static void dma_buffer_end(I82380State *s, int n)
{
    I82380Channel *c = &s->ch[n];

    c->active = false;
    if (c->base_full) {
        dma_base_to_current(c);
        if (c->chain) {
            dma_want_buffer(s, n);
        }
    } else if (!c->chain) {
        c->tc = true;
        if (c->mode1 & 0x10) {          /* autoinitialize */
            dma_base_to_current(c);
        } else {
            c->masked = true;
        }
    }
    trace_i82380_dma_end(n, c->active, c->chain, c->tc);
}

int i82380_dma_rw(I82380State *s, int n, uint8_t *buf, int len, bool to_mem)
{
    I82380Channel *c = &s->ch[n];
    int done = 0;

    while (done < len && c->active && !c->masked) {
        int l = MIN((uint32_t)(len - done), c->count + 1);

        if (to_mem) {
            dma_memory_write(&address_space_memory, c->addr, buf + done, l,
                             MEMTXATTRS_UNSPECIFIED);
        } else {
            dma_memory_read(&address_space_memory, c->addr, buf + done, l,
                            MEMTXATTRS_UNSPECIFIED);
        }
        done += l;
        c->addr += l;
        if (l == c->count + 1) {
            c->count = 0xffffff;
            dma_buffer_end(s, n);
        } else {
            c->count -= l;
        }
    }
    return done;
}

void i82380_dma_set_kick(I82380State *s, int n, void (*kick)(void *opaque),
                         void *opaque)
{
    s->ch[n].kick = kick;
    s->ch[n].kick_opaque = opaque;
}

/*
 * QEMU's ISA devices move a whole transfer in one call, and want to know
 * its length first.  So take all buffers of the chain from the guest,
 * which loads them one by one for IRQ 1, and start the device when the
 * guest has turned chaining off: that was the last buffer.
 */
static void i82380_isa_run(I82380State *s, int n)
{
    I82380Channel *c = &s->ch[n];
    uint32_t total = 0;
    int moved;

    if (!c->dreq || c->masked || !c->handler) {
        return;
    }
    while (c->active && c->segs < I82380_SEGS && !c->tc) {
        c->seg_addr[c->segs] = c->addr;
        c->seg_len[c->segs++] = c->count + 1;
        dma_buffer_end(s, n);
    }
    if (c->chain && !c->tc) {
        return;                         /* more buffers to come */
    }
    if (!c->segs) {
        return;
    }
    for (int i = 0; i < c->segs; i++) {
        total += c->seg_len[i];
    }
    c->tc = true;
    moved = c->handler(c->handler_opaque, n, 0, total);
    trace_i82380_isa_dma(n, total, moved);
    c->segs = 0;
}

static int isa_mem_rw(IsaDma *obj, int n, void *buf, int pos, int len,
                      bool to_mem)
{
    I82380Channel *c = &I82380(obj)->ch[n];
    uint8_t *p = buf;
    int left = len;

    for (int i = 0; i < c->segs && left; i++) {
        int l;

        if (pos >= c->seg_len[i]) {
            pos -= c->seg_len[i];
            continue;
        }
        l = MIN((uint32_t)left, c->seg_len[i] - pos);
        if (to_mem) {
            dma_memory_write(&address_space_memory, c->seg_addr[i] + pos,
                             p, l, MEMTXATTRS_UNSPECIFIED);
        } else {
            dma_memory_read(&address_space_memory, c->seg_addr[i] + pos,
                            p, l, MEMTXATTRS_UNSPECIFIED);
        }
        p += l;
        left -= l;
        pos = 0;
    }
    return len;
}

static int i82380_isa_read(IsaDma *obj, int n, void *buf, int pos, int len)
{
    return isa_mem_rw(obj, n, buf, pos, len, false);
}

static int i82380_isa_write(IsaDma *obj, int n, void *buf, int pos, int len)
{
    return isa_mem_rw(obj, n, buf, pos, len, true);
}

static bool i82380_isa_autoinit(IsaDma *obj, int n)
{
    return I82380(obj)->ch[n].mode1 & 0x10;
}

static void i82380_isa_hold(IsaDma *obj, int n)
{
    I82380State *s = I82380(obj);

    s->ch[n].dreq = true;
    qemu_bh_schedule(s->bh);
}

static void i82380_isa_release(IsaDma *obj, int n)
{
    I82380(obj)->ch[n].dreq = false;
}

static void i82380_isa_schedule(IsaDma *obj)
{
    qemu_bh_schedule(I82380(obj)->bh);
}

static void i82380_isa_register(IsaDma *obj, int n,
                                IsaDmaTransferHandler handler, void *opaque)
{
    I82380State *s = I82380(obj);

    s->ch[n].handler = handler;
    s->ch[n].handler_opaque = opaque;
}

static void i82380_bh(void *opaque)
{
    I82380State *s = opaque;

    for (int n = 0; n < I82380_CHANNELS; n++) {
        i82380_isa_run(s, n);
    }
}

/* The channel may be able to go on */
static void dma_ready(I82380State *s, int n)
{
    I82380Channel *c = &s->ch[n];

    if (c->masked) {
        return;
    }
    if (c->kick) {
        c->kick(c->kick_opaque);
    } else if (c->dreq) {
        qemu_bh_schedule(s->bh);
    }
}

/*
 * A software request moves a buffer from memory to memory, between the
 * channel's address and the address of its requester.
 */
static bool dma_soft_ready(I82380State *s, int n)
{
    I82380Channel *c = &s->ch[n];

    return c->soft && c->active && !c->masked &&
           !(s->regs[n < 4 ? 0x08 : 0xc8] & CMD_DISABLE);
}

static void dma_soft_start(I82380State *s)
{
    for (int n = 0; n < I82380_CHANNELS; n++) {
        if (dma_soft_ready(s, n) && !timer_pending(s->soft_timer)) {
            /* about 10 MB/s; the guest first looks if the request is there */
            timer_mod(s->soft_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      50000 + (int64_t)s->ch[n].count * 100);
        }
    }
}

static void dma_soft_run(void *opaque)
{
    I82380State *s = opaque;
    AddressSpace *as = &address_space_memory;

    for (int n = 0; n < I82380_CHANNELS; n++) {
        I82380Channel *c = &s->ch[n];
        int type = (c->mode1 >> 2) & 3;
        uint32_t left = c->count + 1;

        if (!dma_soft_ready(s, n)) {
            continue;
        }
        if (type != MODE1_VERIFY && !(c->mode2 & MODE2_MEMORY)) {
            qemu_log_mask(LOG_UNIMP, "i82380: software request on channel %d "
                          "with a requester in I/O space\n", n);
            type = MODE1_VERIFY;
        }
        while (left) {
            uint8_t buf[1024];
            uint32_t l = MIN(left, sizeof(buf));

            if (type == MODE1_READ) {
                dma_memory_read(as, c->addr, buf, l, MEMTXATTRS_UNSPECIFIED);
                dma_memory_write(as, c->requester, buf, l,
                                 MEMTXATTRS_UNSPECIFIED);
            } else if (type == MODE1_WRITE) {
                dma_memory_read(as, c->requester, buf, l,
                                MEMTXATTRS_UNSPECIFIED);
                dma_memory_write(as, c->addr, buf, l, MEMTXATTRS_UNSPECIFIED);
            }
            c->addr += l;
            c->requester += l;
            left -= l;
        }
        c->count = 0xffffff;
        dma_buffer_end(s, n);
        if (c->tc) {
            c->soft = false;
            pulse_irq(s, IRQ_SOFT_TC);
        }
    }
    dma_soft_start(s);
}

static void dma_set_mask(I82380State *s, int n, bool on)
{
    s->ch[n].masked = on;
    if (!on) {
        s->ch[n].tc = false;
        dma_ready(s, n);
        dma_soft_start(s);
    }
}

/* Address bits 31-24 were written: a buffer is in the base registers */
static void dma_loaded(I82380State *s, int n)
{
    I82380Channel *c = &s->ch[n];

    trace_i82380_dma_load(n, c->base_addr, c->base_count, c->chain);
    c->base_full = true;
    s->dma_irq &= ~(1 << n);
    dma_update_irq(s);
    if (!c->chain) {
        c->segs = 0;
        dma_base_to_current(c);
        return;
    }
    if (!c->active) {
        dma_base_to_current(c);
        dma_want_buffer(s, n);
        dma_ready(s, n);
    }
}

static void dma_set_chain(I82380State *s, int n, bool on)
{
    I82380Channel *c = &s->ch[n];
    bool was = c->chain;

    c->chain = on;
    if (on) {
        if (!c->base_full) {
            dma_want_buffer(s, n);
        }
        return;
    }
    s->dma_irq &= ~(1 << n);
    dma_update_irq(s);
    if (was && !c->active) {
        /* the last buffer went before the guest turned chaining off */
        c->tc = true;
        c->masked = c->segs == 0;
    }
    if (c->segs) {
        dma_ready(s, n);
    }
}

static void dma_clear(I82380State *s, int g)
{
    for (int n = g; n < g + 4; n++) {
        s->ch[n].masked = true;
        s->ch[n].tc = false;
        s->ch[n].active = false;
        s->ch[n].base_full = false;
        s->ch[n].chain = false;
        s->ch[n].segs = 0;
        s->ch[n].soft = false;
    }
    s->dma_irq &= ~(0xf << g);
    s->flipflop = false;
    dma_update_irq(s);
}

/* The count can also come after the address, when there is no chaining */
static void dma_count_written(I82380Channel *c)
{
    if (!c->chain && !c->segs) {
        c->count = c->base_count;
    }
}

static uint32_t set_byte(uint32_t v, int shift, uint8_t val)
{
    return deposit32(v, shift, 8, val);
}

/* The registers of a group of four channels, at offset r from its base */
static void dma_write(I82380State *s, int g, int r, uint8_t val)
{
    int n = g + ((r >> 1) & 3);
    I82380Channel *c = &s->ch[n];
    int i;

    switch (r) {
    case 0x00: case 0x02: case 0x04: case 0x06:
        c->base_addr = set_byte(c->base_addr, s->flipflop ? 8 : 0, val);
        s->flipflop = !s->flipflop;
        break;
    case 0x01: case 0x03: case 0x05: case 0x07:
        c->base_count = set_byte(c->base_count, s->flipflop ? 8 : 0, val);
        s->flipflop = !s->flipflop;
        dma_count_written(c);
        break;
    case 0x10: case 0x12: case 0x14: case 0x16:
        c->base_addr = set_byte(c->base_addr, 24, val);
        dma_loaded(s, n);
        break;
    case 0x11: case 0x13: case 0x15: case 0x17:
        c->base_count = set_byte(c->base_count, 16, val);
        dma_count_written(c);
        break;
    case 0x08:
        dma_soft_start(s);              /* it may be enabled now */
        break;
    case 0x09:
        s->ch[g + (val & 3)].soft = val & 4;
        dma_soft_start(s);
        break;
    case 0x0a:
        dma_set_mask(s, g + (val & 3), val & 4);
        break;
    case 0x0b:
        s->ch[g + (val & 3)].mode1 = val;
        break;
    case 0x0c:
        s->flipflop = false;
        break;
    case 0x0d:
        dma_clear(s, g);
        break;
    case 0x0e:
        for (i = 0; i < 4; i++) {
            dma_set_mask(s, g + i, false);
        }
        break;
    case 0x0f:
        for (i = 0; i < 4; i++) {
            dma_set_mask(s, g + i, val & (1 << i));
        }
        break;
    case 0x19:
        dma_set_chain(s, g + (val & 3), val & 4);
        break;
    case 0x1b:
        s->ch[g + (val & 3)].mode2 = val;
        break;
    default:    /* bus size, priorities */
        break;
    }
}

static uint8_t dma_read(I82380State *s, int g, int r)
{
    I82380Channel *c = &s->ch[g + ((r >> 1) & 3)];
    uint8_t v = 0;
    int i;

    switch (r) {
    case 0x00: case 0x02: case 0x04: case 0x06:
        v = c->addr >> (s->flipflop ? 8 : 0);
        s->flipflop = !s->flipflop;
        break;
    case 0x01: case 0x03: case 0x05: case 0x07:
        v = c->count >> (s->flipflop ? 8 : 0);
        s->flipflop = !s->flipflop;
        break;
    case 0x10: case 0x12: case 0x14: case 0x16:
        v = c->addr >> 24;
        break;
    case 0x11: case 0x13: case 0x15: case 0x17:
        v = c->count >> 16;
        break;
    case 0x08:
        for (i = 0; i < 4; i++) {
            v |= s->ch[g + i].tc << i;
            v |= s->ch[g + i].dreq << (i + 4);
            s->ch[g + i].tc = false;
        }
        break;
    case 0x09:
        for (i = 0; i < 4; i++) {
            v |= s->ch[g + i].soft << i;
        }
        break;
    case 0x0f:
        v = 0xf0;
        for (i = 0; i < 4; i++) {
            v |= s->ch[g + i].masked << i;
        }
        break;
    case 0x19:
        v = (s->dma_irq >> g) & 0xf;
        break;
    default:
        break;
    }
    return v;
}

/* ---- the register window ---- */

/*
 * The relocation register: bits 7-1 are the upper address bits of the
 * window, bit 0 puts it in memory (A31-A25) or in I/O space (A15-A9).
 */
static void i82380_map(I82380State *s)
{
    uint8_t v = s->regs[RELOCATION];

    memory_region_transaction_begin();
    memory_region_set_enabled(&s->in_io, !(v & 1));
    memory_region_set_enabled(&s->in_mem, v & 1);
    if (v & 1) {
        memory_region_set_address(&s->in_mem, (hwaddr)(v & 0xfe) << 24);
    } else {
        memory_region_set_address(&s->in_io, (hwaddr)(v & 0xfe) << 8);
    }
    memory_region_transaction_commit();
}

static uint64_t i82380_read(void *opaque, hwaddr addr, unsigned size)
{
    /* address bits 23-16, by register: 0x80-0x8f */
    static const int8_t page[16] = {
        -1, 2, 3, 1, -1, -1, -1, 0, -1, 6, 7, 5, -1, -1, -1, 4
    };
    I82380State *s = opaque;
    uint8_t v;

    addr &= 0xff;
    switch (addr) {
    case REFRESH:
        v = s->regs[addr];
        break;
    case 0x00 ... REFRESH - 1:
    case REFRESH + 1 ... 0x1f:
        v = dma_read(s, 0, addr);
        break;
    case 0xc0 ... 0xdf:
        v = dma_read(s, 4, addr - 0xc0);
        break;
    case 0x20:
    case 0x30:
    case 0xa0: {
        I82380Bank *k = &s->bank[addr == 0x30 ? 0 : addr == 0x20 ? 1 : 2];

        v = k->read_isr ? k->isr : k->irr;
        break;
    }
    case 0x21:
        v = s->bank[1].imr;
        break;
    case 0x31:
        v = s->bank[0].imr;
        break;
    case 0xa1:
        v = s->bank[2].imr;
        break;
    case 0x22:
        v = s->bank[1].icw2;
        break;
    case 0x32:
        v = s->bank[0].icw2;
        break;
    case 0xa2:
        v = s->bank[2].icw2;
        break;
    case 0x28 ... 0x2f:
        v = s->bank[1].vect[addr & 7];
        break;
    case 0x38 ... 0x3f:
        v = s->bank[0].vect[addr & 7];
        break;
    case 0xa8 ... 0xaf:
        v = s->bank[2].vect[addr & 7];
        break;
    case 0x40 ... 0x42:
        v = timer_read(s, addr & 3);
        break;
    case 0x44:
        v = timer_read(s, 3);
        break;
    case 0x61:
        v = (s->regs[0x61] & 0xcf) | (timer_out(&s->tmr[2]) ? 0x20 : 0);
        break;
    case 0x80 ... 0x8f:
        v = page[addr & 15] < 0 ? s->regs[addr] :
            s->ch[page[addr & 15]].addr >> 16;
        break;
    default:
        v = s->regs[addr];
        break;
    }
    trace_i82380_read(addr, v);
    return v;
}

static void i82380_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    static const int8_t page[16] = {
        -1, 2, 3, 1, -1, -1, -1, 0, -1, 6, 7, 5, -1, -1, -1, 4
    };
    I82380State *s = opaque;
    int b, n;

    addr &= 0xff;
    val &= 0xff;
    trace_i82380_write(addr, val);
    switch (addr) {
    case 0x21:
    case 0x31:
    case 0xa1:
        b = addr == 0x31 ? 0 : addr == 0x21 ? 1 : 2;
        pic_data(s, &s->bank[b], val);
        pic_update(s);
        return;
    default:
        break;
    }
    s->regs[addr] = val;
    switch (addr) {
    case 0x00 ... 0x1f:
        dma_write(s, 0, addr, val);
        break;
    case 0xc0 ... 0xdf:
        dma_write(s, 4, addr - 0xc0, val);
        break;
    case 0x20:
    case 0x30:
    case 0xa0:
        pic_ocw(s, &s->bank[addr == 0x30 ? 0 : addr == 0x20 ? 1 : 2], val);
        pic_update(s);
        break;
    case 0x28 ... 0x2f:
        s->bank[1].vect[addr & 7] = val;
        break;
    case 0x38 ... 0x3f:
        s->bank[0].vect[addr & 7] = val;
        break;
    case 0xa8 ... 0xaf:
        s->bank[2].vect[addr & 7] = val;
        break;
    case 0x40 ... 0x42:
        timer_write(s, addr & 3, val);
        break;
    case 0x43:
        timer_control(s, 0, 3, val);
        break;
    case 0x44:
        timer_write(s, 3, val);
        break;
    case 0x47:
        timer_control(s, 3, 1, val);
        break;
    case 0x61:
        timer_gate(s, 2, val & 0x01);
        timer_gate(s, 3, val & 0x40);
        break;
    case 0x64:
        if ((val & 0xf0) == 0xf0) {
            s->cpu_reset = true;
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        }
        break;
    case RELOCATION:
        i82380_map(s);
        break;
    case 0x80 ... 0x8f:
        n = page[addr & 15];
        if (n >= 0) {
            s->ch[n].base_addr = set_byte(s->ch[n].base_addr, 16, val);
        }
        break;
    case 0x90 ... 0x9f:
        n = (addr >> 1) & 7;
        s->ch[n].requester = set_byte(s->ch[n].requester,
                                      (addr & 1) * 16 + s->flipflop * 8, val);
        s->flipflop = !s->flipflop;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps i82380_ops = {
    .read = i82380_read,
    .write = i82380_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/* ---- the device ---- */

static void i82380_reset(DeviceState *dev)
{
    I82380State *s = I82380(dev);
    uint8_t relocation = s->regs[RELOCATION];
    uint8_t diag[2] = { s->regs[DIAG_1], s->regs[DIAG_2] };
    int i;

    memset(s->regs, 0, sizeof(s->regs));
    memset(&s->regs[WAIT_STATES], 0xff, 4);
    if (s->cpu_reset) {
        /* a boot PROM finds here why the processor starts again */
        s->regs[RELOCATION] = relocation;
        s->regs[DIAG_1] = diag[0];
        s->regs[DIAG_2] = diag[1];
        s->cpu_reset = false;
    }
    i82380_map(s);
    for (i = 0; i < 3; i++) {
        uint8_t line = s->bank[i].line;

        memset(&s->bank[i], 0, sizeof(s->bank[i]));
        s->bank[i].line = line;
        s->bank[i].imr = 0xff;
        for (int j = 0; j < 8; j++) {
            s->bank[i].vect[j] = i * 8 + j;
        }
    }
    for (i = 0; i < I82380_TIMERS; i++) {
        I82380Timer *t = &s->tmr[i];

        timer_del(t->timer);
        t->mode = t->bcd = 0;
        t->rw = 3;
        t->wr_msb = t->rd_msb = t->loaded = t->latched = false;
        t->status_latched = false;
        t->polled = 0;
        t->count = 0x10000;
        t->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        t->gate = i < 2;
    }
    for (i = 0; i < I82380_CHANNELS; i++) {
        I82380Channel *c = &s->ch[i];

        c->base_addr = c->base_count = c->addr = c->count = 0;
        c->requester = 0;
        c->mode1 = c->mode2 = 0;
        c->dreq = false;
    }
    timer_del(s->soft_timer);
    dma_clear(s, 0);
    dma_clear(s, 4);
    pic_update(s);
}

static void i82380_init(Object *obj)
{
    I82380State *s = I82380(obj);

    memory_region_init_io(&s->window, obj, &i82380_ops, s, "i82380", 0x100);
    memory_region_init_alias(&s->in_io, obj, "i82380.io", &s->window, 0,
                             0x100);
    memory_region_init_alias(&s->in_mem, obj, "i82380.mem", &s->window, 0,
                             0x100);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->cpu_irq);
    qdev_init_gpio_in(DEVICE(s), i82380_set_irq, I82380_IRQS);
}

static void i82380_realize(DeviceState *dev, Error **errp)
{
    I82380State *s = I82380(dev);

    memory_region_set_enabled(&s->in_mem, false);
    memory_region_add_subregion_overlap(get_system_io(), 0, &s->in_io, 1);
    memory_region_add_subregion_overlap(get_system_memory(), 0, &s->in_mem, 1);

    s->bh = qemu_bh_new_guarded(i82380_bh, s, &dev->mem_reentrancy_guard);
    s->soft_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dma_soft_run, s);
    s->tmr[0].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer0_cb, s);
    s->tmr[1].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer0_cb, s);
    s->tmr[2].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer2_cb, s);
    s->tmr[3].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, timer3_cb, s);
}

static const Property i82380_properties[] = {
    DEFINE_PROP_UINT32("poll-ns", I82380State, poll_ns, 0),
};

static const VMStateDescription vmstate_i82380_bank = {
    .name = "i82380/bank",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(irr, I82380Bank),
        VMSTATE_UINT8(imr, I82380Bank),
        VMSTATE_UINT8(isr, I82380Bank),
        VMSTATE_UINT8(line, I82380Bank),
        VMSTATE_UINT8(icw4, I82380Bank),
        VMSTATE_UINT8(init, I82380Bank),
        VMSTATE_UINT8(icw1, I82380Bank),
        VMSTATE_UINT8(icw2, I82380Bank),
        VMSTATE_UINT8_ARRAY(vect, I82380Bank, 8),
        VMSTATE_BOOL(read_isr, I82380Bank),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_i82380_timer = {
    .name = "i82380/timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(mode, I82380Timer),
        VMSTATE_UINT8(rw, I82380Timer),
        VMSTATE_UINT8(bcd, I82380Timer),
        VMSTATE_UINT8(lsb, I82380Timer),
        VMSTATE_BOOL(wr_msb, I82380Timer),
        VMSTATE_BOOL(rd_msb, I82380Timer),
        VMSTATE_BOOL(loaded, I82380Timer),
        VMSTATE_BOOL(latched, I82380Timer),
        VMSTATE_BOOL(status_latched, I82380Timer),
        VMSTATE_UINT8(status, I82380Timer),
        VMSTATE_INT64(polled, I82380Timer),
        VMSTATE_UINT16(latch, I82380Timer),
        VMSTATE_UINT32(count, I82380Timer),
        VMSTATE_INT64(start, I82380Timer),
        VMSTATE_INT64(next, I82380Timer),
        VMSTATE_BOOL(gate, I82380Timer),
        VMSTATE_TIMER_PTR(timer, I82380Timer),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_i82380_channel = {
    .name = "i82380/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(base_addr, I82380Channel),
        VMSTATE_UINT32(base_count, I82380Channel),
        VMSTATE_UINT32(addr, I82380Channel),
        VMSTATE_UINT32(count, I82380Channel),
        VMSTATE_UINT32(requester, I82380Channel),
        VMSTATE_UINT8(mode1, I82380Channel),
        VMSTATE_UINT8(mode2, I82380Channel),
        VMSTATE_BOOL(masked, I82380Channel),
        VMSTATE_BOOL(chain, I82380Channel),
        VMSTATE_BOOL(base_full, I82380Channel),
        VMSTATE_BOOL(active, I82380Channel),
        VMSTATE_BOOL(tc, I82380Channel),
        VMSTATE_BOOL(dreq, I82380Channel),
        VMSTATE_BOOL(soft, I82380Channel),
        VMSTATE_UINT32_ARRAY(seg_addr, I82380Channel, I82380_SEGS),
        VMSTATE_UINT32_ARRAY(seg_len, I82380Channel, I82380_SEGS),
        VMSTATE_UINT32(segs, I82380Channel),
        VMSTATE_END_OF_LIST()
    }
};

static bool i82380_post_load(void *opaque, int version_id, Error **errp)
{
    I82380State *s = opaque;

    for (int i = 0; i < I82380_CHANNELS; i++) {
        if (s->ch[i].segs > I82380_SEGS) {
            error_setg(errp, "i82380: too many DMA buffers");
            return false;
        }
    }
    for (int i = 0; i < I82380_TIMERS; i++) {
        if (!s->tmr[i].count || s->tmr[i].count > 0x10000) {
            error_setg(errp, "i82380: bad timer count");
            return false;
        }
    }
    i82380_map(s);
    return true;
}

static const VMStateDescription vmstate_i82380 = {
    .name = TYPE_I82380,
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load_errp = i82380_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(bank, I82380State, 3, 1, vmstate_i82380_bank,
                             I82380Bank),
        VMSTATE_STRUCT_ARRAY(tmr, I82380State, I82380_TIMERS, 1,
                             vmstate_i82380_timer, I82380Timer),
        VMSTATE_STRUCT_ARRAY(ch, I82380State, I82380_CHANNELS, 1,
                             vmstate_i82380_channel, I82380Channel),
        VMSTATE_BOOL(flipflop, I82380State),
        VMSTATE_UINT8_ARRAY(regs, I82380State, 256),
        VMSTATE_UINT32(dma_irq, I82380State),
        VMSTATE_TIMER_PTR(soft_timer, I82380State),
        VMSTATE_END_OF_LIST()
    }
};

static void i82380_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    IsaDmaClass *idc = ISADMA_CLASS(oc);

    dc->realize = i82380_realize;
    device_class_set_legacy_reset(dc, i82380_reset);
    dc->vmsd = &vmstate_i82380;
    device_class_set_props(dc, i82380_properties);
    dc->user_creatable = false;

    idc->has_autoinitialization = i82380_isa_autoinit;
    idc->read_memory = i82380_isa_read;
    idc->write_memory = i82380_isa_write;
    idc->hold_DREQ = i82380_isa_hold;
    idc->release_DREQ = i82380_isa_release;
    idc->schedule = i82380_isa_schedule;
    idc->register_channel = i82380_isa_register;
}

static const TypeInfo i82380_types[] = {
    {
        .name = TYPE_I82380,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(I82380State),
        .instance_init = i82380_init,
        .class_init = i82380_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { TYPE_ISADMA },
            { }
        },
    },
};

DEFINE_TYPES(i82380_types)
