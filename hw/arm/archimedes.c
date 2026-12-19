/*
 * Acorn Archimedes machines: the BBC A3000, the A420, the A540, the R140
 * and the A5000.
 *
 * An ARM2 or ARM3 with a MEMC (memory and MMU), an IOC (interrupts,
 * timers, keyboard link, I2C) and a VIDC (video and sound).  The MEMC
 * decodes the 26-bit address space:
 *
 *   0x0000000  32 MB logical RAM, mapped through the MEMC's CAM
 *   0x2000000  16 MB physical RAM (supervisor only)
 *   0x3000000   4 MB I/O: IOC, its peripherals and the expansion cards
 *   0x3400000  reads: low ROM; writes: VIDC
 *   0x3600000  writes: MEMC registers
 *   0x3800000  reads: the RISC OS ROM; writes: the MEMC's CAM
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * The A5000 adds the IOEB (machine ID, monitor ID, VIDC clock select)
 * and a Chips and Technologies 82C710 in place of the WD1772, the 6551
 * and the printer latches: floppy, IDE, serial and printer at PC ports,
 * &3010000 + port * 4, with floppy DMA acknowledges at &3012000 and the
 * terminal count at &302A000.
 *
 * References: the Acorn A3000 and A440 Technical Reference Manuals,
 * MAME (aa310.cpp) and Arculator.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/arm/acorn.h"
#include "hw/block/wd1772.h"
#include "hw/block/hd63463.h"
#include "hw/char/mos6551.h"
#include "chardev/char-fe.h"
#include "system/system.h"
#include "hw/i2c/i2c.h"
#include "hw/core/or-irq.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/qtest.h"
#include "target/arm/cpu.h"
#include "cpu.h"

#define TYPE_ARCHIMEDES_MACHINE MACHINE_TYPE_NAME("archimedes")
OBJECT_DECLARE_TYPE(ArchimedesMachineState, ArchimedesMachineClass,
                    ARCHIMEDES_MACHINE)

struct ArchimedesMachineClass {
    MachineClass parent_class;
    const char *rom_name;
    uint32_t rom_max;
    unsigned podule_slots;      /* expansion card slots */
    bool st506;                 /* the A4x0/R140 ST506 controller */
    uint32_t st506_heads;       /* its discs' heads by default, 0: 8 */
    unsigned max_memcs;         /* MEMCs, 4 MB each past the first */
    bool ioeb;                  /* the A5000's IOEB and 82C710 */
};

struct ArchimedesMachineState {
    MachineState parent_obj;

    ARMCPU *cpu;
    AcornMEMCState *memc;
    AcornIOCState *ioc;
    AcornVIDCState *vidc;
    WD1772State *fdc;
    HD63463State *hdc;
    uint32_t st506_heads, st506_secs;
    MOS6551State *acia;
    Acorn82C710State *c710;
    uint8_t ioeb_ctrl;
    MemoryRegion io;

    /* expansion cards */
    char *ics_ide_rom;
    char *scsi_rom;
    DeviceState *podule_or;
    MemoryRegion podule_ioc_alias[4][4];

    /* the printer port */
    CharFrontend prn;
    uint8_t prn_data;
    uint8_t latch_a, latch_b;
    QEMUTimer *prn_ack_timer;
    /* RAM's mirrors in its 16 MB window: 32 with the smallest, 512 KB */
    MemoryRegion ram_alias[ACORN_PHYS_RAM_SIZE / ACORN_MIN_RAM];
};

/* ---- I/O space: 0x3000000 to 0x33fffff ---- */

/*
 * The latches in IOC bank 5.  Latch A: drive select (bits 0-3, active
 * low), side (bit 4, low for side 1), motor (bit 5, active low), in use
 * (bit 6), disc change reset (bit 7).  Latch B: density (bit 1), FDC
 * reset (bit 3), printer strobe (bit 4), audio mute (bit 6).
 */
static void archimedes_latch_write(ArchimedesMachineState *ams,
                                   unsigned off, uint8_t val)
{
    int drive;

    switch (off) {
    case 0x40:
        drive = !(val & 1) ? 0 : !(val & 2) ? 1 : !(val & 4) ? 2 :
                !(val & 8) ? 3 : -1;
        wd1772_select(ams->fdc, drive, (val & 0x10) ? 0 : 1, !(val & 0x20));
        /*
         * Bit 7 low resets the drive's disc changed line on the early
         * boards: Arthur pulses it and then checks IOC IRQ B bit 4.
         */
        if ((ams->latch_a & 0x80) && !(val & 0x80)) {
            wd1772_reset_changed(ams->fdc);
        }
        ams->latch_a = val;
        break;
    case 0x10:
        /* the printer data latch */
        ams->prn_data = val;
        break;
    case 0x18:
        /*
         * Latch B.  Bit 4 strobes the printer: the byte goes out when the
         * strobe goes on, and the printer acknowledges it with a pulse on
         * ACK, which IOC sees on IRQ A bit 2 (falling edge) and control
         * bit 6.
         */
        if ((val & 0x10) && !(ams->latch_b & 0x10)) {
            if (qemu_chr_fe_backend_connected(&ams->prn)) {
                qemu_chr_fe_write_all(&ams->prn, &ams->prn_data, 1);
            }
            qemu_irq_lower(qdev_get_gpio_in(DEVICE(ams->ioc),
                                            IOC_GPIO_IRQA(2)));
            timer_mod(ams->prn_ack_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * SCALE_US);
        }
        ams->latch_b = val;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "archimedes: latch 0x%02x = 0x%02x\n",
                      off, val);
        break;
    }
}

static void archimedes_prn_ack_cb(void *opaque)
{
    ArchimedesMachineState *ams = opaque;

    qemu_irq_raise(qdev_get_gpio_in(DEVICE(ams->ioc), IOC_GPIO_IRQA(2)));
}

/*
 * The IOEB in bank 5: its ID (5 in the low nibble says IOEB), the
 * monitor ID (a multisync), and the control register, whose bits 0-1
 * pick the clock VIDC divides.
 */
static uint32_t archimedes_ioeb_read(ArchimedesMachineState *ams,
                                     unsigned off)
{
    switch (off & 0xf8) {
    case 0x50:
        return 0xf5;
    case 0x70:
        return 0xfb;
    default:
        qemu_log_mask(LOG_UNIMP, "archimedes: IOEB read 0x%02x\n", off);
        return 0xff;
    }
}

static void archimedes_ioeb_write(ArchimedesMachineState *ams, unsigned off,
                                  uint8_t val)
{
    static const uint32_t clock[4] = {
        24000000, 25175000, 36000000, 24000000
    };

    switch (off & 0xf8) {
    case 0x48:
        ams->ioeb_ctrl = val & 0x0f;
        acorn_vidc_set_clock(ams->vidc, clock[val & 3]);
        break;
    case 0x58:
        /* the interrupt latch */
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "archimedes: IOEB write 0x%02x = 0x%02x\n",
                      off, val);
        break;
    }
}

/*
 * The 82C710: its ports in bank 1 (&10000 to &11FFF, with or without bit
 * 21: RISC OS reads the IDE data at &33107C0), the DMA acknowledges from
 * &12000 and the one with terminal count at &2A000, below bit 21; bits
 * 19 and 20 pick the access timing.  False if the address is none of
 * these.
 */
static bool archimedes_c710_port(hwaddr addr)
{
    return ((addr >> 16) & 7) == 1 && (addr & 0xffff) < 0x2000;
}

static bool archimedes_c710_read(ArchimedesMachineState *ams, hwaddr addr,
                                 unsigned size, uint64_t *val)
{
    hwaddr a = addr & ~(hwaddr)0x180000;

    if (!ams->c710) {
        return false;
    }
    if (archimedes_c710_port(addr)) {
        *val = acorn_82c710_read(ams->c710, (addr >> 2) & 0x3ff, size);
        return true;
    }
    if ((addr & (1 << 21)) || a < 0x12000 || a >= 0x2c000) {
        return false;
    }
    *val = acorn_82c710_dack_read(ams->c710, a >= 0x2a000);
    return true;
}

static bool archimedes_c710_write(ArchimedesMachineState *ams, hwaddr addr,
                                  uint64_t val, unsigned size)
{
    hwaddr a = addr & ~(hwaddr)0x180000;

    if (!ams->c710) {
        return false;
    }
    if (archimedes_c710_port(addr)) {
        /* the IDE data register takes a word's lines 16-31 */
        if (((addr >> 2) & 0x3ff) == 0x1f0 && size == 4) {
            val >>= 16;
        }
        acorn_82c710_write(ams->c710, (addr >> 2) & 0x3ff, val, size);
        return true;
    }
    if ((addr & (1 << 21)) || a < 0x12000 || a >= 0x2c000) {
        return false;
    }
    acorn_82c710_dack_write(ams->c710, val, a >= 0x2a000);
    return true;
}

static uint64_t archimedes_io_read(void *opaque, hwaddr addr, unsigned size)
{
    ArchimedesMachineState *ams = opaque;
    unsigned bank = (addr >> 16) & 7;
    uint64_t v;

    if (archimedes_c710_read(ams, addr, size, &v)) {
        return v;
    }
    if (!(addr & (1 << 21))) {
        /* MEMC space of the expansion cards: none fitted */
        return 0xffffffff;
    }
    if (ams->c710 && bank != 0 && bank != 4) {
        return bank == 5 ? archimedes_ioeb_read(ams, addr & 0xff) : 0xff;
    }
    switch (bank) {
    case 0:
        return acorn_ioc_read(ams->ioc, addr);
    case 1:
        return wd1772_read(ams->fdc, addr >> 2);
    case 3:
        return mos6551_read(ams->acia, addr >> 2);
    case 5:
        /* the A4x0/R140 ST506 controller shares the bank with the latches */
        if (ams->hdc) {
            switch (addr & 0xfffc) {
            case 0x08: case 0x0c: case 0x20: case 0x24:
                return hd63463_read(ams->hdc, addr & 0xfffc);
            }
        }
        /* the latches are write only */
        return 0xffffffff;
    default:
        qemu_log_mask(LOG_UNIMP, "archimedes: I/O read 0x%07x (bank %u)\n",
                      (unsigned)(ACORN_IO_BASE + addr), bank);
        return 0xffffffff;
    }
}

static void archimedes_io_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    ArchimedesMachineState *ams = opaque;
    unsigned bank = (addr >> 16) & 7;

    if (archimedes_c710_write(ams, addr, val, size)) {
        return;
    }
    if (!(addr & (1 << 21))) {
        return;
    }
    if (ams->c710 && bank != 0 && bank != 4) {
        if (bank == 5) {
            archimedes_ioeb_write(ams, addr & 0xff, val);
        }
        return;
    }
    switch (bank) {
    case 0:
        /* The IOC sits on data lines 16 to 23. */
        acorn_ioc_write(ams->ioc, addr, size == 4 ? val >> 16 : val);
        break;
    case 1:
        wd1772_write(ams->fdc, addr >> 2, val);
        break;
    case 3:
        mos6551_write(ams->acia, addr >> 2, val);
        break;
    case 5:
        if (ams->hdc) {
            switch (addr & 0xfffc) {
            case 0x00: case 0x04: case 0x08: case 0x0c: case 0x28: case 0x2c:
                /* like all I/O writes, the word comes on lines 16-31 */
                hd63463_write(ams->hdc, addr & 0xfffc,
                              (size == 4 ? val >> 16 : val) & 0xffff);
                return;
            }
        }
        archimedes_latch_write(ams, addr & 0xfffc, val & 0xff);
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "archimedes: I/O write 0x%07x = 0x%08x (bank %u)\n",
                      (unsigned)(ACORN_IO_BASE + addr), (unsigned)val, bank);
        break;
    }
}

static const MemoryRegionOps archimedes_io_ops = {
    .read = archimedes_io_read,
    .write = archimedes_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void archimedes_cpu_reset(void *opaque)
{
    cpu_reset(CPU(opaque));
}

static void archimedes_load_rom(ArchimedesMachineState *ams)
{
    MachineState *machine = MACHINE(ams);
    ArchimedesMachineClass *amc = ARCHIMEDES_MACHINE_GET_CLASS(ams);
    const char *name = machine->firmware ?: amc->rom_name;
    g_autofree char *filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    g_autofree uint8_t *data = NULL;
    gsize size = 0;

    if (!filename || !g_file_get_contents(filename, (char **)&data, &size,
                                          NULL)) {
        if (qtest_enabled()) {
            return;
        }
        error_report("could not load the RISC OS ROM '%s'", name);
        exit(1);
    }
    if (size == 0 || size > amc->rom_max || (size & (size - 1))) {
        error_report("the RISC OS ROM '%s' must be a power of two of at "
                     "most %u KB", name, (unsigned)(amc->rom_max / KiB));
        exit(1);
    }
    acorn_memc_set_rom(ams->memc, data, size);
}

/*
 * Put an expansion card in a slot.  Its IOC space (region 0) answers in
 * bank 4 at each of the four access timings, its MEMC space (region 1)
 * at 0x3000000; its IRQ joins the others on IOC IRQ B bit 5.
 */
static void archimedes_add_podule(ArchimedesMachineState *ams,
                                  unsigned slot, DeviceState *dev)
{
    MemoryRegion *sysmem = get_system_memory();
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    MemoryRegion *ioc = sysbus_mmio_get_region(sbd, 0);

    for (unsigned n = 0; n < 4; n++) {
        memory_region_init_alias(&ams->podule_ioc_alias[slot][n], OBJECT(dev),
                                 "acorn.podule-ioc", ioc, 0,
                                 ACORN_PODULE_SPACE);
        memory_region_add_subregion_overlap(sysmem,
            0x03240000 + (n << 19) + slot * ACORN_PODULE_SPACE,
            &ams->podule_ioc_alias[slot][n], 1);
    }
    memory_region_add_subregion_overlap(sysmem,
        ACORN_IO_BASE + slot * ACORN_PODULE_SPACE,
        sysbus_mmio_get_region(sbd, 1), 1);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(ams->podule_or, slot));
}

/*
 * The A5000's 82C710: floppy IRQ on IRQ B bit 4 and DRQ on FIQ bit 0,
 * IDE on IRQ B bit 3, serial on IRQ B bit 2, the printer on IRQ A bit 0
 * and the floppy index on IRQ A bit 2.
 */
static void archimedes_init_c710(ArchimedesMachineState *ams)
{
    DeviceState *dev = qdev_new(TYPE_ACORN_82C710);
    static const int irq_in[6] = {
        IOC_GPIO_IRQB(4), IOC_GPIO_FIQ(0), IOC_GPIO_IRQB(3),
        IOC_GPIO_IRQB(2), IOC_GPIO_IRQA(0), IOC_GPIO_IRQA(2),
    };
    unsigned n;

    for (n = 0; n < 2; n++) {
        g_autofree char *prop = g_strdup_printf("fdd%u", n);
        DriveInfo *dinfo = drive_get(IF_FLOPPY, 0, n);

        /* An empty drive if none was given, so discs can go in later */
        if (!dinfo) {
            dinfo = drive_new(drive_add(IF_FLOPPY, n, NULL, ""), IF_FLOPPY,
                              &error_fatal);
        }
        qdev_prop_set_drive_err(dev, prop, blk_by_legacy_dinfo(dinfo),
                                &error_fatal);
    }
    qdev_prop_set_chr(dev, "chardev", serial_hd(0));
    if (parallel_hds[0]) {
        qdev_prop_set_chr(dev, "lpt", parallel_hds[0]);
    }
    object_property_add_child(OBJECT(ams), "c82c710", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    ams->c710 = ACORN_82C710(dev);
    acorn_82c710_attach(ams->c710, drive_get(IF_IDE, 0, 0),
                        drive_get(IF_IDE, 0, 1));
    for (n = 0; n < ARRAY_SIZE(irq_in); n++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), n,
                           qdev_get_gpio_in(DEVICE(ams->ioc), irq_in[n]));
    }
}

static void archimedes_init(MachineState *machine)
{
    ArchimedesMachineState *ams = ARCHIMEDES_MACHINE(machine);
    ArchimedesMachineClass *amc = ARCHIMEDES_MACHINE_GET_CLASS(machine);
    MemoryRegion *sysmem = get_system_memory();
    DeviceState *dev;
    DriveInfo *dinfo;
    I2CSlave *rtc;
    unsigned n;

    if (machine->ram_size > MIN(ACORN_PHYS_RAM_SIZE,
                                amc->max_memcs * 4 * MiB) ||
        machine->ram_size < ACORN_MIN_RAM ||
        (machine->ram_size & (machine->ram_size - 1))) {
        error_report("RAM size must be a power of two from 512 KB to %u MB",
                     MIN(16, amc->max_memcs * 4));
        exit(1);
    }

    /* Physical RAM, mirrored through its 16 MB window */
    for (n = 0; n * machine->ram_size < ACORN_PHYS_RAM_SIZE &&
                n < ARRAY_SIZE(ams->ram_alias); n++) {
        if (n == 0) {
            memory_region_add_subregion(sysmem, ACORN_PHYS_RAM_BASE,
                                        machine->ram);
            continue;
        }
        memory_region_init_alias(&ams->ram_alias[n], NULL, "acorn.ram-mirror",
                                 machine->ram, 0, machine->ram_size);
        memory_region_add_subregion(sysmem, ACORN_PHYS_RAM_BASE +
                                    n * machine->ram_size,
                                    &ams->ram_alias[n]);
    }

    /* MEMC */
    ams->memc = ACORN_MEMC(qdev_new(TYPE_ACORN_MEMC));
    /* one MEMC drives 4 MB; the A540 has a master and up to 3 slaves */
    qdev_prop_set_uint32(DEVICE(ams->memc), "memc-count",
                         MAX(1, machine->ram_size / (4 * MiB)));
    sysbus_realize(SYS_BUS_DEVICE(ams->memc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(ams->memc), 0, ACORN_HIGH_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(ams->memc), 1, ACORN_SINK_BASE);
    archimedes_load_rom(ams);

    /* CPU, with the MEMC as its MMU */
    ams->cpu = ARM_CPU(object_new(machine->cpu_type));
    ams->cpu->ext_mmu = OBJECT(ams->memc);
    qdev_realize(DEVICE(ams->cpu), NULL, &error_fatal);
    qemu_register_reset(archimedes_cpu_reset, ams->cpu);

    /* IOC */
    ams->ioc = ACORN_IOC(qdev_new(TYPE_ACORN_IOC));
    sysbus_realize(SYS_BUS_DEVICE(ams->ioc), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(ams->ioc), 0,
                       qdev_get_gpio_in(DEVICE(ams->cpu), ARM_CPU_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(ams->ioc), 1,
                       qdev_get_gpio_in(DEVICE(ams->cpu), ARM_CPU_FIQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(ams->memc), 0,
                       qdev_get_gpio_in(DEVICE(ams->ioc),
                                        IOC_GPIO_IRQB(1)));

    memory_region_init_io(&ams->io, OBJECT(machine), &archimedes_io_ops, ams,
                          "acorn.io", ACORN_IO_SIZE);
    memory_region_add_subregion(sysmem, ACORN_IO_BASE, &ams->io);

    /* PCF8583 clock and CMOS RAM on the IOC's I2C bus */
    rtc = i2c_slave_new("pcf8583", 0x50);
    dinfo = drive_get(IF_MTD, 0, 0);
    if (dinfo) {
        qdev_prop_set_drive(DEVICE(rtc), "drive",
                            blk_by_legacy_dinfo(dinfo));
    }
    /* RISC OS keeps the full year in CMOS &80, which is RAM &C0 */
    qdev_prop_set_int32(DEVICE(rtc), "year-addr", 0xc0);
    i2c_slave_realize_and_unref(rtc, ams->ioc->i2c, &error_fatal);

    if (amc->ioeb) {
        archimedes_init_c710(ams);
    } else {
        /* WD1772 floppy controller: DRQ and INTRQ are FIQ sources */
        dev = qdev_new(TYPE_WD1772);
        for (n = 0; n < 2; n++) {
            g_autofree char *prop = g_strdup_printf("drive%u", n);

            /* An empty drive if none was given, so discs can go in later */
            dinfo = drive_get(IF_FLOPPY, 0, n);
            if (!dinfo) {
                dinfo = drive_new(drive_add(IF_FLOPPY, n, NULL, ""), IF_FLOPPY,
                                  &error_fatal);
            }
            qdev_prop_set_drive_err(dev, prop, blk_by_legacy_dinfo(dinfo),
                                    &error_fatal);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        ams->fdc = WD1772(dev);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(DEVICE(ams->ioc), IOC_GPIO_FIQ(0)));
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                           qdev_get_gpio_in(DEVICE(ams->ioc), IOC_GPIO_FIQ(1)));
        /* The drive's READY on IOC control bit 2, high when ready */
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 2,
                           qdev_get_gpio_in_named(DEVICE(ams->ioc), "ctrl", 2));
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 3,
                           qdev_get_gpio_in(DEVICE(ams->ioc),
                                            IOC_GPIO_IRQB(4)));

        /* 6551 serial port: its interrupt is IRQ B bit 2 */
        dev = qdev_new(TYPE_MOS6551);
        qdev_prop_set_chr(dev, "chardev", serial_hd(0));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        ams->acia = MOS6551(dev);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(DEVICE(ams->ioc),
                                            IOC_GPIO_IRQB(2)));

        /*
         * Printer port: data and strobe in the bank 5 latches.  BUSY (IRQ A
         * bit 0, low when busy) reads not busy; ACK idles high.
         */
        if (parallel_hds[0]) {
            qemu_chr_fe_init(&ams->prn, parallel_hds[0], &error_fatal);
        }
        ams->prn_ack_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                          archimedes_prn_ack_cb, ams);
        qemu_irq_raise(qdev_get_gpio_in(DEVICE(ams->ioc), IOC_GPIO_IRQA(0)));
        qemu_irq_raise(qdev_get_gpio_in(DEVICE(ams->ioc), IOC_GPIO_IRQA(2)));
    }

    /*
     * ICS ideA IDE card in the internal expansion slot, slot 1, given its
     * ROM: IDEFS is in the ROM, so RISC OS needs nothing on disc.
     */
    /*
     * ST506 discs on the A4x0/R140 board: -drive if=ide,index=0 and 1, of
     * 256-byte sectors; the cylinders follow from the size.
     */
    if (amc->st506) {
        if (ams->st506_heads < 1 || ams->st506_heads > 16 ||
            ams->st506_secs < 1 || ams->st506_secs > 64) {
            error_report("st506-heads must be 1 to 16, st506-secs 1 to 64");
            exit(1);
        }
        dev = qdev_new(TYPE_HD63463);
        for (n = 0; n < HD63463_DRIVES; n++) {
            DriveInfo *di = drive_get(IF_IDE, 0, n);
            BlockBackend *blk;
            int64_t len;
            char prop[8];

            if (!di) {
                continue;
            }
            blk = blk_by_legacy_dinfo(di);
            len = blk_getlength(blk);
            if (len <= 0) {
                error_report("cannot get the size of ST506 disc %u", n);
                exit(1);
            }
            snprintf(prop, sizeof(prop), "drive%u", n);
            qdev_prop_set_drive(dev, prop, blk);
            snprintf(prop, sizeof(prop), "cyls%u", n);
            qdev_prop_set_uint32(dev, prop,
                                 len / (ams->st506_heads * ams->st506_secs *
                                        256));
            snprintf(prop, sizeof(prop), "heads%u", n);
            qdev_prop_set_uint32(dev, prop, ams->st506_heads);
            snprintf(prop, sizeof(prop), "secs%u", n);
            qdev_prop_set_uint32(dev, prop, ams->st506_secs);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        ams->hdc = HD63463(dev);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(DEVICE(ams->ioc),
                                            IOC_GPIO_IRQB(3)));
    }

    /* Expansion cards: their IRQs are wired together */
    ams->podule_or = qdev_new(TYPE_OR_IRQ);
    qdev_prop_set_uint16(ams->podule_or, "num-lines", 4);
    qdev_realize_and_unref(ams->podule_or, NULL, &error_fatal);
    qdev_connect_gpio_out(ams->podule_or, 0,
                          qdev_get_gpio_in(DEVICE(ams->ioc),
                                           IOC_GPIO_IRQB(5)));

    if (ams->ics_ide_rom) {
        AcornICSIDEState *ics;

        if (amc->podule_slots != 1) {
            error_report("the ICS ideA card is for the A3000's internal slot");
            exit(1);
        }
        dev = qdev_new(TYPE_ACORN_ICS_IDE);
        qdev_prop_set_string(dev, "romfile", ams->ics_ide_rom);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        ics = ACORN_ICS_IDE(dev);
        acorn_ics_ide_attach(ics, drive_get(IF_IDE, 0, 0),
                             drive_get(IF_IDE, 0, 1));
        /* the A3000's internal slot answers as slot 1 */
        archimedes_add_podule(ams, 1, dev);
    }

    /* Acorn AKA31 SCSI card in slot 0; -drive if=scsi gives its disks */
    if (ams->scsi_rom) {
        if (amc->podule_slots < 4) {
            error_report("this machine has no slot for the AKA31 SCSI card");
            exit(1);
        }
        dev = qdev_new(TYPE_ACORN_AKA31);
        qdev_prop_set_string(dev, "romfile", ams->scsi_rom);
        object_property_add_child(OBJECT(machine), "aka31", OBJECT(dev));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        scsi_bus_legacy_handle_cmdline(acorn_aka31_scsi_bus(dev));
        archimedes_add_podule(ams, 0, dev);
    }

    /* Acorn AKA25 Ethernet (Ether1) in slot 1, when -nic asks for one */
    if (amc->podule_slots >= 4) {
        dev = qemu_create_nic_device(TYPE_ACORN_ETHER1, true, "ether1");
        if (dev) {
            object_property_add_child(OBJECT(machine), "ether1",
                                      OBJECT(dev));
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            archimedes_add_podule(ams, 1, dev);
        }
        /* Acorn AEH54 Ethernet (Ether3) in slot 2, for -nic model=ether3 */
        dev = qemu_create_nic_device(TYPE_ACORN_ETHER3, false, "ether3");
        if (dev) {
            qdev_prop_set_string(dev, "romfile", "ether3.rom");
            object_property_add_child(OBJECT(machine), "ether3",
                                      OBJECT(dev));
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            archimedes_add_podule(ams, 2, dev);
        }
    }

    /* VIDC */
    dev = qdev_new(TYPE_ACORN_VIDC);
    object_property_set_link(OBJECT(dev), "memc", OBJECT(ams->memc),
                             &error_fatal);
    object_property_set_link(OBJECT(dev), "ram", OBJECT(machine->ram),
                             &error_fatal);
    if (machine->audiodev) {
        qdev_prop_set_string(dev, "audiodev", machine->audiodev);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    ams->vidc = ACORN_VIDC(dev);
    ams->memc->vidc = dev;
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(DEVICE(ams->ioc), IOC_GPIO_IRQA(3)));
}

static char *archimedes_get_ics_ide_rom(Object *obj, Error **errp)
{
    return g_strdup(ARCHIMEDES_MACHINE(obj)->ics_ide_rom);
}

static void archimedes_set_ics_ide_rom(Object *obj, const char *value,
                                       Error **errp)
{
    ArchimedesMachineState *ams = ARCHIMEDES_MACHINE(obj);

    g_free(ams->ics_ide_rom);
    ams->ics_ide_rom = g_strdup(value);
}

static char *archimedes_get_scsi_rom(Object *obj, Error **errp)
{
    return g_strdup(ARCHIMEDES_MACHINE(obj)->scsi_rom);
}

static void archimedes_set_scsi_rom(Object *obj, const char *value,
                                    Error **errp)
{
    ArchimedesMachineState *ams = ARCHIMEDES_MACHINE(obj);

    g_free(ams->scsi_rom);
    ams->scsi_rom = g_strdup(value);
}

static void archimedes_instance_init(Object *obj)
{
    ArchimedesMachineState *ams = ARCHIMEDES_MACHINE(obj);
    ArchimedesMachineClass *amc = ARCHIMEDES_MACHINE_GET_CLASS(obj);

    ams->st506_heads = amc->st506_heads ?: 8;
    ams->latch_a = 0xff;
    ams->st506_secs = 32;
}

static void archimedes_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->init = archimedes_init;
    mc->max_cpus = 1;
    mc->default_ram_id = "acorn.ram";
    mc->block_default_type = IF_NONE;
    mc->no_cdrom = true;
    machine_add_audiodev_property(mc);
    object_class_property_add_str(oc, "ics-ide-rom",
                                  archimedes_get_ics_ide_rom,
                                  archimedes_set_ics_ide_rom);
    object_class_property_set_description(oc, "ics-ide-rom",
        "ROM of an ICS ideA IDE card for the internal slot: fits the card");
    object_class_property_add_str(oc, "scsi-rom", archimedes_get_scsi_rom,
                                  archimedes_set_scsi_rom);
    object_class_property_set_description(oc, "scsi-rom",
        "ROM of an Acorn AKA31 SCSI card: fits the card in slot 0");
    object_class_property_add_uint32_ptr(oc, "st506-heads",
        offsetof(ArchimedesMachineState, st506_heads),
        OBJ_PROP_FLAG_READWRITE);
    object_class_property_set_description(oc, "st506-heads",
        "Heads of the ST506 discs (default 8; 4 on the A420)");
    object_class_property_add_uint32_ptr(oc, "st506-secs",
        offsetof(ArchimedesMachineState, st506_secs),
        OBJ_PROP_FLAG_READWRITE);
    object_class_property_set_description(oc, "st506-secs",
        "Sectors (256 bytes) a track of the ST506 discs (default 32)");
}

/* The BBC A3000: ARM2 at 8 MHz, up to 4 MB, one mini expansion slot */
static void a3000_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    ArchimedesMachineClass *amc = ARCHIMEDES_MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("arm2"),
        ARM_CPU_TYPE_NAME("arm250"),
        ARM_CPU_TYPE_NAME("arm3"),
        NULL
    };

    mc->desc = "BBC A3000 (ARM2)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm2");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 4 * MiB;
    amc->rom_name = "riscos200.rom";
    amc->rom_max = 4 * MiB;
    amc->podule_slots = 1;
    amc->max_memcs = 1;
}

/*
 * The A540: ARM3 at 26 MHz, 4 to 16 MB on up to four MEMCs, four
 * expansion slots (SCSI as standard).  Acorn's R260 workstation is the
 * same machine.
 */
static void a540_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    ArchimedesMachineClass *amc = ARCHIMEDES_MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("arm3"),
        ARM_CPU_TYPE_NAME("arm2"),
        NULL
    };

    mc->desc = "Acorn A540 (ARM3)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm3");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 4 * MiB;
    amc->rom_name = "riscos310.rom";
    amc->rom_max = 4 * MiB;
    amc->podule_slots = 4;
    amc->max_memcs = 4;
}

/*
 * The R140: Acorn's RISC iX workstation on the A440 board. ARM2 at 8 MHz,
 * 4 MB, the internal ST506 controller (HD63463), four expansion slots.
 */
static void r140_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    ArchimedesMachineClass *amc = ARCHIMEDES_MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("arm2"),
        ARM_CPU_TYPE_NAME("arm3"),
        NULL
    };

    mc->desc = "Acorn R140 (ARM2, ST506)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm2");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 4 * MiB;
    amc->rom_name = "riscos200.rom";
    amc->rom_max = 4 * MiB;
    amc->podule_slots = 4;
    amc->max_memcs = 1;
    amc->st506 = true;
}

/*
 * The A420: ARM2 at 8 MHz, 2 MB, on the A400 board with the ST506
 * controller (HD63463) and four expansion slots, as sold with Arthur 1.20.
 * Its 20 MB drive is one of Acorn's ST506 shapes (Miniscribe 8425, Kalok
 * KL320): 615 cylinders, 4 heads, 32 sectors of 256 bytes.
 */
static void a420_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    ArchimedesMachineClass *amc = ARCHIMEDES_MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("arm2"),
        ARM_CPU_TYPE_NAME("arm3"),
        NULL
    };

    mc->desc = "Acorn Archimedes 420 (ARM2, ST506)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm2");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 2 * MiB;
    amc->rom_name = "arthur120.rom";
    amc->rom_max = 4 * MiB;
    amc->podule_slots = 4;
    amc->max_memcs = 1;
    amc->st506 = true;
    amc->st506_heads = 4;
}

/*
 * The A5000: ARM3 at 25 MHz, 2 or 4 MB, the IOEB and the 82C710 (a high
 * density floppy drive, IDE, serial and printer), four expansion slots.
 */
static void a5000_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    ArchimedesMachineClass *amc = ARCHIMEDES_MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("arm3"),
        NULL
    };

    mc->desc = "Acorn A5000 (ARM3, IDE)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm3");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 4 * MiB;
    amc->rom_name = "riscos310.rom";
    amc->rom_max = 4 * MiB;
    amc->podule_slots = 4;
    amc->max_memcs = 1;
    amc->ioeb = true;
}

static const TypeInfo archimedes_types[] = {
    {
        .name = TYPE_ARCHIMEDES_MACHINE,
        .parent = TYPE_MACHINE,
        .abstract = true,
        .instance_size = sizeof(ArchimedesMachineState),
        .instance_init = archimedes_instance_init,
        .class_size = sizeof(ArchimedesMachineClass),
        .class_init = archimedes_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("a3000"),
        .parent = TYPE_ARCHIMEDES_MACHINE,
        .class_init = a3000_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("a540"),
        .parent = TYPE_ARCHIMEDES_MACHINE,
        .class_init = a540_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("r140"),
        .parent = TYPE_ARCHIMEDES_MACHINE,
        .class_init = r140_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("a420"),
        .parent = TYPE_ARCHIMEDES_MACHINE,
        .class_init = a420_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("a5000"),
        .parent = TYPE_ARCHIMEDES_MACHINE,
        .class_init = a5000_class_init,
    },
};

DEFINE_TYPES(archimedes_types)
