/*
 * OMRON LUNA-68K workstation (1989)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A 68030 at 25 MHz on a VME bus, with an I/O controller (luna68k-ioc.c), a
 * graphics board (luna68k-gpu.c) and a communications board (luna68k-cmc.c)
 * that have a 680x0 and firmware of their own.  The real firmware of all four
 * runs here.
 *
 *   00000000  RAM
 *   20200000  the CMC's shared RAM, 30000810 its registers
 *   20280000  the IOC's shared RAM, 30000800 its registers
 *   30000ba0  board number: below 40 UniOS swaps in pages of another size
 *   40000000  boot ROM, 128 KiB, and again at 41000000
 *   50000000  uPD7201: two serial ports, in the even bytes (level 6)
 *   58000000  DS1287 clock and NVRAM, its registers in the even bytes
 *   60000000  Am9513 timer: counter 1 is level 7, 2 is level 5
 *   70000000  DIP switches
 *   78000000  write: LEDs, and level 1 in bit 21 for the soft interrupts of
 *             the kernel; read: causes of a bus error
 *   e0000000  the graphics board
 *
 * Bit 21 of the LED register is the request of level 1, until the program
 * clears it.  Bit 24 is the RUN LED: to turn it off is the power off.
 *
 * ROMs, in the -L directories, under the names of MAME's sets:
 * 0283__ac__8117__1.05.ic88, 8145__h__3.24.ic108, 8145__l__3.24.ic100,
 * 8112_v1_1.ic54, jaw-2500__rom0__v1.21.rom0 and jaw-2500__rom1__v1.21.rom1.
 *
 * Written from MAME's luna_68k.cpp, which is Copyright (c) Patrick
 * Mackinlay and Olivier Galibert, BSD-3-Clause.
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/char/upd7201.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/isa/isa.h"
#include "hw/m68k/luna68k.h"
#include "hw/rtc/mc146818rtc.h"
#include "hw/timer/am9513.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "system/address-spaces.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "trace.h"

#define ROM_BASE            0x40000000
#define ROM_MIRROR          0x41000000
#define ROM_SIZE            (128 * KiB)
#define ROM_DELAY_LOOP      0x80
#define ROM_MAC             0x1ffd8     /* "ENADDR", the digits, a checksum */

#define TURN_NS             (2 * SCALE_MS)
#define SIO_BASE            0x50000000
#define RTC_BASE            0x58000000
#define STC_BASE            0x60000000
#define DIP_BASE            0x70000000
#define LED_BASE            0x78000000

#define DIP_AUTOBOOT        0x01
#define DIP_CONSOLE_SCREEN  0x02
#define DIP_UNKNOWN_5       0x20
#define DIP_NO_DIAG         0x80

#define LED_SOFT_IRQ        (1u << 21)
#define LED_RUN_OFF         (1u << 24)

#define STATUS_NO_PARITY    0x00000002

#define RTC_SIZE            64
#define RTC_RAM             14      /* behind the clock's registers */
#define RTC_BOOT_SIZE       32      /* the boot ROM's part, then its XOR */

/* the request lines to the CPU */
enum {
    /* level 4, the first one wins, in the order of LUNA_IOC_IRQ_* */
    LIRQ_IOC,
    LIRQ_VIDEO = LIRQ_IOC + LUNA_IOC_IRQS,
    LIRQ_CMC,
    LIRQ_TIMER1, LIRQ_TIMER2, LIRQ_SOFT, LIRQ_SIO,
    LIRQ_COUNT
};

#define LIRQ_LEVEL4         ((1u << LIRQ_TIMER1) - 1)
#define CMC_VECTOR          0x42

#define TYPE_LUNA68K_MACHINE MACHINE_TYPE_NAME("luna68k")
OBJECT_DECLARE_SIMPLE_TYPE(Luna68kState, LUNA68K_MACHINE)

struct Luna68kState {
    MachineState parent_obj;

    CPUClusterState cluster;
    M68kCPU *cpu;
    MemoryRegion open;
    MemoryRegion rom;
    MemoryRegion rom_mirror;
    MemoryRegion rtc_io;
    MemoryRegion dip_io;
    MemoryRegion led_io;
    MemoryRegion board_io;
    MemoryRegion isa_mem;
    MemoryRegion isa_io;
    MC146818RtcState *rtc;
    Luna68kIOCState *ioc;
    uint8_t *gpu_nvram;
    qemu_irq *irq;
    Notifier exit;
    char *nvram_file;

    uint32_t lines;
    uint32_t levels;            /* of the timer's outputs, to see the edges */
    uint32_t leds;
    uint8_t video_vector;

    bool autoboot;
    bool diag;
    bool serial_console;
};

/* -------- what all four CPUs need -------- */

M68kCPU *luna68k_cpu_new(Object *owner, CPUClusterState *cluster, int id,
                         const char *type, MemoryRegion *memory)
{
    Object *cpu;

    object_initialize_child(owner, "cpu-cluster", cluster, TYPE_CPU_CLUSTER);
    qdev_prop_set_uint32(DEVICE(cluster), "cluster-id", id);
    cpu = object_new(type);
    object_property_add_child(OBJECT(cluster), "cpu", cpu);
    object_property_set_link(cpu, "memory", OBJECT(memory), &error_abort);
    qdev_realize_and_unref(DEVICE(cpu), NULL, &error_fatal);
    qdev_realize(DEVICE(cluster), NULL, &error_fatal);
    return M68K_CPU(cpu);
}

void luna68k_cpu_start(M68kCPU *cpu, const uint8_t *rom)
{
    cpu_reset(CPU(cpu));
    cpu->env.aregs[7] = ldl_be_p(rom);
    cpu->env.pc = ldl_be_p(rom + 4);
}

/*
 * While more than one CPU has work, each turn is TURN_NS long: QEMU's own
 * 100 ms are far too long for CPUs that wait for each other.
 */
static QEMUTimer *luna68k_turn_timer;

static void luna68k_turn(void *opaque)
{
    CPUState *cs;
    int busy = 0;

    CPU_FOREACH(cs) {
        busy += !cs->halted;
    }
    if (busy < 2) {
        return;
    }
    CPU_FOREACH(cs) {
        if (!cs->halted) {
            cpu_exit(cs);
        }
    }
    timer_mod(luna68k_turn_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TURN_NS);
}

void luna68k_cpu_irq(M68kCPU *cpu, int level)
{
    m68k_set_irq_level(cpu, level, EXCP_INT_LEVEL_1 + level - 1);
    if (!level) {
        return;
    }
    if (current_cpu && current_cpu == first_cpu && current_cpu != CPU(cpu)) {
        cpu_exit(current_cpu);
    }
    if (luna68k_turn_timer && !timer_pending(luna68k_turn_timer)) {
        timer_mod(luna68k_turn_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TURN_NS);
    }
}

/*
 * For the boards whose firmware has an idle loop and no STOP.  The CPU can
 * still take an interrupt between this and its halt, and then it must not
 * sleep in the handler: each acknowledge calls luna68k_cpu_wake().
 */
void luna68k_cpu_sleep(M68kCPU *cpu)
{
    CPU(cpu)->halted = 1;
    cpu_exit(CPU(cpu));
}

void luna68k_cpu_wake(M68kCPU *cpu)
{
    CPUState *cs = CPU(cpu);

    if (cs->halted) {
        trace_luna68k_cpu_wake(cs->cpu_index);
        cs->halted = 0;
    }
}

bool luna68k_load_rom(const char *name, uint8_t *rom, size_t size,
                      size_t offset, size_t step, Error **errp)
{
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    g_autofree uint8_t *buf = g_malloc(size);

    if (!path && qtest_enabled()) {
        return true;
    }
    if (!path || load_image_size(path, buf, size) != size) {
        error_setg(errp, "could not load the %" PRIu64 " KiB ROM '%s'",
                   (uint64_t)(size / KiB), name);
        error_append_hint(errp, "Put the files of MAME's ROM sets \"luna\" and "
                          "\"luna_68k_cmc\" in a directory and name it with "
                          "-L.\n");
        return false;
    }
    for (size_t i = 0; i < size; i++) {
        rom[offset + i * step] = buf[i];
    }
    return true;
}

static uint64_t luna68k_open_bus_read(void *opaque, hwaddr addr,
                                      unsigned size)
{
    trace_luna68k_open_bus(memory_region_name(opaque), addr, size);
    return 0;
}

static void luna68k_open_bus_write(void *opaque, hwaddr addr, uint64_t val,
                                   unsigned size)
{
    trace_luna68k_open_bus(memory_region_name(opaque), addr, size);
}

static const MemoryRegionOps luna68k_open_bus_ops = {
    .read = luna68k_open_bus_read,
    .write = luna68k_open_bus_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

void luna68k_open_bus(MemoryRegion *mr, Object *owner, const char *name,
                      uint64_t size)
{
    memory_region_init_io(mr, owner, &luna68k_open_bus_ops, mr, name, size);
}

/* -------- interrupts -------- */

/*
 * The boot ROM's handler of level 7 saves the registers at fixed addresses,
 * and would lose them if the next tick came inside of it.  Here that can
 * happen, when the other CPUs have their turn: the tick waits for the end
 * of the handler.
 */
static void luna68k_update(Luna68kState *s)
{
    bool nmi = s->lines & (1 << LIRQ_TIMER1) && !s->cpu->env.nmi_frame;
    int level = nmi ? 7 :
                s->lines & (1 << LIRQ_SIO) ? 6 :
                s->lines & (1 << LIRQ_TIMER2) ? 5 :
                s->lines & LIRQ_LEVEL4 ? 4 :
                s->lines & (1 << LIRQ_SOFT) ? 1 : 0;

    luna68k_cpu_irq(s->cpu, level);
}

static void luna68k_set_irq(void *opaque, int n, int level)
{
    Luna68kState *s = opaque;
    bool edge = level && !(s->levels & (1 << n));

    s->levels = deposit32(s->levels, n, 1, !!level);
    switch (n) {
    case LIRQ_VIDEO:
        s->video_vector = level;
        break;
    case LIRQ_CMC:
        /* a pulse that the acknowledge ends */
        if (!level) {
            return;
        }
        break;
    case LIRQ_TIMER2:
        /* a flip-flop that the edge sets and the acknowledge clears */
        if (!edge) {
            return;
        }
        break;
    }
    s->lines = deposit32(s->lines, n, 1, !!level);
    luna68k_update(s);
}

static void luna68k_nmi_done(void *opaque)
{
    luna68k_update(opaque);
}

static int luna68k_vector4(Luna68kState *s)
{
    static const uint8_t vectors[LUNA_IOC_IRQS] = {
        [LUNA_IOC_IRQ_SCSI0] = 0x68,
        [LUNA_IOC_IRQ_SCSI1] = 0x6c,
        [LUNA_IOC_IRQ_DMA0] = 0x42,
        [LUNA_IOC_IRQ_DMA1] = 0x78,
    };
    uint32_t lines = s->lines & LIRQ_LEVEL4;
    int n = lines ? ctz32(lines) : -1;

    if (n < 0) {
        return EXCP_SPURIOUS;
    }
    if (n == LIRQ_IOC + LUNA_IOC_IRQ_MAILBOX) {
        return luna68k_ioc_iack(s->ioc);
    }
    if (n == LIRQ_CMC) {
        s->lines &= ~(1 << LIRQ_CMC);
        luna68k_update(s);
        return CMC_VECTOR;
    }
    return n == LIRQ_VIDEO ? s->video_vector : vectors[n - LIRQ_IOC];
}

static int luna68k_iack(void *opaque, int level)
{
    Luna68kState *s = opaque;

    switch (level) {
    case 4:
        return luna68k_vector4(s);
    case 5:
        s->lines &= ~(1 << LIRQ_TIMER2);
        break;
    default:
        break;
    }
    luna68k_update(s);
    return EXCP_INT_LEVEL_1 + level - 1;
}

/* -------- small registers -------- */

static uint64_t luna68k_dip_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna68kState *s = opaque;
    uint32_t val = DIP_UNKNOWN_5 | (s->autoboot ? DIP_AUTOBOOT : 0) |
                   (s->diag ? 0 : DIP_NO_DIAG) |
                   (s->serial_console ? 0 : DIP_CONSOLE_SCREEN);

    return luna68k_long_read(val, addr, size);
}

static void luna68k_dip_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
}

static const MemoryRegionOps luna68k_dip_ops = {
    .read = luna68k_dip_read,
    .write = luna68k_dip_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static uint64_t luna68k_led_read(void *opaque, hwaddr addr, unsigned size)
{
    return luna68k_long_read(STATUS_NO_PARITY, addr, size);
}

static void luna68k_led_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Luna68kState *s = opaque;

    val = luna68k_long_write(s->leds, addr, val, size);
    if (val != s->leds) {
        trace_luna68k_leds(val);
    }
    /* UniOS turns the RUN LED off as the last thing: that is the power off */
    if (val & ~s->leds & LED_RUN_OFF) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    }
    s->leds = val;
    luna68k_set_irq(s, LIRQ_SOFT, !!(val & LED_SOFT_IRQ));
}

static const MemoryRegionOps luna68k_led_ops = {
    .read = luna68k_led_read,
    .write = luna68k_led_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/* A longword that always reads the same */
static uint64_t luna68k_const_read(void *opaque, hwaddr addr, unsigned size)
{
    return luna68k_long_read((uintptr_t)opaque, addr, size);
}

static void luna68k_const_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
}

static const MemoryRegionOps luna68k_const_ops = {
    .read = luna68k_const_read,
    .write = luna68k_const_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/*
 * The file of the property "nvram": the 64 bytes of the DS1287, of which the
 * first 14 are the clock and do not count, and the graphics board's 256.
 * Without the file, or with an empty one, the boot ROM gets the defaults
 * that it offers itself when the checksum is wrong: boot the file "unix"
 * from partition 2 of the internal disk.  The graphics board's firmware
 * puts its own defaults in place of a wrong checksum.
 */
static void luna68k_nvram_load(Luna68kState *s)
{
    static const uint8_t boot[21] = "\0\0\0\002\x63\001unix           ";
    uint8_t *ram = s->rtc->cmos_data + RTC_RAM;
    g_autofree char *buf = NULL;
    gsize len = 0;

    memset(ram, 0, RTC_SIZE - RTC_RAM);
    memcpy(ram, boot, sizeof(boot));
    for (int i = 0; i < RTC_BOOT_SIZE; i++) {
        ram[RTC_BOOT_SIZE] ^= ram[i];
    }
    memset(s->gpu_nvram, 0xff, LUNA68K_GPU_NVRAM_SIZE);
    if (!s->nvram_file || !g_file_get_contents(s->nvram_file, &buf, &len,
                                               NULL) || !len) {
        return;
    }
    if (len != RTC_SIZE + LUNA68K_GPU_NVRAM_SIZE) {
        error_report("'%s' is not an NVRAM file of this machine: it has not "
                     "%d bytes", s->nvram_file,
                     RTC_SIZE + LUNA68K_GPU_NVRAM_SIZE);
        exit(1);
    }
    memcpy(s->rtc->cmos_data + RTC_RAM, buf + RTC_RAM, RTC_SIZE - RTC_RAM);
    memcpy(s->gpu_nvram, buf + RTC_SIZE, LUNA68K_GPU_NVRAM_SIZE);
}

static void luna68k_nvram_save(Notifier *n, void *data)
{
    Luna68kState *s = container_of(n, Luna68kState, exit);
    uint8_t buf[RTC_SIZE + LUNA68K_GPU_NVRAM_SIZE] = {};
    FILE *f;

    memcpy(buf + RTC_RAM, s->rtc->cmos_data + RTC_RAM, RTC_SIZE - RTC_RAM);
    memcpy(buf + RTC_SIZE, s->gpu_nvram, LUNA68K_GPU_NVRAM_SIZE);
    f = fopen(s->nvram_file, "wb");
    if (!f || fwrite(buf, sizeof(buf), 1, f) != 1) {
        warn_report("cannot write the NVRAM file '%s'", s->nvram_file);
    }
    if (f) {
        fclose(f);
    }
}

/* The DS1287 on a bus without its address latch: register n at 2n */
static uint64_t luna68k_rtc_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna68kState *s = opaque;
    uint64_t val = 0;

    if (!(addr & 1)) {
        memory_region_dispatch_write(&s->rtc->io, 0, addr >> 1, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
        memory_region_dispatch_read(&s->rtc->io, 1, &val, MO_8,
                                    MEMTXATTRS_UNSPECIFIED);
    }
    return val;
}

static void luna68k_rtc_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Luna68kState *s = opaque;

    if (!(addr & 1)) {
        memory_region_dispatch_write(&s->rtc->io, 0, addr >> 1, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
        memory_region_dispatch_write(&s->rtc->io, 1, val & 0xff, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
    }
}

static const MemoryRegionOps luna68k_rtc_ops = {
    .read = luna68k_rtc_read,
    .write = luna68k_rtc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* -------- the machine -------- */

static void luna68k_machine_reset(void *opaque)
{
    Luna68kState *s = opaque;

    s->leds = UINT32_MAX;
    s->lines &= ~(1 << LIRQ_TIMER2 | 1 << LIRQ_SOFT | 1 << LIRQ_CMC);
    luna68k_cpu_start(s->cpu, memory_region_get_ram_ptr(&s->rom));
}

/*
 * The boot ROM measures how long a turn of its delay loop takes: it starts the
 * loop, and the next tick of the clock ends it, with a 0 in D0.  But the loop
 * ends by itself after 65536 turns (DBcc counts in 16 bits).  Those take 40 ms
 * on the real board and less than 1 ms here, and then the tick clears the D0
 * of whatever runs by that time.  So the loop counts in 32 bits here.  It
 * reads memory, for a turn that is not shorter than 1 ns: the unit of the ROM.
 */
static void luna68k_rom_patch(uint8_t *rom)
{
    static const uint8_t loop[] = {
        0x20, 0x2f, 0x00, 0x04,                 /*    move.l 4(sp),d0 */
        0x0c, 0x80, 0x00, 0x00, 0x00, 0x00,     /* 1: cmpi.l #0,d0 */
        0x5f, 0xc8, 0xff, 0xf8,                 /*    dble d0,1b */
        0x4e, 0x75,                             /*    rts */
    };
    static const uint8_t loop32[] = {
        0x20, 0x2f, 0x00, 0x04,                 /*    move.l 4(sp),d0 */
        0x4a, 0xaf, 0x00, 0x04,                 /* 1: tst.l 4(sp) */
        0x53, 0x80,                             /*    subq.l #1,d0 */
        0x6e, 0xf8,                             /*    bgt.s 1b */
        0x4e, 0x75,                             /*    rts */
        0x4e, 0x71,                             /*    nop */
    };

    QEMU_BUILD_BUG_ON(sizeof(loop) != sizeof(loop32));
    if (!memcmp(rom + ROM_DELAY_LOOP, loop, sizeof(loop))) {
        memcpy(rom + ROM_DELAY_LOOP, loop32, sizeof(loop32));
    }
}

/* UniOS reads its Ethernet address in the boot ROM */
static void luna68k_rom_mac(uint8_t *rom, const uint8_t *mac)
{
    uint8_t *p = rom + ROM_MAC;
    uint16_t sum = 0;

    memset(p, 0, 26);
    memcpy(p, "ENADDR", 6);
    for (int i = 0; i < 6; i++) {
        p[8 + 2 * i] = "0123456789ABCDEF"[mac[i] >> 4];
        p[9 + 2 * i] = "0123456789ABCDEF"[mac[i] & 15];
    }
    for (int i = 0; i < 24; i += 2) {
        sum ^= lduw_be_p(p + i);
    }
    stw_be_p(p + 24, sum);
}

static void luna68k_rom_init(Luna68kState *s)
{
    uint8_t *rom;

    memory_region_init_rom(&s->rom, NULL, "luna68k.rom", ROM_SIZE,
                           &error_fatal);
    rom = memory_region_get_ram_ptr(&s->rom);
    luna68k_load_rom("0283__ac__8117__1.05.ic88", rom, ROM_SIZE, 0, 1,
                     &error_fatal);
    /* the file has the bytes of each word the other way round */
    for (int i = 0; i < ROM_SIZE; i += 2) {
        stw_be_p(rom + i, lduw_le_p(rom + i));
    }
    luna68k_rom_patch(rom);
    memory_region_add_subregion(get_system_memory(), ROM_BASE, &s->rom);
    memory_region_init_alias(&s->rom_mirror, OBJECT(s), "luna68k.rom-mirror",
                             &s->rom, 0, ROM_SIZE);
    memory_region_add_subregion(get_system_memory(), ROM_MIRROR,
                                &s->rom_mirror);
}

static void luna68k_rtc_init(Luna68kState *s)
{
    ISADevice *isadev;
    ISABus *bus;

    memory_region_init(&s->isa_mem, OBJECT(s), "luna68k.isa-mem", 64 * KiB);
    memory_region_init(&s->isa_io, OBJECT(s), "luna68k.isa-io", 64 * KiB);
    bus = isa_bus_new(NULL, &s->isa_mem, &s->isa_io, &error_fatal);
    /* nothing is on its interrupt pin */
    isa_bus_register_input_irqs(bus, g_new0(qemu_irq, ISA_NUM_IRQS));
    isadev = isa_new(TYPE_MC146818_RTC);
    qdev_prop_set_int32(DEVICE(isadev), "base_year", 1900);
    qdev_prop_set_bit(DEVICE(isadev), "century-byte", false);
    isa_realize_and_unref(isadev, bus, &error_fatal);
    s->rtc = MC146818_RTC(isadev);
    memory_region_init_io(&s->rtc_io, OBJECT(s), &luna68k_rtc_ops, s,
                          "luna68k.rtc", 0x80);
    memory_region_add_subregion(get_system_memory(), RTC_BASE, &s->rtc_io);
}

static void luna68k_small_init(Luna68kState *s)
{
    MemoryRegion *mem = get_system_memory();

    /* below 80000000 nothing ends in a bus error */
    luna68k_open_bus(&s->open, OBJECT(s), "luna68k.open", 2 * GiB);
    memory_region_add_subregion_overlap(mem, 0, &s->open, -1);

    memory_region_init_io(&s->dip_io, OBJECT(s), &luna68k_dip_ops, s,
                          "luna68k.dip", 4);
    memory_region_add_subregion(mem, DIP_BASE, &s->dip_io);
    memory_region_init_io(&s->led_io, OBJECT(s), &luna68k_led_ops, s,
                          "luna68k.led", 4);
    memory_region_add_subregion(mem, LED_BASE, &s->led_io);
    memory_region_init_io(&s->board_io, OBJECT(s), &luna68k_const_ops,
                          (void *)0x400000, "luna68k.board", 4);
    memory_region_add_subregion_overlap(mem, 0x30000ba0, &s->board_io, 1);
}

static int luna68k_post_load(void *opaque, int version_id)
{
    /* a time from before is far in the future of an older state */
    timer_del(luna68k_turn_timer);
    return 0;
}

/* The CPUs and the devices save their own state */
static const VMStateDescription vmstate_luna68k = {
    .name = "luna68k",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = luna68k_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(lines, Luna68kState),
        VMSTATE_UINT32(levels, Luna68kState),
        VMSTATE_UINT32(leds, Luna68kState),
        VMSTATE_UINT8(video_vector, Luna68kState),
        VMSTATE_END_OF_LIST()
    },
};

static void luna68k_init(MachineState *machine)
{
    Luna68kState *s = LUNA68K_MACHINE(machine);
    MemoryRegion *mem = get_system_memory();
    SysBusDevice *sbd;
    DeviceState *dev;

    if (machine->ram_size < 4 * MiB || machine->ram_size > 256 * MiB ||
        machine->ram_size % (4 * MiB)) {
        error_report("RAM must be 4 to 256 MiB, in steps of 4");
        exit(1);
    }
    if (!machine->enable_graphics) {
        s->serial_console = true;
    }

    s->cpu = luna68k_cpu_new(OBJECT(s), &s->cluster, 0, machine->cpu_type,
                             mem);
    s->cpu->iack = luna68k_iack;
    s->cpu->iack_opaque = s;
    luna68k_turn_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, luna68k_turn, NULL);
    s->cpu->nmi_edge = true;
    /* UniOS: exec() has a new stack, and no PFLUSH for the old one */
    s->cpu->atc_limit = true;
    s->cpu->nmi_done = luna68k_nmi_done;
    s->cpu->nmi_done_opaque = s;
    s->irq = qemu_allocate_irqs(luna68k_set_irq, s, LIRQ_COUNT);

    memory_region_add_subregion(mem, 0, machine->ram);
    luna68k_rom_init(s);
    luna68k_small_init(s);
    luna68k_rtc_init(s);

    dev = qdev_new(TYPE_UPD7201);
    qdev_prop_set_uint8(dev, "reg-shift", 1);
    qdev_prop_set_chr(dev, "chrA", serial_hd(0));
    qdev_prop_set_chr(dev, "chrB", serial_hd(1));
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, SIO_BASE);
    sysbus_connect_irq(sbd, 0, s->irq[LIRQ_SIO]);

    dev = qdev_new(TYPE_AM9513);
    qdev_prop_set_uint32(dev, "frequency", 9830000 / 2);
    qdev_prop_set_bit(dev, "fout-gate1", true);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, STC_BASE);
    for (int i = 0; i < 2; i++) {
        sysbus_connect_irq(sbd, i, s->irq[LIRQ_TIMER1 + i]);
    }

    dev = qdev_new(TYPE_LUNA68K_IOC);
    s->ioc = LUNA68K_IOC(dev);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x20280000);
    sysbus_mmio_map(sbd, 1, 0x30000000);
    for (int i = 0; i < LUNA_IOC_IRQS; i++) {
        sysbus_connect_irq(sbd, i, s->irq[LIRQ_IOC + i]);
    }

    dev = qdev_new(TYPE_LUNA68K_GPU);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0xe0000000);
    sysbus_mmio_map(sbd, 1, 0xe1e00000);
    sysbus_mmio_map(sbd, 2, 0xe1f00000);
    qdev_connect_gpio_out_named(dev, "host-irq", 0, s->irq[LIRQ_VIDEO]);
    s->gpu_nvram = luna68k_gpu_nvram(LUNA68K_GPU(dev));

    dev = qdev_new(TYPE_LUNA68K_CMC);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x20200000);
    sysbus_mmio_map_overlap(sbd, 1, 0x30000810, 1);
    sysbus_connect_irq(sbd, 0, s->irq[LIRQ_CMC]);
    luna68k_rom_mac(memory_region_get_ram_ptr(&s->rom),
                    luna68k_cmc_mac(LUNA68K_CMC(dev)));

    luna68k_nvram_load(s);
    if (s->nvram_file) {
        s->exit.notify = luna68k_nvram_save;
        qemu_add_exit_notifier(&s->exit);
    }

    vmstate_register(NULL, 0, &vmstate_luna68k, s);
    qemu_register_reset(luna68k_machine_reset, s);
}

static bool luna68k_get_autoboot(Object *obj, Error **errp)
{
    return LUNA68K_MACHINE(obj)->autoboot;
}

static void luna68k_set_autoboot(Object *obj, bool value, Error **errp)
{
    LUNA68K_MACHINE(obj)->autoboot = value;
}

static bool luna68k_get_diag(Object *obj, Error **errp)
{
    return LUNA68K_MACHINE(obj)->diag;
}

static void luna68k_set_diag(Object *obj, bool value, Error **errp)
{
    LUNA68K_MACHINE(obj)->diag = value;
}

static bool luna68k_get_serial_console(Object *obj, Error **errp)
{
    return LUNA68K_MACHINE(obj)->serial_console;
}

static void luna68k_set_serial_console(Object *obj, bool value, Error **errp)
{
    LUNA68K_MACHINE(obj)->serial_console = value;
}

static char *luna68k_get_nvram(Object *obj, Error **errp)
{
    return g_strdup(LUNA68K_MACHINE(obj)->nvram_file);
}

static void luna68k_set_nvram(Object *obj, const char *value, Error **errp)
{
    Luna68kState *s = LUNA68K_MACHINE(obj);

    g_free(s->nvram_file);
    s->nvram_file = g_strdup(value);
}

static void luna68k_instance_init(Object *obj)
{
    LUNA68K_MACHINE(obj)->autoboot = true;
}

/* The firmware and UniOS know this disk: 9 sectors, 35 tracks... */
static GlobalProperty luna68k_disk_props[] = {
    { "scsi-hd", "vendor", "CDC" },
    { "scsi-hd", "product", "94161-156" },
};

static void luna68k_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "OMRON LUNA-68K workstation (68030)";
    mc->init = luna68k_init;
    mc->default_cpu_type = M68K_CPU_TYPE_NAME("m68030");
    mc->default_ram_size = 16 * MiB;
    mc->default_ram_id = "luna68k.ram";
    mc->block_default_type = IF_SCSI;
    /* the 68030, and those of the I/O and the graphics board */
    mc->min_cpus = mc->max_cpus = mc->default_cpus = 3;
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    compat_props_add(mc->compat_props, luna68k_disk_props,
                     G_N_ELEMENTS(luna68k_disk_props));

    object_class_property_add_bool(oc, "autoboot", luna68k_get_autoboot,
                                   luna68k_set_autoboot);
    object_class_property_set_description(oc, "autoboot",
        "DIP switch 1: the ROM boots the disk by itself");
    object_class_property_add_bool(oc, "diag", luna68k_get_diag,
                                   luna68k_set_diag);
    object_class_property_set_description(oc, "diag",
        "DIP switch 8 off: the ROM tests the machine first");
    object_class_property_add_bool(oc, "serial-console",
                                   luna68k_get_serial_console,
                                   luna68k_set_serial_console);
    object_class_property_set_description(oc, "serial-console",
        "DIP switch 2 off: the console is the first serial port, as with "
        "-nographic, not the screen");
    object_class_property_add_str(oc, "nvram", luna68k_get_nvram,
                                  luna68k_set_nvram);
    object_class_property_set_description(oc, "nvram",
        "File that keeps the settings of the boot ROM and the graphics board");
}

static const TypeInfo luna68k_types[] = {
    {
        .name = TYPE_LUNA68K_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(Luna68kState),
        .instance_init = luna68k_instance_init,
        .class_init = luna68k_class_init,
    },
};

DEFINE_TYPES(luna68k_types)
