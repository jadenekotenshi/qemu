/*
 * CMC, the communications board of the OMRON LUNA-68K
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A 68020 with its firmware in ROM stands between the 68030 and the network:
 * an Am7990 LANCE, which sees the same 256 KiB of RAM as the two CPUs.  On
 * the board are also two SCC8530, for four serial ports or X.25, and a
 * TMS9914 for GPIB.
 *
 * As the host sees it:
 *
 *   20200000  the shared RAM.  The board answers a request with a code in the
 *             second word and an interrupt: level 4, vector 42.  The
 *             acknowledge ends it.
 *   30000810  write: a request is in the first word (level 7 on the board)
 *   30000820  write: start the program that was loaded (level 1)
 *
 * As the 68020 sees it:
 *
 *   000000    256 KiB of RAM
 *   200000    the shared RAM
 *   400000    ROM, 32 KiB
 *   600000    Am9513: counter 5 is the tick of 10 ms (level 2), the others
 *             are the clocks of the serial ports
 *   800000    two SCC8530 (levels 6 and 5), here without lines
 *   a00000    TMS9914 (level 3), not here
 *   c00000    the LANCE (level 4)
 *   e00000    read: DIP switches and modem signals, all low active; write:
 *             two digits of LEDs, and the interrupt for the host in bit 7
 *
 * The ROM only tests the board and loads programs.  UniOS puts a COFF file,
 * /etc/LANCE, in the shared RAM: at the request, the ROM copies its sections
 * to their places, and the start goes to its entry point.
 *
 * Both are endless loops, and all their work begins with an interrupt.  The
 * ROM looks at the switches in each round, and the program puts F00D in the
 * mask of the work that it takes when it finds nothing to do.  Enough of
 * these without an interrupt put the CPU to sleep until the next one.
 *
 * Written from MAME's luna_68k_cmc.cpp, which is Copyright (c) Patrick
 * Mackinlay and Olivier Galibert, BSD-3-Clause, from the firmware, and from
 * the header files and the kernel of UniOS-U 1.40.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "hw/char/escc.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/m68k/luna68k.h"
#include "hw/net/news_lance.h"
#include "hw/timer/am9513.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "qapi/error.h"
#include "system/reset.h"
#include "trace.h"

#define CMC_RAM_SIZE        (256 * KiB)
#define CMC_SHARED_SIZE     (256 * KiB)
#define CMC_ROM_SIZE        (32 * KiB)

#define HOST_REQUEST        0x00
#define HOST_START          0x10
#define HOST_REGS_SIZE      0x20

#define CONTROL_HOST_IRQ    0x80

/* of each kind of work (there are 7), a round does one piece */
#define IDLE_ROUNDS         16
#define IDLE_ROUNDS_TICK    2
#define IDLE_MASK           0xf00d
#define IDLE_TRAP           0x4afc      /* illegal */

#define TICK_COUNTER        5

/* the request lines to the 68020 */
enum {
    CMC_IRQ_START, CMC_IRQ_TICK, CMC_IRQ_LANCE, CMC_IRQ_SCC1B, CMC_IRQ_SCC1A,
    CMC_IRQ_SCC0B, CMC_IRQ_SCC0A, CMC_IRQ_REQUEST, CMC_IRQS
};

static const uint8_t cmc_level[CMC_IRQS] = { 1, 2, 4, 5, 5, 6, 6, 7 };

/* these are flip-flops, which the acknowledge clears */
#define CMC_IRQ_EDGES       (1 << CMC_IRQ_START | 1 << CMC_IRQ_TICK | \
                             1 << CMC_IRQ_REQUEST)

struct Luna68kCMCState {
    SysBusDevice parent_obj;

    CPUClusterState cluster;
    M68kCPU *cpu;
    MemoryRegion cpu_mem;
    MemoryRegion open;
    MemoryRegion rom;
    MemoryRegion ram;
    MemoryRegion shared_cmc;        /* the LANCE has the RAM itself */
    MemoryRegion shared_host;
    MemoryRegion control;
    MemoryRegion host_regs;

    DeviceState *lance;
    qemu_irq host_irq;

    uint32_t lines;
    uint32_t idle_pc;               /* the trap in the program, or 0 */
    uint32_t idle_rounds;           /* since an interrupt */
};

/* -------- the sleep of the 68020 -------- */

static void cmc_idle_round(Luna68kCMCState *s)
{
    CPUState *cs = CPU(s->cpu);

    if (++s->idle_rounds >= IDLE_ROUNDS) {
        /* when it is only the tick that ends the sleep */
        s->idle_rounds = IDLE_ROUNDS - IDLE_ROUNDS_TICK;
        cs->halted = 1;
        cpu_exit(cs);
    }
}

/* Put a trap in the place of the move that says that nothing was to do */
static void cmc_find_idle(Luna68kCMCState *s)
{
    static const uint8_t move[] = { 0x33, 0xfc, IDLE_MASK >> 8,
                                    IDLE_MASK & 0xff };
    const uint8_t *ram = memory_region_get_ram_ptr(&s->ram);

    if (s->idle_pc && lduw_be_p(ram + s->idle_pc) == IDLE_TRAP) {
        return;         /* the same program once more */
    }
    s->idle_pc = 0;
    for (uint32_t pc = 0; pc <= CMC_RAM_SIZE - 8; pc += 2) {
        if (!memcmp(ram + pc, move, sizeof(move)) &&
            ldl_be_p(ram + pc + 4) <= CMC_RAM_SIZE - 2) {
            s->idle_pc = pc;
            address_space_stw_be(cpu_get_address_space(CPU(s->cpu), 0), pc,
                                 IDLE_TRAP, MEMTXATTRS_UNSPECIFIED, NULL);
            return;
        }
    }
}

static bool cmc_exception(void *opaque, CPUM68KState *env, int excp)
{
    Luna68kCMCState *s = opaque;
    const uint8_t *ram = memory_region_get_ram_ptr(&s->ram);

    if (excp != EXCP_ILLEGAL || !s->idle_pc || env->pc != s->idle_pc) {
        return false;
    }
    /* do the instruction that was here; the flags are not used */
    address_space_stw_be(cpu_get_address_space(CPU(s->cpu), 0),
                         ldl_be_p(ram + s->idle_pc + 4), IDLE_MASK,
                         MEMTXATTRS_UNSPECIFIED, NULL);
    env->pc += 8;
    cmc_idle_round(s);
    return true;
}

/* -------- interrupts -------- */

static void cmc_update(Luna68kCMCState *s)
{
    luna68k_cpu_irq(s->cpu,
                    s->lines ? cmc_level[31 - clz32(s->lines)] : 0);
}

static void cmc_set_irq(void *opaque, int n, int level)
{
    Luna68kCMCState *s = opaque;

    if (!level && (CMC_IRQ_EDGES & (1 << n))) {
        return;
    }
    s->lines = deposit32(s->lines, n, 1, !!level);
    cmc_update(s);
}

static int cmc_iack(void *opaque, int level)
{
    Luna68kCMCState *s = opaque;

    trace_luna68k_cmc_iack(level);
    if (level != cmc_level[CMC_IRQ_TICK]) {
        s->idle_rounds = 0;
    }
    if (level == cmc_level[CMC_IRQ_START]) {
        cmc_find_idle(s);
    }
    for (int n = 0; n < CMC_IRQS; n++) {
        if (cmc_level[n] == level) {
            s->lines &= ~(CMC_IRQ_EDGES & (1 << n));
        }
    }
    cmc_update(s);
    return EXCP_INT_LEVEL_1 + level - 1;
}

/* -------- registers -------- */

static uint64_t cmc_host_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void cmc_host_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    Luna68kCMCState *s = opaque;
    uint8_t *shared;

    if (addr != HOST_REQUEST && addr != HOST_START) {
        return;
    }
    shared = memory_region_get_ram_ptr(
        sysbus_mmio_get_region(SYS_BUS_DEVICE(s->lance), 1));
    trace_luna68k_cmc_host_write(addr, lduw_be_p(shared));
    cmc_set_irq(s, addr == HOST_START ? CMC_IRQ_START : CMC_IRQ_REQUEST, 1);
}

static const MemoryRegionOps cmc_host_ops = {
    .read = cmc_host_read,
    .write = cmc_host_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static uint64_t cmc_control_read(void *opaque, hwaddr addr, unsigned size)
{
    Luna68kCMCState *s = opaque;

    if (CPU(s->cpu) == current_cpu && !s->idle_pc) {
        cmc_idle_round(s);
    }
    /* all switches are off: wait for a program.  No modem is there. */
    return MAKE_64BIT_MASK(0, 8 * size);
}

static void cmc_control_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Luna68kCMCState *s = opaque;
    uint8_t *shared = memory_region_get_ram_ptr(
        sysbus_mmio_get_region(SYS_BUS_DEVICE(s->lance), 1));

    trace_luna68k_cmc_control(val, lduw_be_p(shared + 2));
    if (addr + size == 2 && val & CONTROL_HOST_IRQ) {
        qemu_irq_raise(s->host_irq);
    }
}

static const MemoryRegionOps cmc_control_ops = {
    .read = cmc_control_read,
    .write = cmc_control_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 2,
    },
};

/* -------- the device -------- */

static void cmc_machine_reset(void *opaque)
{
    Luna68kCMCState *s = opaque;

    s->lines = 0;
    s->idle_pc = 0;
    s->idle_rounds = 0;
    cmc_update(s);
    luna68k_cpu_start(s->cpu, memory_region_get_ram_ptr(&s->rom));
}

static DeviceState *cmc_chip(Luna68kCMCState *s, DeviceState *dev,
                             const char *name, hwaddr base, Error **errp)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    object_property_add_child(OBJECT(s), name, OBJECT(dev));
    if (!sysbus_realize_and_unref(sbd, errp)) {
        return NULL;
    }
    memory_region_add_subregion(&s->cpu_mem, base,
                                sysbus_mmio_get_region(sbd, 0));
    return dev;
}

static void cmc_realize(DeviceState *dev, Error **errp)
{
    static const int scc_irq[2] = { CMC_IRQ_SCC0B, CMC_IRQ_SCC1B };
    Luna68kCMCState *s = LUNA68K_CMC(dev);
    Object *obj = OBJECT(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    MemoryRegion *shared;
    DeviceState *chip;
    qemu_irq *irq = qemu_allocate_irqs(cmc_set_irq, s, CMC_IRQS);

    memory_region_init(&s->cpu_mem, obj, "luna68k-cmc.cpu", 4 * GiB);
    luna68k_open_bus(&s->open, obj, "luna68k-cmc.open", 4 * GiB);
    memory_region_add_subregion_overlap(&s->cpu_mem, 0, &s->open, -1);
    if (!memory_region_init_ram(&s->ram, obj, "luna68k-cmc.ram",
                                CMC_RAM_SIZE, errp) ||
        !memory_region_init_rom(&s->rom, obj, "luna68k-cmc.rom",
                                CMC_ROM_SIZE, errp) ||
        !luna68k_load_rom("8112_v1_1.ic54",
                          memory_region_get_ram_ptr(&s->rom), CMC_ROM_SIZE,
                          0, 1, errp)) {
        return;
    }
    memory_region_add_subregion(&s->cpu_mem, 0, &s->ram);
    memory_region_add_subregion(&s->cpu_mem, 0x400000, &s->rom);
    memory_region_init_io(&s->control, obj, &cmc_control_ops, s,
                          "luna68k-cmc.control", 2);
    memory_region_add_subregion(&s->cpu_mem, 0xe00000, &s->control);

    s->cpu = luna68k_cpu_new(obj, &s->cluster, 3,
                             M68K_CPU_TYPE_NAME("m68020"), &s->cpu_mem);
    s->cpu->iack = cmc_iack;
    s->cpu->iack_opaque = s;
    s->cpu->exc_hook = cmc_exception;
    s->cpu->exc_hook_opaque = s;
    s->cpu->nmi_edge = true;

    s->lance = qdev_new(TYPE_NEWS_LANCE);
    qdev_prop_set_uint32(s->lance, "ram-size", CMC_SHARED_SIZE);
    qemu_configure_nic_device(s->lance, true, "lance");
    if (!cmc_chip(s, s->lance, "lance", 0xc00000, errp)) {
        return;
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(s->lance), 0, irq[CMC_IRQ_LANCE]);
    shared = sysbus_mmio_get_region(SYS_BUS_DEVICE(s->lance), 1);
    memory_region_init_alias(&s->shared_cmc, obj, "luna68k-cmc.shared-cmc",
                             shared, 0, CMC_SHARED_SIZE);
    memory_region_add_subregion(&s->cpu_mem, 0x200000, &s->shared_cmc);

    chip = qdev_new(TYPE_AM9513);
    qdev_prop_set_uint32(chip, "frequency", 4915200);
    if (!cmc_chip(s, chip, "stc", 0x600000, errp)) {
        return;
    }
    sysbus_connect_irq(SYS_BUS_DEVICE(chip), TICK_COUNTER - 1,
                       irq[CMC_IRQ_TICK]);

    for (int i = 0; i < 2; i++) {
        chip = qdev_new(TYPE_ESCC);
        qdev_prop_set_uint32(chip, "frequency", 4915200);
        qdev_prop_set_bit(chip, "honor-mie", true);
        if (!cmc_chip(s, chip, "scc[*]", 0x800000 + 4 * i, errp)) {
            return;
        }
        for (int n = 0; n < 2; n++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(chip), n, irq[scc_irq[i] + n]);
        }
    }

    /* the host's side */
    memory_region_init_alias(&s->shared_host, obj, "luna68k-cmc.shared-host",
                             shared, 0, CMC_SHARED_SIZE);
    sysbus_init_mmio(sbd, &s->shared_host);
    memory_region_init_io(&s->host_regs, obj, &cmc_host_ops, s,
                          "luna68k-cmc.host", HOST_REGS_SIZE);
    sysbus_init_mmio(sbd, &s->host_regs);
    sysbus_init_irq(sbd, &s->host_irq);

    qemu_register_reset(cmc_machine_reset, s);
}

const uint8_t *luna68k_cmc_mac(Luna68kCMCState *s)
{
    return news_lance_mac(NEWS_LANCE(s->lance));
}

static const VMStateDescription vmstate_luna68k_cmc = {
    .name = TYPE_LUNA68K_CMC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(lines, Luna68kCMCState),
        VMSTATE_UINT32(idle_pc, Luna68kCMCState),
        VMSTATE_UINT32(idle_rounds, Luna68kCMCState),
        VMSTATE_END_OF_LIST()
    },
};

static void cmc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = cmc_realize;
    dc->vmsd = &vmstate_luna68k_cmc;
    dc->desc = "OMRON LUNA-68K communications board";
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo luna68k_cmc_types[] = {
    {
        .name = TYPE_LUNA68K_CMC,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(Luna68kCMCState),
        .class_init = cmc_class_init,
    },
};

DEFINE_TYPES(luna68k_cmc_types)
