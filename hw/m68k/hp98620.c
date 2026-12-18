/*
 * HP 98620 DMA controller (DIO), at 0x500000
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * Two channels that move bytes between memory and the card that asks for
 * them (its DMA request line), after MAME's hp98620.cpp (BSD-3-Clause,
 * Sven Schnelle), with the 98620C (1TQ4) registers at 0x100 and 0x200.
 * A channel runs as long as its card keeps the request up, all at once.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/m68k/hp300.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/dma.h"

OBJECT_DECLARE_SIMPLE_TYPE(HP98620State, HP300_DMA)

#define CTL_IE      0x01
#define CTL_WORD    0x02
#define CTL_OUT     0x04
#define CTL_LWORD   0x0100
#define CTL_START   0x8000

#define MAX_CLIENTS 4

typedef struct HP98620Chan {
    uint32_t address;
    uint32_t tc;
    uint16_t control;
    uint8_t level;
    uint8_t tsz;
    uint8_t subcount;
    bool irq;
    bool ie;
    bool armed;
    bool out;
} HP98620Chan;

struct HP98620State {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    qemu_irq irq[HP300_IRQ_LEVELS];
    HP98620Chan ch[2];
    HP300DMAClient *clients[MAX_CLIENTS];
    int nclients;
    bool busy;
};

static void dma_update_irq(HP98620State *s)
{
    for (int l = 3; l <= 7; l++) {
        bool on = false;

        for (int c = 0; c < 2; c++) {
            if (s->ch[c].level == l && s->ch[c].irq && s->ch[c].ie) {
                on = true;
            }
        }
        qemu_set_irq(s->irq[l], on);
    }
}

static HP300DMAClient *requester(HP98620State *s, int c)
{
    for (int i = 0; i < s->nclients; i++) {
        if (s->clients[i]->dreq[c]) {
            return s->clients[i];
        }
    }
    return NULL;
}

/* Move one byte; false when the channel is done */
static bool dma_one(HP98620State *s, int c, HP300DMAClient *cl)
{
    HP98620Chan *ch = &s->ch[c];
    uint8_t b;

    if (ch->out) {
        address_space_read(&address_space_memory, ch->address,
                           MEMTXATTRS_UNSPECIFIED, &b, 1);
        cl->write(cl->opaque, c, b);
    } else {
        b = cl->read(cl->opaque, c);
        address_space_write(&address_space_memory, ch->address,
                            MEMTXATTRS_UNSPECIFIED, &b, 1);
    }
    ch->address++;
    if (ch->subcount == 0) {
        if (ch->tc-- == 0) {
            ch->armed = false;
            if (ch->ie) {
                ch->irq = true;
                dma_update_irq(s);
            }
            return false;
        }
        ch->subcount = ch->tsz;
    }
    ch->subcount--;
    return true;
}

static void dma_pump(HP98620State *s)
{
    bool moved;

    if (s->busy) {
        return;
    }
    s->busy = true;
    do {
        moved = false;
        for (int c = 0; c < 2; c++) {
            HP300DMAClient *cl;

            while (s->ch[c].armed && (cl = requester(s, c))) {
                moved = true;
                if (!dma_one(s, c, cl)) {
                    break;
                }
            }
        }
    } while (moved);
    s->busy = false;
}

void hp300_dma_register(DeviceState *dev, HP300DMAClient *c)
{
    HP98620State *s = HP300_DMA(dev);

    assert(s->nclients < MAX_CLIENTS);
    s->clients[s->nclients++] = c;
}

void hp300_dma_kick(DeviceState *dev)
{
    dma_pump(HP300_DMA(dev));
}

static void dma_control(HP98620State *s, int c, uint16_t val, bool c1tq4)
{
    HP98620Chan *ch = &s->ch[c];

    ch->control = val & ~CTL_START;
    ch->ie = val & CTL_IE;
    ch->level = 3 + ((val >> 4) & 7);
    ch->out = val & CTL_OUT;
    if (c1tq4 && (val & CTL_LWORD)) {
        ch->tsz = 4;
    } else if (val & CTL_WORD) {
        ch->tsz = 2;
    } else {
        ch->tsz = 1;
    }
    if ((val & CTL_START) || !c1tq4) {
        ch->subcount = ch->tsz - 1;
        ch->armed = true;
        ch->irq = false;
        dma_update_irq(s);
        dma_pump(s);
    }
}

static uint16_t dma_read_word(HP98620State *s, hwaddr addr)
{
    int c;

    switch (addr) {
    case 0x00:
    case 0x08:
        c = addr >> 3;
        s->ch[c].irq = false;
        s->ch[c].armed = false;
        dma_update_irq(s);
        return 0;
    case 0x04:
    case 0x0c:
        return s->ch[addr >> 3].tc & 0xffff;
    case 0x06:
    case 0x0e:
        c = addr >> 3;
        return (s->ch[c].armed ? 1 : 0) | (s->ch[c].irq ? 2 : 0);
    case 0x10:
        return 0x3230;
    case 0x12:
        return 0x4330;
    case 0x100: case 0x200:
        return s->ch[(addr >> 8) - 1].address >> 16;
    case 0x102: case 0x202:
        return s->ch[(addr >> 8) - 1].address & 0xffff;
    case 0x104: case 0x204:
        return s->ch[(addr >> 8) - 1].tc >> 16;
    case 0x106: case 0x206:
        return s->ch[(addr >> 8) - 1].tc & 0xffff;
    case 0x108: case 0x208:
        return s->ch[(addr >> 8) - 1].control;
    case 0x10a: case 0x20a:
        c = (addr >> 8) - 1;
        return (s->ch[c].armed ? 1 : 0) | (s->ch[c].irq ? 2 : 0);
    default:
        return 0;
    }
}

static void dma_write_word(HP98620State *s, hwaddr addr, uint16_t val)
{
    HP98620Chan *ch;

    switch (addr) {
    case 0x00: case 0x08:
    case 0x100: case 0x200:
        ch = &s->ch[addr < 0x100 ? addr >> 3 : (addr >> 8) - 1];
        ch->address = (ch->address & 0xffff) | (val << 16);
        break;
    case 0x02: case 0x0a:
    case 0x102: case 0x202:
        ch = &s->ch[addr < 0x100 ? addr >> 3 : (addr >> 8) - 1];
        ch->address = (ch->address & 0xffff0000) | val;
        break;
    case 0x04: case 0x0c:
        s->ch[addr >> 3].tc = val;
        break;
    case 0x104: case 0x204:
        ch = &s->ch[(addr >> 8) - 1];
        ch->tc = (ch->tc & 0xffff) | (val << 16);
        break;
    case 0x106: case 0x206:
        ch = &s->ch[(addr >> 8) - 1];
        ch->tc = (ch->tc & 0xffff0000) | val;
        break;
    case 0x06: case 0x0e:
        dma_control(s, addr >> 3, val, false);
        break;
    case 0x108: case 0x208:
        dma_control(s, (addr >> 8) - 1, val, true);
        break;
    case 0x14:
        if (val & 0x10) {
            s->ch[0].armed = false;
        }
        if (val & 0x20) {
            s->ch[1].armed = false;
        }
        break;
    }
}

static uint64_t dma_read(void *opaque, hwaddr addr, unsigned size)
{
    uint16_t w = dma_read_word(opaque, addr & ~1);

    if (size == 1) {
        return (addr & 1) ? (w & 0xff) : (w >> 8);
    }
    return w;
}

static void dma_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (size == 1 && !(addr & 1)) {
        val <<= 8;
    }
    dma_write_word(opaque, addr & ~1, val);
}

static const MemoryRegionOps dma_ops = {
    .read = dma_read,
    .write = dma_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

static void hp98620_reset(DeviceState *dev)
{
    HP98620State *s = HP300_DMA(dev);

    memset(s->ch, 0, sizeof(s->ch));
    s->ch[0].tsz = s->ch[1].tsz = 1;
    s->ch[0].level = s->ch[1].level = 3;
    dma_update_irq(s);
}

static void hp98620_realize(DeviceState *dev, Error **errp)
{
    HP98620State *s = HP300_DMA(dev);

    memory_region_init_io(&s->mr, OBJECT(dev), &dma_ops, s, "hp98620",
                          0x210);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    qdev_init_gpio_out_named(dev, s->irq, "irq", HP300_IRQ_LEVELS);
}

static const VMStateDescription vmstate_hp98620_chan = {
    .name = "hp98620-chan",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(address, HP98620Chan),
        VMSTATE_UINT32(tc, HP98620Chan),
        VMSTATE_UINT16(control, HP98620Chan),
        VMSTATE_UINT8(level, HP98620Chan),
        VMSTATE_UINT8(tsz, HP98620Chan),
        VMSTATE_UINT8(subcount, HP98620Chan),
        VMSTATE_BOOL(irq, HP98620Chan),
        VMSTATE_BOOL(ie, HP98620Chan),
        VMSTATE_BOOL(armed, HP98620Chan),
        VMSTATE_BOOL(out, HP98620Chan),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_hp98620 = {
    .name = "hp98620",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, HP98620State, 2, 1, vmstate_hp98620_chan,
                             HP98620Chan),
        VMSTATE_END_OF_LIST()
    }
};

static void hp98620_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = hp98620_realize;
    device_class_set_legacy_reset(dc, hp98620_reset);
    dc->vmsd = &vmstate_hp98620;
}

static const TypeInfo hp98620_info = {
    .name = TYPE_HP300_DMA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(HP98620State),
    .class_init = hp98620_class_init,
};

static void hp98620_register_types(void)
{
    type_register_static(&hp98620_info);
}

type_init(hp98620_register_types)
