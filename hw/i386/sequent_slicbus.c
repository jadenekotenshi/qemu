/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The SLIC bus of a Sequent Symmetry
 *
 * Every board of a Symmetry has a SLIC (System Link and Interrupt
 * Controller), and all SLICs share a serial bus. A SLIC sends interrupts,
 * each with a number ("bin", 0 to 7) and a byte of data, to one SLIC, to
 * all, or to a group; one of the group takes it, the one with the lowest
 * priority level. The bus also has 64 gates (locks), and any SLIC can read
 * and write the 256 "slave registers" of another board.
 *
 * Every processor sees its own SLIC, at the same address. The names are
 * those of struct cpuslic and the SL_* defines in Sequent's slic.h and
 * slicreg.h; the rest is what the DYNIX/ptx kernel (sb8000_unix) does with
 * the chip.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "hw/core/sysbus.h"
#include "hw/i386/x86.h"
#include "hw/misc/sequent_slicbus.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "target/i386/cpu.h"
#include "trace.h"

/* Registers: the byte offset divided by 4 */
enum {
    R_CMD_STAT = 0,     /* W: command, R: status */
    R_DEST     = 1,     /* W: destination */
    R_SMESSAGE = 2,     /* W: message data */
    R_B0INT    = 3,     /* R: bin 0 interrupts, a bit each; clears them */
    R_BININT   = 4,     /* R: message of bin 1 to 7, W: done with it */
    R_NMIINT   = 5,     /* R: NMI message */
    R_LMASK    = 6,     /* RW: local mask, a bit per bin, 1: let in */
    R_GMASK    = 7,     /* R: group mask, a bit per bin, 1: takes it */
    R_IPL      = 8,     /* RW: priority level, lowest gets group messages */
    R_ICTL     = 9,     /* RW: interrupt control */
    R_TCONT    = 10,    /* RW: timer contents */
    R_TRV      = 11,    /* RW: timer reload value */
    R_TCTL     = 12,    /* W: timer control */
    R_SDR      = 13,    /* R: slave data register */
    R_PROCGRP  = 14,    /* RW: processor group */
    R_PROCID   = 15,    /* RW: node number */
    R_CRL      = 16,    /* R: chip revision level */
    R_COUNT    = 17,
};

/* Commands, in the high nibble of R_CMD_STAT */
#define CMD_MINTR       0x10
#define CMD_INTRACK     0x20
#define CMD_SETGM       0x30
#define CMD_REQG        0x40
#define CMD_RELG        0x50
#define CMD_NMINTR      0x60
#define CMD_RDDATA      0x70
#define CMD_WRDATA      0x80
#define CMD_WRADDR      0x90

/* Status bits; SL_BUSY (0x80) never shows, commands end at once */
#define ST_GATEFREE     0x10
#define ST_WRBE         0x08
#define ST_EXISTS       0x02
#define ST_OK           0x01

#define DEST_ALL        0x3f
#define DEST_GROUP      0x40

#define TCTL_INT        0x80
#define TCTL_BIN        0x07
#define TIMER_TICK_NS   100000          /* the bus clock / 1000 */

/* Slave registers */
#define SL_G_BOARDTYPE  0
#define SL_G_HGENERATION 2
#define SL_G_SGENERATION 3
#define SL_G_NONZERO55  29
#define SL_G_NONZEROAA  30
#define SL_G_CHKSUM     31
#define SL_CPU_REVISION 0x0b            /* 1: an early i486, with FPU bugs */
#define  CPU_REVISION           4
#define SL_SICEXT0      0x22
#define  SICEXT0_NOACCERR       0x80
#define  SICEXT0_NO_HOLD_ACK    0x20
#define  SICEXT0_NO_SINGL_STEP  0x10
#define SL_SICEXT1      0x23
#define  SICEXT1_NO_486PERR     0x80
#define  SICEXT1_FRC_PHLD       0x02

#define FIFO_SIZE       64
#define NUM_BINS        8

#define VECTOR_BASE     0x20            /* bin 0's vector */

typedef struct SLICFifo {
    uint8_t data[FIFO_SIZE];
    uint8_t head, count;
} SLICFifo;

typedef struct SLICNode {
    SequentSLICBus *bus;
    CPUState *cpu;
    SequentSLICMessageFn *fn;
    const SequentSLICSubslave *sub;
    void *opaque;
    QEMUTimer *timer;
    uint8_t num;
    uint8_t board_type;
    bool present;

    bool held;
    bool idle;
    hwaddr engine;                      /* physical address, 0: not known */
    uint8_t reg[R_COUNT];
    uint8_t status;
    uint8_t slave_addr;
    uint8_t sub_reg;
    bool sub_reg_known;
    uint8_t slave[256];
    SLICFifo fifo[NUM_BINS];            /* 0 is not used */
    uint8_t in_service;                 /* the bin that R_BININT shows */
    int64_t timer_start;
} SLICNode;

struct SequentSLICBus {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    SLICNode node[SEQUENT_SLICBUS_NODES];
    SLICNode *by_cpu[SEQUENT_SLICBUS_NODES];
    uint64_t gates;
    uint64_t idle;                      /* a bit for each idle node */
    uint8_t next;                       /* where the search of a group starts */
    uint8_t boot_node;
};

static SequentSLICBus *slicbus;         /* for the interrupt acknowledge */

/*
 * Idle processors. The kernel's idle loop waits for a change of its struct
 * engine. A processor that finds work for an idle one only writes it there
 * and sends no interrupt, as it knows that the other one looks. It then
 * lowers its interrupt mask again, so a look at each write to a SLIC is
 * enough to wake the other one in time.
 */
#define E_FLAGS         0x08
#define  E_FLAGS_OFFLINE        0x04
#define E_PRI           0x0d
#define  E_PRI_IDLE     0x7f
#define E_PROC_TO_RUN   0x3c            /* -1: none */

static bool slic_engine_idle(SLICNode *n)
{
    AddressSpace *as = &address_space_memory;
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;

    return address_space_ldl_le(as, n->engine + E_PROC_TO_RUN, attrs,
                                NULL) == 0xffffffff &&
           !(address_space_ldl_le(as, n->engine + E_FLAGS, attrs, NULL) &
             E_FLAGS_OFFLINE) &&
           address_space_ldub(as, n->engine + E_PRI, attrs, NULL) ==
           E_PRI_IDLE;
}

static void slic_not_idle(SLICNode *n)
{
    n->idle = false;
    n->bus->idle &= ~BIT_ULL(n->num);
}

static void slic_wake_work(CPUState *cs, run_on_cpu_data data)
{
    SLICNode *n = data.host_ptr;

    if (!n->held && !n->idle) {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HALT);
        cs->halted = 0;
    }
}

static void slic_wake_idle(SequentSLICBus *bus)
{
    uint64_t left = bus->idle;

    while (left) {
        SLICNode *n = &bus->node[ctz64(left)];

        left &= left - 1;
        if (!slic_engine_idle(n)) {
            slic_not_idle(n);
            async_run_on_cpu(n->cpu, slic_wake_work, RUN_ON_CPU_HOST_PTR(n));
        }
    }
}

void sequent_slicbus_idle(SequentSLICBus *bus, uint32_t engine)
{
    SLICNode *n = current_cpu ? bus->by_cpu[current_cpu->cpu_index] : NULL;

    if (!n || n->held) {
        return;
    }
    if (!n->engine) {
        TranslateForDebugResult tres;

        if (!cpu_translate_for_debug(n->cpu, engine, &tres)) {
            return;
        }
        n->engine = tres.physaddr;
    }
    if (slic_engine_idle(n)) {
        n->idle = true;
        bus->idle |= BIT_ULL(n->num);
        cpu_interrupt(n->cpu, CPU_INTERRUPT_HALT);
    }
}

static uint8_t slic_pending(SLICNode *n)
{
    uint8_t p = n->reg[R_B0INT] ? 1 : 0;
    int bin;

    for (bin = 1; bin < NUM_BINS; bin++) {
        p |= (n->fifo[bin].count != 0) << bin;
    }
    return p & n->reg[R_LMASK];
}

static void slic_update_irq(SLICNode *n)
{
    if (!n->cpu) {
        return;
    }
    if (!n->held && !n->in_service && slic_pending(n)) {
        cpu_interrupt(n->cpu, CPU_INTERRUPT_HARD);
    } else {
        cpu_reset_interrupt(n->cpu, CPU_INTERRUPT_HARD);
    }
}

/* The processor's interrupt acknowledge cycle */
static int slic_intack(CPUState *cs)
{
    SLICNode *n = slicbus->by_cpu[cs->cpu_index];
    uint8_t pending = slic_pending(n);
    int bin = pending ? 31 - clz32(pending) : 0;

    trace_sequent_slicbus_intack(n->num, bin);
    slic_not_idle(n);
    if (bin) {
        n->in_service = bin;
    }
    return VECTOR_BASE + bin;
}

static bool slic_post(SLICNode *n, unsigned bin, uint8_t data)
{
    SLICFifo *f = &n->fifo[bin];

    if (n->fn) {
        n->fn(n->opaque, bin, data);
        return true;
    }
    if (bin == 0) {
        n->reg[R_B0INT] |= data;
    } else {
        if (f->count == FIFO_SIZE) {
            return false;
        }
        f->data[(f->head + f->count++) % FIFO_SIZE] = data;
    }
    slic_update_irq(n);
    return true;
}

bool sequent_slicbus_mintr(SequentSLICBus *bus, uint8_t dest, unsigned bin,
                           uint8_t data)
{
    SLICNode *n, *best = NULL;
    bool ok = false;
    int i;

    bin &= 7;
    if (dest == DEST_ALL) {
        for (i = 0; i < SEQUENT_SLICBUS_NODES; i++) {
            n = &bus->node[i];
            if (n->cpu && !n->held && n->reg[R_GMASK] & (1 << bin)) {
                ok |= slic_post(n, bin, data);
            }
        }
    } else if (dest & DEST_GROUP) {
        for (i = 0; i < SEQUENT_SLICBUS_NODES; i++) {
            n = &bus->node[(bus->next + i) % SEQUENT_SLICBUS_NODES];
            if (n->cpu && !n->held && n->reg[R_GMASK] & (1 << bin) &&
                n->reg[R_PROCGRP] == (dest & 0x3f) &&
                (!best || n->reg[R_IPL] < best->reg[R_IPL])) {
                best = n;
            }
        }
        if (best) {
            bus->next = best->num + 1;
            ok = slic_post(best, bin, data);
        }
    } else {
        n = &bus->node[dest & 0x3f];
        ok = n->present && slic_post(n, bin, data);
    }
    trace_sequent_slicbus_mintr(dest, bin, data, best ? best->num : 0xff, ok);
    return ok;
}

static bool slic_nmi(SequentSLICBus *bus, uint8_t dest, uint8_t data)
{
    bool ok = false;
    int i;

    for (i = 0; i < SEQUENT_SLICBUS_NODES; i++) {
        SLICNode *n = &bus->node[i];

        if (n->cpu && !n->held &&
            (dest == DEST_ALL ||
             (dest & DEST_GROUP ? n->reg[R_PROCGRP] == (dest & 0x3f)
                                : n->num == (dest & 0x3f)))) {
            n->reg[R_NMIINT] = data;
            cpu_interrupt(n->cpu, CPU_INTERRUPT_NMI);
            ok = true;
        }
    }
    return ok;
}

void sequent_slicbus_bus_error(SequentSLICBus *bus)
{
    if (current_cpu) {
        cpu_interrupt(current_cpu, CPU_INTERRUPT_NMI);
    }
}

/* Processor control */

static void slic_clear(SLICNode *n)
{
    memset(n->fifo, 0, sizeof(n->fifo));
    n->reg[R_B0INT] = 0;
    n->in_service = 0;
    n->engine = 0;
    slic_not_idle(n);
    timer_del(n->timer);
}

/* Real mode at 0:0, where the kernel has its start code */
static void slic_start_work(CPUState *cs, run_on_cpu_data data)
{
    CPUX86State *env = cpu_env(cs);

    cpu_reset(cs);
    cpu_x86_load_seg_cache(env, R_CS, 0, 0, 0xffff,
                           DESC_P_MASK | DESC_S_MASK | DESC_CS_MASK |
                           DESC_R_MASK | DESC_A_MASK);
    env->eip = 0;
    cs->halted = 0;
    cs->exception_index = -1;
}

static void slic_hold_work(CPUState *cs, run_on_cpu_data data)
{
    cpu_env(cs)->eflags &= ~IF_MASK;
    cs->halted = 1;
    cs->exception_index = EXCP_HLT;
}

bool sequent_slicbus_start_cpu(SequentSLICBus *bus, unsigned node)
{
    SLICNode *n = &bus->node[node & 0x3f];

    trace_sequent_slicbus_cpu(node, "start");
    if (!n->cpu) {
        return false;
    }
    slic_clear(n);
    n->held = false;
    n->slave[SL_SICEXT0] |= SICEXT0_NO_HOLD_ACK;
    n->slave[SL_SICEXT1] &= ~SICEXT1_FRC_PHLD;
    cpu_reset_interrupt(n->cpu, CPU_INTERRUPT_HARD);
    async_run_on_cpu(n->cpu, slic_start_work, RUN_ON_CPU_NULL);
    return true;
}

bool sequent_slicbus_hold_cpu(SequentSLICBus *bus, unsigned node)
{
    SLICNode *n = &bus->node[node & 0x3f];

    trace_sequent_slicbus_cpu(node, "hold");
    if (!n->cpu) {
        return false;
    }
    slic_clear(n);
    n->held = true;
    n->slave[SL_SICEXT0] &= ~SICEXT0_NO_HOLD_ACK;
    cpu_reset_interrupt(n->cpu, CPU_INTERRUPT_HARD);
    async_run_on_cpu(n->cpu, slic_hold_work, RUN_ON_CPU_NULL);
    return true;
}

bool sequent_slicbus_cpu_held(SequentSLICBus *bus, unsigned node)
{
    return bus->node[node & 0x3f].held;
}

/* The timer: every (reload + 1) ticks, a message in its bin */

static void slic_timer_arm(SLICNode *n)
{
    if (!(n->reg[R_TCTL] & TCTL_INT)) {
        timer_del(n->timer);
        return;
    }
    timer_mod(n->timer, n->timer_start +
              (n->reg[R_TCONT] + 1) * (int64_t)TIMER_TICK_NS);
}

static void slic_timer_cb(void *opaque)
{
    SLICNode *n = opaque;
    unsigned bin = n->reg[R_TCTL] & TCTL_BIN;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t period = (n->reg[R_TRV] + 1) * (int64_t)TIMER_TICK_NS;

    n->timer_start += (n->reg[R_TCONT] + 1) * (int64_t)TIMER_TICK_NS;
    n->reg[R_TCONT] = n->reg[R_TRV];
    if (now - n->timer_start > 100 * period) {
        n->timer_start = now;           /* the host was away: give up */
    }
    slic_timer_arm(n);
    if (!bin || n->fifo[bin].count < 4) {
        slic_post(n, bin, 0);
    }
}

static uint8_t slic_timer_read(SLICNode *n)
{
    int64_t gone;

    if (!timer_pending(n->timer)) {
        return n->reg[R_TCONT];
    }
    gone = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - n->timer_start) /
           TIMER_TICK_NS;
    return gone < n->reg[R_TCONT] ? n->reg[R_TCONT] - gone : 0;
}

static void slic_slave_write(SLICNode *n, uint8_t val)
{
    uint8_t addr = n->slave_addr;

    trace_sequent_slicbus_slave_write(n->num, addr, val);
    if (n->sub && addr == n->sub->addr) {
        if (n->sub_reg_known) {
            n->sub->write(n->opaque, n->sub_reg, val);
        }
        n->sub_reg = n->sub_reg_known ? n->sub_reg : val;
        n->sub_reg_known = true;
        return;
    }
    if (n->cpu && addr == SL_SICEXT0) {
        val = (val & 0x53) | (n->slave[addr] & ~0x53);
    }
    n->slave[addr] = val;
    if (n->cpu && addr == SL_SICEXT1 && val & SICEXT1_FRC_PHLD && !n->held) {
        sequent_slicbus_hold_cpu(n->bus, n->num);
    }
}

static uint8_t slic_slave_read(SLICNode *n)
{
    if (n->sub && n->slave_addr == n->sub->addr) {
        return n->sub->read(n->opaque, n->sub_reg);
    }
    return n->slave[n->slave_addr];
}

static void slic_command(SLICNode *n, uint8_t cmd)
{
    SequentSLICBus *bus = n->bus;
    uint8_t dest = n->reg[R_DEST];
    uint8_t msg = n->reg[R_SMESSAGE];
    SLICNode *to = &bus->node[dest & 0x3f];
    bool ok = true;

    n->status = ST_WRBE;
    switch (cmd & 0xf0) {
    case CMD_WRADDR:
        ok = to->present;
        to->slave_addr = msg;
        to->sub_reg_known = false;
        break;
    case CMD_RDDATA:
        ok = to->present;
        n->reg[R_SDR] = ok ? slic_slave_read(to) : 0xff;
        break;
    case CMD_WRDATA:
        ok = to->present;
        if (ok) {
            slic_slave_write(to, msg);
        }
        break;
    case CMD_SETGM:
        ok = to->present;
        to->reg[R_GMASK] = msg;
        break;
    case CMD_REQG:
        if (!(bus->gates & BIT_ULL(msg & 0x3f))) {
            bus->gates |= BIT_ULL(msg & 0x3f);
            n->status |= ST_GATEFREE;
        }
        break;
    case CMD_RELG:
        bus->gates &= ~BIT_ULL(msg & 0x3f);
        n->status |= ST_GATEFREE;
        break;
    case CMD_MINTR:
        ok = sequent_slicbus_mintr(bus, dest, cmd & 7, msg);
        break;
    case CMD_NMINTR:
        ok = slic_nmi(bus, dest, msg);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "sequent-slicbus: command 0x%02x\n",
                      cmd);
        break;
    }
    if (ok) {
        n->status |= ST_OK | ST_EXISTS;
    }
}

static uint64_t slic_read(void *opaque, hwaddr addr, unsigned size)
{
    SequentSLICBus *bus = opaque;
    SLICNode *n = current_cpu ? bus->by_cpu[current_cpu->cpu_index] : NULL;
    unsigned r = addr >> 2;
    uint8_t val;

    if (!n || addr & 3 || r >= R_COUNT) {
        return 0xff;
    }
    val = n->reg[r];
    switch (r) {
    case R_CMD_STAT:
        val = n->status;
        break;
    case R_B0INT:
        n->reg[r] = 0;
        slic_update_irq(n);
        break;
    case R_BININT:
        val = 0;
        if (n->in_service) {
            val = n->fifo[n->in_service].data[n->fifo[n->in_service].head];
        }
        break;
    case R_TCONT:
        val = slic_timer_read(n);
        break;
    default:
        break;
    }
    return val;
}

static void slic_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SequentSLICBus *bus = opaque;
    SLICNode *n = current_cpu ? bus->by_cpu[current_cpu->cpu_index] : NULL;
    unsigned r = addr >> 2;

    if (!n || addr & 3 || r >= R_COUNT) {
        return;
    }
    slic_wake_idle(bus);
    switch (r) {
    case R_CMD_STAT:
        slic_command(n, val);
        break;
    case R_BININT:
        if (n->in_service) {
            SLICFifo *f = &n->fifo[n->in_service];

            f->head = (f->head + 1) % FIFO_SIZE;
            f->count--;
            n->in_service = 0;
        }
        slic_update_irq(n);
        break;
    case R_LMASK:
        n->reg[r] = val;
        slic_update_irq(n);
        break;
    case R_TCONT:
    case R_TCTL:
        n->reg[r] = val;
        n->timer_start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        slic_timer_arm(n);
        break;
    case R_B0INT:
    case R_NMIINT:
    case R_GMASK:
    case R_SDR:
    case R_CRL:
        break;
    default:
        n->reg[r] = val;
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

static SLICNode *slicbus_add(SequentSLICBus *bus, unsigned node, uint8_t type)
{
    SLICNode *n = &bus->node[node];

    assert(node < DEST_ALL && !n->present);
    n->present = true;
    n->board_type = type;
    return n;
}

void sequent_slicbus_add_cpu(SequentSLICBus *bus, unsigned node,
                             uint8_t board_type, CPUState *cs)
{
    SLICNode *n = slicbus_add(bus, node, board_type);

    n->cpu = cs;
    bus->by_cpu[cs->cpu_index] = n;
}

void sequent_slicbus_add_board(SequentSLICBus *bus, unsigned node,
                               uint8_t board_type,
                               SequentSLICMessageFn *fn, void *opaque)
{
    SLICNode *n = slicbus_add(bus, node, board_type);

    n->fn = fn;
    n->opaque = opaque;
}

void sequent_slicbus_board_subslave(SequentSLICBus *bus, unsigned node,
                                    const SequentSLICSubslave *sub)
{
    bus->node[node].sub = sub;
}

void sequent_slicbus_boot_cpu(SequentSLICBus *bus, unsigned node)
{
    bus->boot_node = node;
}

static void slicbus_reset_hold(Object *obj, ResetType type)
{
    SequentSLICBus *bus = SEQUENT_SLICBUS(obj);
    int i, j;

    bus->gates = 0;
    bus->next = 0;
    for (i = 0; i < SEQUENT_SLICBUS_NODES; i++) {
        SLICNode *n = &bus->node[i];
        uint8_t sum = 0;

        memset(n->reg, 0, sizeof(n->reg));
        memset(n->slave, 0, sizeof(n->slave));
        slic_clear(n);
        n->reg[R_PROCID] = i;
        n->reg[R_CRL] = 0x20;
        n->status = ST_OK | ST_WRBE;
        n->slave_addr = n->sub_reg = 0;
        n->sub_reg_known = false;
        n->held = n->cpu && i != bus->boot_node;

        n->slave[SL_G_BOARDTYPE] = n->board_type;
        n->slave[SL_G_HGENERATION] = 1;
        n->slave[SL_G_SGENERATION] = 1;
        n->slave[SL_G_NONZERO55] = 0x55;
        n->slave[SL_G_NONZEROAA] = 0xaa;
        if (n->cpu) {
            n->slave[SL_CPU_REVISION] = CPU_REVISION;
        }
        for (j = 0; j < SL_G_CHKSUM; j++) {
            sum += n->slave[j];
        }
        n->slave[SL_G_CHKSUM] = -sum;
        if (n->cpu) {
            n->slave[SL_SICEXT0] = SICEXT0_NOACCERR | SICEXT0_NO_SINGL_STEP |
                                   (n->held ? 0 : SICEXT0_NO_HOLD_ACK);
            n->slave[SL_SICEXT1] = SICEXT1_NO_486PERR;
        }
    }
}

static void slicbus_realize(DeviceState *dev, Error **errp)
{
    SequentSLICBus *bus = SEQUENT_SLICBUS(dev);
    int i;

    memory_region_init_io(&bus->mmio, OBJECT(dev), &slic_ops, bus,
                          TYPE_SEQUENT_SLICBUS, 0x80);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &bus->mmio);
    for (i = 0; i < SEQUENT_SLICBUS_NODES; i++) {
        SLICNode *n = &bus->node[i];

        n->bus = bus;
        n->num = i;
        n->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, slic_timer_cb, n);
    }
    slicbus = bus;
    x86_cpu_set_intack(slic_intack);
}

static void slicbus_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = slicbus_realize;
    dc->desc = "Sequent SLIC bus";
    dc->user_creatable = false;
    rc->phases.hold = slicbus_reset_hold;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo slicbus_types[] = {
    {
        .name = TYPE_SEQUENT_SLICBUS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SequentSLICBus),
        .class_init = slicbus_class_init,
    },
};

DEFINE_TYPES(slicbus_types)
