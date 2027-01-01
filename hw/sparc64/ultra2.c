/*
 * Sun Ultra 2: the SBus workstation with one or two UltraSPARC-I or II CPUs
 *
 * The addresses and interrupts are those of the device trees of two real
 * ones (git.kernel.org davem/prtconfs.git, ultra2 and ultra2_2).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/units.h"
#include "cpu.h"
#include "exec/tb-flush.h"
#include "hw/block/fdc.h"
#include "hw/char/escc.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/or-irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/unimp.h"
#include "hw/nvram/sun_nvram.h"
#include "hw/rtc/m48t59.h"
#include "hw/sbus/sbus_card.h"
#include "hw/scsi/fas366.h"
#include "hw/sparc/sparc64.h"
#include "hw/sparc/sun4u_sysio.h"
#include "hw/sparc/sun_obp_nvram.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "trace.h"

#define ULTRA2_OBP          "ultra2-obp-3.25.bin"
#define ULTRA2_PROM_HALF    (512 * KiB)

#define SYSIO_BASE          0x1fe00000000ULL
#define SBUS_BASE           0x1ff00000000ULL
#define MAX_CPUS            2
#define UPA_PORT(n)         (0x1c000000000ULL + (uint64_t)(n) * 0x200000000ULL)
/* PINT_RDQ 1, PREQ_RQ 1, UPACAP 0x1b */
#define UPA_PORTID_CPU      0xfc000000803b0000ULL

#define SBUS_SLOT(n)        (SBUS_BASE + (uint64_t)(n) * 0x10000000ULL)

#define AUDIO_BASE          (SBUS_SLOT(0xd) + 0xc000000)
#define BPP_BASE            (SBUS_SLOT(0xe) + 0xc800000)
#define FAS_DMA_BASE        (SBUS_SLOT(0xe) + 0x8800000)
#define FAS_BASE            (SBUS_SLOT(0xe) + 0x8810000)
#define HME_BASE            (SBUS_SLOT(0xe) + 0x8c00000)

#define OBP_BASE            (SBUS_SLOT(0xf) + 0x0000000)
#define KBD_BASE            (SBUS_SLOT(0xf) + 0x1000000)
#define ZS_BASE             (SBUS_SLOT(0xf) + 0x1100000)
#define NVRAM_BASE          (SBUS_SLOT(0xf) + 0x1200000)
#define SC_BASE             (SBUS_SLOT(0xf) + 0x1300000)
#define PLL_BASE            (SBUS_SLOT(0xf) + 0x1304000)
#define FD_BASE             (SBUS_SLOT(0xf) + 0x1400000)
#define AUXIO_BASE          (SBUS_SLOT(0xf) + 0x1900000)
#define AUXIO2_BASE         (SBUS_SLOT(0xf) + 0x1910000)
#define LED_BASE            (SBUS_SLOT(0xf) + 0x1a00000)
#define POST_BASE           (SBUS_SLOT(0xf) + 0x1380000)

#define ESCC_CLOCK          4915200
#define NVRAM_IDPROM        0x1fd8
#define MACHTYPE_SUN4U      0x80

/* the slots for SBus cards, and the one that -vga cg6 takes */
#define SBUS_CARD_SLOTS     4
#define GFX_SLOT            2

/* Four groups of DIMMs, each with 512 MB of the address space */
#define RAM_GROUP_SIZE      (512 * MiB)
#define RAM_MAX             (4 * RAM_GROUP_SIZE)

/* the UPA port of a Creator: the only one the board has a slot for */
#define FFB_BASE            0x1fc00000000ULL

#define CPU_CLOCK           300000000

/*
 * The board's own registers in SBus slot f: the system controller (sc),
 * which has an index byte at 0 and a 32-bit data register at 4, the clock
 * synthesizer (SUNW,pll), auxio and the diagnostic LEDs.
 */
#define TYPE_ULTRA2_BOARD "ultra2-board"
OBJECT_DECLARE_SIMPLE_TYPE(Ultra2Board, ULTRA2_BOARD)

#define AUXIO_FDENS         0x20    /* read only: high density floppy */
#define AUXIO_FTCNT         0x02    /* terminal count to the floppy */
#define AUXIO2_CLR_PFAIL    0x02
#define AUXIO2_POWER_OFF    0x01

#define SC_CONTROL          0x00
#define SC_ID               0x04

#define SC_CTRL_POR         0x80000000U
#define SC_CTRL_SOFT_POR    0x40000000U
#define SC_CTRL_SOFT_XIR_P0 0x20000000U
#define SC_CTRL_B_POR       0x10000000U
#define SC_CTRL_B_XIR       0x08000000U
#define SC_CTRL_WAKEUP      0x04000000U
#define SC_CTRL_FATAL       0x02000000U
#define SC_CTRL_REASONS     0xfe000000U

#define TYPE_ULTRA2_MACHINE MACHINE_TYPE_NAME("ultra2")
OBJECT_DECLARE_SIMPLE_TYPE(Ultra2Machine, ULTRA2_MACHINE)

struct Ultra2Machine {
    MachineState parent_obj;

    bool creator;
    bool idle_halt;
    DeviceState *sysio;
    MemoryRegion *dma_mr;
    bool slot_used[SBUS_CARD_SLOTS];
};

struct Ultra2Board {
    SysBusDevice parent_obj;

    MemoryRegion sc_mr;
    MemoryRegion pll_mr;
    MemoryRegion auxio_mr;
    MemoryRegion auxio2_mr;
    MemoryRegion led_mr;
    qemu_irq fd_tc;
    uint8_t sc_index;
    uint32_t sc[64];
    uint8_t pll[3];
    uint8_t auxio;
    uint8_t led;
    uint8_t led_cpus;           /* those that wrote LED_FREE this time */
    uint8_t led_runs;           /* what CPU 1 has to run on for CPU 0 to go on */
    bool led_asked;
    uint32_t reset_reason;  /* what SC_CONTROL says after the next reset */
};

static uint64_t ultra2_sc_read(void *opaque, hwaddr addr, unsigned size)
{
    Ultra2Board *s = opaque;
    uint32_t val = s->sc[s->sc_index >> 2];

    if (addr < 4) {
        return addr ? 0 : s->sc_index;
    }
    if (addr == 7) {
        trace_ultra2_sc_read(s->sc_index, val);
    }
    return extract32(val, (7 - addr) * 8, 8);
}

static void ultra2_sc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    Ultra2Board *s = opaque;
    uint32_t *reg = &s->sc[s->sc_index >> 2];
    uint32_t old = *reg;

    if (addr < 4) {
        if (!addr) {
            s->sc_index = val & 0xfc;
        }
        return;
    }
    if (s->sc_index == SC_ID) {
        return;
    }
    *reg = deposit32(old, (7 - addr) * 8, 8, val);
    if (addr == 7) {
        trace_ultra2_sc_write(s->sc_index, *reg);
    }
    if (s->sc_index == SC_CONTROL && addr == 4 &&
        (val << 24) & (SC_CTRL_SOFT_POR | SC_CTRL_SOFT_XIR_P0)) {
        s->reset_reason = (val << 24) & (SC_CTRL_SOFT_POR |
                                         SC_CTRL_SOFT_XIR_P0);
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static const MemoryRegionOps ultra2_sc_ops = {
    .read = ultra2_sc_read,
    .write = ultra2_sc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/*
 * The LED register keeps what is written, and OpenBoot's CPUs talk through
 * it. To choose the master both write 0xff, CPU n waits n * 32 loops, and
 * the first to find 0xff there writes its number. The master then sends its
 * commands to CPU 1, which sets bit 7 when it is done, and gives up on a CPU
 * that does not answer the first one within 32 reads.
 *
 * On the board the CPUs leave the reset together, here they are threads of
 * the host. So the register sees to the order: CPU 1 never finds 0xff, but
 * the number of CPU 0, which always takes it; an 0xff that comes late does
 * not undo the choice; and a read waits a little for the other CPU's move.
 */
#define LED_FREE        0xff
#define LED_DONE        0x80
#define LED_RUNS        4

static void ultra2_led_wait(Ultra2Board *s, int us)
{
    int64_t end = g_get_monotonic_time() + us;
    uint8_t val = s->led;

    /* the other CPU may be waiting for this one to stop */
    while (s->led == val && g_get_monotonic_time() < end &&
           !qatomic_read(&current_cpu->exit_request)) {
        bql_unlock();
        g_usleep(20);
        bql_lock();
    }
}

static void ultra2_led_ran(CPUState *cs, run_on_cpu_data data)
{
    Ultra2Board *s = data.host_ptr;

    BQL_LOCK_GUARD();
    s->led_asked = false;
    if (s->led_runs) {
        s->led_runs--;
    }
}

/*
 * After the last write here OpenBoot's CPU 1 sets a flag in memory, and CPU 0
 * looks at it once, some instructions later. If the host kept CPU 1 waiting
 * just then, both wait for each other forever. So CPU 0 does not see what CPU 1
 * wrote until CPU 1's thread has been seen running a few times since.
 */
static void ultra2_led_hold(Ultra2Board *s)
{
    int64_t end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    /* all in one read: CPU 0 does not read often before it gives up */
    while (s->led_runs && g_get_monotonic_time() < end &&
           !qatomic_read(&current_cpu->exit_request)) {
        if (!s->led_asked) {
            s->led_asked = true;
            async_run_on_cpu(qemu_get_cpu(1), ultra2_led_ran,
                             RUN_ON_CPU_HOST_PTR(s));
        }
        bql_unlock();
        g_usleep(1000);
        bql_lock();
    }
}

static uint64_t ultra2_led_read(void *opaque, hwaddr addr, unsigned size)
{
    Ultra2Board *s = opaque;
    int cpu = current_cpu ? current_cpu->cpu_index : 0;
    uint8_t val;

    if (cpu == 0 && !(s->led & LED_DONE) && current_cpu &&
        current_machine->smp.cpus > 1) {
        ultra2_led_wait(s, 20000);
    } else if (cpu && s->led != LED_FREE && (s->led & LED_DONE)) {
        ultra2_led_wait(s, 1000);
    }
    val = cpu && s->led == LED_FREE ? 0 : s->led;
    if (cpu == 0 && s->led_runs) {
        ultra2_led_hold(s);
        /* it can only have stopped early: then CPU 0 has to read again */
        val = s->led_runs ? val & ~LED_DONE : val;
    }
    trace_ultra2_led_read(cpu, val);
    return val;
}

static void ultra2_led_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    Ultra2Board *s = opaque;
    uint8_t cpu = 1 << (current_cpu ? current_cpu->cpu_index : 0);

    trace_ultra2_led_write(cpu >> 1, val);
    if (val == LED_FREE) {
        if (s->led_cpus && !(s->led_cpus & cpu)) {
            /* the other CPU has begun this choice */
            s->led_cpus |= cpu;
            return;
        }
        s->led_cpus = cpu;
    }
    s->led = val;
    s->led_runs = cpu == 2 ? LED_RUNS : 0;
}

static const MemoryRegionOps ultra2_led_ops = {
    .read = ultra2_led_read,
    .write = ultra2_led_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

/*
 * The clock synthesizer: 14 bits go into it serially through byte 2, and a
 * write to byte 0 loads them and resets the machine on the new clock.
 * OpenBoot does this when SC_CONTROL says power-on, and waits for the reset.
 */
static void ultra2_pll_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    Ultra2Board *s = opaque;

    trace_ultra2_pll_write(addr, val);
    s->pll[addr] = val;
    if (addr == 0) {
        s->reset_reason = SC_CTRL_B_POR;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static uint64_t ultra2_pll_read(void *opaque, hwaddr addr, unsigned size)
{
    Ultra2Board *s = opaque;

    return s->pll[addr];
}

static const MemoryRegionOps ultra2_pll_ops = {
    .read = ultra2_pll_read,
    .write = ultra2_pll_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static uint64_t ultra2_auxio_read(void *opaque, hwaddr addr, unsigned size)
{
    Ultra2Board *s = opaque;

    return s->auxio | AUXIO_FDENS;
}

static void ultra2_auxio_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    Ultra2Board *s = opaque;

    s->auxio = val & ~AUXIO_FDENS;
    qemu_set_irq(s->fd_tc, !!(val & AUXIO_FTCNT));
}

static const MemoryRegionOps ultra2_auxio_ops = {
    .read = ultra2_auxio_read,
    .write = ultra2_auxio_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static uint64_t ultra2_auxio2_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void ultra2_auxio2_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    if (val & AUXIO2_POWER_OFF) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    }
}

static const MemoryRegionOps ultra2_auxio2_ops = {
    .read = ultra2_auxio2_read,
    .write = ultra2_auxio2_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static void ultra2_board_reset_hold(Object *obj, ResetType type)
{
    Ultra2Board *s = ULTRA2_BOARD(obj);

    memset(s->sc, 0, sizeof(s->sc));
    s->sc_index = 0;
    s->sc[SC_CONTROL >> 2] = s->reset_reason;
    s->reset_reason = SC_CTRL_POR;
    s->auxio = 0;
    s->led = 0;
    s->led_cpus = 0;
    s->led_runs = 0;
}

static void ultra2_board_init(Object *obj)
{
    Ultra2Board *s = ULTRA2_BOARD(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    s->reset_reason = SC_CTRL_POR;
    memory_region_init_io(&s->sc_mr, obj, &ultra2_sc_ops, s, "ultra2.sc", 8);
    sysbus_init_mmio(sbd, &s->sc_mr);
    memory_region_init_io(&s->pll_mr, obj, &ultra2_pll_ops, s,
                          "ultra2.pll", 3);
    sysbus_init_mmio(sbd, &s->pll_mr);
    memory_region_init_io(&s->auxio_mr, obj, &ultra2_auxio_ops, s,
                          "ultra2.auxio", 1);
    sysbus_init_mmio(sbd, &s->auxio_mr);
    memory_region_init_io(&s->led_mr, obj, &ultra2_led_ops, s,
                          "ultra2.led", 1);
    /* one CPU can wait in it for the other one's write */
    s->led_mr.disable_reentrancy_guard = true;
    sysbus_init_mmio(sbd, &s->led_mr);
    memory_region_init_io(&s->auxio2_mr, obj, &ultra2_auxio2_ops, s,
                          "ultra2.auxio2", 1);
    sysbus_init_mmio(sbd, &s->auxio2_mr);
    qdev_init_gpio_out_named(DEVICE(obj), &s->fd_tc, "fd-tc", 1);
}

static const VMStateDescription vmstate_ultra2_board = {
    .name = "ultra2-board",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(sc_index, Ultra2Board),
        VMSTATE_UINT32_ARRAY(sc, Ultra2Board, 64),
        VMSTATE_UINT8_ARRAY(pll, Ultra2Board, 3),
        VMSTATE_UINT8(auxio, Ultra2Board),
        VMSTATE_UINT8(led, Ultra2Board),
        VMSTATE_UINT8(led_cpus, Ultra2Board),
        VMSTATE_UINT32(reset_reason, Ultra2Board),
        VMSTATE_END_OF_LIST()
    }
};

static void ultra2_board_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->vmsd = &vmstate_ultra2_board;
    dc->user_creatable = false;
    rc->phases.hold = ultra2_board_reset_hold;
}

static const TypeInfo ultra2_board_info = {
    .name          = TYPE_ULTRA2_BOARD,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Ultra2Board),
    .instance_init = ultra2_board_init,
    .class_init    = ultra2_board_class_init,
};

static void ultra2_load_prom(const char *name)
{
    g_autofree char *filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    g_autofree uint8_t *data = NULL;
    MemoryRegion *obp = g_new(MemoryRegion, 1);
    MemoryRegion *post = g_new(MemoryRegion, 1);
    gsize size;

    memory_region_init_rom(obp, NULL, "ultra2.obp", ULTRA2_PROM_HALF,
                           &error_fatal);
    memory_region_init_rom(post, NULL, "ultra2.post", ULTRA2_PROM_HALF,
                           &error_fatal);
    memory_region_add_subregion(get_system_memory(), OBP_BASE, obp);
    memory_region_add_subregion(get_system_memory(), POST_BASE, post);

    if (!filename || !g_file_get_contents(filename, (char **)&data, &size,
                                          NULL)) {
        error_report("could not load the boot PROM '%s'", name);
        exit(1);
    }
    if (size != 2 * ULTRA2_PROM_HALF || memcmp(data, "OBMD", 4)) {
        error_report("'%s' is not a 1 MB Ultra 2 flash image: OpenBoot, "
                     "then POST", name);
        exit(1);
    }
    rom_add_blob_fixed("ultra2.obp", data, ULTRA2_PROM_HALF, OBP_BASE);
    rom_add_blob_fixed("ultra2.post", data + ULTRA2_PROM_HALF,
                       ULTRA2_PROM_HALF, POST_BASE);
}

static DeviceState *ultra2_zs(hwaddr base, qemu_irq irq, bool serial,
                              bool disabled)
{
    DeviceState *dev = qdev_new(TYPE_ESCC);
    DeviceState *orgate = qdev_new(TYPE_OR_IRQ);
    SysBusDevice *s = SYS_BUS_DEVICE(dev);

    qdev_prop_set_uint32(dev, "disabled", disabled);
    qdev_prop_set_uint32(dev, "frequency", ESCC_CLOCK);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    /* OpenBoot looks for a break every 10 ms */
    qdev_prop_set_uint32(dev, "break-ms", 100);
    /* NetBSD enables the interrupt at the SYSIO before it has a handler */
    qdev_prop_set_bit(dev, "master-ie", true);
    /* OpenBSD turns the Tx interrupt off with one pending */
    qdev_prop_set_bit(dev, "txint-follows-ie", true);
    qdev_prop_set_chr(dev, "chrB", serial ? serial_hd(1) : NULL);
    qdev_prop_set_chr(dev, "chrA", serial ? serial_hd(0) : NULL);
    qdev_prop_set_uint32(dev, "chnBtype", serial ? escc_serial : escc_mouse);
    qdev_prop_set_uint32(dev, "chnAtype", serial ? escc_serial : escc_kbd);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, base);

    object_property_set_int(OBJECT(orgate), "num-lines", 2, &error_fatal);
    qdev_realize_and_unref(orgate, NULL, &error_fatal);
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(orgate, 0));
    sysbus_connect_irq(s, 1, qdev_get_gpio_in(orgate, 1));
    qdev_connect_gpio_out(orgate, 0, irq);
    return dev;
}

/*
 * OpenBoot sizes a DIMM group by writing and reading back patterns. Where
 * there is none it reads something else, with no error.
 */
static uint64_t ultra2_no_memory_read(void *opaque, hwaddr addr,
                                      unsigned size)
{
    return 0;
}

static void ultra2_no_memory_write(void *opaque, hwaddr addr, uint64_t val,
                                   unsigned size)
{
}

static const MemoryRegionOps ultra2_no_memory_ops = {
    .read = ultra2_no_memory_read,
    .write = ultra2_no_memory_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
};

/*
 * OpenBoot's variables as it saved them after "setenv diag-switch? false"
 * on an NVRAM it had set to its defaults. Without them it sets diag-switch?
 * to true and boots from the network.
 */
static const SunOBPNvramChunk ultra2_obp_nvram[] = {
    { 0x000, 3, (const uint8_t[]) { 0x78, 0x00, 0x40 } },
    { 0x00b, 1, (const uint8_t[]) { 0x01 } },
    { 0x2c3, 16, (const uint8_t[]) {
        0x22, 0x00, 0x00, 0x00, 0x50, 0xff, 0x00, 0x08, 0x64, 0x69, 0x73,
        0x6b, 0x20, 0x6e, 0x65, 0x74 } },
    { 0x44e, 4, (const uint8_t[]) { 0x03, 0x6e, 0x65, 0x74 } },
    { 0x5d3, 6, (const uint8_t[]) {
        0xff, 0x04, 0x62, 0x6f, 0x6f, 0x74 } },
    { 0x618, 11, (const uint8_t[]) {
        0x40, 0x00, 0x08, 0x6b, 0x65, 0x79, 0x62, 0x6f, 0x61, 0x72, 0x64 } },
    { 0x63c, 7, (const uint8_t[]) {
        0x06, 0x73, 0x63, 0x72, 0x65, 0x65, 0x6e } },
    { 0x65f, 13, (const uint8_t[]) {
        0x0c, 0x39, 0x36, 0x30, 0x30, 0x2c, 0x38, 0x2c, 0x6e, 0x2c, 0x31,
        0x2c, 0x2d } },
    { 0x671, 13, (const uint8_t[]) {
        0x0c, 0x39, 0x36, 0x30, 0x30, 0x2c, 0x38, 0x2c, 0x6e, 0x2c, 0x31,
        0x2c, 0x2d } },
    { 0x683, 10, (const uint8_t[]) {
        0xff, 0x00, 0xff, 0x00, 0x05, 0x65, 0x30, 0x31, 0x32, 0x33 } },
    { 0x818, 2, (const uint8_t[]) { 0x07, 0xff } },
};

static void ultra2_cpu_reset(void *opaque)
{
    SPARCCPU *cpu = opaque;

    /* every reset of the board is a power-on reset to the CPUs */
    sparc64_cpu_reset_at(cpu, OBP_BASE + 0x20);
    /* the PROM clears the RAM: drop the code translated from it */
    queue_tb_flush(CPU(cpu));
}

/*
 * What a CPU answers to the others at its UPA port: only the ID, whose top
 * byte OpenBoot looks at. An empty port gives a bus error.
 */
static uint64_t ultra2_upa_port_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr ? 0 : UPA_PORTID_CPU;
}

static void ultra2_upa_port_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size)
{
}

static const MemoryRegionOps ultra2_upa_port_ops = {
    .read = ultra2_upa_port_read,
    .write = ultra2_upa_port_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 8, .max_access_size = 8 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void ultra2_upa_port(MemoryRegion *sysmem, int port)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    memory_region_init_io(mr, NULL, &ultra2_upa_port_ops, NULL,
                          "ultra2.cpu-port", 8 * KiB);
    memory_region_add_subregion(sysmem, UPA_PORT(port), mr);
}

static void ultra2_init(MachineState *machine)
{
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *no_memory;
    /* without a display there is no keyboard: OpenBoot takes ttya */
    bool graphics = machine->enable_graphics &&
                    vga_interface_type != VGA_NONE;
    SPARCCPU *cpu[MAX_CPUS] = { };
    DeviceState *iommu, *sysio, *zs_or, *dev;
    DriveInfo *fd[MAX_FD];
    NICInfo *nd;
    MemoryRegion *dma_mr;
    qemu_irq fd_tc;
    MACAddr macaddr = { };
    struct Sun_nvram header;
    Nvram *nvram;
    NvramClass *k;

    if (machine->ram_size > RAM_MAX ||
        machine->ram_size % RAM_GROUP_SIZE) {
        error_report("the Ultra 2 takes 512, 1024, 1536 or 2048 MB (-m)");
        exit(1);
    }
    memory_region_add_subregion(sysmem, 0, machine->ram);
    no_memory = g_new(MemoryRegion, 1);
    memory_region_init_io(no_memory, NULL, &ultra2_no_memory_ops, NULL,
                          "ultra2.no-memory", RAM_MAX);
    memory_region_add_subregion_overlap(sysmem, 0, no_memory, -1);

    for (int i = 0; i < machine->smp.cpus; i++) {
        cpu[i] = sparc64_cpu_create(machine->cpu_type);
        qemu_register_reset(ultra2_cpu_reset, cpu[i]);
        /*
         * With two CPUs one could halt just as the other finds it work:
         * only Solaris has a halt for that, see target/sparc/sparc64_idle.c
         * and solaris_idle_mp.c
         */
        cpu[i]->env.idle_halt = machine->smp.cpus == 1 &&
                                ULTRA2_MACHINE(machine)->idle_halt;
        cpu[i]->env.solaris_idle_mp = machine->smp.cpus > 1 &&
                                      ULTRA2_MACHINE(machine)->idle_halt;
        cpu[i]->env.tick->frequency = CPU_CLOCK;
        ultra2_upa_port(sysmem, i);
    }

    ultra2_load_prom(machine->firmware ?: ULTRA2_OBP);

    iommu = qdev_new(TYPE_SUN4U_IOMMU);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(iommu), &error_fatal);

    sysio = qdev_new(TYPE_SUN4U_SYSIO);
    object_property_set_link(OBJECT(sysio), "iommu", OBJECT(iommu),
                             &error_abort);
    for (int i = 0; i < machine->smp.cpus; i++) {
        g_autofree char *name = g_strdup_printf("cpu%d", i);

        object_property_set_link(OBJECT(sysio), name, OBJECT(cpu[i]),
                                 &error_abort);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sysio), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(sysio), 0, SYSIO_BASE);
    for (int i = 0; i < machine->smp.cpus; i++) {
        qdev_connect_gpio_out_named(DEVICE(cpu[i]), "ivec-taken", 0,
                        qdev_get_gpio_in_named(sysio, "ivec-taken", i));
    }

    /* what has no model yet */
    create_unimplemented_device("ultra2.macio", SBUS_SLOT(0xe) + 0x8800000,
                                0x4100000);
    create_unimplemented_device("ultra2.slavio", SBUS_SLOT(0xf), 0x2000000);

    dev = qdev_new(TYPE_ULTRA2_BOARD);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, SC_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, PLL_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 2, AUXIO_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 3, LED_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 4, AUXIO2_BASE);

    for (int i = 0; i < MAX_FD; i++) {
        fd[i] = drive_get(IF_FLOPPY, 0, i);
    }
    sun4m_fdctrl_init(qdev_get_gpio_in(sysio, SYSIO_INO_FLOPPY), FD_BASE, fd,
                      &fd_tc);
    qdev_connect_gpio_out_named(dev, "fd-tc", 0, fd_tc);

    dma_mr = MEMORY_REGION(&SUN4U_IOMMU(iommu)->iommu);
    ULTRA2_MACHINE(machine)->sysio = sysio;
    ULTRA2_MACHINE(machine)->dma_mr = dma_mr;

    dev = qdev_new(TYPE_SUN_FAS366);
    object_property_set_link(OBJECT(dev), "dma-mr", OBJECT(dma_mr),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FAS_DMA_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, FAS_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(sysio, SYSIO_INO_SCSI));
    scsi_bus_legacy_handle_cmdline(&SUN_FAS366(dev)->esp.bus);

    dev = qdev_new("sun-hme-onboard");
    nd = qemu_find_nic_info("sun-hme-onboard", true, "hme");
    if (nd) {
        qdev_set_nic_properties(dev, nd);
        macaddr = nd->macaddr;
    }
    qemu_macaddr_default_if_unset(&macaddr);
    object_property_set_link(OBJECT(dev), "dma-mr", OBJECT(dma_mr),
                             &error_abort);
    qdev_prop_set_macaddr(dev, "mac", macaddr.a);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, HME_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(sysio, SYSIO_INO_ETH));

    dev = qdev_new("sun-CS4231");
    if (machine->audiodev) {
        qdev_prop_set_string(dev, "audiodev", machine->audiodev);
    }
    object_property_set_link(OBJECT(dev), "dma-mr", OBJECT(dma_mr),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, AUDIO_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qdev_get_gpio_in(sysio, SYSIO_INO_AUDIO));

    /*
     * OpenBoot takes the revision of the FEPS chip, which has the SCSI, the
     * Ethernet and this port, from here: 2.2, as in the two real machines.
     * Solaris 10 refuses the SCSI of a 1.0.
     */
    dev = qdev_new("sun-bpp");
    qdev_prop_set_uint32(dev, "dev-id", 0x20010000);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, BPP_BASE);

    if (graphics && ULTRA2_MACHINE(machine)->creator) {
        dev = qdev_new("sun-ffb");
        qdev_prop_set_uint16(dev, "width", 1280);
        qdev_prop_set_uint16(dev, "height", 1024);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, FFB_BASE);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in(sysio, SYSIO_INO_GFX));
        vga_interface_created = true;
    } else if (graphics && vga_interface_type == VGA_CG6) {
        dev = qdev_new("sun-cg6");
        qdev_prop_set_uint16(dev, "width", graphic_width ?: 1152);
        qdev_prop_set_uint16(dev, "height", graphic_height ?: 900);
        qdev_prop_set_uint32(dev, "slot", GFX_SLOT);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        vga_interface_created = true;
    } else if (graphics) {
        error_report("the Ultra 2 has -vga cg6 or none");
        exit(1);
    }

    /* the on-board HME took the first -nic; each further one gets a card */
    while ((dev = qemu_create_nic_device("sun-hme-sbus", true, "hme"))) {
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    }

    dev = qdev_new("sysbus-m48t59");
    qdev_prop_set_int32(dev, "base-year", 1968);
    object_property_add_child(OBJECT(machine), "nvram", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, NVRAM_BASE);
    nvram = NVRAM(dev);
    k = NVRAM_GET_CLASS(nvram);
    Sun_init_header(&header, macaddr.a, MACHTYPE_SUN4U);
    if (!m48t59_nvram_restored(nvram)) {
        sun_obp_nvram_init(nvram, ultra2_obp_nvram,
                           ARRAY_SIZE(ultra2_obp_nvram));
    }
    sun_obp_nvram_env(nvram, machine->boot_config.order);
    for (int i = 0; i < sizeof(header); i++) {
        (k->write)(nvram, NVRAM_IDPROM + i, ((uint8_t *)&header)[i]);
    }

    zs_or = qdev_new(TYPE_OR_IRQ);
    object_property_set_int(OBJECT(zs_or), "num-lines", 2, &error_fatal);
    qdev_realize_and_unref(zs_or, NULL, &error_fatal);
    qdev_connect_gpio_out(zs_or, 0, qdev_get_gpio_in(sysio, SYSIO_INO_ZS));
    ultra2_zs(KBD_BASE, qdev_get_gpio_in(zs_or, 0), false,
              !graphics);
    ultra2_zs(ZS_BASE, qdev_get_gpio_in(zs_or, 1), true, false);
}

/*
 * SBus cards, and the cg6: the board maps them into their slot and gives them
 * the IOMMU, if they do DMA, and their slot's interrupts. One that does not
 * say its slot gets the first free one.
 */
static const HotplugHandler *
ultra2_get_hotplug_handler(MachineState *machine, DeviceState *dev)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_SBUS_CARD) ||
        object_dynamic_cast(OBJECT(dev), "sun-cg6")) {
        return HOTPLUG_HANDLER(machine);
    }
    return NULL;
}

static void ultra2_pre_plug(const HotplugHandler *hotplug_dev,
                            DeviceState *dev, Error **errp)
{
    Ultra2Machine *m = ULTRA2_MACHINE(hotplug_dev);
    unsigned slot = object_property_get_uint(OBJECT(dev), "slot",
                                             &error_abort);

    if (slot == SBUS_SLOT_AUTO) {
        for (slot = 0; slot < SBUS_CARD_SLOTS && m->slot_used[slot]; slot++) {
            ;
        }
        if (slot == SBUS_CARD_SLOTS) {
            error_setg(errp, "all %d SBus slots have a card", SBUS_CARD_SLOTS);
            return;
        }
        qdev_prop_set_uint32(dev, "slot", slot);
    }
    if (slot >= SBUS_CARD_SLOTS) {
        error_setg(errp, "the Ultra 2 has SBus slots 0 to %d",
                   SBUS_CARD_SLOTS - 1);
        return;
    }
    if (m->slot_used[slot]) {
        error_setg(errp, "SBus slot %u already has a card", slot);
        return;
    }
    if (object_dynamic_cast(OBJECT(dev), TYPE_SBUS_CARD)) {
        SBUS_CARD(dev)->bus_path = "/sbus@1f,0";
        object_property_set_link(OBJECT(dev), "dma-mr", OBJECT(m->dma_mr),
                                 errp);
    }
}

static void ultra2_plug(const HotplugHandler *hotplug_dev, DeviceState *dev,
                        Error **errp)
{
    Ultra2Machine *m = ULTRA2_MACHINE(hotplug_dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    unsigned slot = object_property_get_uint(OBJECT(dev), "slot",
                                             &error_abort);

    m->slot_used[slot] = true;
    sysbus_mmio_map(sbd, 0, SBUS_SLOT(slot));
    if (object_dynamic_cast(OBJECT(dev), TYPE_SBUS_CARD)) {
        for (int level = 1; level <= SBUS_LEVELS; level++) {
            sysbus_connect_irq(sbd, level - 1,
                               qdev_get_gpio_in(m->sysio, slot * 8 + level));
        }
    } else {
        /* the FCode of the cg6 says 5 */
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(m->sysio, slot * 8 + 5));
    }
}

/*
 * Solaris' format takes the geometry of an unlabelled disk from this page.
 * The floppy driver of Solaris 2.6 resets the chip first and then goes to
 * sleep for the interrupt. OpenBoot calls the drive unit 1 in its commands,
 * and selects drive 0 in the DOR. It reads one sector and leaves the rest of
 * the track to an overrun. All of them can eject the disk.
 */
static GlobalProperty ultra2_props[] = {
    { "scsi-hd", "quirk_mode_page_format_device", "on" },
    { "sun-fdtwo", "reset-latency-us", "500" },
    { "sun-fdtwo", "dor-selects-drive", "on" },
    { "sun-fdtwo", "overrun-us", "20000" },
    { "sun-fdtwo", "dor-ejects", "on" },
};

static bool ultra2_get_idle_halt(Object *obj, Error **errp)
{
    return ULTRA2_MACHINE(obj)->idle_halt;
}

static void ultra2_set_idle_halt(Object *obj, bool value, Error **errp)
{
    ULTRA2_MACHINE(obj)->idle_halt = value;
}

static void ultra2_machine_instance_init(Object *obj)
{
    ULTRA2_MACHINE(obj)->idle_halt = true;
}

static bool ultra2_get_creator(Object *obj, Error **errp)
{
    return ULTRA2_MACHINE(obj)->creator;
}

static void ultra2_set_creator(Object *obj, bool value, Error **errp)
{
    ULTRA2_MACHINE(obj)->creator = value;
}

static void ultra2_class_init(ObjectClass *oc, const void *data)
{
    static const char * const cpu_types[] = {
        SPARC_CPU_TYPE_NAME("TI-UltraSparc-I"),
        SPARC_CPU_TYPE_NAME("TI-UltraSparc-II"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(oc);
    static GlobalProperty compat[] = {
        /* see sun4m_compat_props */
        { "usb-storage", "scsi_version", "2" },
    };

    compat_props_add(mc->compat_props, compat, G_N_ELEMENTS(compat));
    mc->desc = "Sun Ultra 2 (sun4u, SBus)";
    mc->init = ultra2_init;
    mc->block_default_type = IF_SCSI;
    mc->default_boot_order = "c";
    mc->max_cpus = MAX_CPUS;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-UltraSparc-II");
    mc->valid_cpu_types = cpu_types;
    mc->default_ram_size = 512 * MiB;
    mc->default_ram_id = "ultra2.ram";
    mc->no_parallel = 1;
    mc->default_display = "cg6";
    mc->get_hotplug_handler = ultra2_get_hotplug_handler;
    hc->pre_plug = ultra2_pre_plug;
    hc->plug = ultra2_plug;
    machine_class_allow_dynamic_sysbus_dev(mc, TYPE_SBUS_CARD);
    machine_class_allow_dynamic_sysbus_dev(mc, "sun-cg6");
    machine_add_audiodev_property(mc);
    object_class_property_add_bool(oc, "idle-halt", ultra2_get_idle_halt,
                                   ultra2_set_idle_halt);
    object_class_property_set_description(oc, "idle-halt",
        "Halt a CPU while a known guest kernel is idle: with one CPU NetBSD, "
        "OpenBSD, Solaris, illumos, and Linux 3.2 and later, with two "
        "Solaris 2.6 to 10 (default: on)");
    object_class_property_add_bool(oc, "creator", ultra2_get_creator,
                                   ultra2_set_creator);
    object_class_property_set_description(oc, "creator",
        "a Creator3D (SUNW,ffb) in the UPA slot, in place of the cg6");
    compat_props_add(mc->compat_props, ultra2_props,
                     G_N_ELEMENTS(ultra2_props));
}

static const TypeInfo ultra2_type = {
    .name = TYPE_ULTRA2_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(Ultra2Machine),
    .instance_init = ultra2_machine_instance_init,
    .class_init = ultra2_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_HOTPLUG_HANDLER },
        { }
    },
};

static void ultra2_register_types(void)
{
    type_register_static(&ultra2_board_info);
    type_register_static(&ultra2_type);
}

type_init(ultra2_register_types)
