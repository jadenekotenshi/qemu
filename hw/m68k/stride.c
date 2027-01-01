/*
 * Stride 440
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A multi-user computer of 1984 from Sage Computer Technology, later Stride
 * Micro: a 68010 at 10 MHz on a VME board with 68681 serial ports, a uPD765
 * floppy controller, an 8254 and an MM58167; a second board with a
 * Winchester and tape interface and six more serial ports; and a small MMU
 * between the CPU and its socket.  It runs the p-System, CP/M-68K, PDOS and
 * UniStride, a UNIX System V.
 *
 * Address map, physical:
 *
 *   000000  RAM, up to 12 MB
 *   f80000  graphics board: not there
 *   fe0000  boot ROM, 32 KB
 *   ff4000  the MMU's table
 *   ff8000  RAM with a battery, 16 KB
 *   ffc000  FPU (32081): not there
 *   ffc1c0  printer, and the inputs of the floppy
 *   ffc200  general and floppy outputs
 *   ffc240  8254
 *   ffc280  MM58167
 *   ffc2c0  uPD765
 *   ffc300  68681 with ports 0 (the console) and 1; ffc340 with 2 and 3
 *   ffc380  Omninet network chips, an option
 *   ffc400  Winchester interface
 *   ffc600, ffc640, ffc680  68681 with ports 4 to 9
 *   ffc780  QIC-02 tape interface
 *   ffca01  MMU control
 *
 * What is not there gives a bus error after a time-out; the ROM and the
 * kernels look for boards that way.
 *
 * The MMU: 4 KB pages, one table of 1024 entries for the user and one for
 * the supervisor, so 4 MB for each.  The addresses of the supervisor above
 * that go to the bus as they are.
 *
 * Interrupts: 7 parity, 6 floppy, 4 with a vector for each cause, first
 * those of the CPU board, 2 the 68681 with their own vectors, 1 software.
 *
 * References: Stride 400 Series Owner's Manual, volume 1; the circuit
 * diagrams of the CPU and Winchester boards by Tony Duell and of the MMU;
 * the UniStride 2.1 kernel sources.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "exec/target_page.h"
#include "exec/tb-flush.h"
#include "hw/block/stride_wd.h"
#include "hw/block/upd765.h"
#include "hw/char/scn2681.h"
#include "hw/net/omninet.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/rtc/mm58167.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/m68k/cpu.h"
#include "trace.h"

#define RAM_MAX             (12 * MiB)
#define ROM_BASE            0xfe0000
#define ROM_SIZE            (32 * KiB)
#define TABLE_BASE          0xff4000
#define TABLE_WINDOW        0x4000
#define CMOS_BASE           0xff8000
#define CMOS_SIZE           (16 * KiB)
#define IO_BASE             0xffc000

#define IO_PRINTER          0x1c0
#define IO_OUTPUT           0x200
#define IO_TIMER            0x240
#define IO_CLOCK            0x280
#define IO_FLOPPY           0x2c0
#define IO_NETWORK          0x380
#define IO_WINCHESTER       0x400
#define IO_TAPE             0x780
#define IO_MMU              0xa00
#define IO_WINDOW           0x40

#define STRIDE_PAGE_BITS    12
#define STRIDE_PAGE_SIZE    (1 << STRIDE_PAGE_BITS)
#define STRIDE_PAGES        1024            /* in each table */
#define STRIDE_MAPPED       (STRIDE_PAGES * STRIDE_PAGE_SIZE)

#define PAGE_FRAME          0x0fff
#define PAGE_DISABLED       0x1000
#define PAGE_PROTECTED      0x2000
#define PAGE_INT_B          0x4000
#define PAGE_INT_A          0x8000

#define MMU_USER_TABLE      0x20            /* else all use the second one */
#define MMU_OFF             0x80

/* The general output latch */
#define OUT_SOFT_INT        0x02
#define OUT_SOFT_INT_ENABLE 0x04
#define OUT_TIMER_A_RUN     0x10            /* 0 clears the interrupt */
#define OUT_NETWORK_INT     0x20            /* 0 clears the interrupt */
#define OUT_NETWORK_RUN     0x40            /* 0 is reset */
#define OUT_TIMER_B_RUN     0x80

/* The floppy output latch */
#define FLOPPY_TC           0x01
#define FLOPPY_READY        0x02
#define FLOPPY_INT_ENABLE   0x04
#define FLOPPY_NOT_SELECT0  0x08
#define FLOPPY_NOT_SELECT1  0x10
#define FLOPPY_MOTOR_OFF    0x20
#define FLOPPY_RESET        0x80

/* The inputs next to the printer port */
#define IN_FLOPPY_INT       0x01
#define IN_NOT_PROTECTED    0x02
#define IN_INDEX            0x04

#define STRIDE_DUARTS       5
#define TIMER_NS            15625           /* 64 kHz */

/* The interrupts of level 4, in the order of their priority */
enum {
    IRQ4_WINCHESTER,            /* vectors 0x60 to 0x6f */
    IRQ4_TAPE_READY = IRQ4_WINCHESTER,
    IRQ4_TAPE_EXCEPTION,
    IRQ4_SEEK,
    IRQ4_DISK_DONE,
    IRQ4_TX9,
    IRQ4_TX4 = IRQ4_TX9 + 5,
    IRQ4_RX9,
    IRQ4_RX4 = IRQ4_RX9 + 5,
    IRQ4_CPU_BOARD,             /* vectors 0x40 to 0x4f */
    IRQ4_PRINTER = IRQ4_CPU_BOARD + 3,
    IRQ4_CLOCK,
    IRQ4_TIMER_B,
    IRQ4_TIMER_A,
    IRQ4_OMNINET,
    IRQ4_TX3,
    IRQ4_TX0 = IRQ4_TX3 + 3,
    IRQ4_RX3,
    IRQ4_RX0 = IRQ4_RX3 + 3,
    IRQ4_COUNT,
};

#define VECTOR_SPURIOUS     24
#define VECTOR_FLOPPY       0x52
#define VECTOR_SOFTWARE     0x53

#define TYPE_STRIDE_MACHINE MACHINE_TYPE_NAME("stride")
OBJECT_DECLARE_SIMPLE_TYPE(StrideState, STRIDE_MACHINE)

typedef struct StrideTimer {
    uint8_t mode, access;
    bool low_written, high_next;    /* for the two bytes of a count */
    bool latched;
    uint16_t preset, latch;
    bool running;
    int64_t start;                  /* when the count was loaded */
} StrideTimer;

struct StrideState {
    MachineState parent_obj;

    M68kCPU *cpu;
    SCN2681State *duart[STRIDE_DUARTS];
    UPD765State *fdc;
    OmninetState *network;      /* NULL: the sockets are empty */
    MemoryRegion rom, table;
    MemoryRegion printer_io, output_io, timer_io, network_io, mmu_io;

    /* the MMU: the user's table, then the supervisor's */
    uint16_t page[2 * STRIDE_PAGES];
    uint8_t mmu_control;
    bool mmu_armed;             /* bit 7 of the control went up once */
    bool user_flushed;          /* no page of the user is in the TLB */

    uint8_t output, floppy_output, printer_data, printer_control;
    uint32_t irq4;
    uint8_t irq2;               /* the 68681 */
    bool floppy_irq;

    StrideTimer timer[3];
    QEMUTimer *timer_a, *timer_b;
};

/* -------- the MMU -------- */

static bool stride_mmu_on(StrideState *s)
{
    return s->mmu_armed && !(s->mmu_control & MMU_OFF);
}

static bool stride_translate(void *opaque, vaddr va, MMUAccessType type,
                             bool super, bool debug, hwaddr *phys, int *prot,
                             int *lg_page_size)
{
    StrideState *s = opaque;
    uint32_t addr = va & 0xffffff;
    bool store = type == MMU_DATA_STORE;
    uint16_t entry;
    bool second;

    *lg_page_size = STRIDE_PAGE_BITS;
    *phys = addr;
    *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
    if (!super && !debug) {
        s->user_flushed = false;
    }
    if (!stride_mmu_on(s) || (super && addr >= STRIDE_MAPPED)) {
        return true;
    }
    if (addr >= STRIDE_MAPPED) {
        return false;
    }
    second = super || !(s->mmu_control & MMU_USER_TABLE);
    entry = s->page[(second ? STRIDE_PAGES : 0) + (addr >> STRIDE_PAGE_BITS)];
    if ((entry & PAGE_DISABLED) || (store && (entry & PAGE_PROTECTED))) {
        return false;
    }
    if (entry & PAGE_PROTECTED) {
        *prot = PAGE_READ | PAGE_EXEC;
    }
    *phys = (hwaddr)(entry & PAGE_FRAME) << STRIDE_PAGE_BITS |
            (addr & (STRIDE_PAGE_SIZE - 1));
    return true;
}

static uint64_t stride_table_read(void *opaque, hwaddr addr, unsigned size)
{
    StrideState *s = opaque;
    uint16_t entry = s->page[addr >> 1 & (2 * STRIDE_PAGES - 1)];

    return size == 2 ? entry : addr & 1 ? entry & 0xff : entry >> 8;
}

static void stride_table_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    StrideState *s = opaque;
    int n = addr >> 1 & (2 * STRIDE_PAGES - 1);
    uint16_t old = s->page[n];

    if (size == 2) {
        s->page[n] = val;
    } else {
        s->page[n] = deposit32(old, addr & 1 ? 0 : 8, 8, val);
    }
    if (s->page[n] == old) {
        return;
    }
    trace_stride_page(n, s->page[n]);
    if (n >= STRIDE_PAGES) {
        /* the top byte of an address is not on the bus: all its aliases */
        tlb_flush_range_by_mmuidx(CPU(s->cpu),
                                  (n - STRIDE_PAGES) << STRIDE_PAGE_BITS,
                                  STRIDE_PAGE_SIZE,
                                  1 << MMU_KERNEL_IDX | 1 << MMU_USER_IDX,
                                  24);
    } else if (!s->user_flushed) {
        /* the kernel writes the whole table when it changes the process */
        tlb_flush_by_mmuidx(CPU(s->cpu), 1 << MMU_USER_IDX);
        s->user_flushed = true;
    }
}

static const MemoryRegionOps stride_table_ops = {
    .read = stride_table_read,
    .write = stride_table_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 2,
    },
};

static uint64_t stride_mmu_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0xff;
}

static void stride_mmu_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    StrideState *s = opaque;

    if (!(addr & 1)) {
        return;
    }
    trace_stride_mmu_control(val);
    if (val & 0x03) {
        qemu_log_mask(LOG_UNIMP, "stride: MMU interrupts\n");
    }
    if ((val & MMU_OFF) && !(s->mmu_control & MMU_OFF)) {
        s->mmu_armed = true;
    }
    s->mmu_control = val;
    tlb_flush(CPU(s->cpu));
}

static const MemoryRegionOps stride_mmu_ops = {
    .read = stride_mmu_read,
    .write = stride_mmu_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- an empty socket: the board answers, the bus floats -------- */

static uint64_t stride_empty_read(void *opaque, hwaddr addr, unsigned size)
{
    return MAKE_64BIT_MASK(0, size * 8);
}

static void stride_empty_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
}

static const MemoryRegionOps stride_empty_ops = {
    .read = stride_empty_read,
    .write = stride_empty_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* -------- the interrupts -------- */

static bool stride_soft_irq(StrideState *s)
{
    return (s->output & (OUT_SOFT_INT | OUT_SOFT_INT_ENABLE)) ==
           (OUT_SOFT_INT | OUT_SOFT_INT_ENABLE);
}

static void stride_update_irq(StrideState *s)
{
    int level = 0;

    if (s->floppy_irq && (s->floppy_output & FLOPPY_INT_ENABLE)) {
        level = 6;
    } else if (s->irq4) {
        level = 4;
    } else if (s->irq2) {
        level = 2;
    } else if (stride_soft_irq(s)) {
        level = 1;
    }
    m68k_set_irq_level(s->cpu, level, VECTOR_SPURIOUS);
}

static void stride_set_irq4(void *opaque, int n, int level)
{
    StrideState *s = opaque;
    uint32_t old = s->irq4;

    s->irq4 = deposit32(s->irq4, n, 1, !!level);
    if (s->irq4 != old) {
        trace_stride_irq4(n, level);
        stride_update_irq(s);
    }
}

static void stride_set_irq2(void *opaque, int n, int level)
{
    StrideState *s = opaque;

    s->irq2 = deposit32(s->irq2, n, 1, !!level);
    stride_update_irq(s);
}

static void stride_set_floppy_irq(void *opaque, int n, int level)
{
    StrideState *s = opaque;

    s->floppy_irq = level;
    stride_update_irq(s);
}

static int stride_iack(void *opaque, int level)
{
    StrideState *s = opaque;
    int n;

    switch (level) {
    case 6:
        return VECTOR_FLOPPY;
    case 4:
        if (!s->irq4) {
            break;
        }
        n = 31 - clz32(s->irq4);
        return n >= IRQ4_CPU_BOARD ? 0x40 + n - IRQ4_CPU_BOARD : 0x60 + n;
    case 2:
        if (!s->irq2) {
            break;
        }
        return scn2681_vector(s->duart[ctz32(s->irq2)]);
    case 1:
        return VECTOR_SOFTWARE;
    default:
        break;
    }
    return VECTOR_SPURIOUS;
}

/* -------- the 8254 -------- */

/*
 * Counters 0 and 1 count a clock of 64 kHz, counter 2 counts the periods of
 * counter 1.  The edges up of the outputs 0 and 2 set the interrupts A and
 * B; the general output latch clears them.
 */
static int64_t stride_timer_tick(StrideState *s, int n)
{
    if (n < 2) {
        return TIMER_NS;
    }
    return (int64_t)TIMER_NS * (s->timer[1].preset ?: 0x10000);
}

static uint16_t stride_timer_value(StrideState *s, int n)
{
    StrideTimer *t = &s->timer[n];
    uint32_t period = t->preset ?: 0x10000;
    int64_t ticks;

    if (!t->running || (n == 2 && !s->timer[1].running)) {
        return t->preset;
    }
    ticks = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->start) /
            stride_timer_tick(s, n);
    switch (t->mode) {
    case 2:
        return period - ticks % period;
    case 3:
        return period - ticks * 2 % period;
    default:
        return period - ticks;
    }
}

/* Set the QEMU timer for the next edge up of an output */
static void stride_timer_arm(StrideState *s, int n)
{
    StrideTimer *t = &s->timer[n];
    QEMUTimer *qt = n ? s->timer_b : s->timer_a;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t length = stride_timer_tick(s, n) * (t->preset ?: 0x10000);

    if (!t->running || (n == 2 && !s->timer[1].running)) {
        timer_del(qt);
    } else if (t->mode == 2 || t->mode == 3) {
        timer_mod(qt, t->start + ((now - t->start) / length + 1) * length);
    } else if (now < t->start + length) {
        timer_mod(qt, t->start + length);
    } else {
        timer_del(qt);
    }
}

static void stride_timer_a(void *opaque)
{
    StrideState *s = opaque;

    if (s->output & OUT_TIMER_A_RUN) {
        stride_set_irq4(s, IRQ4_TIMER_A, 1);
    }
    stride_timer_arm(s, 0);
}

static void stride_timer_b(void *opaque)
{
    StrideState *s = opaque;

    if (s->output & OUT_TIMER_B_RUN) {
        stride_set_irq4(s, IRQ4_TIMER_B, 1);
    }
    stride_timer_arm(s, 2);
}

static uint64_t stride_timer_read(void *opaque, hwaddr addr, unsigned size)
{
    StrideState *s = opaque;
    int n = addr >> 1 & 3;
    StrideTimer *t = &s->timer[n];
    uint16_t val;
    bool high;

    if (n == 3 || !(addr & 1)) {
        return 0xff;
    }
    val = t->latched ? t->latch : stride_timer_value(s, n);
    high = t->access == 2 || (t->access == 3 && t->high_next);
    if (t->access == 3) {
        t->high_next = !t->high_next;
    }
    if (t->access != 3 || high) {
        t->latched = false;
    }
    return high ? val >> 8 : val & 0xff;
}

static void stride_timer_load(StrideState *s, int n, uint16_t val)
{
    StrideTimer *t = &s->timer[n];

    trace_stride_timer(n, t->mode, val);
    if (n == 1 && s->timer[2].running) {
        /* counter 2 goes on from where it is, with the new clock */
        if (s->timer[1].running) {
            s->timer[2].preset = stride_timer_value(s, 2);
        }
        s->timer[2].start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    t->preset = val;
    t->running = true;
    t->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    stride_timer_arm(s, n ? 2 : 0);
}

static void stride_timer_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    StrideState *s = opaque;
    int n = addr >> 1 & 3;
    StrideTimer *t;

    if (!(addr & 1)) {
        return;
    }
    if (n == 3) {
        n = val >> 6;
        if (n == 3) {
            qemu_log_mask(LOG_UNIMP, "stride: 8254 read-back command\n");
            return;
        }
        t = &s->timer[n];
        if (!(val & 0x30)) {
            if (!t->latched) {
                t->latch = stride_timer_value(s, n);
                t->latched = true;
            }
            return;
        }
        t->access = val >> 4 & 3;
        t->mode = val >> 1 & 7;
        if (t->mode > 5) {
            t->mode -= 4;
        }
        t->low_written = t->high_next = t->latched = false;
        t->running = false;
        stride_timer_arm(s, n ? 2 : 0);
        return;
    }

    t = &s->timer[n];
    switch (t->access) {
    case 1:
        stride_timer_load(s, n, val);
        break;
    case 2:
        stride_timer_load(s, n, val << 8);
        break;
    default:
        if (!t->low_written) {
            t->latch = val;
            t->low_written = true;
        } else {
            t->low_written = false;
            stride_timer_load(s, n, (t->latch & 0xff) | val << 8);
        }
        break;
    }
}

static const MemoryRegionOps stride_timer_ops = {
    .read = stride_timer_read,
    .write = stride_timer_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- the latches -------- */

static void stride_update_network(StrideState *s)
{
    if (s->network) {
        omninet_set_lines(s->network, s->output & OUT_NETWORK_RUN,
                          s->output & OUT_NETWORK_INT);
    }
}

static uint64_t stride_output_read(void *opaque, hwaddr addr, unsigned size)
{
    StrideState *s = opaque;

    return (addr & 3) == 1 ? s->output : 0xff;
}

static void stride_output_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    StrideState *s = opaque;

    switch (addr & 3) {
    case 1:
        s->output = val;
        if (!(val & OUT_TIMER_A_RUN)) {
            stride_set_irq4(s, IRQ4_TIMER_A, 0);
        }
        if (!(val & OUT_TIMER_B_RUN)) {
            stride_set_irq4(s, IRQ4_TIMER_B, 0);
        }
        stride_update_network(s);
        break;
    case 3:
        s->floppy_output = val;
        upd765_select(s->fdc, !(val & FLOPPY_NOT_SELECT0) ? 0 :
                              !(val & FLOPPY_NOT_SELECT1) ? 1 : -1);
        upd765_set_reset(s->fdc, val & FLOPPY_RESET);
        upd765_set_ready(s->fdc, val & FLOPPY_READY);
        upd765_set_tc(s->fdc, val & FLOPPY_TC);
        break;
    default:
        return;
    }
    stride_update_irq(s);
}

static const MemoryRegionOps stride_output_ops = {
    .read = stride_output_read,
    .write = stride_output_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static uint64_t stride_printer_read(void *opaque, hwaddr addr, unsigned size)
{
    StrideState *s = opaque;
    uint8_t val = 0xf8 | IN_NOT_PROTECTED;

    if ((addr & 7) != 7) {
        return 0xff;
    }
    if (upd765_irq_level(s->fdc)) {
        val |= IN_FLOPPY_INT;
    }
    if (upd765_write_protected(s->fdc)) {
        val &= ~IN_NOT_PROTECTED;
    }
    /* 300 turns a minute, and a hole of 4 ms */
    if (upd765_has_disk(s->fdc) && !(s->floppy_output & FLOPPY_MOTOR_OFF) &&
        qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) % 200 < 4) {
        val |= IN_INDEX;
    }
    return val;
}

static void stride_printer_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    StrideState *s = opaque;

    switch (addr & 7) {
    case 1:
        s->printer_data = val;
        break;
    case 5:
        s->printer_control = val;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps stride_printer_ops = {
    .read = stride_printer_read,
    .write = stride_printer_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- the RAM with a battery -------- */

#define TYPE_STRIDE_CMOS "stride-cmos"
OBJECT_DECLARE_SIMPLE_TYPE(StrideCMOSState, STRIDE_CMOS)

/*
 * The configuration is at the start.  The BIOS has its stack and variables
 * in the rest, so only a change of the configuration goes to the file at
 * once; the rest does so with it, and at the end.
 */
#define CMOS_CONFIG_SIZE    0x100

struct StrideCMOSState {
    SysBusDevice parent_obj;

    MemoryRegion ram;
    BlockBackend *blk;
    uint8_t *saved;             /* what the file has */
    QEMUTimer *timer;
    Notifier exit;
};

static void stride_cmos_save(StrideCMOSState *s)
{
    void *ram = memory_region_get_ram_ptr(&s->ram);

    if (memcmp(s->saved, ram, CMOS_SIZE)) {
        memcpy(s->saved, ram, CMOS_SIZE);
        if (blk_pwrite(s->blk, 0, CMOS_SIZE, s->saved, 0) < 0) {
            error_report("stride: cannot write the CMOS RAM image");
        }
    }
}

static void stride_cmos_check(void *opaque)
{
    StrideCMOSState *s = opaque;

    if (runstate_is_running() &&
        memcmp(s->saved, memory_region_get_ram_ptr(&s->ram),
               CMOS_CONFIG_SIZE)) {
        stride_cmos_save(s);
    }
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
}

static void stride_cmos_exit(Notifier *n, void *data)
{
    stride_cmos_save(container_of(n, StrideCMOSState, exit));
}

static void stride_cmos_realize(DeviceState *dev, Error **errp)
{
    StrideCMOSState *s = STRIDE_CMOS(dev);
    uint8_t *ram;

    if (!memory_region_init_ram(&s->ram, OBJECT(dev), "stride.cmos",
                                CMOS_SIZE, errp)) {
        return;
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->ram);
    if (!s->blk) {
        return;
    }
    ram = memory_region_get_ram_ptr(&s->ram);
    if (blk_getlength(s->blk) != CMOS_SIZE) {
        error_setg(errp, "the CMOS RAM image must have %" PRIu64 " bytes",
                   CMOS_SIZE);
        return;
    }
    if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                     BLK_PERM_ALL, errp) < 0) {
        return;
    }
    if (blk_pread(s->blk, 0, CMOS_SIZE, ram, 0) < 0) {
        error_setg(errp, "cannot read the CMOS RAM image");
        return;
    }
    s->saved = g_memdup2(ram, CMOS_SIZE);
    s->timer = timer_new_ms(QEMU_CLOCK_REALTIME, stride_cmos_check, s);
    timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000);
    s->exit.notify = stride_cmos_exit;
    qemu_add_exit_notifier(&s->exit);
}

static const Property stride_cmos_properties[] = {
    DEFINE_PROP_DRIVE("drive", StrideCMOSState, blk),
};

static void stride_cmos_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Stride 440 battery-backed RAM";
    dc->realize = stride_cmos_realize;
    dc->user_creatable = false;
    device_class_set_props(dc, stride_cmos_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

/* -------- the machine -------- */

static void stride_attach(DeviceState *dev, const char *prop,
                          BlockInterfaceType type, int unit)
{
    DriveInfo *dinfo = drive_get(type, type == IF_IDE ? unit / 2 : 0,
                                 type == IF_IDE ? unit % 2 : unit);

    if (dinfo) {
        qdev_prop_set_drive_err(dev, prop, blk_by_legacy_dinfo(dinfo),
                                &error_fatal);
    }
}

/* Both boards have the 68681 pins OP4 to OP7 on level 4 */
static void stride_add_duart(StrideState *s, int n, uint32_t offset)
{
    DeviceState *dev = qdev_new(TYPE_SCN2681);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    int port = 2 * n;
    int rx = n < 2 ? IRQ4_RX0 - port : IRQ4_RX4 - (port - 4);
    int tx = n < 2 ? IRQ4_TX0 - port : IRQ4_TX4 - (port - 4);

    s->duart[n] = SCN2681(dev);
    qdev_prop_set_uint8(dev, "reg-shift", 1);
    qdev_prop_set_chr(dev, "chrA", serial_hd(port));
    qdev_prop_set_chr(dev, "chrB", serial_hd(port + 1));
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, qemu_allocate_irq(stride_set_irq2, s, n));
    for (int i = 0; i < 2; i++) {
        qdev_connect_gpio_out_named(dev, "op", 4 + i,
            qemu_allocate_irq(stride_set_irq4, s, rx - i));
        qdev_connect_gpio_out_named(dev, "op", 6 + i,
            qemu_allocate_irq(stride_set_irq4, s, tx - i));
        /* clear to send, and carrier for a port that has a line */
        qemu_set_irq(qdev_get_gpio_in_named(dev, "ip", i), 0);
        qemu_set_irq(qdev_get_gpio_in_named(dev, "ip", 3 - i),
                     !serial_hd(port + i));
    }
    sysbus_mmio_map(sbd, 0, IO_BASE + offset);
}

static void stride_bus_reset(void *opaque, int n, int level)
{
    StrideState *s = opaque;

    if (level) {
        /* the devices on the boards, not the CPU */
        bus_cold_reset(sysbus_get_default());
        stride_update_network(s);
        s->mmu_control = 0;
        s->mmu_armed = false;
        tlb_flush(CPU(s->cpu));
    }
}

static void stride_reset(MachineState *machine, ResetType type)
{
    StrideState *s = STRIDE_MACHINE(machine);
    CPUState *cs = CPU(s->cpu);
    uint8_t *rom = memory_region_get_ram_ptr(&s->rom);

    s->mmu_control = 0;
    s->mmu_armed = false;
    s->output = 0;
    s->floppy_output = 0;
    for (int i = 0; i < ARRAY_SIZE(s->timer); i++) {
        s->timer[i].running = false;
    }
    timer_del(s->timer_a);
    timer_del(s->timer_b);
    qemu_devices_reset(type);
    cpu_reset(cs);
    s->irq4 &= ~(1u << IRQ4_TIMER_A | 1u << IRQ4_TIMER_B);
    stride_update_irq(s);
    tlb_flush(cs);
    queue_tb_flush(cs);

    /* the first bus cycles come from the ROM */
    s->cpu->env.aregs[7] = ldl_be_p(rom);
    s->cpu->env.pc = ldl_be_p(rom + 4);
}

static void stride_add_io(StrideState *s, MemoryRegion *mr, uint32_t offset,
                          const MemoryRegionOps *ops, const char *name)
{
    memory_region_init_io(mr, OBJECT(s), ops, s, name, IO_WINDOW);
    memory_region_add_subregion(get_system_memory(), IO_BASE + offset, mr);
}

static void stride_load_rom(StrideState *s, const char *name)
{
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    uint8_t *rom;
    int64_t size;

    memory_region_init_rom(&s->rom, NULL, "stride.rom", ROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(get_system_memory(), ROM_BASE, &s->rom);
    rom = memory_region_get_ram_ptr(&s->rom);
    size = path ? load_image_size(path, rom, ROM_SIZE) : -1;
    if (size == ROM_SIZE / 2) {
        /* the smaller chips are there twice */
        memcpy(rom + size, rom, size);
    } else if (size != ROM_SIZE && !qtest_enabled()) {
        error_report("stride: cannot load the boot ROM %s: 16 or 32 KB, the "
                     "even bytes from one chip and the odd ones from the "
                     "other", name);
        exit(1);
    }
}

static void stride_init(MachineState *machine)
{
    static const uint16_t duart_io[STRIDE_DUARTS] = {
        0x300, 0x340, 0x600, 0x640, 0x680
    };
    static const uint8_t wd_irq[STRIDE_WD_IRQS] = {
        [STRIDE_WD_IRQ_TAPE_READY] = IRQ4_TAPE_READY,
        [STRIDE_WD_IRQ_TAPE_EXCEPTION] = IRQ4_TAPE_EXCEPTION,
        [STRIDE_WD_IRQ_SEEK] = IRQ4_SEEK,
        [STRIDE_WD_IRQ_DONE] = IRQ4_DISK_DONE,
    };
    static const char * const hd[STRIDE_WD_DRIVES] = {
        "hd0", "hd1", "hd2", "hd3"
    };
    StrideState *s = STRIDE_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    SysBusDevice *sbd;
    DeviceState *dev;
    BlockBackend *tape;
    NICInfo *nd;

    if (machine->ram_size < 256 * KiB || machine->ram_size > RAM_MAX ||
        machine->ram_size % (128 * KiB)) {
        error_report("stride: the memory is 256 KB to 12 MB, in steps of "
                     "128 KB");
        exit(1);
    }

    s->cpu = M68K_CPU(cpu_create(machine->cpu_type));
    m68k_cpu_set_board_mmu(s->cpu, stride_translate, s);
    s->cpu->iack = stride_iack;
    s->cpu->iack_opaque = s;
    qdev_connect_gpio_out_named(DEVICE(s->cpu), "reset-out", 0,
                                qemu_allocate_irq(stride_bus_reset, s, 0));

    memory_region_add_subregion(sysmem, 0, machine->ram);
    stride_load_rom(s, machine->firmware ?: "stride440.rom");
    memory_region_init_io(&s->table, OBJECT(s), &stride_table_ops, s,
                          "stride.mmu-table", TABLE_WINDOW);
    memory_region_add_subregion(sysmem, TABLE_BASE, &s->table);
    stride_add_io(s, &s->printer_io, IO_PRINTER, &stride_printer_ops,
                  "stride.printer");
    stride_add_io(s, &s->output_io, IO_OUTPUT, &stride_output_ops,
                  "stride.output");
    stride_add_io(s, &s->timer_io, IO_TIMER, &stride_timer_ops,
                  "stride.timer");
    stride_add_io(s, &s->mmu_io, IO_MMU, &stride_mmu_ops, "stride.mmu");
    s->timer_a = timer_new_ns(QEMU_CLOCK_VIRTUAL, stride_timer_a, s);
    s->timer_b = timer_new_ns(QEMU_CLOCK_VIRTUAL, stride_timer_b, s);

    dev = qdev_new(TYPE_STRIDE_CMOS);
    stride_attach(dev, "drive", IF_MTD, 0);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, CMOS_BASE);

    dev = qdev_new(TYPE_MM58167);
    qdev_prop_set_uint8(dev, "reg-shift", 1);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, qemu_allocate_irq(stride_set_irq4, s,
                                                 IRQ4_CLOCK));
    sysbus_mmio_map(sbd, 0, IO_BASE + IO_CLOCK);

    dev = qdev_new(TYPE_UPD765);
    s->fdc = UPD765(dev);
    qdev_prop_set_uint8(dev, "reg-shift", 1);
    stride_attach(dev, "fd0", IF_FLOPPY, 0);
    stride_attach(dev, "fd1", IF_FLOPPY, 1);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, qemu_allocate_irq(stride_set_floppy_irq, s,
                                                 0));
    sysbus_mmio_map(sbd, 0, IO_BASE + IO_FLOPPY);

    for (int i = 0; i < STRIDE_DUARTS; i++) {
        stride_add_duart(s, i, duart_io[i]);
    }

    nd = qemu_find_nic_info(TYPE_OMNINET, true, NULL);
    if (nd) {
        dev = qdev_new(TYPE_OMNINET);
        s->network = OMNINET(dev);
        qdev_set_nic_properties(dev, nd);
        sbd = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_connect_irq(sbd, 0, qemu_allocate_irq(stride_set_irq4, s,
                                                     IRQ4_OMNINET));
        sysbus_mmio_map(sbd, 0, IO_BASE + IO_NETWORK);
    } else {
        stride_add_io(s, &s->network_io, IO_NETWORK, &stride_empty_ops,
                      "stride.network");
    }

    /* the disks: -hda to -hdd; the cartridge: -drive if=none,id=tape */
    dev = qdev_new(TYPE_STRIDE_WD);
    for (int i = 0; i < STRIDE_WD_DRIVES; i++) {
        stride_attach(dev, hd[i], IF_IDE, i);
    }
    tape = blk_by_name("tape");
    if (tape) {
        qdev_prop_set_drive_err(DEVICE(&STRIDE_WD(dev)->tape), "drive", tape,
                                &error_fatal);
    }
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    for (int i = 0; i < STRIDE_WD_IRQS; i++) {
        sysbus_connect_irq(sbd, i, qemu_allocate_irq(stride_set_irq4, s,
                                                     wd_irq[i]));
    }
    sysbus_mmio_map(sbd, 0, IO_BASE + IO_WINCHESTER);
    sysbus_mmio_map(sbd, 1, IO_BASE + IO_TAPE);
}

static int stride_post_load(void *opaque, int version_id)
{
    StrideState *s = opaque;

    s->user_flushed = false;
    tlb_flush(CPU(s->cpu));
    stride_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_stride_timer = {
    .name = "stride-timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(mode, StrideTimer),
        VMSTATE_UINT8(access, StrideTimer),
        VMSTATE_BOOL(low_written, StrideTimer),
        VMSTATE_BOOL(high_next, StrideTimer),
        VMSTATE_BOOL(latched, StrideTimer),
        VMSTATE_UINT16(preset, StrideTimer),
        VMSTATE_UINT16(latch, StrideTimer),
        VMSTATE_BOOL(running, StrideTimer),
        VMSTATE_INT64(start, StrideTimer),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_stride = {
    .name = "stride",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = stride_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(page, StrideState, 2 * STRIDE_PAGES),
        VMSTATE_UINT8(mmu_control, StrideState),
        VMSTATE_BOOL(mmu_armed, StrideState),
        VMSTATE_UINT8(output, StrideState),
        VMSTATE_UINT8(floppy_output, StrideState),
        VMSTATE_UINT8(printer_data, StrideState),
        VMSTATE_UINT8(printer_control, StrideState),
        VMSTATE_UINT32(irq4, StrideState),
        VMSTATE_UINT8(irq2, StrideState),
        VMSTATE_BOOL(floppy_irq, StrideState),
        VMSTATE_STRUCT_ARRAY(timer, StrideState, 3, 1, vmstate_stride_timer,
                             StrideTimer),
        VMSTATE_TIMER_PTR(timer_a, StrideState),
        VMSTATE_TIMER_PTR(timer_b, StrideState),
        VMSTATE_END_OF_LIST()
    }
};

static void stride_machine_init(MachineState *machine)
{
    stride_init(machine);
    vmstate_register(NULL, 0, &vmstate_stride, STRIDE_MACHINE(machine));
}

static void stride_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = {
        M68K_CPU_TYPE_NAME("m68010"),
        M68K_CPU_TYPE_NAME("m68000"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Stride 440";
    mc->init = stride_machine_init;
    mc->reset = stride_reset;
    mc->default_cpu_type = M68K_CPU_TYPE_NAME("m68010");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 4 * MiB;
    mc->default_ram_id = "stride.ram";
    mc->max_cpus = 1;
    mc->minimum_page_bits = STRIDE_PAGE_BITS;
    mc->block_default_type = IF_IDE;
    mc->default_nic = TYPE_OMNINET;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;
}

static const TypeInfo stride_types[] = {
    {
        .name = TYPE_STRIDE_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(StrideState),
        .class_init = stride_class_init,
    },
    {
        .name = TYPE_STRIDE_CMOS,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(StrideCMOSState),
        .class_init = stride_cmos_class_init,
    },
};

DEFINE_TYPES(stride_types)
