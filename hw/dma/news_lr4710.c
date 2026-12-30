/*
 * LR4710: the DMA controller of the Sony NWS-4000 for its floppy and sound
 *
 * The name is the one in the messages of NEWS-OS 6.1.2. Channel 0 is that of
 * the floppy, 1 and 2 are for sound. The registers are words:
 *
 *   9000 w  reset: 04 channel 0, 08 channel 1, 10 channel 2
 *   9004    set-up
 *   9008 r  errors, 900c their address, 9010 their data. None happens here
 *   a000, a004, a014  set-up of the interrupts, a bit each as in a010
 *   a008 r  what is on the board: 48 a floppy drive that says nothing about
 *           its disk
 *   a00c    interrupt enables
 *   a010 r  interrupts: 04 floppy controller, 10 sound chip, 40000 the end of
 *           channel 0, 80000 and 100000 those of channels 1 and 2
 *
 * and for channel n, at 28000 + n * 10000:
 *
 *   00, 04  set-up
 *   08      01 on, 10 to memory, 80000 take the buffers from a list, 200 the
 *           end has come: writing it takes that back
 *   10      address, for the map of the APbus
 *   14      bytes to go
 *   20      address of the list
 *
 * Lists are not here: only sound uses them, and there is none yet.
 *
 * From what the drivers of NEWS-OS 6.1.2 do with it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/dma/news_lr4710.h"
#include "hw/isa/isa.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "trace.h"

#define CTRL_SIZE       0x1018
#define CHANNEL_SIZE    0x40

enum {
    R_RESET = 0x0000, R_SETUP = 0x0004, R_ERROR = 0x0008,
    R_INT_SETUP0 = 0x1000, R_INT_SETUP1 = 0x1004, R_BOARD = 0x1008,
    R_INT_ENABLE = 0x100c, R_INT_STATUS = 0x1010, R_INT_SETUP2 = 0x1014,
};

#define RESET_CHANNEL(n)    (0x04 << (n))
#define INT_FLOPPY          0x04
#define INT_END(n)          (0x40000 << (n))

enum {
    R_CONTROL = 0x08 / 4, R_ADDRESS = 0x10 / 4, R_COUNT = 0x14 / 4,
};

#define CONTROL_ON      0x01
#define CONTROL_END     0x200
#define CONTROL_LIST    0x80000

typedef struct NewsLR4710Channel {
    NewsLR4710State *chip;
    MemoryRegion mr;
    uint32_t regs[CHANNEL_SIZE / 4];
    bool dreq;
    IsaDmaTransferHandler handler;
    void *opaque;
} NewsLR4710Channel;

struct NewsLR4710State {
    SysBusDevice parent_obj;

    MemoryRegion mr, *dma_mr;
    AddressSpace as;
    qemu_irq irq;
    QEMUBH *bh;
    uint32_t setup, int_setup[3], enable;
    bool floppy_irq;
    NewsLR4710Channel chan[NEWS_LR4710_CHANNELS];
};

static uint32_t lr4710_int_status(NewsLR4710State *s)
{
    uint32_t val = s->floppy_irq ? INT_FLOPPY : 0;
    int i;

    for (i = 0; i < NEWS_LR4710_CHANNELS; i++) {
        if (s->chan[i].regs[R_CONTROL] & CONTROL_END) {
            val |= INT_END(i);
        }
    }
    return val;
}

static void lr4710_update_irq(NewsLR4710State *s)
{
    qemu_set_irq(s->irq, !!(lr4710_int_status(s) & s->enable));
}

static void lr4710_set_floppy_irq(void *opaque, int n, int level)
{
    NewsLR4710State *s = opaque;

    s->floppy_irq = level;
    lr4710_update_irq(s);
}

/* ---- the floppy controller ---------------------------------------------- */

static bool lr4710_has_autoinit(IsaDma *obj, int nchan)
{
    return false;
}

static int lr4710_move(IsaDma *obj, int nchan, void *buf, int len,
                       DMADirection dir)
{
    NewsLR4710State *s = NEWS_LR4710(obj);
    uint32_t *regs = s->chan[nchan].regs;

    len = MIN(len, regs[R_COUNT]);
    if (!len) {
        return 0;
    }
    trace_news_lr4710_dma(nchan, dir == DMA_DIRECTION_FROM_DEVICE,
                          regs[R_ADDRESS], len);
    dma_memory_rw(&s->as, regs[R_ADDRESS], buf, len, dir,
                  MEMTXATTRS_UNSPECIFIED);
    regs[R_ADDRESS] += len;
    regs[R_COUNT] -= len;
    if (!regs[R_COUNT]) {
        regs[R_CONTROL] &= ~CONTROL_ON;
        regs[R_CONTROL] |= CONTROL_END;
        lr4710_update_irq(s);
    }
    return len;
}

static int lr4710_read_memory(IsaDma *obj, int nchan, void *buf, int pos,
                              int len)
{
    return lr4710_move(obj, nchan, buf, len, DMA_DIRECTION_TO_DEVICE);
}

static int lr4710_write_memory(IsaDma *obj, int nchan, void *buf, int pos,
                               int len)
{
    return lr4710_move(obj, nchan, buf, len, DMA_DIRECTION_FROM_DEVICE);
}

/* The floppy controller moves all there is in one go, and ends its command */
static void lr4710_run(void *opaque)
{
    NewsLR4710State *s = opaque;
    int i;

    for (i = 0; i < NEWS_LR4710_CHANNELS; i++) {
        NewsLR4710Channel *c = &s->chan[i];

        if (c->dreq && c->handler && (c->regs[R_CONTROL] & CONTROL_ON) &&
            c->regs[R_COUNT]) {
            c->handler(c->opaque, i, 0, MIN(c->regs[R_COUNT], INT_MAX));
        }
    }
}

static void lr4710_hold_dreq(IsaDma *obj, int nchan)
{
    NewsLR4710State *s = NEWS_LR4710(obj);

    s->chan[nchan].dreq = true;
    qemu_bh_schedule(s->bh);
}

static void lr4710_release_dreq(IsaDma *obj, int nchan)
{
    NEWS_LR4710(obj)->chan[nchan].dreq = false;
}

static void lr4710_schedule(IsaDma *obj)
{
    qemu_bh_schedule(NEWS_LR4710(obj)->bh);
}

static void lr4710_register_channel(IsaDma *obj, int nchan,
                                    IsaDmaTransferHandler handler,
                                    void *opaque)
{
    NewsLR4710State *s = NEWS_LR4710(obj);

    s->chan[nchan].handler = handler;
    s->chan[nchan].opaque = opaque;
}

/* ---- registers ---------------------------------------------------------- */

static uint64_t lr4710_channel_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsLR4710Channel *c = opaque;
    uint32_t val = c->regs[addr / 4];

    trace_news_lr4710_channel_read(c - c->chip->chan, addr, val);
    return val;
}

static void lr4710_channel_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    NewsLR4710Channel *c = opaque;
    NewsLR4710State *s = c->chip;

    trace_news_lr4710_channel_write(c - s->chan, addr, val);
    if (addr / 4 != R_CONTROL) {
        c->regs[addr / 4] = val;
        return;
    }
    if (!(val & CONTROL_END)) {
        val |= c->regs[R_CONTROL] & CONTROL_END;
    } else {
        val &= ~CONTROL_END;
    }
    c->regs[R_CONTROL] = val;
    if ((val & CONTROL_ON) && (val & CONTROL_LIST)) {
        qemu_log_mask(LOG_UNIMP, "news-lr4710: channel %d: list of buffers\n",
                      (int)(c - s->chan));
    } else if (val & CONTROL_ON) {
        qemu_bh_schedule(s->bh);
    }
    lr4710_update_irq(s);
}

static uint64_t lr4710_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsLR4710State *s = opaque;
    uint32_t val = 0;

    switch (addr) {
    case R_SETUP:
        val = s->setup;
        break;
    case R_INT_SETUP0:
    case R_INT_SETUP1:
        val = s->int_setup[(addr - R_INT_SETUP0) / 4];
        break;
    case R_INT_SETUP2:
        val = s->int_setup[2];
        break;
    case R_INT_ENABLE:
        val = s->enable;
        break;
    case R_INT_STATUS:
        val = lr4710_int_status(s);
        break;
    }
    trace_news_lr4710_read(addr, val);
    return val;
}

static void lr4710_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    NewsLR4710State *s = opaque;
    int i;

    trace_news_lr4710_write(addr, val);
    switch (addr) {
    case R_RESET:
        for (i = 0; i < NEWS_LR4710_CHANNELS; i++) {
            if (val & RESET_CHANNEL(i)) {
                s->chan[i].regs[R_CONTROL] = 0;
            }
        }
        break;
    case R_SETUP:
        s->setup = val;
        break;
    case R_INT_SETUP0:
    case R_INT_SETUP1:
        s->int_setup[(addr - R_INT_SETUP0) / 4] = val;
        break;
    case R_INT_SETUP2:
        s->int_setup[2] = val;
        break;
    case R_INT_ENABLE:
        s->enable = val;
        break;
    }
    lr4710_update_irq(s);
}

static const MemoryRegionOps lr4710_ops = {
    .read = lr4710_read,
    .write = lr4710_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static const MemoryRegionOps lr4710_channel_ops = {
    .read = lr4710_channel_read,
    .write = lr4710_channel_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void lr4710_reset(DeviceState *dev)
{
    NewsLR4710State *s = NEWS_LR4710(dev);
    int i;

    s->setup = s->enable = 0;
    memset(s->int_setup, 0, sizeof(s->int_setup));
    for (i = 0; i < NEWS_LR4710_CHANNELS; i++) {
        memset(s->chan[i].regs, 0, sizeof(s->chan[i].regs));
    }
    lr4710_update_irq(s);
}

static void lr4710_realize(DeviceState *dev, Error **errp)
{
    NewsLR4710State *s = NEWS_LR4710(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    int i;

    if (!s->dma_mr) {
        error_setg(errp, TYPE_NEWS_LR4710 " needs the property dma-mr");
        return;
    }
    address_space_init(&s->as, s->dma_mr, "news-lr4710");
    memory_region_init_io(&s->mr, OBJECT(dev), &lr4710_ops, s, "news-lr4710",
                          CTRL_SIZE);
    sysbus_init_mmio(sbd, &s->mr);
    for (i = 0; i < NEWS_LR4710_CHANNELS; i++) {
        s->chan[i].chip = s;
        memory_region_init_io(&s->chan[i].mr, OBJECT(dev), &lr4710_channel_ops,
                              &s->chan[i], "news-lr4710.channel",
                              CHANNEL_SIZE);
        sysbus_init_mmio(sbd, &s->chan[i].mr);
    }
    s->bh = qemu_bh_new_guarded(lr4710_run, s, &dev->mem_reentrancy_guard);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_in(dev, lr4710_set_floppy_irq, 1);
}

static const VMStateDescription vmstate_lr4710_channel = {
    .name = "news-lr4710/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, NewsLR4710Channel, CHANNEL_SIZE / 4),
        VMSTATE_BOOL(dreq, NewsLR4710Channel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_lr4710 = {
    .name = TYPE_NEWS_LR4710,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(setup, NewsLR4710State),
        VMSTATE_UINT32_ARRAY(int_setup, NewsLR4710State, 3),
        VMSTATE_UINT32(enable, NewsLR4710State),
        VMSTATE_BOOL(floppy_irq, NewsLR4710State),
        VMSTATE_STRUCT_ARRAY(chan, NewsLR4710State, NEWS_LR4710_CHANNELS, 1,
                             vmstate_lr4710_channel, NewsLR4710Channel),
        VMSTATE_END_OF_LIST()
    }
};

static const Property lr4710_properties[] = {
    DEFINE_PROP_LINK("dma-mr", NewsLR4710State, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void lr4710_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    IsaDmaClass *idc = ISADMA_CLASS(oc);

    device_class_set_props(dc, lr4710_properties);
    dc->realize = lr4710_realize;
    dc->vmsd = &vmstate_lr4710;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, lr4710_reset);

    idc->has_autoinitialization = lr4710_has_autoinit;
    idc->read_memory = lr4710_read_memory;
    idc->write_memory = lr4710_write_memory;
    idc->hold_DREQ = lr4710_hold_dreq;
    idc->release_DREQ = lr4710_release_dreq;
    idc->schedule = lr4710_schedule;
    idc->register_channel = lr4710_register_channel;
}

static const TypeInfo lr4710_info = {
    .name = TYPE_NEWS_LR4710,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsLR4710State),
    .class_init = lr4710_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_ISADMA },
        { }
    }
};

static void lr4710_register_types(void)
{
    type_register_static(&lr4710_info);
}

type_init(lr4710_register_types)
