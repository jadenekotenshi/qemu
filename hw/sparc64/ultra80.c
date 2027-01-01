/*
 * Sun Ultra 80 (and Enterprise 420R): the PCI workstation with one to four
 * UltraSPARC-II CPUs
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "cpu.h"
#include "exec/tb-flush.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/unimp.h"
#include "hw/nvram/sun_nvram.h"
#include "hw/pci-host/psycho.h"
#include "hw/pci/pci.h"
#include "hw/rtc/m48t59.h"
#include "hw/sparc/sparc64.h"
#include "hw/sparc/sun4u_ebus.h"
#include "hw/sparc/sun_obp_nvram.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "migration/vmstate.h"
#include "monitor/qdev.h"
#include "trace.h"

#define ULTRA80_OBP         "ultra80-obp-3.31.bin"
#define ULTRA80_PROM_SIZE   (1 * MiB)

#define MAX_CPUS            4
#define UPA_PORT(n)         (0x1c000000000ULL + (uint64_t)(n) * 0x200000000ULL)
#define UPA_PORTID_CPU      0xfc000000803b0000ULL

#define PSYCHO_BASE         0x1fe00000000ULL
#define PCI_MEM_A           0x1ff00000000ULL
#define PCI_MEM_B           0x1ff80000000ULL
#define PROM_BASE           0x1fff0000000ULL

/* PCI addresses on bus B: the flash PROM and the devices of the EBus */
#define EBUS_BAR0           0x70000000
#define EBUS_BAR1           0x71000000

#define NVRAM_IDPROM        0x1fd8
#define MACHTYPE_SUN4U      0x80

#define RAM_MAX             (4 * GiB)
#define CPU_CLOCK           450000000

/* The system controller, in the EBus: an index byte, a 32-bit data register */
#define EBUS_SC             0x500000
/* and the clock synthesizer */
#define EBUS_PLL            0x504000
/* and the registers OpenBoot's CPUs talk through */
#define EBUS_MBOX           0x730000

#define SC_CONTROL          0x00
#define SC_ID               0x04

#define SC_CTRL_POR         0x80000000U
#define SC_CTRL_SOFT_POR    0x40000000U
#define SC_CTRL_SOFT_XIR    0x20000000U
#define SC_CTRL_B_POR       0x10000000U

#define TYPE_ULTRA80_SC "ultra80-sc"
OBJECT_DECLARE_SIMPLE_TYPE(Ultra80Sc, ULTRA80_SC)

struct Ultra80Sc {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    MemoryRegion pll_mr;
    uint8_t pll[3];
    MemoryRegion mbox_mr;
    uint32_t mbox[MAX_CPUS];
    uint8_t mbox_cpus;          /* those that wrote MBOX_FREE this time */
    uint8_t mbox_runs[MAX_CPUS];    /* what CPU n has to run on for CPU 0 */
    uint8_t mbox_asked;
    uint8_t index;
    uint32_t regs[64];
    uint32_t reset_reason;  /* what SC_CONTROL says after the next reset */
};

#define TYPE_ULTRA80_MACHINE MACHINE_TYPE_NAME("ultra80")
OBJECT_DECLARE_SIMPLE_TYPE(Ultra80Machine, ULTRA80_MACHINE)

struct Ultra80Machine {
    MachineState parent_obj;

    bool idle_halt;
    uint8_t creators;
    Notifier powerdown;
    qemu_irq power_irq;
};

static uint64_t ultra80_sc_read(void *opaque, hwaddr addr, unsigned size)
{
    Ultra80Sc *s = opaque;
    uint32_t val = s->regs[s->index >> 2];

    if (addr < 4) {
        return addr ? 0 : s->index;
    }
    if (addr == 7) {
        trace_ultra80_sc_read(s->index, val);
    }
    return extract32(val, (7 - addr) * 8, 8);
}

static void ultra80_sc_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    Ultra80Sc *s = opaque;
    uint32_t *reg = &s->regs[s->index >> 2];

    if (addr < 4) {
        if (!addr) {
            s->index = val & 0xfc;
        }
        return;
    }
    if (s->index == SC_ID) {
        return;
    }
    *reg = deposit32(*reg, (7 - addr) * 8, 8, val);
    if (addr == 7) {
        trace_ultra80_sc_write(s->index, *reg);
    }
    if (s->index == SC_CONTROL && addr == 4 &&
        (val << 24) & (SC_CTRL_SOFT_POR | SC_CTRL_SOFT_XIR)) {
        s->reset_reason = (val << 24) & (SC_CTRL_SOFT_POR | SC_CTRL_SOFT_XIR);
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static const MemoryRegionOps ultra80_sc_ops = {
    .read = ultra80_sc_read,
    .write = ultra80_sc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

/*
 * As in the Ultra 2, the bits go in serially through byte 2, and a write to
 * byte 0 loads them and resets the machine on the new clock.
 */
static void ultra80_pll_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Ultra80Sc *s = opaque;

    s->pll[addr] = val;
    if (addr == 0) {
        s->reset_reason = SC_CTRL_B_POR;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static uint64_t ultra80_pll_read(void *opaque, hwaddr addr, unsigned size)
{
    Ultra80Sc *s = opaque;

    return s->pll[addr];
}

static const MemoryRegionOps ultra80_pll_ops = {
    .read = ultra80_pll_read,
    .write = ultra80_pll_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 1 },
};

/*
 * Four registers that keep what is written. To choose the master every CPU
 * writes MBOX_FREE to the first, CPU n waits a little longer than CPU n - 1,
 * and the first to find MBOX_FREE there writes its number. The master then
 * sends its commands to CPU n through register n, with bit 0 clear, and that
 * CPU sets bit 0 when it is done. The master gives up on a CPU that does not
 * answer the first one within some hundred reads.
 *
 * On the board the CPUs leave the reset together, here they are threads of
 * the host. So, as in the Ultra 2, the registers see to the order: only CPU 0
 * finds MBOX_FREE; one that comes late does not undo the choice; and a read
 * waits a little for the other CPU's move.
 */
#define MBOX_FREE       0xffffffffU
#define MBOX_VALID      0x80
#define MBOX_DONE       0x01
#define MBOX_SHUTDOWN   0x8c    /* no answer: that CPU stops until the reset */
#define MBOX_RUNS       4

static bool ultra80_mbox_busy(uint32_t val)
{
    return val != MBOX_FREE && val != MBOX_SHUTDOWN &&
           (val & MBOX_VALID) && !(val & MBOX_DONE);
}

static void ultra80_mbox_wait(Ultra80Sc *s, unsigned n, int us)
{
    int64_t end = g_get_monotonic_time() + us;
    uint32_t val = s->mbox[n];

    /* the other CPU may be waiting for this one to stop */
    while (s->mbox[n] == val && g_get_monotonic_time() < end &&
           !qatomic_read(&current_cpu->exit_request)) {
        bql_unlock();
        g_usleep(20);
        bql_lock();
    }
}

static void ultra80_mbox_ran(CPUState *cs, run_on_cpu_data data)
{
    Ultra80Sc *s = data.host_ptr;

    BQL_LOCK_GUARD();
    s->mbox_asked &= ~(1 << cs->cpu_index);
    if (s->mbox_runs[cs->cpu_index]) {
        s->mbox_runs[cs->cpu_index]--;
    }
}

/*
 * After its last answer a CPU sets a flag in memory, which CPU 0 looks at
 * once, some instructions later. So CPU 0 does not see the answer until the
 * other CPU's thread has been seen running a few times since.
 */
static void ultra80_mbox_hold(Ultra80Sc *s, unsigned n)
{
    int64_t end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    while (s->mbox_runs[n] && g_get_monotonic_time() < end &&
           !qatomic_read(&current_cpu->exit_request)) {
        if (!(s->mbox_asked & (1 << n))) {
            s->mbox_asked |= 1 << n;
            async_run_on_cpu(qemu_get_cpu(n), ultra80_mbox_ran,
                             RUN_ON_CPU_HOST_PTR(s));
        }
        bql_unlock();
        g_usleep(1000);
        bql_lock();
    }
}

static uint64_t ultra80_mbox_read(void *opaque, hwaddr addr, unsigned size)
{
    Ultra80Sc *s = opaque;
    unsigned n = addr >> 2;
    int cpu = current_cpu ? current_cpu->cpu_index : 0;
    uint32_t val;

    if (cpu == 0 && n && n < current_machine->smp.cpus && current_cpu) {
        if (ultra80_mbox_busy(s->mbox[n])) {
            ultra80_mbox_wait(s, n, 20000);
        }
        if (s->mbox_runs[n]) {
            ultra80_mbox_hold(s, n);
            if (s->mbox_runs[n]) {
                /* stopped early: CPU 0 has to read again */
                return s->mbox[n] & ~MBOX_DONE;
            }
        }
    } else if (cpu && cpu == n && !ultra80_mbox_busy(s->mbox[n])) {
        ultra80_mbox_wait(s, n, 1000);
    }
    val = cpu && !n && s->mbox[0] == MBOX_FREE ? 0 : s->mbox[n];
    trace_ultra80_mbox_read(cpu, n, val);
    return val;
}

static void ultra80_mbox_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    Ultra80Sc *s = opaque;
    unsigned n = addr >> 2;
    int cpu = current_cpu ? current_cpu->cpu_index : 0;

    trace_ultra80_mbox_write(cpu, n, val);
    if (!n && val == MBOX_FREE) {
        if (s->mbox_cpus && !(s->mbox_cpus & (1 << cpu))) {
            /* another CPU has begun this choice */
            s->mbox_cpus |= 1 << cpu;
            return;
        }
        s->mbox_cpus = 1 << cpu;
    }
    s->mbox[n] = val;
    s->mbox_runs[n] = cpu && cpu == n ? MBOX_RUNS : 0;
}

static const MemoryRegionOps ultra80_mbox_ops = {
    .read = ultra80_mbox_read,
    .write = ultra80_mbox_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void ultra80_sc_reset_hold(Object *obj, ResetType type)
{
    Ultra80Sc *s = ULTRA80_SC(obj);

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->mbox, 0, sizeof(s->mbox));
    memset(s->mbox_runs, 0, sizeof(s->mbox_runs));
    s->mbox_cpus = 0;
    s->index = 0;
    s->regs[SC_CONTROL >> 2] = s->reset_reason;
    s->reset_reason = SC_CTRL_POR;
}

static void ultra80_sc_init(Object *obj)
{
    Ultra80Sc *s = ULTRA80_SC(obj);

    s->reset_reason = SC_CTRL_POR;
    memory_region_init_io(&s->mr, obj, &ultra80_sc_ops, s, "ultra80.sc", 8);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    memory_region_init_io(&s->pll_mr, obj, &ultra80_pll_ops, s,
                          "ultra80.pll", 3);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->pll_mr);
    memory_region_init_io(&s->mbox_mr, obj, &ultra80_mbox_ops, s,
                          "ultra80.mbox", 4 * MAX_CPUS);
    /* a CPU that waits in a read lets the others in */
    s->mbox_mr.disable_reentrancy_guard = true;
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mbox_mr);
}

static const VMStateDescription vmstate_ultra80_sc = {
    .name = "ultra80-sc",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(index, Ultra80Sc),
        VMSTATE_UINT32_ARRAY(mbox, Ultra80Sc, MAX_CPUS),
        VMSTATE_UINT8(mbox_cpus, Ultra80Sc),
        VMSTATE_UINT8_ARRAY(pll, Ultra80Sc, 3),
        VMSTATE_UINT32_ARRAY(regs, Ultra80Sc, 64),
        VMSTATE_UINT32(reset_reason, Ultra80Sc),
        VMSTATE_END_OF_LIST()
    }
};

static void ultra80_sc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_ultra80_sc;
    dc->user_creatable = false;
    RESETTABLE_CLASS(klass)->phases.hold = ultra80_sc_reset_hold;
}

static const TypeInfo ultra80_sc_type = {
    .name = TYPE_ULTRA80_SC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Ultra80Sc),
    .instance_init = ultra80_sc_init,
    .class_init = ultra80_sc_class_init,
};

/*
 * Bus B: the EBus and the Ethernet are device 1, the two SCSI channels are
 * device 3, and the slots devices 2, 4 and 5
 */
static int ultra80_map_irq_b(PCIDevice *dev, int pin)
{
    int slot = PCI_SLOT(dev->devfn);

    switch (slot) {
    case 1:
        return PSYCHO_INO_ETH;
    case 3:
        return pin ? PSYCHO_INO_SCSI2 : PSYCHO_INO_SCSI;
    default:
        return 0x10 | (((slot - 2) & 3) << 2) | pin;
    }
}

static void ultra80_cpu_reset(void *opaque)
{
    SPARCCPU *cpu = opaque;

    sparc64_cpu_reset_at(cpu, PROM_BASE + 0x20);
    /* the PROM clears the RAM: drop the code translated from it */
    queue_tb_flush(CPU(cpu));
}

/* What a CPU answers to the others at its UPA port: only the ID */
static uint64_t ultra80_upa_port_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr ? 0 : UPA_PORTID_CPU;
}

static void ultra80_upa_port_write(void *opaque, hwaddr addr, uint64_t val,
                                   unsigned size)
{
}

static const MemoryRegionOps ultra80_upa_port_ops = {
    .read = ultra80_upa_port_read,
    .write = ultra80_upa_port_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 8, .max_access_size = 8 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/* An empty DIMM bank reads something else than what was written, no error */
static uint64_t ultra80_no_memory_read(void *opaque, hwaddr addr,
                                       unsigned size)
{
    return 0;
}

static void ultra80_no_memory_write(void *opaque, hwaddr addr, uint64_t val,
                                    unsigned size)
{
}

static const MemoryRegionOps ultra80_no_memory_ops = {
    .read = ultra80_no_memory_read,
    .write = ultra80_no_memory_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static MemoryRegion *ultra80_load_prom(const char *name)
{
    g_autofree char *filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    g_autofree uint8_t *data = NULL;
    MemoryRegion *prom = g_new(MemoryRegion, 1);
    gsize size;

    memory_region_init_rom(prom, NULL, "ultra80.prom", ULTRA80_PROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion_overlap(get_system_memory(), PROM_BASE, prom,
                                        1);
    if (!filename || !g_file_get_contents(filename, (char **)&data, &size,
                                          NULL)) {
        error_report("could not load the boot PROM '%s'", name);
        exit(1);
    }
    if (size != ULTRA80_PROM_SIZE || memcmp(data, "OBMD", 4)) {
        error_report("'%s' is not a 1 MB Ultra 80 flash image: OpenBoot, "
                     "then POST", name);
        exit(1);
    }
    rom_add_blob_fixed("ultra80.prom", data, size, PROM_BASE);
    return prom;
}

/*
 * The NVRAM as OpenBoot 3.31 leaves it with its defaults, but diag-switch?
 * false: on its own it takes an NVRAM it does not know for that of a machine
 * to be tested, resets once more and boots from the network.
 */
static const SunOBPNvramChunk ultra80_obp_nvram[] = {
    { 0x000, 3, (const uint8_t[]) { 0x6c, 0x00, 0x20 } },
    { 0x00b, 1, (const uint8_t[]) { 0x01 } },
    { 0x2c3, 16, (const uint8_t[]) {
        0x22, 0x00, 0x00, 0x00, 0x50, 0xff, 0x00, 0x08, 0x64, 0x69, 0x73,
        0x6b, 0x20, 0x6e, 0x65, 0x74 } },
    { 0x44e, 4, (const uint8_t[]) {
        0x03, 0x6e, 0x65, 0x74 } },
    { 0x5d3, 6, (const uint8_t[]) {
        0xff, 0x04, 0x62, 0x6f, 0x6f, 0x74 } },
    { 0x618, 11, (const uint8_t[]) {
        0x40, 0x00, 0x08, 0x6b, 0x65, 0x79, 0x62, 0x6f, 0x61, 0x72, 0x64 } },
    { 0x63c, 7, (const uint8_t[]) {
        0x06, 0x73, 0x63, 0x72, 0x65, 0x65, 0x6e } },
    /* the name in the banner, which the factory sets */
    { 0x65f, 22, (const uint8_t *)"\xff\x14" "Sun Ultra 80 UPA/PCI" },
    { 0x688, 57, (const uint8_t[]) {
        0x09, 0x31, 0x2c, 0x33, 0x2c, 0x32, 0x2c, 0x34, 0x2c, 0x35, 0x00,
        0x00, 0x01, 0x31, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x39, 0x36, 0x30,
        0x30, 0x2c, 0x38, 0x2c, 0x6e, 0x2c, 0x31, 0x2c, 0x2d, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x0c, 0x39, 0x36, 0x30, 0x30, 0x2c, 0x38, 0x2c,
        0x6e, 0x2c, 0x31, 0x2c, 0x2d, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff,
        0x00, 0xff } },
    { 0x849, 1, (const uint8_t[]) { 0x07 } },
};

static void ultra80_powerdown_req(Notifier *n, void *opaque)
{
    Ultra80Machine *m = container_of(n, Ultra80Machine, powerdown);

    qemu_irq_pulse(m->power_irq);
}

static void ultra80_init(MachineState *machine)
{
    /* -vga std: the Creators; -vga ati: a PGX64 */
    bool graphics = machine->enable_graphics && vga_interface_type != VGA_NONE;
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *no_memory = g_new(MemoryRegion, 1);
    MemoryRegion *prom;
    SPARCCPU *cpu[MAX_CPUS] = { };
    DeviceState *iommu, *psycho, *dev;
    PCIBus *busa, *busb;
    PCIDevice *ebus, *hme;
    NICInfo *nd;
    MACAddr macaddr = { };
    struct Sun_nvram header;
    Nvram *nvram;
    NvramClass *k;
    static const struct {
        int isa, ino;
    } ebus_irqs[] = {
        { 7, PSYCHO_INO_BPP }, { 6, PSYCHO_INO_FLOPPY },
        { 1, PSYCHO_INO_KBD }, { 12, PSYCHO_INO_MOUSE },
        { 4, PSYCHO_INO_SERIAL },
    };

    if (machine->ram_size > RAM_MAX) {
        error_report("the Ultra 80 takes up to 4 GB (-m)");
        exit(1);
    }
    memory_region_add_subregion(sysmem, 0, machine->ram);
    memory_region_init_io(no_memory, NULL, &ultra80_no_memory_ops, NULL,
                          "ultra80.no-memory", 16 * GiB);
    memory_region_add_subregion_overlap(sysmem, 0, no_memory, -1);

    for (int i = 0; i < machine->smp.cpus; i++) {
        MemoryRegion *port = g_new(MemoryRegion, 1);

        cpu[i] = sparc64_cpu_create(machine->cpu_type);
        qemu_register_reset(ultra80_cpu_reset, cpu[i]);
        cpu[i]->env.idle_halt = machine->smp.cpus == 1 &&
                                ULTRA80_MACHINE(machine)->idle_halt;
        cpu[i]->env.solaris_idle_mp = machine->smp.cpus > 1 &&
                                      ULTRA80_MACHINE(machine)->idle_halt;
        cpu[i]->env.tick->frequency = CPU_CLOCK;
        memory_region_init_io(port, NULL, &ultra80_upa_port_ops, NULL,
                              "ultra80.cpu-port", 8 * KiB);
        memory_region_add_subregion(sysmem, UPA_PORT(i), port);
    }

    prom = ultra80_load_prom(machine->firmware ?: ULTRA80_OBP);

    iommu = qdev_new(TYPE_SUN4U_IOMMU);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(iommu), &error_fatal);

    psycho = qdev_new(TYPE_PSYCHO);
    object_property_set_link(OBJECT(psycho), "iommu", OBJECT(iommu),
                             &error_abort);
    for (int i = 0; i < machine->smp.cpus; i++) {
        g_autofree char *name = g_strdup_printf("cpu%d", i);

        object_property_set_link(OBJECT(psycho), name, OBJECT(cpu[i]),
                                 &error_abort);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(psycho), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(psycho), 0, PSYCHO_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(psycho), 1, PSYCHO_BASE + 0x1000000);
    sysbus_mmio_map(SYS_BUS_DEVICE(psycho), 2, PSYCHO_BASE + 0x2000000);
    sysbus_mmio_map(SYS_BUS_DEVICE(psycho), 3, PSYCHO_BASE + 0x2010000);
    sysbus_mmio_map(SYS_BUS_DEVICE(psycho), 4, PCI_MEM_A);
    sysbus_mmio_map(SYS_BUS_DEVICE(psycho), 5, PCI_MEM_B);
    for (int i = 0; i < machine->smp.cpus; i++) {
        qdev_connect_gpio_out_named(DEVICE(cpu[i]), "ivec-taken", 0,
                        qdev_get_gpio_in_named(psycho, "ivec-taken", i));
    }
    busa = psycho_pci_bus(PSYCHO(psycho), PSYCHO_BUS_A);
    busb = psycho_pci_bus(PSYCHO(psycho), PSYCHO_BUS_B);
    psycho_map_irq(PSYCHO(psycho), PSYCHO_BUS_B, ultra80_map_irq_b);
    sun4u_obp_pci_ids(busa);
    sun4u_obp_pci_ids(busb);

    ebus = pci_new_multifunction(PCI_DEVFN(1, 0), TYPE_EBUS);
    qdev_prop_set_bit(DEVICE(ebus), "ultra5", true);
    qdev_prop_set_uint32(DEVICE(ebus), "bar0", EBUS_BAR0);
    qdev_prop_set_bit(DEVICE(ebus), "sun-keyboard",
                      graphics);
    object_property_set_link(OBJECT(ebus), "prom", OBJECT(prom), &error_abort);
    pci_realize_and_unref(ebus, busb, &error_fatal);
    memory_region_add_subregion_overlap(sysmem, PCI_MEM_B + EBUS_BAR1,
                                        sun4u_ebus_bar1_boot(ebus), 1);
    for (int i = 0; i < ARRAY_SIZE(ebus_irqs); i++) {
        qdev_connect_gpio_out_named(DEVICE(ebus), "isa-irq", ebus_irqs[i].isa,
                                    qdev_get_gpio_in(psycho,
                                                     ebus_irqs[i].ino));
    }

    hme = pci_new_multifunction(PCI_DEVFN(1, 1), "sunhme");
    /* the board's hme has no ROM of its own */
    qdev_prop_set_string(DEVICE(hme), "romfile", "");
    nd = qemu_find_nic_info("sunhme", true, NULL);
    if (nd) {
        qdev_set_nic_properties(DEVICE(hme), nd);
        macaddr = nd->macaddr;
    }
    qemu_macaddr_default_if_unset(&macaddr);
    qdev_prop_set_macaddr(DEVICE(hme), "mac", macaddr.a);
    pci_realize_and_unref(hme, busb, &error_fatal);

    for (int i = 0; i < 2; i++) {
        PCIDevice *scsi = pci_new_multifunction(PCI_DEVFN(3, i),
                                                "lsi53c875");

        /* Solaris says "Rev. 20 Symbios 53c875", and refuses a 0 */
        qdev_prop_set_uint8(DEVICE(scsi), "pci-revision", 0x14);
        /* Solaris takes DATA IN during SYNCHRONIZE CACHE for an overrun */
        qdev_prop_set_bit(DEVICE(scsi), "wait-complete", true);
        /* NetBSD acknowledges an interrupt after it starts a new command */
        qdev_prop_set_bit(DEVICE(scsi), "wait-intf", true);
        pci_realize_and_unref(scsi, busb, &error_fatal);
        /* one chip, a 53C876: its second function has INTB# */
        pci_config_set_interrupt_pin(scsi->config, 1 + i);
        lsi53c8xx_handle_legacy_cmdline(DEVICE(scsi));
    }

    /* what is left for cards: bus B devices 2, 4 and 5, bus A device 1 */
    pci_bus_set_slot_reserved_mask(busa, ~(1U << 1));
    pci_bus_set_slot_reserved_mask(busb, ~0x34U);

    if (graphics) {
        if (vga_interface_type == VGA_ATI) {
            PCIDevice *pgx = pci_new(PCI_DEVFN(2, 0), "ati-rage-pro");

            /* Sun's PGX64 */
            qdev_prop_set_uint32(DEVICE(pgx), "vram-mb", 8);
            pci_realize_and_unref(pgx, busb, &error_fatal);
        } else {
            for (int i = 0; i < ULTRA80_MACHINE(machine)->creators; i++) {
                dev = qdev_new("sun-ffb");
                /* for the monitor's screendump */
                qdev_set_id(dev, g_strdup_printf("creator%d", i),
                            &error_fatal);
                qdev_prop_set_uint8(dev, "card", i);
                qdev_prop_set_uint16(dev, "width", 1280);
                qdev_prop_set_uint16(dev, "height", 1024);
                sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
                sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, UPA_PORT(0x1e - i));
                sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                    qdev_get_gpio_in(psycho, PSYCHO_INO_GFX0 + i));
            }
        }
        vga_interface_created = true;
    }

    ULTRA80_MACHINE(machine)->power_irq = qdev_get_gpio_in(psycho,
                                                           PSYCHO_INO_PFAIL);
    ULTRA80_MACHINE(machine)->powerdown.notify = ultra80_powerdown_req;
    qemu_register_powerdown_notifier(&ULTRA80_MACHINE(machine)->powerdown);

    dev = qdev_new(TYPE_ULTRA80_SC);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(sun4u_ebus_bar1(ebus), EBUS_SC,
                        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0));
    memory_region_add_subregion(sun4u_ebus_bar1(ebus), EBUS_PLL,
                        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 1));
    memory_region_add_subregion(sun4u_ebus_bar1(ebus), EBUS_MBOX,
                        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 2));

    dev = qdev_new("sysbus-m48t59");
    qdev_prop_set_int32(dev, "base-year", 1968);
    object_property_add_child(OBJECT(machine), "nvram", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(sun4u_ebus_bar1(ebus), 0,
                        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0));
    nvram = NVRAM(dev);
    k = NVRAM_GET_CLASS(nvram);
    Sun_init_header(&header, macaddr.a, MACHTYPE_SUN4U);
    if (!m48t59_nvram_restored(nvram)) {
        sun_obp_nvram_init(nvram, ultra80_obp_nvram,
                           ARRAY_SIZE(ultra80_obp_nvram));
    }
    sun_obp_nvram_env(nvram, machine->boot_config.order);
    for (int i = 0; i < sizeof(header); i++) {
        (k->write)(nvram, NVRAM_IDPROM + i, ((uint8_t *)&header)[i]);
    }
}

static void ultra80_get_creators(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    visit_type_uint8(v, name, &ULTRA80_MACHINE(obj)->creators, errp);
}

static void ultra80_set_creators(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    uint8_t n;

    if (!visit_type_uint8(v, name, &n, errp)) {
        return;
    }
    if (n < 1 || n > 2) {
        error_setg(errp, "the Ultra 80 takes one or two Creators");
        return;
    }
    ULTRA80_MACHINE(obj)->creators = n;
}

static bool ultra80_get_idle_halt(Object *obj, Error **errp)
{
    return ULTRA80_MACHINE(obj)->idle_halt;
}

static void ultra80_set_idle_halt(Object *obj, bool value, Error **errp)
{
    ULTRA80_MACHINE(obj)->idle_halt = value;
}

static void ultra80_machine_instance_init(Object *obj)
{
    ULTRA80_MACHINE(obj)->idle_halt = true;
    ULTRA80_MACHINE(obj)->creators = 1;
}

static void ultra80_class_init(ObjectClass *oc, const void *data)
{
    static const char * const cpu_types[] = {
        SPARC_CPU_TYPE_NAME("TI-UltraSparc-II"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);
    static GlobalProperty compat[] = {
        /* OpenBoot calls the drive unit 2 */
        { "isa-fdc", "four-units", "on" },
        /* the geometry, for format(1M) before Solaris 10 */
        { "scsi-hd", "quirk_mode_page_format_device", "on" },
    };

    compat_props_add(mc->compat_props, compat, G_N_ELEMENTS(compat));
    mc->desc = "Sun Ultra 80 (sun4u, PCI)";
    mc->init = ultra80_init;
    mc->block_default_type = IF_SCSI;
    mc->default_boot_order = "c";
    mc->max_cpus = MAX_CPUS;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-UltraSparc-II");
    mc->valid_cpu_types = cpu_types;
    mc->default_ram_size = 1 * GiB;
    mc->default_ram_id = "ultra80.ram";
    mc->default_nic = "sunhme";
    mc->default_display = "std";
    object_class_property_add(oc, "creators", "uint8", NULL,
                              ultra80_get_creators, ultra80_set_creators,
                              NULL, NULL);
    object_class_property_set_description(oc, "creators",
        "Creator3D cards (SUNW,ffb) in the UPA slots: 1 (default) or 2");
    object_class_property_add_bool(oc, "idle-halt", ultra80_get_idle_halt,
                                   ultra80_set_idle_halt);
    object_class_property_set_description(oc, "idle-halt",
        "Halt a CPU while a known guest kernel is idle; with more than one "
        "CPU only Solaris 2.6 to 10 (default: on)");
}

static const TypeInfo ultra80_type = {
    .name = TYPE_ULTRA80_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(Ultra80Machine),
    .instance_init = ultra80_machine_instance_init,
    .class_init = ultra80_class_init,
};

static void ultra80_register_types(void)
{
    type_register_static(&ultra80_sc_type);
    type_register_static(&ultra80_type);
}

type_init(ultra80_register_types)
