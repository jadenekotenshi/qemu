/*
 * Acorn Risc PC 600, 700 and StrongARM.
 *
 * An ARM610, ARM710 or SA-110 with its own MMU, the IOMD (interrupts,
 * timers, PS/2 keyboard, quadrature mouse, DMA), the VIDC20 (video and
 * 16-bit sound) and an SMC FDC37C665GT Super I/O (floppy, IDE, serial,
 * printer), modelled by the 82C710 the A5000 has, as both answer at the
 * same PC ports.  The physical map:
 *
 *   0x00000000  ROM (mirrored through 16 MB)
 *   0x02000000  VRAM (1 or 2 MB, mirrored through 16 MB)
 *   0x03000000  I/O: IOMD (bank 0), the Super I/O at 0x03010000 + port
 *               * 4 (floppy DMA at 0x03012000), the mouse buttons at
 *               0x03310000, expansion cards (banks 4 and 7, and their
 *               MEMC space at 0x03000000 with bit 21 clear)
 *   0x03400000  VIDC20 (writes)
 *   0x08000000  expansion card EASI space
 *   0x10000000  DRAM, SIMM 0 (mirrored through 64 MB)
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the Risc PC Technical Reference Manual, the IOMD and
 * VIDC20 datasheets and RPCEmu.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "system/qtest.h"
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
#include "hw/arm/acorn_riscpc.h"
#include "hw/i2c/i2c.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/arm/cpu.h"
#include "cpu.h"

#define RPC_ROM_BASE     0x00000000
#define RPC_VRAM_BASE    0x02000000
#define RPC_IO_BASE      0x03000000
#define RPC_EASI_BASE    0x08000000
#define RPC_DRAM_BASE    0x10000000
#define RPC_DRAM_BANK    (64 * MiB)

#define TYPE_RISCPC_MACHINE MACHINE_TYPE_NAME("riscpc")
OBJECT_DECLARE_TYPE(RiscPCMachineState, RiscPCMachineClass, RISCPC_MACHINE)

struct RiscPCMachineClass {
    MachineClass parent_class;
    const char *rom_name;
};

struct RiscPCMachineState {
    MachineState parent_obj;

    ARMCPU *cpu;
    AcornIOMDState *iomd;
    AcornVIDC20State *vidc;
    Acorn82C710State *c710;
    uint32_t vram_size;

    MemoryRegion rom, vram, io, easi, empty;
    MemoryRegion podule_ioc_alias[4];
    MemoryRegion rom_alias[8], vram_alias[16], ram_alias[64];
};

/* ---- I/O space: 0x03000000 to 0x03ffffff ---- */

static bool riscpc_c710_port(hwaddr addr)
{
    return addr >= 0x10000 && addr < 0x12000;
}

static uint64_t riscpc_io_read(void *opaque, hwaddr addr, unsigned size)
{
    RiscPCMachineState *rms = opaque;

    if (addr & 0xc00000) {
        qemu_log_mask(LOG_UNIMP, "riscpc: I/O read 0x%08x\n",
                      (unsigned)(RPC_IO_BASE + addr));
        return 0;
    }
    switch ((addr >> 16) & 7) {
    case 0:
        return acorn_iomd_read(rms->iomd, addr);
    case 1:
    case 2:
        if (addr == 0x310000) {
            return acorn_iomd_buttons(rms->iomd);
        }
        if (riscpc_c710_port(addr)) {
            return acorn_82c710_read(rms->c710, (addr >> 2) & 0x3ff, size);
        }
        if (addr >= 0x12000 && addr <= 0x2a000) {
            return acorn_82c710_dack_read(rms->c710, addr == 0x2a000);
        }
        if ((addr & 0xfff400) == 0x2b000) {
            /* the network card slot: empty */
            return 0xffffffff;
        }
        break;
    case 4:
    case 7:
        /* expansion card space: no cards yet */
        return 0xffff;
    }
    qemu_log_mask(LOG_UNIMP, "riscpc: I/O read 0x%08x\n",
                  (unsigned)(RPC_IO_BASE + addr));
    return 0;
}

static void riscpc_io_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    RiscPCMachineState *rms = opaque;

    if ((addr & 0xc00000) == 0x400000) {
        acorn_vidc20_write(rms->vidc, val);
        return;
    }
    if (addr & 0xc00000) {
        qemu_log_mask(LOG_UNIMP, "riscpc: I/O write 0x%08x = 0x%08x\n",
                      (unsigned)(RPC_IO_BASE + addr), (unsigned)val);
        return;
    }
    switch ((addr >> 16) & 7) {
    case 0:
        acorn_iomd_write(rms->iomd, addr, val);
        return;
    case 1:
    case 2:
        if (riscpc_c710_port(addr)) {
            acorn_82c710_write(rms->c710, (addr >> 2) & 0x3ff, val, size);
            return;
        }
        if (addr >= 0x12000 && addr <= 0x2a000) {
            acorn_82c710_dack_write(rms->c710, val, addr == 0x2a000);
            return;
        }
        if ((addr & 0xfff400) == 0x2b000 || addr == 0x310000) {
            /* the network card slot; &3310000 the IOMD's mouse latch */
            return;
        }
        break;
    case 4:
    case 7:
        return;
    }
    qemu_log_mask(LOG_UNIMP, "riscpc: I/O write 0x%08x = 0x%08x\n",
                  (unsigned)(RPC_IO_BASE + addr), (unsigned)val);
}

static const MemoryRegionOps riscpc_io_ops = {
    .read = riscpc_io_read,
    .write = riscpc_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t riscpc_easi_read(void *opaque, hwaddr addr, unsigned size)
{
    return ~0ULL;
}

static void riscpc_easi_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
}

static const MemoryRegionOps riscpc_easi_ops = {
    .read = riscpc_easi_read,
    .write = riscpc_easi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/*
 * Nothing there: the Risc PC's buses read some value and take writes
 * where no memory answers, as when RISC OS looks for RAM in a SIMM bank;
 * an abort would stop it.
 */
static uint64_t riscpc_empty_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void riscpc_empty_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
}

static const MemoryRegionOps riscpc_empty_ops = {
    .read = riscpc_empty_read,
    .write = riscpc_empty_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void riscpc_cpu_reset(void *opaque)
{
    cpu_reset(CPU(opaque));
}

static void riscpc_load_rom(RiscPCMachineState *rms, MemoryRegion *sysmem)
{
    MachineState *machine = MACHINE(rms);
    RiscPCMachineClass *rmc = RISCPC_MACHINE_GET_CLASS(rms);
    const char *name = machine->firmware ? machine->firmware : rmc->rom_name;
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    int64_t size;
    unsigned n;

    if (!path) {
        if (qtest_enabled()) {
            /* the ROM is not in the tree: tests get a blank one */
            memory_region_init_rom(&rms->rom, NULL, "riscpc.rom", 4 * MiB,
                                   &error_fatal);
            memory_region_add_subregion(sysmem, RPC_ROM_BASE, &rms->rom);
            return;
        }
        error_report("riscpc: cannot find the ROM '%s' (give it with -bios)",
                     name);
        exit(1);
    }
    size = get_image_size(path, NULL);
    if (size <= 0 || size > 16 * MiB || (size & (size - 1))) {
        error_report("riscpc: the ROM '%s' must be a power of two up to "
                     "16 MB", name);
        exit(1);
    }
    memory_region_init_rom(&rms->rom, NULL, "riscpc.rom", size,
                           &error_fatal);
    if (load_image_size(path, memory_region_get_ram_ptr(&rms->rom),
                        size) != size) {
        error_report("riscpc: cannot read the ROM '%s'", name);
        exit(1);
    }
    /* the ROM repeats through the first 16 MB */
    for (n = 0; n * size < 16 * MiB && n < ARRAY_SIZE(rms->rom_alias); n++) {
        if (n == 0) {
            memory_region_add_subregion(sysmem, RPC_ROM_BASE, &rms->rom);
            continue;
        }
        memory_region_init_alias(&rms->rom_alias[n], OBJECT(rms),
                                 "riscpc.rom-mirror", &rms->rom, 0, size);
        memory_region_add_subregion(sysmem, RPC_ROM_BASE + n * size,
                                    &rms->rom_alias[n]);
    }
}

/*
 * The Super I/O: floppy IRQ on IRQ B bit 4 and DRQ on FIQ bit 0, IDE on
 * IRQ B bit 1, serial on FIQ bit 4, the printer on IRQ A bit 0 and the
 * floppy index on IRQ A bit 2.
 */
static void riscpc_init_superio(RiscPCMachineState *rms)
{
    DeviceState *dev = qdev_new(TYPE_ACORN_82C710);
    static const int irq_in[6] = {
        IOMD_GPIO_IRQB(4), IOMD_GPIO_FIQ(0), IOMD_GPIO_IRQB(1),
        IOMD_GPIO_FIQ(4), IOMD_GPIO_IRQA(0), IOMD_GPIO_IRQA(2),
    };
    unsigned n;

    for (n = 0; n < 2; n++) {
        g_autofree char *prop = g_strdup_printf("fdd%u", n);
        DriveInfo *dinfo = drive_get(IF_FLOPPY, 0, n);

        if (!dinfo) {
            dinfo = drive_new(drive_add(IF_FLOPPY, n, NULL, ""), IF_FLOPPY,
                              &error_fatal);
        }
        qdev_prop_set_drive_err(dev, prop, blk_by_legacy_dinfo(dinfo),
                                &error_fatal);
    }
    qdev_prop_set_chr(dev, "chardev", serial_hd(0));
    qdev_prop_set_uint8(dev, "device-id", 0x65);    /* an FDC37C665 */
    if (parallel_hds[0]) {
        qdev_prop_set_chr(dev, "lpt", parallel_hds[0]);
    }
    object_property_add_child(OBJECT(rms), "superio", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    rms->c710 = ACORN_82C710(dev);
    acorn_82c710_attach(rms->c710, drive_get(IF_IDE, 0, 0),
                        drive_get(IF_IDE, 0, 1));
    for (n = 0; n < ARRAY_SIZE(irq_in); n++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), n,
                           qdev_get_gpio_in(DEVICE(rms->iomd), irq_in[n]));
    }
}

/*
 * An Acorn AEH54 Ethernet card (Ether3) in slot 0, when -nic asks for
 * one.  Its IOC space answers at &3240000 at each of the four access
 * timings, its MEMC space at &3000000 (address bit 21 clear; IOMD is at
 * &3200000), and its interrupt is IOMD IRQ B bit 5.  As on the
 * Archimedes, the card takes 32-bit writes from data lines 16-31.
 */
static void riscpc_init_ether3(RiscPCMachineState *rms)
{
    MemoryRegion *sysmem = get_system_memory();
    g_autofree char *rom = qemu_find_file(QEMU_FILE_TYPE_BIOS, "ether3.rom");
    DeviceState *dev;
    SysBusDevice *sbd;

    /* the card's ROM is not in the tree: tests run without the card */
    if (!rom && qtest_enabled()) {
        return;
    }
    dev = qemu_create_nic_device(TYPE_ACORN_ETHER3, true, "ether3");
    if (!dev) {
        return;
    }
    sbd = SYS_BUS_DEVICE(dev);
    qdev_prop_set_string(dev, "romfile", "ether3.rom");
    object_property_add_child(OBJECT(rms), "ether3", OBJECT(dev));
    sysbus_realize_and_unref(sbd, &error_fatal);
    for (unsigned n = 0; n < 4; n++) {
        memory_region_init_alias(&rms->podule_ioc_alias[n], OBJECT(dev),
                                 "riscpc.podule-ioc",
                                 sysbus_mmio_get_region(sbd, 0), 0,
                                 ACORN_PODULE_SPACE);
        memory_region_add_subregion_overlap(sysmem,
            RPC_IO_BASE + 0x240000 + (n << 19), &rms->podule_ioc_alias[n], 1);
    }
    memory_region_add_subregion_overlap(sysmem, RPC_IO_BASE,
                                        sysbus_mmio_get_region(sbd, 1), 1);
    sysbus_connect_irq(sbd, 0,
                       qdev_get_gpio_in(DEVICE(rms->iomd), IOMD_GPIO_IRQB(5)));
}

static void riscpc_init(MachineState *machine)
{
    RiscPCMachineState *rms = RISCPC_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    DeviceState *dev;
    DriveInfo *dinfo;
    I2CSlave *rtc;
    unsigned n;

    if (machine->ram_size < 4 * MiB || machine->ram_size > 2 * RPC_DRAM_BANK ||
        (machine->ram_size & (machine->ram_size - 1))) {
        error_report("RAM size must be a power of two from 4 to 128 MB");
        exit(1);
    }

    /* under everything: the 512 MB IOMD decodes, nothing there */
    memory_region_init_io(&rms->empty, OBJECT(machine), &riscpc_empty_ops,
                          rms, "riscpc.empty", 512 * MiB);
    memory_region_add_subregion_overlap(sysmem, 0, &rms->empty, -1);

    /*
     * DRAM: a double-sided SIMM 0, half of it in each bank (0x10000000
     * and 0x14000000), each half repeated through its 64 MB, as RISC OS
     * sizes it.
     */
    for (n = 0; n < 2 * RPC_DRAM_BANK / (machine->ram_size / 2); n++) {
        uint64_t half = machine->ram_size / 2;
        unsigned bank = n / (RPC_DRAM_BANK / half);
        uint64_t off = (n % (RPC_DRAM_BANK / half)) * half;

        memory_region_init_alias(&rms->ram_alias[n], OBJECT(rms),
                                 "riscpc.ram-bank", machine->ram,
                                 bank * half, half);
        memory_region_add_subregion(sysmem, RPC_DRAM_BASE +
                                    bank * RPC_DRAM_BANK + off,
                                    &rms->ram_alias[n]);
    }

    /* VRAM, repeated through 16 MB */
    if (rms->vram_size != 1 && rms->vram_size != 2) {
        error_report("vram must be 1 or 2 (MB)");
        exit(1);
    }
    memory_region_init_ram(&rms->vram, NULL, "riscpc.vram",
                           rms->vram_size * MiB, &error_fatal);
    for (n = 0; n * rms->vram_size < 16; n++) {
        if (n == 0) {
            memory_region_add_subregion(sysmem, RPC_VRAM_BASE, &rms->vram);
            continue;
        }
        memory_region_init_alias(&rms->vram_alias[n], OBJECT(rms),
                                 "riscpc.vram-mirror", &rms->vram, 0,
                                 rms->vram_size * MiB);
        memory_region_add_subregion(sysmem,
                                    RPC_VRAM_BASE + n * rms->vram_size * MiB,
                                    &rms->vram_alias[n]);
    }

    riscpc_load_rom(rms, sysmem);

    /* CPU */
    rms->cpu = ARM_CPU(object_new(machine->cpu_type));
    qdev_realize(DEVICE(rms->cpu), NULL, &error_fatal);
    qemu_register_reset(riscpc_cpu_reset, rms->cpu);

    /* IOMD */
    dev = qdev_new(TYPE_ACORN_IOMD);
    object_property_add_child(OBJECT(machine), "iomd", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    rms->iomd = ACORN_IOMD(dev);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(DEVICE(rms->cpu), ARM_CPU_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1,
                       qdev_get_gpio_in(DEVICE(rms->cpu), ARM_CPU_FIQ));

    memory_region_init_io(&rms->io, OBJECT(machine), &riscpc_io_ops, rms,
                          "riscpc.io", 16 * MiB);
    memory_region_add_subregion(sysmem, RPC_IO_BASE, &rms->io);
    memory_region_init_io(&rms->easi, OBJECT(machine), &riscpc_easi_ops, rms,
                          "riscpc.easi", 128 * MiB);
    memory_region_add_subregion(sysmem, RPC_EASI_BASE, &rms->easi);

    /* PCF8583 clock and CMOS RAM on IOMD's I2C bus */
    rtc = i2c_slave_new("pcf8583", 0x50);
    dinfo = drive_get(IF_MTD, 0, 0);
    if (dinfo) {
        qdev_prop_set_drive(DEVICE(rtc), "drive", blk_by_legacy_dinfo(dinfo));
    }
    qdev_prop_set_int32(DEVICE(rtc), "year-addr", 0xc0);
    i2c_slave_realize_and_unref(rtc, rms->iomd->i2c, &error_fatal);

    riscpc_init_superio(rms);
    riscpc_init_ether3(rms);

    /* VIDC20 */
    dev = qdev_new(TYPE_ACORN_VIDC20);
    object_property_set_link(OBJECT(dev), "iomd", OBJECT(rms->iomd),
                             &error_fatal);
    if (machine->audiodev) {
        qdev_prop_set_string(dev, "audiodev", machine->audiodev);
    }
    object_property_add_child(OBJECT(machine), "vidc20", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    rms->vidc = ACORN_VIDC20(dev);
}

static void riscpc_instance_init(Object *obj)
{
    RiscPCMachineState *rms = RISCPC_MACHINE(obj);

    rms->vram_size = 2;
}

static void riscpc_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->init = riscpc_init;
    mc->max_cpus = 1;
    mc->default_ram_id = "riscpc.ram";
    mc->default_ram_size = 16 * MiB;
    mc->block_default_type = IF_NONE;
    mc->no_cdrom = true;
    machine_add_audiodev_property(mc);
    object_class_property_add_uint32_ptr(oc, "vram",
        offsetof(RiscPCMachineState, vram_size), OBJ_PROP_FLAG_READWRITE);
    object_class_property_set_description(oc, "vram",
        "VRAM in MB: 1 or 2 (default 2)");
}

static void riscpc600_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    RiscPCMachineClass *rmc = RISCPC_MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("arm610"),
        ARM_CPU_TYPE_NAME("arm710"),
        ARM_CPU_TYPE_NAME("sa110"),
        NULL
    };

    mc->desc = "Acorn Risc PC 600 (ARM610)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm610");
    mc->valid_cpu_types = valid_cpu_types;
    rmc->rom_name = "riscos350.rom";
}

static void riscpc700_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    RiscPCMachineClass *rmc = RISCPC_MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("arm710"),
        ARM_CPU_TYPE_NAME("arm610"),
        ARM_CPU_TYPE_NAME("sa110"),
        NULL
    };

    mc->desc = "Acorn Risc PC 700 (ARM710)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("arm710");
    mc->valid_cpu_types = valid_cpu_types;
    rmc->rom_name = "riscos360.rom";
}

static void riscpcsa_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    RiscPCMachineClass *rmc = RISCPC_MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("sa110"),
        ARM_CPU_TYPE_NAME("arm710"),
        ARM_CPU_TYPE_NAME("arm610"),
        NULL
    };

    mc->desc = "Acorn Risc PC with StrongARM (SA-110)";
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("sa110");
    mc->valid_cpu_types = valid_cpu_types;
    rmc->rom_name = "riscos370.rom";
}

static const TypeInfo riscpc_types[] = {
    {
        .name = TYPE_RISCPC_MACHINE,
        .parent = TYPE_MACHINE,
        .abstract = true,
        .instance_size = sizeof(RiscPCMachineState),
        .instance_init = riscpc_instance_init,
        .class_size = sizeof(RiscPCMachineClass),
        .class_init = riscpc_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("riscpc600"),
        .parent = TYPE_RISCPC_MACHINE,
        .class_init = riscpc600_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("riscpc700"),
        .parent = TYPE_RISCPC_MACHINE,
        .class_init = riscpc700_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("riscpcsa"),
        .parent = TYPE_RISCPC_MACHINE,
        .class_init = riscpcsa_class_init,
    },
};

DEFINE_TYPES(riscpc_types)
