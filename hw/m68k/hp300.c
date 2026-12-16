/*
 * HP 9000/300 (68k) workstations: HP 9000/370 and 9000/380
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * The board follows MAME's hp9k_3xx.cpp (BSD-3-Clause, R. Belmont) and
 * the DIO cards of its bus/hp_dio, with the addresses of NetBSD's hp300
 * port:
 *
 *   0x000000  boot ROM, 128 KB; a write to 0x1fffc sets the LEDs
 *   0x200000  frame buffer of the internal graphics (topcat)
 *   0x420000  8042 keyboard controller (HIL, clock)
 *   0x470000  HP-IB, select code 7
 *   0x500000  98620 DMA controller
 *   0x560000  graphics ROM and registers
 *   0x5f4000  16 bytes of RAM the boot ROM wants
 *   0x5f8000  MC6840 timer, 250 kHz, interrupt level 6
 *   0x600000  DIO cards, 64 KB per select code: 98644 serial at 9,
 *             98265A SCSI at 14, 98643 LAN at 21
 *   top       RAM, up to 0xffffffff
 *
 * The cards interrupt on autovectored levels 1 to 7.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "cpu.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/m68k/hp300.h"
#include "hw/timer/mc6840.h"
#include "hw/scsi/scsi.h"
#include "net/net.h"
#include "system/system.h"
#include "system/reset.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "chardev/char.h"
#include "system/qtest.h"

#define HP300_ROM_SIZE      (128 * KiB)
#define HP300_LED_ADDR      0x1fffc
#define HP300_MAX_SOURCES   16

typedef struct HP300ModelInfo HP300ModelInfo;

#define TYPE_HP300_MACHINE MACHINE_TYPE_NAME("hp300")
OBJECT_DECLARE_TYPE(HP300MachineState, HP300MachineClass, HP300_MACHINE)

struct HP300MachineClass {
    MachineClass parent_class;
    const HP300ModelInfo *info;
};

struct HP300MachineState {
    MachineState parent_obj;

    M68kCPU *cpu;
    DeviceState *hi;
    MemoryRegion rom;
    MemoryRegion sram;
    MemoryRegion ctl040;
    qemu_irq *irq_in;
    uint8_t levels[HP300_MAX_SOURCES];
    int nsources;
    uint8_t led;
    char *graphics;
};

struct HP300ModelInfo {
    const char *name;
    const char *desc;
    const char *cpu;
    const char *rom;
    bool ctl040;        /* has the control register at 0x400000 */
};

/*
 * HP-UX writes 0xff to 0x400007 on the 68040 machines when it starts the
 * clock, and takes a bus error as a panic. What the register does is not
 * known; it reads as 0xff and takes the writes.
 */
static uint64_t hp300_ctl040_read(void *opaque, hwaddr addr, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "hp300: read 0x%" HWADDR_PRIx
                  " of the 68040 control register\n", 0x400000 + addr);
    return size == 1 ? 0xff : (size == 2 ? 0xffff : 0xffffffff);
}

static void hp300_ctl040_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "hp300: write 0x%" PRIx64 " to 0x%" HWADDR_PRIx
                  " of the 68040 control register\n", val, 0x400000 + addr);
}

static const MemoryRegionOps hp300_ctl040_ops = {
    .read = hp300_ctl040_read,
    .write = hp300_ctl040_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void hp300_set_irq(void *opaque, int n, int level)
{
    HP300MachineState *m = opaque;
    int src = n / HP300_IRQ_LEVELS;
    int lvl = n % HP300_IRQ_LEVELS;
    int ipl = 0;

    if (level) {
        m->levels[src] |= 1 << lvl;
    } else {
        m->levels[src] &= ~(1 << lvl);
    }
    for (int i = 0; i < m->nsources; i++) {
        uint8_t l = m->levels[i] & 0xfe;

        if (l) {
            ipl = MAX(ipl, 31 - clz32(l));
        }
    }
    m68k_set_irq_level(m->cpu, ipl, ipl ? 24 + ipl : 0);
}

static void hp300_connect(HP300MachineState *m, DeviceState *dev)
{
    int src = m->nsources++;

    assert(src < HP300_MAX_SOURCES);
    for (int i = 0; i < HP300_IRQ_LEVELS; i++) {
        qdev_connect_gpio_out_named(dev, "irq", i,
                                    m->irq_in[src * HP300_IRQ_LEVELS + i]);
    }
}

static uint64_t hp300_rom_write_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void hp300_rom_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    HP300MachineState *m = opaque;

    if ((addr & ~3) == HP300_LED_ADDR) {
        m->led = val;
        qemu_log_mask(LOG_UNIMP, "hp300: LEDs %02x\n", m->led);
    }
}

static const MemoryRegionOps hp300_rom_ops = {
    .read = hp300_rom_write_read,
    .write = hp300_rom_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void hp300_cpu_reset(void *opaque)
{
    M68kCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);

    cpu_reset(cs);
    cpu->env.aregs[7] = ldl_phys(cs->as, 0);
    cpu->env.pc = ldl_phys(cs->as, 4);
}

/*
 * The CPU's RESET instruction resets the DIO cards and the devices of the
 * mainboard. The human interface decides about its 8042 itself.
 */
static void hp300_reset_insn(void *opaque, int n, int level)
{
    HP300MachineState *m = opaque;
    BusChild *kid;

    if (!level) {
        return;
    }
    QTAILQ_FOREACH(kid, &sysbus_get_default()->children, sibling) {
        if (kid->child == m->hi) {
            qemu_irq_pulse(qdev_get_gpio_in_named(m->hi, "bus-reset", 0));
        } else {
            device_cold_reset(kid->child);
        }
    }
}

static void hp300_init(MachineState *machine)
{
    HP300MachineState *m = HP300_MACHINE(machine);
    const HP300ModelInfo *info = HP300_MACHINE_GET_CLASS(m)->info;
    MemoryRegion *sysmem = get_system_memory();
    const char *bios = machine->firmware ?: info->rom;
    g_autofree char *path = NULL;
    DeviceState *dev, *dma;
    SysBusDevice *sbd;
    NICInfo *nd;
    ram_addr_t ram_size = machine->ram_size;

    if (ram_size > 256 * MiB || ram_size & (MiB - 1)) {
        error_report("hp300: memory must be whole MB, at most 256 MB");
        exit(1);
    }

    m->cpu = M68K_CPU(cpu_create(machine->cpu_type));
    qemu_register_reset(hp300_cpu_reset, m->cpu);
    qdev_connect_gpio_out_named(DEVICE(m->cpu), "reset-out", 0,
                                qemu_allocate_irq(hp300_reset_insn, m, 0));
    m->irq_in = qemu_allocate_irqs(hp300_set_irq, m,
                                   HP300_MAX_SOURCES * HP300_IRQ_LEVELS);

    /* RAM ends at the top of the address space */
    memory_region_add_subregion(sysmem, 0x100000000ULL - ram_size,
                                machine->ram);

    /* Boot ROM */
    memory_region_init_rom_device(&m->rom, NULL, &hp300_rom_ops, m,
                                  "hp300.rom", HP300_ROM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, 0, &m->rom);
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, bios);
    if ((!path || load_image_size(path, memory_region_get_ram_ptr(&m->rom),
                                  HP300_ROM_SIZE) != HP300_ROM_SIZE) &&
        !qtest_enabled()) {
        error_report("hp300: cannot load the boot ROM %s (128 KB)", bios);
        exit(1);
    }

    memory_region_init_ram(&m->sram, NULL, "hp300.sram", 0x1000,
                           &error_fatal);
    memory_region_add_subregion(sysmem, 0x5f4000, &m->sram);

    if (info->ctl040) {
        memory_region_init_io(&m->ctl040, NULL, &hp300_ctl040_ops, m,
                              "hp300.ctl040", 0x1000);
        memory_region_add_subregion(sysmem, 0x400000, &m->ctl040);
    }

    /* MC6840 timer */
    dev = qdev_new(TYPE_MC6840);
    qdev_prop_set_uint32(dev, "clock-hz", 250000);
    qdev_prop_set_bit(dev, "chain-o3-c2", true);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x5f8000);
    sysbus_connect_irq(sbd, 0, m->irq_in[m->nsources * HP300_IRQ_LEVELS + 6]);
    m->nsources++;

    /* Human interface: keyboard controller, HIL, clock, HP-IB */
    dev = qdev_new(TYPE_HP300_HI);
    m->hi = dev;
    qdev_prop_set_string(dev, "keyboard-rom", "1820-4784.bin");
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x420000);
    sysbus_mmio_map(sbd, 1, 0x470000);
    hp300_connect(m, dev);

    /* Internal graphics: frame buffer at 0x200000, ROM and registers at
     * 0x560000. The boot ROM and HP-UX use it as the console. */
    /* gfx defaults to the 98550, as on MAME's 370, or none with
     * -nographic */
    if (!m->graphics) {
        m->graphics = g_strdup(machine->enable_graphics ? "98550" : "none");
    }
    if (strcmp(m->graphics, "none")) {
        uint32_t model = strtoul(m->graphics, NULL, 10);

        if (model == 98550) {
            dev = qdev_new(TYPE_HP300_CATSEYE);
        } else if (model == 98544 || model == 98543) {
            dev = qdev_new(TYPE_HP300_TOPCAT);
            qdev_prop_set_uint32(dev, "model", model);
        } else {
            error_report("hp300: gfx must be none, 98544, 98543 or 98550");
            exit(1);
        }
        sbd = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, 0x200000);
        sysbus_mmio_map(sbd, 1, 0x560000);
        hp300_connect(m, dev);
    }

    /* 98620 DMA */
    dma = qdev_new(TYPE_HP300_DMA);
    sbd = SYS_BUS_DEVICE(dma);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, 0x500000);
    hp300_connect(m, dma);

    /* 98265A SCSI at select code 14, level 4 */
    dev = qdev_new(TYPE_HP300_SCSI);
    object_property_set_link(OBJECT(dev), "dma", OBJECT(dma), &error_fatal);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, hp300_sc_addr(14));
    hp300_connect(m, dev);
    scsi_bus_legacy_handle_cmdline(SCSI_BUS(qdev_get_child_bus(dev, "scsi.0")));

    /* 98643 LAN at select code 21, level 5, with an HP MAC address */
    nd = qemu_find_nic_info(TYPE_HP300_LAN, true, "hp98643");
    if (nd) {
        MACAddr mac;

        dev = qdev_new(TYPE_HP300_LAN);
        qdev_set_nic_properties(dev, nd);
        memcpy(mac.a, nd->macaddr.a, sizeof(mac.a));
        mac.a[0] = 0x08;
        mac.a[1] = 0x00;
        mac.a[2] = 0x09;
        qdev_prop_set_macaddr(dev, "mac", mac.a);
        sbd = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, hp300_sc_addr(21));
        hp300_connect(m, dev);
    }

    /* 98644 serial at select code 9: the console when there is no
     * graphics card (its "remote" switch) */
    dev = qdev_new(TYPE_HP300_SERIAL);
    qdev_prop_set_chr(dev, "chardev", serial_hd(0));
    qdev_prop_set_uint32(dev, "baudbase", 2457600 / 16);
    qdev_prop_set_bit(dev, "remote", !strcmp(m->graphics, "none"));
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, hp300_sc_addr(9));
    hp300_connect(m, dev);
}

static char *hp300_get_graphics(Object *obj, Error **errp)
{
    return g_strdup(HP300_MACHINE(obj)->graphics ?: "98550");
}

static void hp300_set_graphics(Object *obj, const char *value, Error **errp)
{
    HP300MachineState *m = HP300_MACHINE(obj);

    g_free(m->graphics);
    m->graphics = g_strdup(value);
}

static void hp300_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    object_class_property_add_str(oc, "gfx", hp300_get_graphics,
                                  hp300_set_graphics);
    object_class_property_set_description(oc, "gfx",
        "internal graphics card: none, 98544 (mono), 98543 (colour) or "
        "98550 (colour, 1280 x 1024, the default; none with -nographic)");

    mc->init = hp300_init;
    mc->block_default_type = IF_SCSI;
    mc->default_ram_id = "hp300.ram";
    mc->default_ram_size = 32 * MiB;
}

static void hp300_model_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    const HP300ModelInfo *info = data;

    HP300_MACHINE_CLASS(oc)->info = info;
    mc->desc = info->desc;
    mc->default_cpu_type = info->cpu;
}

static const HP300ModelInfo hp300_models[] = {
    {
        .name = MACHINE_TYPE_NAME("hp9k370"),
        .desc = "HP 9000/370 (68030)",
        .cpu = M68K_CPU_TYPE_NAME("m68030"),
        .rom = "hp9k370.rom",
    },
    {
        .name = MACHINE_TYPE_NAME("hp9k380"),
        .desc = "HP 9000/380 (68040)",
        .cpu = M68K_CPU_TYPE_NAME("m68040"),
        .rom = "hp9k380.rom",
        .ctl040 = true,
    },
};

static const TypeInfo hp300_machine_info = {
    .name = TYPE_HP300_MACHINE,
    .parent = TYPE_MACHINE,
    .abstract = true,
    .instance_size = sizeof(HP300MachineState),
    .class_size = sizeof(HP300MachineClass),
    .class_init = hp300_machine_class_init,
};

static void hp300_register_types(void)
{
    type_register_static(&hp300_machine_info);
    for (int i = 0; i < ARRAY_SIZE(hp300_models); i++) {
        TypeInfo ti = {
            .name = hp300_models[i].name,
            .parent = TYPE_HP300_MACHINE,
            .class_init = hp300_model_class_init,
            .class_data = &hp300_models[i],
        };
        type_register_static(&ti);
    }
}

type_init(hp300_register_types)
