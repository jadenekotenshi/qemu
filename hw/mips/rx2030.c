/*
 * MIPS RC2030 (M/12 "Jupiter" server, 1989)
 *
 * An R2000A with an R2010A FPU at 16.67 MHz, up to 16 MiB of RAM, and an
 * NEC V50 I/O processor (rx2030_iop.c) that runs all the I/O. The RS2030
 * is the same board with a 1280x1024 graphics board, keyboard and mouse.
 *
 * The R2000 stays in reset until the IOP has run its power-on tests and
 * copied the R2000 PROM into RAM.
 *
 * R2000 physical memory:
 *   00000000-00ffffff  RAM
 *   02000000-02000003  IOP command and status register (byte 3)
 *   1fc00000-1fc00fff  RAM page 0 again, read-only: the IOP copies the
 *                      R2000 PROM into RAM and puts the reset code here
 *
 * Serial ports: the first -serial is SCC channel B (tty1, the console),
 * the second is SCC channel A (tty0).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/clock.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/misc/unimp.h"
#include "system/address-spaces.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/mips/cpu.h"

#include "rx2030_iop.h"

#define RX2030_VIDEO_BASE   0x01000000
#define RX2030_CMDREG_BASE  0x02000000
#define RX2030_PROM_BASE    0x1fc00000

#define TYPE_RC2030_MACHINE MACHINE_TYPE_NAME("rc2030")
OBJECT_DECLARE_SIMPLE_TYPE(RX2030MachineState, RC2030_MACHINE)

struct RX2030MachineState {
    MachineState parent_obj;

    char *nvram_file;
    MIPSCPU *cpu;
};

static void rx2030_cpu_reset(void *opaque)
{
    MIPSCPU *cpu = opaque;

    /* start_powered_off: the R2000 waits until the IOP releases it */
    cpu_reset(CPU(cpu));
}

static void rx2030_r2000_run(CPUState *cs, run_on_cpu_data data)
{
    cpu_reset(cs);
    cs->halted = data.host_int;
}

/* the IOP holds the R2000 in reset (level 1) or lets it run (level 0) */
static void rx2030_r2000_reset(void *opaque, int n, int level)
{
    RX2030MachineState *rms = opaque;

    async_run_on_cpu(CPU(rms->cpu), rx2030_r2000_run,
                     RUN_ON_CPU_HOST_INT(!!level));
}

static void rx2030_init(MachineState *machine)
{
    static const int r2k_int[4] = { 0, 1, 2, 4 };
    RX2030MachineState *rms = RC2030_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *prom = g_new(MemoryRegion, 1);
    CPUMIPSState *env;
    Clock *cpuclk;
    DeviceState *iop;
    SysBusDevice *sbd;
    int i;

    if (machine->ram_size != 4 * MiB && machine->ram_size != 8 * MiB &&
        machine->ram_size != 12 * MiB && machine->ram_size != 16 * MiB) {
        error_report("rc2030: RAM must be 4, 8, 12 or 16 MiB");
        exit(1);
    }

    /* 33.33 MHz crystal, divided by 2 */
    cpuclk = clock_new(OBJECT(machine), "cpu-refclk");
    clock_set_hz(cpuclk, 16666667);
    rms->cpu = mips_cpu_create_with_clock(machine->cpu_type, cpuclk, true);
    CPU(rms->cpu)->start_powered_off = true;
    qemu_register_reset(rx2030_cpu_reset, rms->cpu);
    /* no Count/Compare timer: the R2000 has none */
    cpu_mips_irq_init_cpu(rms->cpu);
    env = &rms->cpu->env;

    memory_region_add_subregion(sysmem, 0, machine->ram);
    memory_region_init_alias(prom, NULL, "rx2030.prom", machine->ram,
                             0, 4 * KiB);
    memory_region_set_readonly(prom, true);
    memory_region_add_subregion(sysmem, RX2030_PROM_BASE, prom);

    iop = qdev_new(TYPE_RX2030_IOP);
    if (machine->firmware) {
        qdev_prop_set_string(iop, "romfile", machine->firmware);
    } else if (!qtest_enabled()) {
        warn_report("rc2030: no -bios given, so the I/O processor has no "
                    "EPROM image and nothing runs (see machines/rc2030)");
    }
    if (rms->nvram_file) {
        qdev_prop_set_string(iop, "nvram", rms->nvram_file);
    }
    /* RISC/os uses tty0, SCC channel A, as the console */
    qdev_prop_set_chr(iop, "chrA", serial_hd(0));
    qdev_prop_set_chr(iop, "chrB", serial_hd(1));
    sbd = SYS_BUS_DEVICE(iop);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, RX2030_CMDREG_BASE);

    /*
     * The RS2030 video board (frame buffer, Bt458) sits here. Without it
     * the bus ignores writes, and the PROM writes there all the same.
     */
    create_unimplemented_device("rx2030.video", RX2030_VIDEO_BASE, 16 * MiB);

    /*
     * R2000 interrupt n is CPU interrupt input n + 2 (Cause.IP).
     * Interrupt 3 is the R2010 FPU, interrupt 5 the RS2030 vertical blank.
     */
    for (i = 0; i < ARRAY_SIZE(r2k_int); i++) {
        qdev_connect_gpio_out_named(iop, "r2000-irq", i,
                                    env->irq[2 + r2k_int[i]]);
    }
    qdev_connect_gpio_out_named(iop, "r2000-reset", 0,
                                qemu_allocate_irq(rx2030_r2000_reset,
                                                  rms, 0));
}

static char *rx2030_get_nvram(Object *obj, Error **errp)
{
    return g_strdup(RC2030_MACHINE(obj)->nvram_file);
}

static void rx2030_set_nvram(Object *obj, const char *value, Error **errp)
{
    RX2030MachineState *rms = RC2030_MACHINE(obj);

    g_free(rms->nvram_file);
    rms->nvram_file = g_strdup(value);
}

static void rc2030_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "MIPS RC2030 (work in progress)";
    mc->init = rx2030_init;
    mc->default_cpu_type = MIPS_CPU_TYPE_NAME("R2000");
    mc->default_ram_size = 16 * MiB;
    mc->default_ram_id = "rx2030.ram";
    mc->no_parallel = 1;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;

    object_class_property_add_str(oc, "nvram", rx2030_get_nvram,
                                  rx2030_set_nvram);
    object_class_property_set_description(oc, "nvram",
        "File for the 64 bytes of DS1287 clock and NVRAM; kept up to date");
}

static const TypeInfo rx2030_machine_types[] = {
    {
        .name = TYPE_RC2030_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(RX2030MachineState),
        .class_init = rc2030_class_init,
    },
};

DEFINE_TYPES(rx2030_machine_types)
