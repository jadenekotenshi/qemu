/*
 * Sony WSC-FIFO (CXD8442Q): four FIFOs between slow devices and the APbus
 *
 * The chip has 128 KiB of RAM. Each channel uses a part of it as a ring,
 * which the CPU fills or empties through a data port, and a device through
 * the chip's DMA. The registers are words, 64 KiB from channel to channel:
 *
 *   00    size of the ring in bytes, minus one
 *   04    where the ring starts in the RAM
 *   08 w  clear the interrupts
 *   0c    mode: 01 on, 02 from memory to the device, 04 delay the floppy's
 *         request, 08 the device says when it is ready
 *   10    wait states
 *   14 w  clear the request
 *   18    interrupts: 01 "valid" on, 02 notice "valid", 04 "delay" on,
 *         08 notice "delay", 10 once more
 *   1c r  01 the "valid" interrupt, 02 "valid" noticed, 04 the "delay"
 *         interrupt, 08 "delay" noticed
 *   20    water mark: "valid" is more data than this from a device, or less
 *         than this to it
 *   24    delay, in units of 100 us: data from a device has waited so long
 *   28    DMA pointer, 2c CPU pointer, in the ring
 *   30 r  bytes in the ring
 *   34    data port. A byte of any lane is the byte
 *
 * Which bit is what follows from the use that the drivers of NEWS-OS 4.2.1
 * make of them. The registers and their numbers are from NetBSD's newsmips
 * and MAME's cxd8442q.cpp, which is Copyright (c) Brice Onken, BSD-3-Clause.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/dma/news_fifo.h"
#include "hw/isa/isa.h"
#include "hw/misc/news_apbus.h"
#include "migration/vmstate.h"
#include "trace.h"

#define FIFO_RAM        (128 * KiB)
#define FIFO_CH_SHIFT   16
#define FIFO_DELAY_NS   (100 * SCALE_US)

#define MODE_ON         0x01
#define MODE_TO_DEV     0x02

#define IC_VALID_ON     0x01
#define IC_VALID        0x02
#define IC_DELAY_ON     0x04
#define IC_DELAY        0x08
#define IC_MASK         0x1f
#define IC_REVISION     0x0100

#define IS_VALID_INT    0x01
#define IS_VALID        0x02
#define IS_DELAY_INT    0x04
#define IS_DELAY        0x08

enum {
    R_SIZE = 0x00, R_START = 0x04, R_INTCLR = 0x08, R_MODE = 0x0c,
    R_WAIT = 0x10, R_DRQCLR = 0x14, R_INTCTL = 0x18, R_INTSTAT = 0x1c,
    R_WATER = 0x20, R_DELAY = 0x24, R_DMAPTR = 0x28, R_CPUPTR = 0x2c,
    R_COUNT = 0x30, R_DATA = 0x34,
};

typedef struct NewsFIFOChannel {
    NewsFIFOState *fifo;
    uint32_t size, start, mode, wait, intctl, water, delay;
    uint32_t dma_ptr, cpu_ptr;
    uint32_t count;             /* bytes in the ring */
    bool late;                  /* they have waited for the delay */
    bool dreq;
    bool busy;                  /* the DMA runs: a request changes nothing */
    QEMUTimer *timer;

    NewsFIFORead read;
    NewsFIFOWrite write;
    void *opaque;

    IsaDmaTransferHandler handler;      /* of a floppy controller */
    void *handler_opaque;
} NewsFIFOChannel;

struct NewsFIFOState {
    SysBusDevice parent_obj;

    MemoryRegion regs, window, ram, alias[NEWS_FIFO_RAM_SIZE / FIFO_RAM];
    uint8_t *buf;
    uint32_t nr;
    qemu_irq irq;
    QEMUBH *bh;
    NewsFIFOChannel chan[NEWS_FIFO_CHANNELS];
};

static uint8_t *fifo_byte(NewsFIFOChannel *c, uint32_t ptr)
{
    return &c->fifo->buf[(c->start + (ptr & c->size)) & (FIFO_RAM - 1)];
}

static bool fifo_valid(NewsFIFOChannel *c)
{
    return c->mode & MODE_TO_DEV ? c->count < MAX(c->water, 1)
                                 : c->count > c->water;
}

static uint32_t fifo_intstat(NewsFIFOChannel *c)
{
    uint32_t val = 0;

    if ((c->intctl & IC_VALID) && fifo_valid(c)) {
        val |= IS_VALID | (c->intctl & IC_VALID_ON ? IS_VALID_INT : 0);
    }
    if ((c->intctl & IC_DELAY) && c->late) {
        val |= IS_DELAY | (c->intctl & IC_DELAY_ON ? IS_DELAY_INT : 0);
    }
    return val;
}

static void fifo_update_irq(NewsFIFOState *s)
{
    uint32_t on = 0;
    int i;

    for (i = 0; i < NEWS_FIFO_CHANNELS; i++) {
        on |= fifo_intstat(&s->chan[i]);
    }
    qemu_set_irq(s->irq, !!(on & (IS_VALID_INT | IS_DELAY_INT)));
}

/* Data from the device starts to wait now, or there is none */
static void fifo_start_delay(NewsFIFOChannel *c)
{
    c->late = false;
    if (c->count && !(c->mode & MODE_TO_DEV)) {
        timer_mod(c->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                            MAX(c->delay, 1) * FIFO_DELAY_NS);
    } else {
        timer_del(c->timer);
    }
}

static void fifo_delay_over(void *opaque)
{
    NewsFIFOChannel *c = opaque;

    c->late = true;
    fifo_update_irq(c->fifo);
}

/* Move bytes for as long as the device asks and the ring has some, or room */
static void fifo_run(NewsFIFOChannel *c)
{
    bool waiting = c->count;
    int n = 0;

    if (c->busy) {
        return;
    }
    c->busy = true;
    while (c->dreq && (c->mode & MODE_ON)) {
        if (c->mode & MODE_TO_DEV) {
            if (!c->count || !c->write) {
                break;
            }
            c->count--;
            c->write(c->opaque, *fifo_byte(c, c->dma_ptr));
        } else {
            if (c->count > c->size || !c->read) {
                break;
            }
            *fifo_byte(c, c->dma_ptr) = c->read(c->opaque);
            c->count++;
        }
        c->dma_ptr = (c->dma_ptr + 1) & c->size;
        n++;
    }
    c->busy = false;
    if (n) {
        trace_news_fifo_dma(c - c->fifo->chan, !!(c->mode & MODE_TO_DEV), n,
                            c->count);
        if (!waiting) {
            fifo_start_delay(c);
        }
    }
    fifo_update_irq(c->fifo);
}

/* ---- a floppy controller ------------------------------------------------ */

static bool fifo_isa_has_autoinit(IsaDma *obj, int nchan)
{
    return false;
}

static int fifo_isa_read_memory(IsaDma *obj, int nchan, void *buf, int pos,
                                int len)
{
    NewsFIFOChannel *c = &NEWS_FIFO(obj)->chan[nchan];
    uint8_t *p = buf;
    int n;

    for (n = 0; n < len && c->count; n++) {
        p[n] = *fifo_byte(c, c->dma_ptr);
        c->dma_ptr = (c->dma_ptr + 1) & c->size;
        c->count--;
    }
    trace_news_fifo_dma(nchan, true, n, c->count);
    return n;
}

static int fifo_isa_write_memory(IsaDma *obj, int nchan, void *buf, int pos,
                                 int len)
{
    NewsFIFOChannel *c = &NEWS_FIFO(obj)->chan[nchan];
    uint8_t *p = buf;
    int n;

    for (n = 0; n < len && c->count <= c->size; n++) {
        *fifo_byte(c, c->dma_ptr) = p[n];
        c->dma_ptr = (c->dma_ptr + 1) & c->size;
        c->count++;
    }
    trace_news_fifo_dma(nchan, false, n, c->count);
    return n;
}

/*
 * The floppy controller moves all there is in one go and then ends its
 * command. That is right for the drivers, which have the whole transfer in
 * the ring before they start the command, or want it there after the end.
 */
static void fifo_isa_run(void *opaque)
{
    NewsFIFOState *s = opaque;
    int i;

    for (i = 0; i < NEWS_FIFO_CHANNELS; i++) {
        NewsFIFOChannel *c = &s->chan[i];
        int len = c->mode & MODE_TO_DEV ? c->count : c->size + 1 - c->count;

        if (c->dreq && c->handler && (c->mode & MODE_ON) && len > 0) {
            c->handler(c->handler_opaque, i, 0, len);
            fifo_update_irq(s);
        }
    }
}

static void fifo_isa_hold_dreq(IsaDma *obj, int nchan)
{
    NewsFIFOState *s = NEWS_FIFO(obj);

    s->chan[nchan].dreq = true;
    qemu_bh_schedule(s->bh);
}

static void fifo_isa_release_dreq(IsaDma *obj, int nchan)
{
    NEWS_FIFO(obj)->chan[nchan].dreq = false;
}

static void fifo_isa_schedule(IsaDma *obj)
{
    qemu_bh_schedule(NEWS_FIFO(obj)->bh);
}

static void fifo_isa_register(IsaDma *obj, int nchan,
                              IsaDmaTransferHandler handler, void *opaque)
{
    NewsFIFOState *s = NEWS_FIFO(obj);

    s->chan[nchan].handler = handler;
    s->chan[nchan].handler_opaque = opaque;
}

/* ---- registers ---------------------------------------------------------- */

static void fifo_set_dreq(void *opaque, int n, int level)
{
    NewsFIFOState *s = opaque;

    s->chan[n].dreq = level;
    if (level) {
        fifo_run(&s->chan[n]);
    }
}

void news_fifo_set_device(NewsFIFOState *s, int channel, NewsFIFORead read,
                          NewsFIFOWrite write, void *opaque)
{
    s->chan[channel].read = read;
    s->chan[channel].write = write;
    s->chan[channel].opaque = opaque;
}

/*
 * A pointer has been written: what is between them is the data. The floppy
 * driver fills the ring first and then writes the length as the CPU pointer,
 * which is the size of the ring when that is full.
 */
static void fifo_set_ptr(NewsFIFOChannel *c, uint32_t *ptr, uint32_t val)
{
    *ptr = val & c->size;
    if ((c->mode & MODE_TO_DEV) && ptr == &c->cpu_ptr &&
        val - c->dma_ptr == c->size + 1) {
        c->count = c->size + 1;
    } else {
        c->count = (c->mode & MODE_TO_DEV ? c->cpu_ptr - c->dma_ptr
                                          : c->dma_ptr - c->cpu_ptr) & c->size;
    }
    fifo_start_delay(c);
}

static uint8_t fifo_pop(NewsFIFOChannel *c)
{
    uint8_t val = *fifo_byte(c, c->cpu_ptr);

    c->cpu_ptr = (c->cpu_ptr + 1) & c->size;
    if (c->count) {
        c->count--;
    }
    fifo_start_delay(c);
    fifo_run(c);
    return val;
}

static void fifo_push(NewsFIFOChannel *c, uint8_t val)
{
    *fifo_byte(c, c->cpu_ptr) = val;
    c->cpu_ptr = (c->cpu_ptr + 1) & c->size;
    if (c->count <= c->size) {
        c->count++;
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "news-fifo: channel %d overrun\n",
                      (int)(c - c->fifo->chan));
    }
    fifo_run(c);
}

static uint64_t fifo_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsFIFOState *s = opaque;
    int n = addr >> FIFO_CH_SHIFT;
    NewsFIFOChannel *c = &s->chan[n];
    uint32_t reg = addr & 0xfffc;
    uint32_t val = 0;

    switch (reg) {
    case R_SIZE:
        val = c->size;
        break;
    case R_START:
        val = c->start;
        break;
    case R_MODE:
        val = c->mode;
        break;
    case R_WAIT:
        val = c->wait;
        break;
    case R_INTCTL:
        val = c->intctl | IC_REVISION;
        break;
    case R_INTSTAT:
        val = fifo_intstat(c);
        break;
    case R_WATER:
        val = c->water;
        break;
    case R_DELAY:
        val = c->delay;
        break;
    case R_DMAPTR:
        val = c->dma_ptr;
        break;
    case R_CPUPTR:
        val = c->cpu_ptr;
        break;
    case R_COUNT:
        val = c->count;
        break;
    case R_DATA:
        val = fifo_pop(c) * 0x01010101u;
        break;
    }
    trace_news_fifo_read(n, reg, val);
    return news_apbus_lane(val, addr, size);
}

static void fifo_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    NewsFIFOState *s = opaque;
    int n = addr >> FIFO_CH_SHIFT;
    NewsFIFOChannel *c = &s->chan[n];
    uint32_t reg = addr & 0xfffc;

    trace_news_fifo_write(n, reg, val);
    switch (reg) {
    case R_SIZE:
        c->size = val & (FIFO_RAM - 1);
        break;
    case R_START:
        c->start = val & (FIFO_RAM - 1);
        break;
    case R_INTCLR:
        fifo_start_delay(c);
        break;
    case R_MODE:
        c->mode = val;
        if (c->handler) {
            qemu_bh_schedule(s->bh);
        }
        fifo_run(c);
        return;
    case R_WAIT:
        c->wait = val;
        break;
    case R_INTCTL:
        c->intctl = val & IC_MASK;
        break;
    case R_WATER:
        c->water = val;
        break;
    case R_DELAY:
        c->delay = val;
        break;
    case R_DMAPTR:
        fifo_set_ptr(c, &c->dma_ptr, val);
        break;
    case R_CPUPTR:
        fifo_set_ptr(c, &c->cpu_ptr, val);
        break;
    case R_DATA:
        fifo_push(c, val);
        return;
    }
    fifo_update_irq(s);
}

static const MemoryRegionOps fifo_ops = {
    .read = fifo_read,
    .write = fifo_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void fifo_reset(DeviceState *dev)
{
    NewsFIFOState *s = NEWS_FIFO(dev);
    int i;

    for (i = 0; i < NEWS_FIFO_CHANNELS; i++) {
        NewsFIFOChannel *c = &s->chan[i];

        c->size = c->start = c->mode = c->wait = 0;
        c->intctl = c->water = c->delay = 0;
        c->dma_ptr = c->cpu_ptr = c->count = 0;
        c->late = false;
        timer_del(c->timer);
    }
    fifo_update_irq(s);
}

static void fifo_realize(DeviceState *dev, Error **errp)
{
    NewsFIFOState *s = NEWS_FIFO(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    g_autofree char *name = NULL;
    int i;

    memory_region_init_io(&s->regs, OBJECT(dev), &fifo_ops, s, "news-fifo",
                          NEWS_FIFO_REGS_SIZE);
    sysbus_init_mmio(sbd, &s->regs);

    name = g_strdup_printf("news-fifo%u.ram", s->nr);
    if (!memory_region_init_ram(&s->ram, OBJECT(dev), name, FIFO_RAM, errp)) {
        return;
    }
    s->buf = memory_region_get_ram_ptr(&s->ram);
    memory_region_init(&s->window, OBJECT(dev), "news-fifo.window",
                       NEWS_FIFO_RAM_SIZE);
    for (i = 0; i < ARRAY_SIZE(s->alias); i++) {
        memory_region_init_alias(&s->alias[i], OBJECT(dev), "news-fifo.mirror",
                                 &s->ram, 0, FIFO_RAM);
        memory_region_add_subregion(&s->window, i * FIFO_RAM, &s->alias[i]);
    }
    sysbus_init_mmio(sbd, &s->window);

    for (i = 0; i < NEWS_FIFO_CHANNELS; i++) {
        s->chan[i].fifo = s;
        s->chan[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, fifo_delay_over,
                                        &s->chan[i]);
    }
    s->bh = qemu_bh_new_guarded(fifo_isa_run, s, &dev->mem_reentrancy_guard);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_in(dev, fifo_set_dreq, NEWS_FIFO_CHANNELS);
}

static const VMStateDescription vmstate_fifo_channel = {
    .name = "news-fifo/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(size, NewsFIFOChannel),
        VMSTATE_UINT32(start, NewsFIFOChannel),
        VMSTATE_UINT32(mode, NewsFIFOChannel),
        VMSTATE_UINT32(wait, NewsFIFOChannel),
        VMSTATE_UINT32(intctl, NewsFIFOChannel),
        VMSTATE_UINT32(water, NewsFIFOChannel),
        VMSTATE_UINT32(delay, NewsFIFOChannel),
        VMSTATE_UINT32(dma_ptr, NewsFIFOChannel),
        VMSTATE_UINT32(cpu_ptr, NewsFIFOChannel),
        VMSTATE_UINT32(count, NewsFIFOChannel),
        VMSTATE_BOOL(late, NewsFIFOChannel),
        VMSTATE_BOOL(dreq, NewsFIFOChannel),
        VMSTATE_TIMER_PTR(timer, NewsFIFOChannel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_fifo = {
    .name = TYPE_NEWS_FIFO,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(chan, NewsFIFOState, NEWS_FIFO_CHANNELS, 1,
                             vmstate_fifo_channel, NewsFIFOChannel),
        VMSTATE_END_OF_LIST()
    }
};

static const Property fifo_properties[] = {
    DEFINE_PROP_UINT32("nr", NewsFIFOState, nr, 0),
};

static void fifo_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    IsaDmaClass *idc = ISADMA_CLASS(oc);

    device_class_set_props(dc, fifo_properties);
    dc->realize = fifo_realize;
    dc->vmsd = &vmstate_fifo;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, fifo_reset);

    idc->has_autoinitialization = fifo_isa_has_autoinit;
    idc->read_memory = fifo_isa_read_memory;
    idc->write_memory = fifo_isa_write_memory;
    idc->hold_DREQ = fifo_isa_hold_dreq;
    idc->release_DREQ = fifo_isa_release_dreq;
    idc->schedule = fifo_isa_schedule;
    idc->register_channel = fifo_isa_register;
}

static const TypeInfo fifo_info = {
    .name = TYPE_NEWS_FIFO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsFIFOState),
    .class_init = fifo_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_ISADMA },
        { }
    },
};

static void fifo_register_types(void)
{
    type_register_static(&fifo_info);
}

type_init(fifo_register_types)
