/*
 * OMRON LUNA-88K workstation
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The first LUNA-88K, with one MC88100 at 25 MHz and two MC88200. The board
 * has sockets for three more CPUs.
 *
 *   00000000  RAM, at most 64 MiB; after a reset the ROM, until the first
 *             write to the ROM's own address
 *   41000000  ROM, 256 KiB
 *   43000000  fuse ROM: the Ethernet address
 *   45000000  MK48T02 clock and NVRAM
 *   49000000  8255: DIP switches, and the line of the I/O processor
 *   4d000000  8255: LCD on the front, and power off
 *   51000000  uPD7201: channel A is the serial port, B keyboard and mouse
 *   61000000  a byte for a lock between CPUs
 *   63000000  acknowledge the clock interrupt
 *   65000000  interrupt mask and level, for each CPU
 *   69000000  software interrupt
 *   6d000000  reset
 *   71000000  128 KiB RAM for the CPU, the LANCE and the I/O processor
 *   b1000000  frame buffer
 *   c1000000  its palette
 *   e1000000  MB89352 SCSI
 *   f1000000  LANCE
 *   fff00000  the CMMUs, each at its ID
 *
 * Almost everything is also visible 16 MiB below. An 8 bit chip is in the
 * most significant byte of each longword.
 *
 * The HD647180 I/O processor, for the PC-9801 slots, sound and the parallel
 * port, is not here: the ROM warns about it and goes on.
 *
 * Written with MAME's luna_88k.cpp, which is Copyright (c) Patrick Mackinlay,
 * BSD-3-Clause, as the reference.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/cutils.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "exec/cpu-common.h"
#include "hw/char/upd7201.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/m88k/luna88k-fb.h"
#include "hw/m88k/mc88200.h"
#include "hw/net/news_lance.h"
#include "hw/scsi/mb89352.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/m88k/cpu.h"
#include "trace.h"

#define TYPE_LUNA88K_MACHINE MACHINE_TYPE_NAME("luna88k")
OBJECT_DECLARE_SIMPLE_TYPE(Luna88kState, LUNA88K_MACHINE)

#define ROM_SIZE        (256 * KiB)
#define SHARED_RAM      0x71000000
#define SHARED_RAM_SIZE (128 * KiB)
#define XP_PROGRAM      0xf3c3          /* di; jp */
#define RAM_SPACE       (64 * MiB)
#define MIRROR          0x02000000

#define CLOCK_PERIOD    (10 * SCALE_MS)

/*
 * The power goes off a millisecond after the line went down. A write of the
 * mode register also clears the line for a moment: give a slow host time.
 */
#define POWER_OFF_DELAY (100 * SCALE_MS)

#define FUSE_BYTES      128

enum {
    IRQ_SOFT = 1, IRQ_SCSI = 3, IRQ_LANCE = 4, IRQ_SIO = 5, IRQ_CLOCK = 6,
};

/* DIP switch 1; a switch that is up is 1 */
#define SW1_AUTOBOOT    0x80
#define SW1_GRAPHICS    0x40
#define SW1_UNUSED      0x3e
#define SW1_NORMAL      0x01            /* no long self-test */

/* Port C of PIO0 */
#define PIO0C_IRQ_EN    0x14            /* interrupts of the I/O processor */
#define PIO0C_PARITY    0x40
#define PIO0C_XP_RESET  0x80

/* Port C of PIO1 */
#define PIO1C_XP_IDLE   0x02
#define PIO1C_POWER     0x10
#define PIO1C_LCD       0xe0
#define PIO1C_OPEN      0x0d

/* The registers of an 8 bit chip, which are 4 bytes apart on the bus */
typedef struct Luna88kLane {
    MemoryRegion io;
    MemoryRegion *chip;
    uint32_t mask;
} Luna88kLane;

struct Luna88kState {
    MachineState parent_obj;

    M88KCPU cpu;
    MC88200State cmmu_code, cmmu_data;
    DeviceState *sio, *spc, *lance, *rtc, *fb;

    MemoryRegion open_bus[8];
    MemoryRegion rom, rom_low, rom_mirror;
    MemoryRegion fuse, fuse_mirror;
    MemoryRegion pio[2], tas, clock, intc, softint, softint_clr, reset;
    MemoryRegion lance_io, shared_mirror, palette_mirror;
    Luna88kLane sio_lane, spc_lane, rtc_lane;

    qemu_irq cpu_irq;
    uint8_t irq_active;         /* a bit for each level */
    uint8_t irq_mask;           /* the same */

    QEMUTimer *clock_timer;
    int64_t clock_next;
    QEMUTimer *power_timer;

    bool rom_at_0;              /* since the reset */
    uint8_t tas_val;
    uint8_t pio_ctl[2];
    uint8_t pio_c[2];

    /* properties */
    bool autoboot;
    bool serial_console;
    uint8_t sw2;
    uint8_t planes;
};

/* -------- interrupts -------- */

static void luna88k_irq_update(Luna88kState *s)
{
    int level = !!(s->irq_active & s->irq_mask);

    trace_luna88k_irq(s->irq_active, s->irq_mask, level);
    qemu_set_irq(s->cpu_irq, level);
}

static void luna88k_set_irq(void *opaque, int n, int level)
{
    Luna88kState *s = opaque;

    s->irq_active = deposit32(s->irq_active, n, 1, !!level);
    luna88k_irq_update(s);
}

/* One register for each CPU. Of those, only the first is here. */
/* The part of a register of 32 bits which an access of fewer bytes reads */
static uint32_t luna88k_lanes(uint32_t val, hwaddr addr, unsigned size)
{
    return extract32(val, (4 - size - (addr & 3)) * 8, size * 8);
}

static uint64_t luna88k_intc_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna88kState *s = opaque;
    uint32_t on = s->irq_active & s->irq_mask;

    if (addr > 3) {
        return 0;
    }
    return luna88k_lanes((on ? 31 - clz32(on) : 0) << 29 |
                         extract32(s->irq_mask, 1, 6) << 18, addr, size);
}

static void luna88k_intc_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    Luna88kState *s = opaque;

    if (!addr) {
        s->irq_mask = extract32(val << (4 - size) * 8, 26, 6) << 1;
        luna88k_irq_update(s);
    }
}

static uint64_t luna88k_softint_read(void *opaque, hwaddr addr, unsigned size)
{
    if (!addr) {
        luna88k_set_irq(opaque, IRQ_SOFT, 0);
    }
    return 0xffffffff;
}

static void luna88k_softint_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size)
{
    if (!addr) {
        luna88k_set_irq(opaque, IRQ_SOFT, 1);
    }
}

static void luna88k_ignore_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
}

static uint64_t luna88k_clock_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna88kState *s = opaque;

    return luna88k_lanes(s->irq_active & (1 << IRQ_CLOCK) ? 0xffffffff
                                                          : 0x7fffffff,
                         addr, size);
}

static void luna88k_clock_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    if (!addr) {
        luna88k_set_irq(opaque, IRQ_CLOCK, 0);
    }
}

static void luna88k_clock_tick(void *opaque)
{
    Luna88kState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    luna88k_set_irq(s, IRQ_CLOCK, 1);
    s->clock_next += CLOCK_PERIOD;
    if (s->clock_next < now) {
        /* The host was away: ticks are lost, not sent in a burst */
        s->clock_next = now + CLOCK_PERIOD;
    }
    timer_mod(s->clock_timer, s->clock_next);
}

static void luna88k_reset_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    /* The registers before this one reset a single CPU */
    if (addr == 0x10) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static uint64_t luna88k_open_read(void *opaque, hwaddr addr, unsigned size)
{
    MemoryRegion *mr = opaque;

    trace_luna88k_open_bus("read", mr->addr + addr);
    return 0xffffffff;
}

static void luna88k_open_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    MemoryRegion *mr = opaque;

    trace_luna88k_open_bus("write", mr->addr + addr);
}

#define LUNA88K_REG_OPS(name, rd, wr)                   \
    static const MemoryRegionOps luna88k_##name = {     \
        .read = rd,                                     \
        .write = wr,                                    \
        .endianness = DEVICE_BIG_ENDIAN,                \
        .impl.min_access_size = 1,                      \
        .impl.max_access_size = 4,                      \
    }

LUNA88K_REG_OPS(intc_ops, luna88k_intc_read, luna88k_intc_write);
LUNA88K_REG_OPS(softint_ops, luna88k_softint_read, luna88k_softint_write);
LUNA88K_REG_OPS(softint_clr_ops, luna88k_softint_read, luna88k_ignore_write);
LUNA88K_REG_OPS(clock_ops, luna88k_clock_read, luna88k_clock_write);
LUNA88K_REG_OPS(reset_ops, luna88k_open_read, luna88k_reset_write);
LUNA88K_REG_OPS(open_ops, luna88k_open_read, luna88k_open_write);

/* -------- 8 bit chips -------- */

static uint64_t luna88k_lane_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna88kLane *lane = opaque;
    uint64_t val = 0xff;

    if (addr & 3) {
        return 0xff;
    }
    memory_region_dispatch_read(lane->chip, (addr >> 2) & lane->mask, &val,
                                MO_8, MEMTXATTRS_UNSPECIFIED);
    return val & 0xff;
}

static void luna88k_lane_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    Luna88kLane *lane = opaque;

    if (!(addr & 3)) {
        memory_region_dispatch_write(lane->chip, (addr >> 2) & lane->mask,
                                     val & 0xff, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
    }
}

#define LUNA88K_BYTE_OPS(name, rd, wr)                  \
    static const MemoryRegionOps luna88k_##name = {     \
        .read = rd,                                     \
        .write = wr,                                    \
        .endianness = DEVICE_BIG_ENDIAN,                \
        .valid.min_access_size = 1,                     \
        .valid.max_access_size = 4,                     \
        .impl.min_access_size = 1,                      \
        .impl.max_access_size = 1,                      \
    }

LUNA88K_BYTE_OPS(lane_ops, luna88k_lane_read, luna88k_lane_write);

static void luna88k_lane_init(Luna88kState *s, Luna88kLane *lane,
                              DeviceState *dev, const char *name, hwaddr addr,
                              unsigned regs)
{
    lane->chip = sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0);
    lane->mask = regs - 1;
    memory_region_init_io(&lane->io, OBJECT(s), &luna88k_lane_ops, lane, name,
                          MIRROR);
    memory_region_add_subregion(get_system_memory(), addr, &lane->io);
}

static uint64_t luna88k_tas_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna88kState *s = opaque;

    return addr & 3 ? 0xff : s->tas_val;
}

static void luna88k_tas_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Luna88kState *s = opaque;

    if (!(addr & 3)) {
        s->tas_val = val;
    }
}

LUNA88K_BYTE_OPS(tas_ops, luna88k_tas_read, luna88k_tas_write);

/* -------- the two 8255 -------- */

static void luna88k_set_pio1_c(Luna88kState *s, uint8_t val)
{
    uint8_t old = s->pio_c[1];

    s->pio_c[1] = val;
    if (val & PIO1C_POWER) {
        timer_del(s->power_timer);
    } else if (old & PIO1C_POWER) {
        timer_mod(s->power_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + POWER_OFF_DELAY);
    }
}

static void luna88k_power_off(void *opaque)
{
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
}

static uint8_t luna88k_sw1(Luna88kState *s)
{
    return SW1_UNUSED | SW1_NORMAL | (s->autoboot ? SW1_AUTOBOOT : 0) |
           (s->serial_console || !MACHINE(s)->enable_graphics
            ? 0 : SW1_GRAPHICS);
}

static uint8_t luna88k_pio_read(Luna88kState *s, int n, int port)
{
    switch (n * 4 + port) {
    case 0:
        return luna88k_sw1(s);
    case 1:
        return s->sw2;
    case 2:
        return s->pio_c[0] & (PIO0C_XP_RESET | PIO0C_PARITY | PIO0C_IRQ_EN);
    case 4:
        return 0;               /* the LCD is never busy */
    case 6:
        return (s->pio_c[1] & (PIO1C_LCD | PIO1C_POWER)) | PIO1C_XP_IDLE |
               PIO1C_OPEN;
    case 3:
    case 7:
        return s->pio_ctl[n];
    }
    return 0xff;
}

/*
 * The ROM loads a program for the I/O processor to the shared RAM, and starts
 * it. To say that it runs, the program puts 0 over its first word. Without that
 * answer the ROM does not boot on its own, so give it; nothing else of the
 * I/O processor is here.
 */
static void luna88k_xp_start(Luna88kState *s)
{
    AddressSpace *as = &address_space_memory;
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;

    if (s->autoboot &&
        address_space_lduw_be(as, SHARED_RAM, attrs, NULL) == XP_PROGRAM) {
        address_space_stw_be(as, SHARED_RAM, 0, attrs, NULL);
    }
}

static void luna88k_pio_write(Luna88kState *s, int n, int port, uint8_t val)
{
    uint8_t c = s->pio_c[n];

    trace_luna88k_pio_write(n, port, val);
    switch (port) {
    case 2:
        c = val;
        break;
    case 3:
        if (val & 0x80) {
            /* Setting the mode clears the outputs */
            s->pio_ctl[n] = val;
            c = 0;
        } else {
            c = deposit32(c, extract32(val, 1, 3), 1, val & 1);
        }
        break;
    default:
        return;
    }
    if (n) {
        luna88k_set_pio1_c(s, c);
    } else {
        bool start = s->pio_c[0] & ~c & PIO0C_XP_RESET;

        s->pio_c[0] = c;
        if (start) {
            luna88k_xp_start(s);
        }
    }
}

#define LUNA88K_PIO(n)                                                  \
static uint64_t luna88k_pio##n##_read(void *opaque, hwaddr addr,        \
                                      unsigned size)                    \
{                                                                       \
    return addr & 3 ? 0xff                                              \
                    : luna88k_pio_read(opaque, n, extract32(addr, 2, 2)); \
}                                                                       \
static void luna88k_pio##n##_write(void *opaque, hwaddr addr,           \
                                   uint64_t val, unsigned size)         \
{                                                                       \
    if (!(addr & 3)) {                                                  \
        luna88k_pio_write(opaque, n, extract32(addr, 2, 2), val);       \
    }                                                                   \
}                                                                       \
LUNA88K_BYTE_OPS(pio##n##_ops, luna88k_pio##n##_read, luna88k_pio##n##_write)

LUNA88K_PIO(0);
LUNA88K_PIO(1);

/* -------- Ethernet -------- */

/* RDP and RAP are in the upper halves of two longwords */
static uint64_t luna88k_lance_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna88kState *s = opaque;
    uint64_t val = 0xffff;

    if (!(addr & 2)) {
        memory_region_dispatch_read(
            sysbus_mmio_get_region(SYS_BUS_DEVICE(s->lance), 0),
            (addr & 4) >> 1, &val, MO_BE | MO_16, MEMTXATTRS_UNSPECIFIED);
    }
    return val;
}

static void luna88k_lance_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    Luna88kState *s = opaque;

    if (!(addr & 2)) {
        memory_region_dispatch_write(
            sysbus_mmio_get_region(SYS_BUS_DEVICE(s->lance), 0),
            (addr & 4) >> 1, val, MO_BE | MO_16, MEMTXATTRS_UNSPECIFIED);
    }
}

static const MemoryRegionOps luna88k_lance_ops = {
    .read = luna88k_lance_read,
    .write = luna88k_lance_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl.min_access_size = 2,
    .impl.max_access_size = 2,
};

/*
 * The fuse ROM has a text with the Ethernet address, and then zeros up to a
 * byte that makes the exclusive or of all of them zero. Each byte is in two
 * longwords, in bits 31 to 28: first the upper half of it.
 */
static void luna88k_make_fuse_rom(Luna88kState *s)
{
    const uint8_t *mac = news_lance_mac(NEWS_LANCE(s->lance));
    uint32_t *rom = memory_region_get_ram_ptr(&s->fuse);
    uint8_t text[FUSE_BYTES] = { };
    uint8_t sum = 0;

    snprintf((char *)text, sizeof(text), "ENADDR=%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    for (int i = 0; i < FUSE_BYTES - 1; i++) {
        sum ^= text[i];
    }
    text[FUSE_BYTES - 1] = sum;

    for (int i = 0; i < FUSE_BYTES; i++) {
        rom[i * 2] = cpu_to_be32((text[i] & 0xf0) << 24 | 0x0fffffff);
        rom[i * 2 + 1] = cpu_to_be32((uint32_t)text[i] << 28 | 0x0fffffff);
    }
}

/* -------- ROM -------- */

static uint64_t luna88k_rom_read(void *opaque, hwaddr addr, unsigned size)
{
    g_assert_not_reached();
}

static void luna88k_map_rom_low(Luna88kState *s, bool on)
{
    s->rom_at_0 = on;
    memory_region_set_enabled(&s->rom_low, on);
}

/* The first write to the ROM puts the RAM at address 0 */
static void luna88k_rom_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Luna88kState *s = opaque;

    luna88k_map_rom_low(s, false);
}

static const MemoryRegionOps luna88k_rom_ops = {
    .read = luna88k_rom_read,
    .write = luna88k_rom_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* Version 1.22 of the monitor, as the two chips were read */
static const char * const rom_chips[] = { "l122hi.ic92", "l122lo.ic102" };

static void luna88k_load_rom(Luna88kState *s)
{
    uint8_t *rom = memory_region_get_ram_ptr(&s->rom);
    const char *firmware = MACHINE(s)->firmware;

    memset(rom, 0xff, ROM_SIZE);

    if (firmware) {
        g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, firmware);

        if (!path || load_image_size(path, rom, ROM_SIZE) <= 0) {
            error_report("could not load the ROM '%s'", firmware);
            exit(1);
        }
        return;
    }

    /* Each chip has one half of the longwords, with the bytes swapped */
    for (int chip = 0; chip < ARRAY_SIZE(rom_chips); chip++) {
        g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS,
                                               rom_chips[chip]);
        g_autofree uint8_t *buf = g_malloc(ROM_SIZE / 2);

        if (!path || load_image_size(path, buf, ROM_SIZE / 2) !=
                     ROM_SIZE / 2) {
            if (qtest_enabled()) {
                return;
            }
            error_report("could not load the ROM: it needs the files %s and "
                         "%s (see -L), or one file with -bios", rom_chips[0],
                         rom_chips[1]);
            exit(1);
        }
        for (int i = 0; i < ROM_SIZE / 2; i++) {
            rom[(i / 2) * 4 + chip * 2 + (i & 1)] = buf[i ^ 1];
        }
    }
}

/* -------- machine -------- */

static void luna88k_machine_reset(MachineState *machine, ResetType type)
{
    Luna88kState *s = LUNA88K_MACHINE(machine);

    luna88k_map_rom_low(s, true);
    qemu_devices_reset(type);

    s->irq_active &= ~(1 << IRQ_SOFT | 1 << IRQ_CLOCK);
    s->irq_mask = 0;
    s->tas_val = 0;
    for (int i = 0; i < 2; i++) {
        s->pio_ctl[i] = 0x9b;           /* all are inputs */
        s->pio_c[i] = 0;
    }
    timer_del(s->power_timer);
    s->clock_next = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CLOCK_PERIOD;
    timer_mod(s->clock_timer, s->clock_next);
    luna88k_irq_update(s);

    cpu_reset(CPU(&s->cpu));
}

static void luna88k_io(Luna88kState *s, MemoryRegion *mr,
                       const MemoryRegionOps *ops, const char *name,
                       hwaddr addr, uint64_t size)
{
    memory_region_init_io(mr, OBJECT(s), ops, s, name, size);
    memory_region_add_subregion(get_system_memory(), addr, mr);
}

static void luna88k_alias(Luna88kState *s, MemoryRegion *mr,
                          MemoryRegion *orig, const char *name, hwaddr addr)
{
    memory_region_init_alias(mr, OBJECT(s), name, orig, 0,
                             memory_region_size(orig));
    memory_region_add_subregion(get_system_memory(), addr, mr);
}

/*
 * Where nothing answers, either the board ends the access and the data lines
 * are high, or there is a bus error.
 */
static void luna88k_init_open_bus(Luna88kState *s)
{
    static const struct {
        hwaddr addr;
        uint64_t size;
    } range[] = {
        { 0x00000000, 0x04000000 },
        { 0x40000000, 0x40000000 },
        { 0xa1000000, 0x01000000 },
        { 0xb1000000, 0x01000000 },
        { 0xc1000000, 0x01000000 },
        { 0xd1000000, 0x01000000 },
        { 0xe0000000, 0x1f000000 },
        { 0xff000000, 0x01000000 },
    };

    QEMU_BUILD_BUG_ON(ARRAY_SIZE(range) != ARRAY_SIZE(s->open_bus));
    for (int i = 0; i < ARRAY_SIZE(range); i++) {
        memory_region_init_io(&s->open_bus[i], OBJECT(s), &luna88k_open_ops,
                              &s->open_bus[i], "luna88k.open-bus",
                              range[i].size);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            range[i].addr, &s->open_bus[i],
                                            -1);
    }
}

static void luna88k_init_cpu(Luna88kState *s)
{
    static const struct {
        const char *name;
        uint8_t id;
    } cmmu[] = { { "cmmu-code", 7 }, { "cmmu-data", 6 } };
    MC88200State *state[] = { &s->cmmu_code, &s->cmmu_data };

    object_initialize_child(OBJECT(s), "cpu", &s->cpu,
                            MACHINE(s)->cpu_type);
    s->cpu.cmmu_code = &s->cmmu_code;
    s->cpu.cmmu_data = &s->cmmu_data;

    for (int i = 0; i < ARRAY_SIZE(cmmu); i++) {
        object_initialize_child(OBJECT(s), cmmu[i].name, state[i],
                                TYPE_MC88200);
        qdev_prop_set_uint8(DEVICE(state[i]), "id", cmmu[i].id);
    }
    mc88200_set_cpu(&s->cmmu_code, CPU(&s->cpu), 1 << MMU_CODE_USER_IDX,
                    1 << MMU_CODE_SUPER_IDX);
    mc88200_set_cpu(&s->cmmu_data, CPU(&s->cpu), 1 << MMU_DATA_USER_IDX,
                    1 << MMU_DATA_SUPER_IDX);

    qdev_realize(DEVICE(&s->cpu), NULL, &error_fatal);
    sysbus_realize(SYS_BUS_DEVICE(&s->cmmu_code), &error_fatal);
    sysbus_realize(SYS_BUS_DEVICE(&s->cmmu_data), &error_fatal);
    s->cpu_irq = qdev_get_gpio_in(DEVICE(&s->cpu), 0);
}

static int luna88k_post_load(void *opaque, int version_id)
{
    Luna88kState *s = opaque;

    luna88k_map_rom_low(s, s->rom_at_0);
    luna88k_irq_update(s);
    return 0;
}

static const VMStateDescription vmstate_luna88k = {
    .name = "luna88k",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = luna88k_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(irq_active, Luna88kState),
        VMSTATE_UINT8(irq_mask, Luna88kState),
        VMSTATE_TIMER_PTR(clock_timer, Luna88kState),
        VMSTATE_INT64(clock_next, Luna88kState),
        VMSTATE_TIMER_PTR(power_timer, Luna88kState),
        VMSTATE_UINT8(tas_val, Luna88kState),
        VMSTATE_UINT8_ARRAY(pio_ctl, Luna88kState, 2),
        VMSTATE_UINT8_ARRAY(pio_c, Luna88kState, 2),
        VMSTATE_BOOL(rom_at_0, Luna88kState),
        VMSTATE_END_OF_LIST()
    }
};

static void luna88k_init(MachineState *machine)
{
    Luna88kState *s = LUNA88K_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    qemu_irq *irq = qemu_allocate_irqs(luna88k_set_irq, s, 8);
    SysBusDevice *sbd;
    DriveInfo *dinfo;

    if (machine->ram_size > RAM_SPACE ||
        !QEMU_IS_ALIGNED(machine->ram_size, 1 * MiB)) {
        error_report("the LUNA-88K has at most 64 MiB of RAM");
        exit(1);
    }

    s->clock_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, luna88k_clock_tick, s);
    s->power_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, luna88k_power_off, s);

    luna88k_init_cpu(s);

    /* Memories */
    luna88k_init_open_bus(s);
    memory_region_add_subregion(sysmem, 0, machine->ram);

    memory_region_init_rom_device(&s->rom, NULL, &luna88k_rom_ops, s,
                                  "luna88k.rom", ROM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, 0x41000000, &s->rom);
    luna88k_alias(s, &s->rom_mirror, &s->rom, "luna88k.rom-mirror",
                  0x40000000);
    memory_region_init_alias(&s->rom_low, OBJECT(s), "luna88k.rom-low",
                             &s->rom, 0, ROM_SIZE);
    memory_region_add_subregion_overlap(sysmem, 0, &s->rom_low, 1);
    luna88k_load_rom(s);

    /* Registers of the board */
    luna88k_io(s, &s->pio[0], &luna88k_pio0_ops, "luna88k.pio0", 0x48000000,
               MIRROR);
    luna88k_io(s, &s->pio[1], &luna88k_pio1_ops, "luna88k.pio1", 0x4c000000,
               MIRROR);
    luna88k_io(s, &s->tas, &luna88k_tas_ops, "luna88k.tas", 0x60000000,
               MIRROR);
    luna88k_io(s, &s->clock, &luna88k_clock_ops, "luna88k.clock", 0x63000000,
               0x10);
    luna88k_io(s, &s->intc, &luna88k_intc_ops, "luna88k.intc", 0x65000000,
               0x10);
    luna88k_io(s, &s->softint, &luna88k_softint_ops, "luna88k.softint",
               0x69000000, 0x10);
    luna88k_io(s, &s->softint_clr, &luna88k_softint_clr_ops,
               "luna88k.softint-clear", 0x6b000000, 0x10);
    memory_region_init_io(&s->reset, OBJECT(s), &luna88k_reset_ops, &s->reset,
                          "luna88k.reset", 0x14);
    memory_region_add_subregion(sysmem, 0x6d000000, &s->reset);

    /* Clock and NVRAM */
    s->rtc = qdev_new("sysbus-m48t02");
    qdev_prop_set_int32(s->rtc, "base-year", 1970);
    dinfo = drive_get(IF_MTD, 0, 0);
    if (dinfo) {
        qdev_prop_set_drive_err(s->rtc, "drive", blk_by_legacy_dinfo(dinfo),
                                &error_fatal);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->rtc), &error_fatal);
    luna88k_lane_init(s, &s->rtc_lane, s->rtc, "luna88k.rtc", 0x44000000,
                      2 * KiB);

    /* Serial port, and the keyboard with the mouse */
    s->sio = qdev_new(TYPE_UPD7201);
    qdev_prop_set_chr(s->sio, "chrA", serial_hd(0));
    qdev_prop_set_chr(s->sio, "chrB",
                      qemu_chr_new("luna-kbd", "luna-kbd", NULL));
    sbd = SYS_BUS_DEVICE(s->sio);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, irq[IRQ_SIO]);
    luna88k_lane_init(s, &s->sio_lane, s->sio, "luna88k.sio", 0x50000000, 4);

    /* SCSI */
    s->spc = qdev_new(TYPE_MB89352);
    sbd = SYS_BUS_DEVICE(s->spc);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, irq[IRQ_SCSI]);
    scsi_bus_legacy_handle_cmdline(&MB89352(s->spc)->bus);
    luna88k_lane_init(s, &s->spc_lane, s->spc, "luna88k.spc", 0xe0000000, 16);

    /* Ethernet, with the RAM that the I/O processor also has */
    s->lance = qdev_new(TYPE_NEWS_LANCE);
    qdev_prop_set_uint32(s->lance, "ram-size", SHARED_RAM_SIZE);
    qemu_configure_nic_device(s->lance, true, "lance");
    sbd = SYS_BUS_DEVICE(s->lance);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, irq[IRQ_LANCE]);
    luna88k_io(s, &s->lance_io, &luna88k_lance_ops, "luna88k.lance",
               0xf0000000, MIRROR);
    sysbus_mmio_map(sbd, 1, SHARED_RAM);
    luna88k_alias(s, &s->shared_mirror, sysbus_mmio_get_region(sbd, 1),
                  "luna88k.shared-mirror", 0x70000000);

    memory_region_init_rom(&s->fuse, NULL, "luna88k.fuse-rom",
                           FUSE_BYTES * 8, &error_fatal);
    memory_region_add_subregion(sysmem, 0x43000000, &s->fuse);
    luna88k_alias(s, &s->fuse_mirror, &s->fuse, "luna88k.fuse-mirror",
                  0x42000000);
    luna88k_make_fuse_rom(s);

    /* The screen */
    s->fb = qdev_new(TYPE_LUNA88K_FB);
    qdev_prop_set_uint8(s->fb, "planes", s->planes);
    sbd = SYS_BUS_DEVICE(s->fb);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0xb1000000);
    sysbus_mmio_map(sbd, 1, 0xc1000000);
    luna88k_alias(s, &s->palette_mirror, sysbus_mmio_get_region(sbd, 1),
                  "luna88k.palette-mirror", 0xc1100000);

    vmstate_register(NULL, 0, &vmstate_luna88k, s);
}

static bool luna88k_get_autoboot(Object *obj, Error **errp)
{
    return LUNA88K_MACHINE(obj)->autoboot;
}

static void luna88k_set_autoboot(Object *obj, bool on, Error **errp)
{
    LUNA88K_MACHINE(obj)->autoboot = on;
}

static bool luna88k_get_serial_console(Object *obj, Error **errp)
{
    return LUNA88K_MACHINE(obj)->serial_console;
}

static void luna88k_set_serial_console(Object *obj, bool on, Error **errp)
{
    LUNA88K_MACHINE(obj)->serial_console = on;
}

static void luna88k_instance_init(Object *obj)
{
    Luna88kState *s = LUNA88K_MACHINE(obj);

    s->autoboot = true;
    s->planes = 1;
    object_property_add_uint8_ptr(obj, "planes", &s->planes,
                                  OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "planes",
                                    "Planes of the frame buffer: 1, 4 or 8");
    object_property_add_uint8_ptr(obj, "dipsw2", &s->sw2,
                                  OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "dipsw2",
                                    "DIP switch 2, for the operating system");
}

/* The ROM sets the block size of a disk before it reads the boot program */
static GlobalProperty luna88k_disk_props[] = {
    { "scsi-hd", "quirk_mode_page_set_block_size", "on" },
    { "scsi-cd", "quirk_mode_page_set_block_size", "on" },
};

static void luna88k_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "OMRON LUNA-88K (MC88100)";
    mc->init = luna88k_init;
    mc->reset = luna88k_machine_reset;
    mc->default_cpu_type = M88K_CPU_TYPE_NAME("mc88100");
    mc->default_ram_id = "luna88k.ram";
    mc->default_ram_size = 64 * MiB;
    mc->default_nic = TYPE_NEWS_LANCE;
    mc->block_default_type = IF_SCSI;
    mc->no_parallel = 1;
    mc->no_cdrom = 1;
    mc->no_floppy = 1;
    mc->is_default = true;
    compat_props_add(mc->compat_props, luna88k_disk_props,
                     G_N_ELEMENTS(luna88k_disk_props));

    object_class_property_add_bool(oc, "autoboot", luna88k_get_autoboot,
                                   luna88k_set_autoboot);
    object_class_property_set_description(oc, "autoboot",
        "DIP switch 1-1: start the operating system without a question");
    object_class_property_add_bool(oc, "serial-console",
                                   luna88k_get_serial_console,
                                   luna88k_set_serial_console);
    object_class_property_set_description(oc, "serial-console",
        "DIP switch 1-2: the console is the first serial port, as with "
        "-nographic, not the screen");
}

static const TypeInfo luna88k_types[] = {
    {
        .name = TYPE_LUNA88K_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(Luna88kState),
        .instance_init = luna88k_instance_init,
        .class_init = luna88k_class_init,
    },
};

DEFINE_TYPES(luna88k_types)
