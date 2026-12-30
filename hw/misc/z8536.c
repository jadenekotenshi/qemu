/*
 * Zilog Z8036 Z-CIO / Z8536 CIO counter/timer and parallel I/O unit.
 *
 * The chip has three 8-bit ports (A, B and C, the last one 4 bits wide),
 * three 16-bit counter/timers and an interrupt controller with three
 * vector registers. The registers are reached through a control port:
 * write the register number, then read or write the data. The three
 * data ports are also reachable directly.
 *
 * This model covers the register file, the control port protocol, the
 * ports with their direction and polarity, the three down counters and
 * the interrupt logic. The port pins are not connected to any board
 * signal: the input pins read the value of the "port-in" property.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/char/escc.h"
#include "hw/core/irq.h"
#include "hw/isa/isa.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qom/object.h"

#define TYPE_Z8536 "z8536"
OBJECT_DECLARE_SIMPLE_TYPE(Z8536State, Z8536)

/* Main control registers */
#define Z8536_MICR          0x00
#define Z8536_MCCR          0x01
#define Z8536_PA_VEC        0x02
#define Z8536_PB_VEC        0x03
#define Z8536_CT_VEC        0x04
#define Z8536_PC_POL        0x05
#define Z8536_PC_DIR        0x06
#define Z8536_PC_IO         0x07
#define Z8536_PA_CS         0x08
#define Z8536_PB_CS         0x09
#define Z8536_CT1_CS        0x0a
#define Z8536_CT2_CS        0x0b
#define Z8536_CT3_CS        0x0c
#define Z8536_PA_DATA       0x0d
#define Z8536_PB_DATA       0x0e
#define Z8536_PC_DATA       0x0f
#define Z8536_CT1_CNT_MSB   0x10
#define Z8536_CT1_CNT_LSB   0x11
#define Z8536_CT2_CNT_MSB   0x12
#define Z8536_CT2_CNT_LSB   0x13
#define Z8536_CT3_CNT_MSB   0x14
#define Z8536_CT3_CNT_LSB   0x15
#define Z8536_CT1_TC_MSB    0x16
#define Z8536_CT1_TC_LSB    0x17
#define Z8536_CT2_TC_MSB    0x18
#define Z8536_CT2_TC_LSB    0x19
#define Z8536_CT3_TC_MSB    0x1a
#define Z8536_CT3_TC_LSB    0x1b
#define Z8536_CT1_MODE      0x1c
#define Z8536_CT2_MODE      0x1d
#define Z8536_CT3_MODE      0x1e
#define Z8536_CURR_VEC      0x1f
#define Z8536_PA_POL        0x22
#define Z8536_PA_DIR        0x23
#define Z8536_PA_MODE       0x20
#define Z8536_PB_MODE       0x28
#define Z8536_PC_MODE       0x30

/* Master interrupt control register */
#define MICR_MIE            0x80
#define MICR_DLC            0x40
#define MICR_NV             0x20
#define MICR_PA_VIS         0x10
#define MICR_PB_VIS         0x08
#define MICR_CT_VIS         0x04
#define MICR_RJA            0x02
#define MICR_RESET          0x01

/* Command and status register bits: IUS is bit 7, IE bit 6, IP bit 5 */
#define CS_IUS              0x80
#define CS_IE               0x40
#define CS_IP               0x20
#define CS_CIP              0x08    /* Count in progress, counter/timer only */

/*
 * The command is bits 7 to 5 of a write: 001 clears IP and IUS, 010 sets
 * IUS, 011 clears IUS, 100 sets IP, 101 clears IP, 110 sets IE and 111
 * clears IE.
 */
#define CS_CMD_SHIFT        5

/* Trigger and gate command bits: they start a counter/timer */
#define CS_TRIGGER_GATE     0x06


/* Counter/timer mode specification */
#define CTM_CONTINUOUS      0x80
#define CTM_SOURCE_MASK     0x07

#define Z8536_NUM_PORTS     3
#define Z8536_NUM_CT        3

typedef struct Z8536CT {
    uint16_t count;
    uint16_t tc;
    uint8_t mode;
    QEMUTimer *timer;
    struct Z8536State *s;
    int num;
} Z8536CT;

struct Z8536State {
    ISADevice parent_obj;

    MemoryRegion io;
    MemoryRegion iack;

    uint8_t regs[0x40];
    uint8_t pointer;
    bool pointer_valid;
    bool in_reset;

    uint8_t port_out[Z8536_NUM_PORTS];
    uint32_t port_in;
    /* Port A pins, for the board signals wired to them */
    qemu_irq pa_out[8];

    Z8536CT ct[Z8536_NUM_CT];

    qemu_irq irq;
    /* The SCC that shares the interrupt line, if the board has one */
    ESCCState *scc;
    uint32_t iobase;
    uint32_t irq_level;
    uint32_t pclk;
};

static const uint8_t z8536_cs_reg[Z8536_NUM_CT] = {
    Z8536_CT1_CS, Z8536_CT2_CS, Z8536_CT3_CS,
};

static const uint8_t z8536_tc_msb_reg[Z8536_NUM_CT] = {
    Z8536_CT1_TC_MSB, Z8536_CT2_TC_MSB, Z8536_CT3_TC_MSB,
};

static const uint8_t z8536_tc_lsb_reg[Z8536_NUM_CT] = {
    Z8536_CT1_TC_LSB, Z8536_CT2_TC_LSB, Z8536_CT3_TC_LSB,
};

static const uint8_t z8536_cnt_msb_reg[Z8536_NUM_CT] = {
    Z8536_CT1_CNT_MSB, Z8536_CT2_CNT_MSB, Z8536_CT3_CNT_MSB,
};

static const uint8_t z8536_mode_reg[Z8536_NUM_CT] = {
    Z8536_CT1_MODE, Z8536_CT2_MODE, Z8536_CT3_MODE,
};

static const uint8_t z8536_port_data_reg[Z8536_NUM_PORTS] = {
    Z8536_PA_DATA, Z8536_PB_DATA, Z8536_PC_DATA,
};

static const uint8_t z8536_port_cs_reg[Z8536_NUM_PORTS] = {
    Z8536_PA_CS, Z8536_PB_CS, 0,
};

static const uint8_t z8536_port_dir_reg[Z8536_NUM_PORTS] = {
    0x23, 0x2b, Z8536_PC_DIR,
};

static const uint8_t z8536_port_pol_reg[Z8536_NUM_PORTS] = {
    0x22, 0x2a, Z8536_PC_POL,
};

static const uint8_t z8536_port_vec_reg[Z8536_NUM_PORTS] = {
    Z8536_PA_VEC, Z8536_PB_VEC, 0,
};

/*
 * Drive the Port A pins. A pin configured as an output carries the data
 * register value after the polarity, and a pin configured as an input is
 * left alone. Board signals such as BRDFAIL (PA6) follow these lines.
 */
static void z8536_update_pa(Z8536State *s)
{
    uint8_t pins = (s->port_out[0] ^ s->regs[Z8536_PA_POL]) &
                   ~s->regs[Z8536_PA_DIR];

    for (int i = 0; i < 8; i++) {
        qemu_set_irq(s->pa_out[i], (pins >> i) & 1);
    }
}

static bool z8536_irq_pending(Z8536State *s)
{
    bool pending = false;
    int i;

    if (s->regs[Z8536_MICR] & MICR_MIE) {
        for (i = 0; i < Z8536_NUM_PORTS; i++) {
            if (z8536_port_cs_reg[i] &&
                (s->regs[z8536_port_cs_reg[i]] & (CS_IP | CS_IE)) ==
                (CS_IP | CS_IE)) {
                pending = true;
            }
        }
        for (i = 0; i < Z8536_NUM_CT; i++) {
            if ((s->regs[z8536_cs_reg[i]] & (CS_IP | CS_IE)) ==
                (CS_IP | CS_IE)) {
                pending = true;
            }
        }
    }

    return pending;
}

static void z8536_update_irq(Z8536State *s)
{
    qemu_set_irq(s->irq, z8536_irq_pending(s));
}

/* The vector of the highest priority source with a pending interrupt */
static uint8_t z8536_current_vector(Z8536State *s)
{
    uint8_t micr = s->regs[Z8536_MICR];
    int i;

    for (i = 0; i < Z8536_NUM_PORTS; i++) {
        uint8_t cs = z8536_port_cs_reg[i];

        if (cs && (s->regs[cs] & (CS_IP | CS_IE)) == (CS_IP | CS_IE)) {
            uint8_t vec = s->regs[z8536_port_vec_reg[i]];

            if (i == 0 && (micr & MICR_PA_VIS)) {
                vec = (vec & 0xf8) | ((s->regs[cs] >> 5) & 0x07);
            } else if (i == 1 && (micr & MICR_PB_VIS)) {
                vec = (vec & 0xf8) | ((s->regs[cs] >> 5) & 0x07);
            }
            return vec;
        }
    }

    for (i = 0; i < Z8536_NUM_CT; i++) {
        if ((s->regs[z8536_cs_reg[i]] & (CS_IP | CS_IE)) ==
            (CS_IP | CS_IE)) {
            uint8_t vec = s->regs[Z8536_CT_VEC];

            if (micr & MICR_CT_VIS) {
                vec = (vec & 0xf8) | ((i + 1) & 0x07);
            }
            return vec;
        }
    }

    return 0;
}

/* Acknowledge the pending interrupt: set IUS and clear IP */
static void z8536_ack(Z8536State *s)
{
    int i;

    for (i = 0; i < Z8536_NUM_PORTS; i++) {
        uint8_t cs = z8536_port_cs_reg[i];

        if (cs && (s->regs[cs] & (CS_IP | CS_IE)) == (CS_IP | CS_IE)) {
            s->regs[cs] = (s->regs[cs] & ~CS_IP) | CS_IUS;
            z8536_update_irq(s);
            return;
        }
    }
    for (i = 0; i < Z8536_NUM_CT; i++) {
        uint8_t cs = z8536_cs_reg[i];

        if ((s->regs[cs] & (CS_IP | CS_IE)) == (CS_IP | CS_IE)) {
            s->regs[cs] = (s->regs[cs] & ~CS_IP) | CS_IUS;
            z8536_update_irq(s);
            return;
        }
    }
}

static void z8536_ct_expire(void *opaque)
{
    Z8536CT *ct = opaque;
    Z8536State *s = ct->s;
    int i = ct->num;

    s->regs[z8536_cs_reg[i]] |= CS_IP;
    z8536_update_irq(s);

    if (ct->mode & CTM_CONTINUOUS) {
        ct->count = ct->tc;
        timer_mod(ct->timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (int64_t)(ct->tc ? ct->tc : 0x10000) *
                  NANOSECONDS_PER_SECOND / s->pclk);
    } else {
        ct->count = 0;
        s->regs[z8536_cs_reg[i]] &= ~CS_CIP;
    }
}

static void z8536_ct_start(Z8536State *s, int i)
{
    Z8536CT *ct = &s->ct[i];

    timer_del(ct->timer);
    s->regs[z8536_cs_reg[i]] |= CS_CIP;
    /*
     * The counter counts down from its current count, which is zero after
     * a reset: the terminal count then comes at once. In continuous mode
     * the time constant is loaded again at each terminal count.
     *
     * The count source bits select the clock: this model always uses the
     * counter clock, which is what the firmware expects on this board.
     */
    timer_mod(ct->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (int64_t)(ct->count ? ct->count : 1) *
              NANOSECONDS_PER_SECOND / s->pclk);
}

static void z8536_reset(DeviceState *dev)
{
    Z8536State *s = Z8536(dev);
    int i;

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->port_out, 0, sizeof(s->port_out));
    s->pointer = 0;
    s->pointer_valid = false;
    s->in_reset = true;
    for (i = 0; i < Z8536_NUM_CT; i++) {
        timer_del(s->ct[i].timer);
        s->ct[i].count = 0;
        s->ct[i].tc = 0;
        s->ct[i].mode = 0;
    }
    qemu_set_irq(s->irq, 0);
    z8536_update_pa(s);
}

static uint8_t z8536_port_read(Z8536State *s, int i)
{
    uint8_t dir = s->regs[z8536_port_dir_reg[i]];
    uint8_t pol = s->regs[z8536_port_pol_reg[i]];
    uint8_t in = (s->port_in >> (8 * i)) & 0xff;
    uint8_t pins = ((s->port_out[i] ^ pol) & ~dir) | (in & dir);

    return pins ^ pol;
}

static void z8536_port_write(Z8536State *s, int i, uint8_t val)
{
    uint8_t pol = s->regs[z8536_port_pol_reg[i]];

    s->port_out[i] = val ^ pol;
    if (i == 0) {
        z8536_update_pa(s);
    }
}

static uint8_t z8536_reg_read(Z8536State *s, uint8_t reg)
{
    int i;

    if (s->in_reset) {
        return 0x01;
    }

    switch (reg) {
    case Z8536_PA_DATA:
    case Z8536_PB_DATA:
    case Z8536_PC_DATA:
        for (i = 0; i < Z8536_NUM_PORTS; i++) {
            if (z8536_port_data_reg[i] == reg) {
                return z8536_port_read(s, i);
            }
        }
        return 0;
    case Z8536_CT1_CNT_MSB:
    case Z8536_CT2_CNT_MSB:
    case Z8536_CT3_CNT_MSB:
        for (i = 0; i < Z8536_NUM_CT; i++) {
            if (z8536_cnt_msb_reg[i] == reg) {
                return s->ct[i].count >> 8;
            }
        }
        return 0;
    case Z8536_CT1_CNT_LSB:
    case Z8536_CT2_CNT_LSB:
    case Z8536_CT3_CNT_LSB:
        for (i = 0; i < Z8536_NUM_CT; i++) {
            if (z8536_cnt_msb_reg[i] + 1 == reg) {
                return s->ct[i].count & 0xff;
            }
        }
        return 0;
    case Z8536_CURR_VEC:
        return z8536_current_vector(s);
    default:
        return s->regs[reg & 0x3f];
    }
}

/* Apply the command in bits 7 to 5 of a command and status write */
static void z8536_cmd(Z8536State *s, uint8_t reg, uint8_t val)
{
    uint8_t *cs = &s->regs[reg];

    switch (val >> CS_CMD_SHIFT) {
    case 1:                     /* Clear IP and IUS */
        *cs &= ~(CS_IP | CS_IUS);
        break;
    case 2:                     /* Set IUS */
        *cs |= CS_IUS;
        break;
    case 3:                     /* Clear IUS */
        *cs &= ~CS_IUS;
        break;
    case 4:                     /* Set IP */
        *cs |= CS_IP;
        break;
    case 5:                     /* Clear IP */
        *cs &= ~CS_IP;
        break;
    case 6:                     /* Set IE */
        *cs |= CS_IE;
        break;
    case 7:                     /* Clear IE */
        *cs &= ~CS_IE;
        break;
    default:                    /* Null code */
        break;
    }
}

static void z8536_reg_write(Z8536State *s, uint8_t reg, uint8_t val)
{
    int i;

    if (s->in_reset) {
        if (!(val & MICR_RESET)) {
            s->in_reset = false;
        }
        return;
    }

    switch (reg) {
    case Z8536_MICR:
        if (val & MICR_RESET) {
            z8536_reset(DEVICE(s));
            return;
        }
        s->regs[reg] = val;
        z8536_update_irq(s);
        return;
    case Z8536_PA_DATA:
    case Z8536_PB_DATA:
    case Z8536_PC_DATA:
        for (i = 0; i < Z8536_NUM_PORTS; i++) {
            if (z8536_port_data_reg[i] == reg) {
                z8536_port_write(s, i, val);
            }
        }
        return;
    case Z8536_PA_CS:
    case Z8536_PB_CS:
        z8536_cmd(s, reg, val);
        z8536_update_irq(s);
        return;
    case Z8536_CT1_CS:
    case Z8536_CT2_CS:
    case Z8536_CT3_CS:
        z8536_cmd(s, reg, val);
        for (i = 0; i < Z8536_NUM_CT; i++) {
            if (z8536_cs_reg[i] == reg && (val & CS_TRIGGER_GATE)) {
                z8536_ct_start(s, i);
            }
        }
        z8536_update_irq(s);
        return;
    case Z8536_CT1_TC_MSB:
    case Z8536_CT2_TC_MSB:
    case Z8536_CT3_TC_MSB:
        s->regs[reg] = val;
        return;
    case Z8536_CT1_TC_LSB:
    case Z8536_CT2_TC_LSB:
    case Z8536_CT3_TC_LSB:
        s->regs[reg] = val;
        for (i = 0; i < Z8536_NUM_CT; i++) {
            if (z8536_tc_lsb_reg[i] == reg) {
                s->ct[i].tc = (s->regs[z8536_tc_msb_reg[i]] << 8) | val;
            }
        }
        return;
    case Z8536_CT1_MODE:
    case Z8536_CT2_MODE:
    case Z8536_CT3_MODE:
        s->regs[reg] = val;
        for (i = 0; i < Z8536_NUM_CT; i++) {
            if (z8536_mode_reg[i] == reg) {
                s->ct[i].mode = val;
            }
        }
        return;
    case Z8536_CURR_VEC:
        /* Read only */
        return;
    default:
        s->regs[reg & 0x3f] = val;
        if ((reg & 0x3f) == Z8536_PA_POL ||
            (reg & 0x3f) == Z8536_PA_DIR) {
            z8536_update_pa(s);
        }
        return;
    }
}

static uint64_t z8536_io_read(void *opaque, hwaddr addr, unsigned size)
{
    Z8536State *s = opaque;
    uint64_t ret;

    switch (addr) {
    case 0:
        return z8536_port_read(s, 2);
    case 1:
        return z8536_port_read(s, 1);
    case 2:
        return z8536_port_read(s, 0);
    case 3:
        if (s->in_reset) {
            return 0x01;
        }
        if (!s->pointer_valid) {
            /*
             * No new register selected: the last one stays selected and
             * can be read again.
             */
            return z8536_reg_read(s, s->pointer);
        }
        s->pointer_valid = false;
        ret = z8536_reg_read(s, s->pointer);
        return ret;
    default:
        return 0xff;
    }
}

static void z8536_io_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    Z8536State *s = opaque;

    switch (addr) {
    case 0:
        z8536_port_write(s, 2, val);
        break;
    case 1:
        z8536_port_write(s, 1, val);
        break;
    case 2:
        z8536_port_write(s, 0, val);
        break;
    case 3:
        if (s->in_reset) {
            if (!(val & MICR_RESET)) {
                s->in_reset = false;
            }
            break;
        }
        if (!s->pointer_valid) {
            s->pointer = val & 0x3f;
            s->pointer_valid = true;
        } else {
            s->pointer_valid = false;
            z8536_reg_write(s, s->pointer, val);
        }
        break;
    }
}

static const MemoryRegionOps z8536_io_ops = {
    .read = z8536_io_read,
    .write = z8536_io_write,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static uint64_t z8536_iack_read(void *opaque, hwaddr addr, unsigned size)
{
    Z8536State *s = opaque;
    uint8_t vec;

    if (z8536_irq_pending(s)) {
        vec = z8536_current_vector(s);
        z8536_ack(s);
        return vec;
    }
    /*
     * The pseudo IACK port answers for both devices on the line: when
     * the CIO has nothing pending, the vector is the one of the SCC.
     */
    if (s->scc) {
        return escc_iack(s->scc);
    }
    return z8536_current_vector(s);
}

static const MemoryRegionOps z8536_iack_ops = {
    .read = z8536_iack_read,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void z8536_realize(DeviceState *dev, Error **errp)
{
    Z8536State *s = Z8536(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    int i;

    memory_region_init_io(&s->io, OBJECT(s), &z8536_io_ops, s, "z8536", 4);
    isa_register_ioport(isa, &s->io, s->iobase);

    memory_region_init_io(&s->iack, OBJECT(s), &z8536_iack_ops, s,
                          "z8536-iack", 1);
    isa_register_ioport(isa, &s->iack, s->iobase + 0x0b);

    qdev_init_gpio_out(dev, &s->irq, 1);
    qdev_init_gpio_out_named(dev, s->pa_out, "porta", 8);
    /* A board that shares the line with another device wires it itself */
    if (s->irq_level) {
        isa_connect_gpio_out(isa, 0, s->irq_level);
    }

    for (i = 0; i < Z8536_NUM_CT; i++) {
        s->ct[i].s = s;
        s->ct[i].num = i;
        s->ct[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                      z8536_ct_expire, &s->ct[i]);
    }
}

static const Property z8536_properties[] = {
    DEFINE_PROP_UINT32("iobase", Z8536State, iobase, 0x844),
    DEFINE_PROP_UINT32("irq", Z8536State, irq_level, 9),
    DEFINE_PROP_UINT32("pclk", Z8536State, pclk, 8000000),
    DEFINE_PROP_UINT32("port-in", Z8536State, port_in, 0xffffff),
    DEFINE_PROP_LINK("scc", Z8536State, scc, TYPE_ESCC, ESCCState *),
};

static const VMStateDescription vmstate_z8536 = {
    .name = "z8536",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(regs, Z8536State, 0x40),
        VMSTATE_UINT8(pointer, Z8536State),
        VMSTATE_BOOL(pointer_valid, Z8536State),
        VMSTATE_BOOL(in_reset, Z8536State),
        VMSTATE_UINT8_ARRAY(port_out, Z8536State, Z8536_NUM_PORTS),
        VMSTATE_END_OF_LIST()
    },
};

static void z8536_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = z8536_realize;
    device_class_set_legacy_reset(dc, z8536_reset);
    device_class_set_props(dc, z8536_properties);
    dc->vmsd = &vmstate_z8536;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo z8536_types[] = {
    {
        .name = TYPE_Z8536,
        .parent = TYPE_ISA_DEVICE,
        .instance_size = sizeof(Z8536State),
        .class_init = z8536_class_init,
    },
};

DEFINE_TYPES(z8536_types)
