/*
 * PowerPC-based Motorola MVME single board computers.
 *
 * This file contains emulation support for:
 *
 * An MVME1600-001 base board with a PowerPC 603 or a 604. The
 * memory map and the register layouts follow the MVME1603/MVME1604
 * Single Board Computer Programmer's Reference Guide (V1600-1A/PGX)
 * and the Installation and Use manual (V1600-1A/IH3):
 *
 *   00000000-7fffffff  DRAM, through the MPC105
 *   80000000-807fffff  ISA/PCI I/O, contiguous
 *   80800000-80ffffff  direct mapped PCI configuration space
 *   81000000-bf7fffff  PCI I/O space
 *   bffffff0-bfffffff  PCI IACK cycles
 *   c0000000-c0ffffff  PCI/ISA memory space
 *   c1000000-feffffff  PCI memory space
 *   ff000000-ffffffff  1MB boot flash, repeated every 1MB
 *
 * On the PCI bus the board documentation fixes the IDSELs of the IBC
 * (i82378) at device 11, the 53C810 SCSI controller at 12, the VME2PCI
 * bridge at 13 and the PMC slot at 16. Ethernet and video are placed in
 * the two free slots here, 14 and 15, with the suggested PCI to ISA
 * interrupt routing of table 4-3: Ethernet on IRQ10, VME2PCI on IRQ11,
 * SCSI on IRQ14 and video on IRQ15.
 *
 * The ISASIO is a PC87303 at its 0x398/0x399 configuration ports,
 * strapped for the floppy controller, COM1, COM2 and LPT1 at 0x3bc, so
 * software can move or disable those ports through its configuration
 * registers as on the real board.
 *
 * Not modelled: the VMEbus and the VMEchip2 DMA controller, the board
 * signals behind the Z8536 CIO port pins and the ABORT switch. The
 * second 512 KB flash bank is part of one 1 MB CFI chip here: the two
 * banks are contiguous in the processor's address map.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "system/qtest.h"
#include "system/system.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/block/flash.h"
#include "hw/char/escc.h"
#include "hw/core/or-irq.h"
#include "hw/intc/i8259.h"
#include "hw/isa/isa.h"
#include "hw/misc/z8536.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pci_device.h"
#include "hw/pci-host/mpc105.h"
#include "hw/ppc/mvmeppc_panel.h"
#include "hw/ppc/ppc.h"
#include "hw/rtc/m48t59.h"
#include "hw/scsi/scsi.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/kvm.h"
#include "system/reset.h"
#include "target/ppc/cpu-qom.h"
#include "cpu.h"

#define TYPE_MVMEPPC_MACHINE "mvmeppc-machine"
OBJECT_DECLARE_SIMPLE_TYPE(MvmeppcMachineState, MVMEPPC_MACHINE)

#define TYPE_MVME1600_MACHINE MACHINE_TYPE_NAME("mvme1600")

#define MVMEPPC_FLASH_BASE    0xff000000
#define MVMEPPC_FLASH_SIZE    (1 * MiB)
/* The flash decodes over 16 MB, every 1 MB (note 4 of table 2-1) */
#define MVMEPPC_FLASH_WINDOW  (16 * MiB)

#define MVMEPPC_MAX_RAM       (128 * MiB)

/* Clock configuration CKM=11: 33 MHz PCI, 66 MHz processor bus */
#define MVMEPPC_BUS_HZ        66000000

/* Processor side CSRs, in ISA I/O space (table 2-3) */
#define MVMEPPC_CSR_BASE      0x0800
#define MVMEPPC_CSR_SIZE      8

#define MVMEPPC_CSR_CPU       0
#define MVMEPPC_CSR_SRH       1
#define MVMEPPC_CSR_BOARD     2
#define MVMEPPC_CSR_DRAMSIZ   4

/*
 * CPU Configuration Register: CPUTYPE is hardwired to 0001, CKM1-CKM0
 * is 11 (33 MHz PCI, 66 MHz bus) and L2P1-L2P0 is 11, no L2 cache.
 */
#define MVMEPPC_CPUTYPE       0x10
#define MVMEPPC_CKM           0x0c
#define MVMEPPC_NOL2          0x03

/*
 * Board Configuration Register: a set bit means the option is absent.
 * GIOP_ SCCP_ PMCP_ VMEP_ GFXP_ LANP_ SCSIP_ occupy SD7 to SD1 in the
 * register description; SD0 is not named and reads high. The PMC slot
 * is empty and the base board has its SCC, video, Ethernet and SCSI.
 */
#define MVMEPPC_BOARD_SD0     0x01
#define MVMEPPC_BOARD_PMCP    0x20

/* DRAM Size Register: ASYM, SIZ2, SIZ1, SIZ0 for banks 2/3 and 0/1 */
#define MVMEPPC_DRAM_NONE     0xf

/* Table 4-3: suggested PCI to ISA interrupt routing */
#define MVMEPPC_CIO_BASE      0x0844
#define MVMEPPC_CIO_PORT_IN   0xffffbfff
#define MVMEPPC_SCC_BASE      0x0840
/* The SCC's serial clock, the source of its baud rate generator */
#define MVMEPPC_SCC_CLOCK     8000000
#define MVMEPPC_IRQ_CIO       9
#define MVMEPPC_IRQ_LANC      10
#define MVMEPPC_IRQ_VME       11
#define MVMEPPC_IRQ_SCSI      14
#define MVMEPPC_IRQ_VIDEO     15

/* PCI slots */
#define MVMEPPC_IBC_DEVFN     PCI_DEVFN(11, 0)
#define MVMEPPC_SCSI_DEVFN    PCI_DEVFN(12, 0)
#define MVMEPPC_VME_DEVFN     PCI_DEVFN(13, 0)
#define MVMEPPC_LANC_DEVFN    PCI_DEVFN(14, 0)
#define MVMEPPC_VIDEO_DEVFN   PCI_DEVFN(15, 0)

struct MvmeppcMachineState {
    MachineState parent_obj;

    MemoryRegion csr;
    /* The four SCC ports, an alias of the ESCC model's region */
    MemoryRegion scc;
    uint8_t board_config;
    uint8_t dram_size;
};

static void mvmeppc_cpu_reset(void *opaque)
{
    PowerPCCPU *cpu = opaque;

    cpu_reset(CPU(cpu));
    cpu_ppc_tb_reset(&cpu->env);
}

static PowerPCCPU *mvmeppc_cpu_init(MachineState *machine)
{
    PowerPCCPU *cpu = POWERPC_CPU(cpu_create(machine->cpu_type));

    if (PPC_INPUT(&cpu->env) != PPC_FLAGS_INPUT_6xx) {
        error_report("only 6xx bus is supported on this machine");
        exit(1);
    }
    cpu_ppc_tb_init(&cpu->env, MVMEPPC_BUS_HZ / 4);
    qemu_register_reset(mvmeppc_cpu_reset, cpu);
    return cpu;
}

/*
 * Z85230 ESCC at 0x840 and Z8536 CIO at 0x844, the CIO's pseudo IACK
 * port at 0x84f, and the front panel. The CIO's interrupt and the two
 * SCC channel interrupts are wire ORed into IRQ9 on the board, so they
 * meet in an OR gate. The BFL LED follows the BRDFAIL output of the
 * CIO, Port A bit 6; the panel keeps FUS and SYS lit itself.
 */
static void mvmeppc_init_cio(MachineState *machine, MvmeppcMachineState *s,
                             ISABus *isa_bus)
{
    DeviceState *scc, *cio, *or_irq, *panel;
    ISADevice *isa_dev;

    /*
     * The device comes first because the CIO below takes it as a link.
     * Its region is aliased as a whole because the four bytes are in
     * the order of the ports: channel B control and data, then channel
     * A control and data.
     *
     * PPCBug's SCC IRQ test runs on baud rate generator zero count
     * interrupts and reads plain WR2 at the pseudo IACK port.
     */
    scc = qdev_new(TYPE_ESCC);
    qdev_prop_set_uint32(scc, "frequency", MVMEPPC_SCC_CLOCK);
    qdev_prop_set_bit(scc, "brg-zero-count", true);
    qdev_prop_set_bit(scc, "iack-wr2", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(scc), &error_fatal);
    memory_region_init_alias(&s->scc, OBJECT(machine), "mvmeppc-scc",
                             sysbus_mmio_get_region(SYS_BUS_DEVICE(scc), 0),
                             0, 4);
    memory_region_add_subregion(isa_address_space_io(NULL),
                                MVMEPPC_SCC_BASE, &s->scc);

    /*
     * Port C data at 0x844, Port B data at 0x845, Port A data at 0x846,
     * control register at 0x847 and the pseudo IACK port at 0x84f.
     * The machine wire ORs the CIO and the SCC onto IRQ9 itself.
     */
    isa_dev = isa_new(TYPE_Z8536);
    qdev_prop_set_uint32(DEVICE(isa_dev), "iobase", MVMEPPC_CIO_BASE);
    qdev_prop_set_uint32(DEVICE(isa_dev), "irq", 0);
    qdev_prop_set_uint32(DEVICE(isa_dev), "port-in", MVMEPPC_CIO_PORT_IN);
    object_property_set_link(OBJECT(isa_dev), "scc", OBJECT(scc), &error_fatal);
    isa_realize_and_unref(isa_dev, isa_bus, &error_fatal);
    cio = DEVICE(isa_dev);

    or_irq = qdev_new(TYPE_OR_IRQ);
    qdev_prop_set_uint16(or_irq, "num-lines", 3);
    qdev_realize_and_unref(or_irq, NULL, &error_fatal);
    qdev_connect_gpio_out(or_irq, 0, isa_get_irq(NULL, MVMEPPC_IRQ_CIO));
    qdev_connect_gpio_out(DEVICE(isa_dev), 0, qdev_get_gpio_in(or_irq, 0));
    sysbus_connect_irq(SYS_BUS_DEVICE(scc), 0, qdev_get_gpio_in(or_irq, 1));
    sysbus_connect_irq(SYS_BUS_DEVICE(scc), 1, qdev_get_gpio_in(or_irq, 2));

    panel = qdev_new(TYPE_MVMEPPC_PANEL);
    panel->id = g_strdup("panel");
    object_property_add_child(OBJECT(machine), "panel", OBJECT(panel));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(panel), &error_fatal);
    qdev_connect_gpio_out_named(cio, "porta", 6,
                                qdev_get_gpio_in(panel, MVMEPPC_LED_BFL));
}

/*
 * The DRAM Size Register gives one four bit field per pair of banks,
 * B2/B3 in bits 7-4 and B0/B1 in bits 3-0. In a field, the low three
 * bits select the bank size and bit 3 says whether the second bank of
 * the pair is populated: 0x2 is one 8 MB bank, 0x1 one 32 MB bank,
 * 0xe two 8 MB banks and 0xd two 32 MB banks, while 0xf means the pair
 * is empty. The processor module carries banks 0 and 1; banks 2 and 3
 * would be on a RAM104, which this machine does not have.
 */
static uint8_t mvmeppc_dram_size(uint64_t ram_size)
{
    uint8_t banks01;

    switch (ram_size) {
    case 8 * MiB:
        banks01 = 0x2;
        break;
    case 16 * MiB:
        banks01 = 0xe;
        break;
    case 32 * MiB:
        banks01 = 0x1;
        break;
    case 64 * MiB:
        banks01 = 0xd;
        break;
    default:
        banks01 = MVMEPPC_DRAM_NONE;
        break;
    }

    return MVMEPPC_DRAM_NONE << 4 | banks01;
}

static uint64_t mvmeppc_csr_read(void *opaque, hwaddr addr, unsigned size)
{
    MvmeppcMachineState *s = opaque;

    switch (addr) {
    case MVMEPPC_CSR_CPU:
        return MVMEPPC_CPUTYPE | MVMEPPC_CKM | MVMEPPC_NOL2;
    case MVMEPPC_CSR_SRH:
        /*
         * SRH0-SRH3 are installed as the board ships. SRH0 in place keeps
         * the debugger from putting its memory at address zero.
         */
        return 0xf0;
    case MVMEPPC_CSR_BOARD:
        return s->board_config;
    case MVMEPPC_CSR_DRAMSIZ:
        return s->dram_size;
    default:
        return 0;
    }
}

static void mvmeppc_csr_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR,
                  "mvmeppc: write of 0x%" PRIx64 " to read-only CSR "
                  "0x%" HWADDR_PRIx "\n", val, addr);
}

static const MemoryRegionOps mvmeppc_csr_ops = {
    .read = mvmeppc_csr_read,
    .write = mvmeppc_csr_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.max_access_size = 1,
    .impl.max_access_size = 1,
};

static void mvmeppc_init_flash(MachineState *machine)
{
    DriveInfo *dinfo = drive_get(IF_PFLASH, 0, 0);
    MemoryRegion *sysmem = get_system_memory();
    const int mirrors = MVMEPPC_FLASH_WINDOW / MVMEPPC_FLASH_SIZE;

    if (dinfo) {
        BlockBackend *blk = blk_by_legacy_dinfo(dinfo);

        if (blk_getlength(blk) != MVMEPPC_FLASH_SIZE) {
            error_report("mvmeppc: the boot flash image must be 1 MB");
            exit(1);
        }
        pflash_cfi02_register(MVMEPPC_FLASH_BASE, "mvmeppc.flash",
                              MVMEPPC_FLASH_SIZE, blk, 64 * KiB, mirrors, 1,
                              0x01, 0xd5, 0x00, 0x00, 0x5555, 0x2aaa, 1);
        if (machine->firmware) {
            warn_report("mvmeppc: -bios is ignored, the flash drive is used");
        }
    } else {
        const char *name = machine->firmware ?: "mvmeppc-flash.bin";
        g_autofree char *filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
        MemoryRegion *rom = g_new(MemoryRegion, 1);
        int i;

        if (!filename && !qtest_enabled()) {
            error_report("mvmeppc: no boot flash, give it with -bios or "
                         "-drive if=pflash (see machines/mvmeppc/README.md)");
            exit(1);
        }
        /* qtest starts every machine without firmware: map an empty ROM */
        memory_region_init_rom(rom, NULL, "mvmeppc.rom", MVMEPPC_FLASH_SIZE,
                               &error_fatal);
        if (filename && load_image_mr(filename, rom) < 0) {
            error_report("mvmeppc: could not load boot flash '%s'", filename);
            exit(1);
        }
        for (i = 0; i < mirrors; i++) {
            MemoryRegion *alias = g_new(MemoryRegion, 1);

            memory_region_init_alias(alias, NULL, "mvmeppc.rom-mirror", rom, 0,
                                     MVMEPPC_FLASH_SIZE);
            memory_region_add_subregion(sysmem,
                                        MVMEPPC_FLASH_BASE +
                                        i * MVMEPPC_FLASH_SIZE, alias);
        }
    }
}

static void mvmeppc_init(MachineState *machine)
{
    MvmeppcMachineState *s = MVMEPPC_MACHINE(machine);
    MachineClass *mc = MACHINE_GET_CLASS(machine);
    PowerPCCPU *cpu;
    DeviceState *pcihost, *i82378, *dev;
    PCIBus *pci_bus;
    ISABus *isa_bus;
    ISADevice *isa_dev;

    if (kvm_enabled()) {
        error_report("machine %s does not support the KVM accelerator",
                     mc->name);
        exit(EXIT_FAILURE);
    }
    if (machine->ram_size > MVMEPPC_MAX_RAM) {
        error_report("mvmeppc: at most %d MB of RAM",
                     (int)(MVMEPPC_MAX_RAM / MiB));
        exit(EXIT_FAILURE);
    }

    /* CPU: Only a 603 or a 604 is supported */
    cpu = mvmeppc_cpu_init(machine);

    mvmeppc_init_flash(machine);

    /* MPC105 bridge and memory controller */
    pcihost = qdev_new(TYPE_MPC105_PCI_HOST_BRIDGE);
    object_property_set_link(OBJECT(pcihost), "ram", OBJECT(machine->ram),
                             &error_fatal);
    object_property_add_child(OBJECT(machine), "mpc105", OBJECT(pcihost));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(pcihost), &error_fatal);
    pci_bus = PCI_BUS(qdev_get_child_bus(pcihost, "pci.0"));

    /* IBC, the i82378 PCI to ISA bridge, with its 8259s and DMA */
    i82378 = DEVICE(pci_new(MVMEPPC_IBC_DEVFN, "i82378"));
    /* PPCBug never sends an end of interrupt: the ack line does it */
    qdev_prop_set_bit(i82378, "ack-eoi", true);
    qdev_realize_and_unref(i82378, BUS(pci_bus), &error_fatal);
    qdev_connect_gpio_out(i82378, 0,
                          qdev_get_gpio_in(DEVICE(cpu), PPC6xx_INPUT_INT));
    /*
     * The 8259s keep the request pending until an INTA cycle. The CPU
     * pulses its ext-ack line when it takes the interrupt, which is the
     * acknowledge the firmware does not send. The bridge also ends the
     * request there, because the firmware sends no end of interrupt
     * either.
     */
    qdev_connect_gpio_out_named(DEVICE(cpu), "ext-ack", 0,
                                qdev_get_gpio_in_named(i82378, "ext-ack", 0));
    isa_bus = ISA_BUS(qdev_get_child_bus(i82378, "isa.0"));

    /* Board CSRs */
    s->board_config = MVMEPPC_BOARD_SD0 | MVMEPPC_BOARD_PMCP;
    s->dram_size = mvmeppc_dram_size(machine->ram_size);
    memory_region_init_io(&s->csr, OBJECT(machine), &mvmeppc_csr_ops, s,
                          "mvmeppc-csr", MVMEPPC_CSR_SIZE);
    memory_region_add_subregion(isa_address_space_io(NULL),
                                MVMEPPC_CSR_BASE, &s->csr);

    /* PReP system control ports */
    isa_dev = isa_new("prep-systemio");
    isa_realize_and_unref(isa_dev, isa_bus, &error_fatal);

    mvmeppc_init_cio(machine, s, isa_bus);

    /* M48T18 RTC and its 8 KB of NVRAM */
    isa_create_simple(isa_bus, "isa-m48t59");

    if (defaults_enabled()) {
        /*
         * PC87303 ISASIO, strapped for FDC, COM1, COM2 and LPT1 at
         * 0x3bc: FER 0x0f, FAR 0x11. Its configuration ports are at
         * 0x398 and 0x399 and it brings its own keyboard and mouse
         * controller.
         */
        isa_dev = isa_new("pc87303");
        qdev_prop_set_uint8(DEVICE(isa_dev), "fer", 0x0f);
        qdev_prop_set_uint8(DEVICE(isa_dev), "far", 0x11);
        isa_realize_and_unref(isa_dev, isa_bus, &error_fatal);
    }

    /*
     * PCI devices. The host bridge gives one interrupt line to each of
     * the four slots from device 12 on; route them as table 4-3 of the
     * reference guide suggests.
     */
    sysbus_connect_irq(SYS_BUS_DEVICE(pcihost), 0,
                       qdev_get_gpio_in(i82378, MVMEPPC_IRQ_SCSI));
    sysbus_connect_irq(SYS_BUS_DEVICE(pcihost), 1,
                       qdev_get_gpio_in(i82378, MVMEPPC_IRQ_VME));
    sysbus_connect_irq(SYS_BUS_DEVICE(pcihost), 2,
                       qdev_get_gpio_in(i82378, MVMEPPC_IRQ_LANC));
    sysbus_connect_irq(SYS_BUS_DEVICE(pcihost), 3,
                       qdev_get_gpio_in(i82378, MVMEPPC_IRQ_VIDEO));

    /* VME2PCI: the bridge to the VMEchip2 */
    dev = DEVICE(pci_new(MVMEPPC_VME_DEVFN, "vme2pci"));
    pci_realize_and_unref(PCI_DEVICE(dev), pci_bus, &error_fatal);

    if (defaults_enabled()) {
        dev = DEVICE(pci_create_simple(pci_bus, MVMEPPC_SCSI_DEVFN,
                                       "lsi53c810"));
        lsi53c8xx_handle_legacy_cmdline(dev);
    }

    if (vga_interface_type != VGA_NONE) {
        PCIDevice *vga = pci_new(MVMEPPC_VIDEO_DEVFN, "cirrus-vga-gd5434");

        pci_realize_and_unref(vga, pci_bus, &error_fatal);
    }

    if (defaults_enabled()) {
        pci_init_nic_in_slot(pci_bus, mc->default_nic, NULL, "14");
    }
}

/* ---- machine types ---- */

static void mvme1600_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Motorola MVME160x board";
    mc->init = mvmeppc_init;
    mc->max_cpus = 1;
    mc->default_ram_size = 32 * MiB;
    mc->default_ram_id = "mvmeppc.ram";
    mc->block_default_type = IF_SCSI;
    mc->default_boot_order = "c";
    mc->default_cpu_type = POWERPC_CPU_TYPE_NAME("604");
    mc->default_display = "cirrus";
    mc->default_nic = "tulip";
}

static const TypeInfo mvmeppc_machine_info = {
    .name = TYPE_MVMEPPC_MACHINE,
    .parent = TYPE_MACHINE,
    .abstract = true,
    .instance_size = sizeof(MvmeppcMachineState),
};

static const TypeInfo mvme1600_machine_info = {
    .name = TYPE_MVME1600_MACHINE,
    .parent = TYPE_MVMEPPC_MACHINE,
    .class_init = mvme1600_machine_class_init,
};

static void mvmeppc_machine_register_types(void)
{
    type_register_static(&mvmeppc_machine_info);
    type_register_static(&mvme1600_machine_info);
}

type_init(mvmeppc_machine_register_types)
