/*
 * SGI Indy (IP24)
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "hw/audio/sgi_hal2.h"
#include "hw/core/boards.h"
#include "hw/core/clock.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/display/hostgl.h"
#include "hw/display/sgi_newport.h"
#include "hw/mips/mips.h"
#include "hw/mips/sgi_hostcall.h"
#include "hw/mips/sgi_indy.h"
#include "hw/scsi/scsi.h"
#include "net/net.h"
#include "qapi/error.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/mips/cpu.h"

#define TYPE_INDY_MACHINE MACHINE_TYPE_NAME("indy")
OBJECT_DECLARE_SIMPLE_TYPE(IndyMachineState, INDY_MACHINE)

#define PROM_BASE           0x1fc00000
#define PROM_SPACE          (1 * MiB)
#define PROM_SIZE           (512 * KiB)

#define GIO_BASE            0x18000000
#define GIO_SIZE            0x07a00000
#define NEWPORT_BASE        0x1f000000
#define HPC_2ND_BASE        0x1f980000
#define HPC_2ND_SIZE        0x00010000
#define MC_BASE             0x1fa00000
#define HPC1_BASE           0x1fb00000
#define HPC1_SIZE           0x00080000
#define HPC3_BASE           0x1fb80000
#define HAL2_BASE           (HPC3_BASE + 0x58000)
#define HAL2_VOLUME_BASE    (HPC3_BASE + 0x58800)
#define IOC_BASE            (HPC3_BASE + 0x59800)
#define EISA_HOLE_BASE      0x02080000
#define EISA_HOLE_SIZE      0x00010000

#define MAX_BANK_MB         128

struct IndyMachineState {
    MachineState parent_obj;

    char *nvram_file;
    bool irix_idle;
    bool host_gl;
    DeviceState *mc;
    MemoryRegion bus_error, gio_timeout, prom;
    MemoryRegion hole[3];
};

/* Nothing decodes the address: the MC notes it, and the CPU reads ones */
static uint64_t indy_bus_error_read(void *opaque, hwaddr addr, unsigned size)
{
    IndyMachineState *s = opaque;

    sgi_mc_cpu_error(s->mc, addr);
    return ~0ull;
}

static void indy_bus_error_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    IndyMachineState *s = opaque;

    sgi_mc_cpu_error(s->mc, addr);
}

static const MemoryRegionOps indy_bus_error_ops = {
    .read = indy_bus_error_read,
    .write = indy_bus_error_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl.max_access_size = 8,
};

/*
 * No board answers in this GIO slot.  The PROM and the kernel look for boards
 * with reads that end in a bus error.
 */
static MemTxResult indy_gio_read(void *opaque, hwaddr addr, uint64_t *data,
                                 unsigned size, MemTxAttrs attrs)
{
    IndyMachineState *s = opaque;

    *data = ~0ull;
    return sgi_mc_gio_timeout(s->mc, GIO_BASE + addr) ? MEMTX_ERROR : MEMTX_OK;
}

static MemTxResult indy_gio_write(void *opaque, hwaddr addr, uint64_t data,
                                  unsigned size, MemTxAttrs attrs)
{
    IndyMachineState *s = opaque;

    sgi_mc_gio_timeout(s->mc, GIO_BASE + addr);
    return MEMTX_OK;
}

static const MemoryRegionOps indy_gio_ops = {
    .read_with_attrs = indy_gio_read,
    .write_with_attrs = indy_gio_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl.max_access_size = 8,
};

/* Addresses of the Indigo2's chips: no error, and nothing there */
static uint64_t indy_hole_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void indy_hole_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
}

static const MemoryRegionOps indy_hole_ops = {
    .read = indy_hole_read,
    .write = indy_hole_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl.max_access_size = 8,
};

static void main_cpu_reset(void *opaque)
{
    cpu_reset(CPU(opaque));
}

static void indy_load_prom(IndyMachineState *s, const char *firmware)
{
    g_autofree char *filename = NULL;
    uint8_t *p;
    int size;

    memory_region_init_rom(&s->prom, NULL, "indy.prom", PROM_SPACE,
                           &error_fatal);
    memory_region_add_subregion(get_system_memory(), PROM_BASE, &s->prom);
    p = memory_region_get_ram_ptr(&s->prom);
    memset(p, 0xff, PROM_SPACE);

    if (!firmware && qtest_enabled()) {
        return;
    }
    if (!firmware) {
        error_report("The Indy needs its PROM: -bios FILE (512 KiB)");
        exit(1);
    }
    filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, firmware);
    size = filename ? load_image_size(filename, p, PROM_SPACE) : -1;
    if (size < 256 * KiB) {
        error_report("Could not load the Indy PROM '%s'", firmware);
        exit(1);
    }
}

/* Fill the four banks with the SIMM sizes an Indy takes */
static void indy_ram_banks(uint64_t ram_size, uint32_t bank_mb[SGI_MC_BANKS])
{
    uint64_t left = ram_size / MiB;
    int i;

    for (i = 0; i < SGI_MC_BANKS; i++) {
        bank_mb[i] = left ? pow2floor(MIN(left, MAX_BANK_MB)) : 0;
        left -= bank_mb[i];
    }
    if (left || ram_size % (8 * MiB) || ram_size < 16 * MiB) {
        error_report("RAM size must be 16 MiB to 512 MiB, made of at most "
                     "four banks of 8, 16, 32, 64 or 128 MiB");
        exit(1);
    }
}

static void indy_init(MachineState *machine)
{
    IndyMachineState *s = INDY_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    static const struct {
        const char *name;
        hwaddr base;
        uint64_t size;
    } holes[] = {
        { "indy.eisa", EISA_HOLE_BASE, EISA_HOLE_SIZE },
        { "indy.hpc-2", HPC_2ND_BASE, HPC_2ND_SIZE },
        { "indy.hpc1", HPC1_BASE, HPC1_SIZE },
    };
    uint32_t bank_mb[SGI_MC_BANKS];
    DeviceState *hpc3, *ioc, *hal2, *newport;
    Clock *cpuclk;
    bool r5000 = !strcmp(machine->cpu_type, MIPS_CPU_TYPE_NAME("R5000"));
    MIPSCPU *cpu;
    int i;

    indy_ram_banks(machine->ram_size, bank_mb);

    cpuclk = clock_new(OBJECT(machine), "cpu-refclk");
    clock_set_hz(cpuclk, r5000 ? 180000000 : 150000000);
    cpu = mips_cpu_create_with_clock(machine->cpu_type, cpuclk, true);
    /* on an R5000 IRIX itself executes WAIT when idle */
    cpu->irix_idle = s->irix_idle && !r5000;
    qemu_register_reset(main_cpu_reset, cpu);
    cpu_mips_irq_init_cpu(cpu);
    cpu_mips_clock_init(cpu);

    s->mc = qdev_new(TYPE_SGI_MC);
    object_property_add_child(OBJECT(machine), "mc", OBJECT(s->mc));
    qdev_prop_set_bit(s->mc, "scache", !r5000);
    sgi_mc_set_ram(s->mc, machine->ram, bank_mb);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->mc), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->mc), 0, MC_BASE);

    memory_region_init_io(&s->bus_error, OBJECT(machine), &indy_bus_error_ops,
                          s, "indy.bus-error", 4 * GiB);
    memory_region_add_subregion_overlap(sysmem, 0, &s->bus_error, -10);
    memory_region_init_io(&s->gio_timeout, OBJECT(machine), &indy_gio_ops, s,
                          "indy.gio", GIO_SIZE);
    memory_region_add_subregion_overlap(sysmem, GIO_BASE, &s->gio_timeout, -5);
    for (i = 0; i < ARRAY_SIZE(holes); i++) {
        memory_region_init_io(&s->hole[i], OBJECT(machine), &indy_hole_ops, s,
                              holes[i].name, holes[i].size);
        memory_region_add_subregion(sysmem, holes[i].base, &s->hole[i]);
    }
    indy_load_prom(s, machine->firmware);

    ioc = qdev_new(TYPE_SGI_IOC2);
    object_property_add_child(OBJECT(machine), "ioc", OBJECT(ioc));
    /* channel B is serial port 1 */
    qdev_prop_set_chr(ioc, "chrB", serial_hd(0));
    qdev_prop_set_chr(ioc, "chrA", serial_hd(1));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(ioc), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(ioc), 0, IOC_BASE, 1);
    for (i = 0; i < 5; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(ioc), i, cpu->env.irq[2 + i]);
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(s->mc), 0,
                       qdev_get_gpio_in(ioc, SGI_IOC_L0(SGI_L0_MC_DMA)));

    hpc3 = qdev_new(TYPE_SGI_HPC3);
    object_property_add_child(OBJECT(machine), "hpc3", OBJECT(hpc3));
    if (s->nvram_file) {
        qdev_prop_set_string(hpc3, "nvram", s->nvram_file);
    }
    qemu_configure_nic_device(hpc3, true, "seeq8003");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(hpc3), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(hpc3), 0, HPC3_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(hpc3), SGI_HPC3_IRQ_SCSI,
                       qdev_get_gpio_in(ioc, SGI_IOC_L0(SGI_L0_SCSI0)));
    sysbus_connect_irq(SYS_BUS_DEVICE(hpc3), SGI_HPC3_IRQ_ENET,
                       qdev_get_gpio_in(ioc, SGI_IOC_L0(SGI_L0_ETHERNET)));
    sysbus_connect_irq(SYS_BUS_DEVICE(hpc3), SGI_HPC3_IRQ_PBUS,
                       qdev_get_gpio_in(ioc, SGI_IOC_L1(SGI_L1_HPC_DMA)));
    scsi_bus_legacy_handle_cmdline(&sgi_hpc3_scsi(hpc3)->bus);

    hal2 = qdev_new(TYPE_SGI_HAL2);
    object_property_add_child(OBJECT(machine), "hal2", OBJECT(hal2));
    if (machine->audiodev) {
        qdev_prop_set_string(hal2, "audiodev", machine->audiodev);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(hal2), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(hal2), 0, HAL2_BASE, 1);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(hal2), 1, HAL2_VOLUME_BASE, 1);
    sgi_hpc3_set_hal2(hpc3, hal2);

    if (machine->enable_graphics) {
        newport = qdev_new(TYPE_SGI_NEWPORT);
        object_property_add_child(OBJECT(machine), "newport",
                                  OBJECT(newport));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(newport), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(newport), 0, NEWPORT_BASE);
        sysbus_connect_irq(SYS_BUS_DEVICE(newport), 0,
                           qdev_get_gpio_in(ioc,
                                            SGI_IOC_L1(SGI_L1_RETRACE)));
        sysbus_connect_irq(SYS_BUS_DEVICE(newport), 1,
                           qdev_get_gpio_in(ioc, SGI_IOC_L0(SGI_L0_FIFO)));
        if (s->host_gl) {
            if (hostgl_init()) {
                sgi_hostcall_init(cpu);
                hostgl_set_display(sgi_newport_present, newport);
            } else {
                warn_report("host-gl: no usable OpenGL on this host; the "
                            "guest's own is used");
            }
        }
    }
}

/*
 * IRIX's EFS CD-ROMs have 512-byte blocks, which its driver and the PROM ask
 * for with MODE SELECT. mediad knows the Sony drive that SGI sold.
 */
static GlobalProperty indy_compat[] = {
    { "scsi-cd", "vendor", "SONY" },
    { "scsi-cd", "product", "CD-ROM CDU-76S" },
    { "scsi-cd", "ver", "1.0" },
    { "scsi-cd", "quirk_mode_page_set_block_size", "on" },
    { "scsi-cd", "quirk_mode_page_truncated", "on" },
    { "scsi-cd", "quirk_mode_sense_rom_use_dbd", "on" },
    { "scsi-cd", "quirk_mode_sense_rom_wp", "on" },
    { "scsi-hd", "vendor", "SGI" },
    { "scsi-hd", "product", "LEMU DISK" },
};

static char *indy_get_nvram(Object *obj, Error **errp)
{
    return g_strdup(INDY_MACHINE(obj)->nvram_file);
}

static void indy_set_nvram(Object *obj, const char *value, Error **errp)
{
    IndyMachineState *s = INDY_MACHINE(obj);

    g_free(s->nvram_file);
    s->nvram_file = g_strdup(value);
}

static bool indy_get_irix_idle(Object *obj, Error **errp)
{
    return INDY_MACHINE(obj)->irix_idle;
}

static void indy_set_irix_idle(Object *obj, bool value, Error **errp)
{
    INDY_MACHINE(obj)->irix_idle = value;
}

static bool indy_get_host_gl(Object *obj, Error **errp)
{
    return INDY_MACHINE(obj)->host_gl;
}

static void indy_set_host_gl(Object *obj, bool value, Error **errp)
{
    INDY_MACHINE(obj)->host_gl = value;
}

static void indy_instance_init(Object *obj)
{
    INDY_MACHINE(obj)->irix_idle = true;
}

static void indy_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = {
        MIPS_CPU_TYPE_NAME("R4400SC"),
        MIPS_CPU_TYPE_NAME("R5000"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "SGI Indy (IP24)";
    mc->init = indy_init;
    mc->block_default_type = IF_SCSI;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("R4400SC");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_id = "indy.ram";
    mc->default_ram_size = 128 * MiB;
    mc->default_nic = TYPE_SGI_HPC3;
    compat_props_add(mc->compat_props, indy_compat, G_N_ELEMENTS(indy_compat));
    machine_add_audiodev_property(mc);
    object_class_property_add_str(oc, "nvram", indy_get_nvram,
                                  indy_set_nvram);
    object_class_property_set_description(oc, "nvram",
                                          "File backing the 8KB NVRAM");
    object_class_property_add_bool(oc, "irix-idle", indy_get_irix_idle,
                                   indy_set_irix_idle);
    object_class_property_set_description(oc, "irix-idle",
        "Halt the CPU in the IRIX idle loop instead of spinning");
    object_class_property_add_bool(oc, "host-gl", indy_get_host_gl,
                                   indy_set_host_gl);
    object_class_property_set_description(oc, "host-gl",
        "Let guest programs with LEMU's libGL draw with the host's OpenGL");
}

static const TypeInfo indy_type = {
    .name = TYPE_INDY_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(IndyMachineState),
    .instance_init = indy_instance_init,
    .class_init = indy_class_init,
};

static void indy_register_types(void)
{
    type_register_static(&indy_type);
}

type_init(indy_register_types)
