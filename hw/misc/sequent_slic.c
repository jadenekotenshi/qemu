/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Sequent SLIC (System Link and Interrupt Controller)
 *
 * Ported from the MAME device sequent_slic.cpp of
 * https://github.com/ajfa/mame-dynix-ptx,
 * Copyright (c) MAME Team and contributors.
 *
 * Every processor and every board of a Sequent Symmetry has a SLIC. The
 * SLICs send interrupts to each other over their own serial bus, hold the
 * 64 gates (locks) of the machine, and let any processor read the small
 * register file ("slave registers") of any board. The EISA machines have
 * one processor and take their device interrupts from the PC's 8259s, but
 * their kernel still wants the chip: the processor ID, the command
 * handshake and the timer.
 *
 * Seventeen one-byte registers, four bytes apart. The names and bits are
 * those of struct cpuslic and the SL_* defines in Sequent's slic.h and
 * slicreg.h.
 *
 * One node only. The interrupt and NMI outputs are GPIOs ("irq", "nmi");
 * the EISA machine leaves them open, because its kernel gets the clock
 * from the 8254 and sends no interrupts to itself through the SLIC.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/sequent_slic.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(SequentSLICState, SEQUENT_SLIC)

/* Registers: the byte offset divided by 4 */
enum {
    R_CMD_STAT = 0,     /* W: command, R: status */
    R_DEST     = 1,     /* W: destination node */
    R_SMESSAGE = 2,     /* W: message data */
    R_B0INT    = 3,     /* R: bin 0 interrupt */
    R_BININT   = 4,     /* RW: bin 1-7 interrupts */
    R_NMIINT   = 5,     /* R: NMI interrupt */
    R_LMASK    = 6,     /* RW: local interrupt mask */
    R_GMASK    = 7,     /* R: group interrupt mask */
    R_IPL      = 8,     /* RW: interrupt priority level */
    R_ICTL     = 9,     /* RW: interrupt control */
    R_TCONT    = 10,    /* RW: timer contents */
    R_TRV      = 11,    /* RW: timer reload value */
    R_TCTL     = 12,    /* W: timer control */
    R_SDR      = 13,    /* R: slave data register */
    R_PROCGRP  = 14,    /* RW: processor group */
    R_PROCID   = 15,    /* RW: processor ID */
    R_CRL      = 16,    /* R: chip revision level */
    R_COUNT    = 17,
};

/* Commands, in the high nibble of R_CMD_STAT */
#define CMD_MINTR       0x10    /* send a maskable interrupt */
#define CMD_INTRACK     0x20    /* interrupt acknowledge */
#define CMD_SETGM       0x30    /* set the group interrupt mask */
#define CMD_REQG        0x40    /* request a gate */
#define CMD_RELG        0x50    /* release a gate */
#define CMD_NMINTR      0x60    /* send a non-maskable interrupt */
#define CMD_RDDATA      0x70    /* read slave data */
#define CMD_WRDATA      0x80    /* write slave data */
#define CMD_WRADDR      0x90    /* write the slave register address */

/* Status bits. SL_BUSY (0x80) never shows: commands end at once. */
#define ST_GATEFREE     0x10
#define ST_WRBE         0x08
#define ST_EXISTS       0x02
#define ST_OK           0x01

/* Timer control */
#define TCTL_INT        0x80    /* timer interrupt enable */
#define TCTL_5MHZ       0x08    /* 5 MHz instead of 10 kHz */
#define TCTL_BIN        0x07

/* Slave registers of a processor board (slicreg.h) */
#define SL_G_BOARDTYPE   0
#define SL_G_VARIATION   1
#define SL_G_HGENERATION 2
#define SL_G_SGENERATION 3
#define SL_G_NONZERO55   29
#define SL_G_NONZEROAA   30
#define SL_G_CHKSUM      31
#define SL_G_BERR        32
#define SL_G_POLICY      41
#define SLB_ENBD         0x80

#define SLB_SGSPROCBOARD 0x06

#define SLAVE_REGS      64
#define NUM_GATES       64
#define NODE_ALL        0x3f

struct SequentSLICState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    qemu_irq nmi;
    QEMUTimer *timer;

    uint8_t procid;             /* properties */
    uint8_t boardtype;

    uint8_t reg[R_COUNT];
    uint8_t status;
    uint8_t slave_addr;
    uint8_t slave[SLAVE_REGS];
    uint64_t gates;
    int64_t timer_start;        /* QEMU_CLOCK_VIRTUAL, when TCONT was set */
};

static bool slic_node_exists(SequentSLICState *s, uint8_t node)
{
    return node == (s->reg[R_PROCID] & 0x3f);
}

static void slic_update_irq(SequentSLICState *s)
{
    uint8_t pending = (s->reg[R_BININT] | s->reg[R_B0INT]) &
                      ~s->reg[R_LMASK] & s->reg[R_GMASK];

    qemu_set_irq(s->irq, pending != 0);
    qemu_set_irq(s->nmi, s->reg[R_NMIINT] != 0);
}

/*
 * What every board on the bus answers. DYNIX walks the nodes, looks for
 * the 0x55 and 0xaa bytes and reads the board type.
 */
static void slic_build_slave(SequentSLICState *s)
{
    uint8_t *p = s->slave, sum = 0;
    int i;

    p[SL_G_BOARDTYPE] = s->boardtype;
    p[SL_G_VARIATION] = 0x00;
    p[SL_G_HGENERATION] = 0x01;
    p[SL_G_SGENERATION] = 0x01;
    p[SL_G_NONZERO55] = 0x55;
    p[SL_G_NONZEROAA] = 0xaa;
    for (i = 0; i < SL_G_CHKSUM; i++) {
        sum += p[i];
    }
    p[SL_G_CHKSUM] = -sum;
    p[SL_G_BERR] = 0x00;
    p[SL_G_POLICY] = SLB_ENBD;
}

static int64_t slic_tick_ns(SequentSLICState *s)
{
    return NANOSECONDS_PER_SECOND /
           (s->reg[R_TCTL] & TCTL_5MHZ ? 5000000 : 10000);
}

/* Count down from TCONT; at zero, raise the timer's bin and reload. */
static void slic_timer_arm(SequentSLICState *s)
{
    if (!(s->reg[R_TCTL] & TCTL_INT)) {
        timer_del(s->timer);
        return;
    }
    s->timer_start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_mod(s->timer, s->timer_start +
              (s->reg[R_TCONT] + 1) * slic_tick_ns(s));
}

static void slic_timer_cb(void *opaque)
{
    SequentSLICState *s = opaque;

    s->reg[R_TCONT] = s->reg[R_TRV];
    slic_timer_arm(s);
    s->reg[R_BININT] |= 1 << (s->reg[R_TCTL] & TCTL_BIN);
    slic_update_irq(s);
}

static uint8_t slic_timer_read(SequentSLICState *s)
{
    int64_t gone;

    if (!timer_pending(s->timer)) {
        return s->reg[R_TCONT];
    }
    gone = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->timer_start) /
           slic_tick_ns(s);
    return gone < s->reg[R_TCONT] ? s->reg[R_TCONT] - gone : 0;
}

static void slic_command(SequentSLICState *s, uint8_t cmd)
{
    uint8_t dest = s->reg[R_DEST];
    uint8_t msg = s->reg[R_SMESSAGE];
    bool here = slic_node_exists(s, dest);

    s->status = ST_WRBE;

    switch (cmd & 0xf0) {
    case CMD_WRADDR:
        s->slave_addr = msg & (SLAVE_REGS - 1);
        if (here) {
            s->status |= ST_OK | ST_EXISTS;
        }
        break;
    case CMD_RDDATA:
        s->reg[R_SDR] = 0xff;
        if (here) {
            s->reg[R_SDR] = s->slave[s->slave_addr];
            s->status |= ST_OK | ST_EXISTS;
        }
        break;
    case CMD_WRDATA:
        if (here) {
            s->slave[s->slave_addr] = msg;
            s->status |= ST_OK | ST_EXISTS;
        }
        break;
    case CMD_SETGM:
        s->reg[R_GMASK] = msg;
        s->status |= ST_OK | ST_EXISTS;
        slic_update_irq(s);
        break;
    case CMD_REQG:
        if (!(s->gates & BIT_ULL(msg % NUM_GATES))) {
            s->gates |= BIT_ULL(msg % NUM_GATES);
            s->status |= ST_GATEFREE;
        }
        s->status |= ST_OK | ST_EXISTS;
        break;
    case CMD_RELG:
        s->gates &= ~BIT_ULL(msg % NUM_GATES);
        s->status |= ST_OK | ST_EXISTS | ST_GATEFREE;
        break;
    case CMD_MINTR:
        /* bit 6 of the destination: a processor group */
        if (dest == NODE_ALL || slic_node_exists(s, dest & 0x3f)) {
            s->reg[R_BININT] |= 1 << (msg & 7);
            s->status |= ST_OK | ST_EXISTS;
            slic_update_irq(s);
        }
        break;
    case CMD_NMINTR:
        if (dest == NODE_ALL || slic_node_exists(s, dest & 0x3f)) {
            s->reg[R_NMIINT] |= 1 << (msg & 7);
            s->status |= ST_OK | ST_EXISTS;
            slic_update_irq(s);
        }
        break;
    case CMD_INTRACK:
        /* hand back the highest pending bin and clear it */
        if (s->reg[R_BININT]) {
            s->reg[R_SDR] = 31 - clz32(s->reg[R_BININT]);
            s->reg[R_BININT] &= ~(1 << s->reg[R_SDR]);
        } else {
            s->reg[R_SDR] = 0;
            s->reg[R_B0INT] = 0;
        }
        s->status |= ST_OK | ST_EXISTS;
        slic_update_irq(s);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "sequent-slic: command 0x%02x\n", cmd);
        s->status |= ST_OK;
        break;
    }
    trace_sequent_slic_command(cmd, dest, msg, s->status, s->reg[R_SDR]);
}

static uint64_t slic_read(void *opaque, hwaddr addr, unsigned size)
{
    SequentSLICState *s = opaque;
    unsigned r = addr >> 2;
    uint8_t val;

    if (addr & 3 || r >= R_COUNT) {
        return 0xff;
    }
    switch (r) {
    case R_CMD_STAT:
        val = s->status;
        break;
    case R_TCONT:
        val = slic_timer_read(s);
        break;
    default:
        val = s->reg[r];
        break;
    }
    trace_sequent_slic_read(r, val);
    return val;
}

static void slic_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SequentSLICState *s = opaque;
    unsigned r = addr >> 2;

    if (addr & 3 || r >= R_COUNT) {
        return;
    }
    trace_sequent_slic_write(r, val);
    switch (r) {
    case R_CMD_STAT:
        slic_command(s, val);
        break;
    case R_TCONT:
    case R_TCTL:
        s->reg[r] = val;
        slic_timer_arm(s);
        break;
    case R_BININT:
    case R_LMASK:
    case R_IPL:
        s->reg[r] = val;
        slic_update_irq(s);
        break;
    default:
        s->reg[r] = val;
        break;
    }
}

static const MemoryRegionOps slic_ops = {
    .read = slic_read,
    .write = slic_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void slic_reset_hold(Object *obj, ResetType type)
{
    SequentSLICState *s = SEQUENT_SLIC(obj);

    timer_del(s->timer);
    memset(s->reg, 0, sizeof(s->reg));
    memset(s->slave, 0, sizeof(s->slave));
    s->reg[R_PROCID] = s->procid;
    s->reg[R_GMASK] = 0xff;
    s->reg[R_CRL] = 0x20;
    s->status = ST_OK | ST_WRBE;
    s->slave_addr = 0;
    s->gates = 0;
    slic_build_slave(s);
    slic_update_irq(s);
}

static void slic_realize(DeviceState *dev, Error **errp)
{
    SequentSLICState *s = SEQUENT_SLIC(dev);

    memory_region_init_io(&s->mmio, OBJECT(dev), &slic_ops, s,
                          TYPE_SEQUENT_SLIC, SEQUENT_SLIC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    qdev_init_gpio_out_named(dev, &s->irq, "irq", 1);
    qdev_init_gpio_out_named(dev, &s->nmi, "nmi", 1);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, slic_timer_cb, s);
}

static const VMStateDescription vmstate_slic = {
    .name = TYPE_SEQUENT_SLIC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(reg, SequentSLICState, R_COUNT),
        VMSTATE_UINT8(status, SequentSLICState),
        VMSTATE_UINT8(slave_addr, SequentSLICState),
        VMSTATE_UINT8_ARRAY(slave, SequentSLICState, SLAVE_REGS),
        VMSTATE_UINT64(gates, SequentSLICState),
        VMSTATE_INT64(timer_start, SequentSLICState),
        VMSTATE_TIMER_PTR(timer, SequentSLICState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property slic_properties[] = {
    DEFINE_PROP_UINT8("procid", SequentSLICState, procid, 0),
    DEFINE_PROP_UINT8("boardtype", SequentSLICState, boardtype,
                      SLB_SGSPROCBOARD),
};

static void slic_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = slic_realize;
    dc->vmsd = &vmstate_slic;
    dc->desc = "Sequent SLIC";
    dc->user_creatable = false;
    rc->phases.hold = slic_reset_hold;
    device_class_set_props(dc, slic_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo slic_types[] = {
    {
        .name = TYPE_SEQUENT_SLIC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SequentSLICState),
        .class_init = slic_class_init,
    },
};

DEFINE_TYPES(slic_types)
