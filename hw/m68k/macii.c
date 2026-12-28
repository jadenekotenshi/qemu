/*
 * Apple Macintosh IIx
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * A 68030 with its 68882, the GLUE, two VIAs, the SCC, the NCR 5380, the
 * ASC, six NuBus slots and an Apple Macintosh Display Card 8*24 in slot
 * 9 (video=toby: the first Macintosh II Video Card; video=lemufb: LEMU's
 * own card). It runs Apple's ROM of the IIx, IIcx and SE/30 (97221136), so
 * Mac OS and A/UX 1.x to 3.x start as on the real machine.
 *
 *   0x00000000  RAM: banks A and B, as the GLUE's RAM size bits place them
 *               (with the ROM over it after a reset, until VIA1 PA4 goes
 *               low)
 *   0x40000000  ROM, 256 KB, repeated
 *   0x50000000  I/O, 1 MB, repeated to 0x50ffffff:
 *               +0x00000 VIA1   +0x02000 VIA2    +0x04000 SCC
 *               +0x06000 SCSI pseudo-DMA          +0x10000 NCR 5380
 *               +0x12000 SCSI pseudo-DMA          +0x14000 ASC
 *               +0x16000 IWM    +0x40000 VIA1
 *   0x90000000  NuBus super slots 9 to E
 *   0xf9000000  NuBus slots 9 to E
 *
 * Interrupts: VIA1 at level 1, VIA2 (NuBus, SCSI, ASC) at level 2, the
 * SCC at level 4, the programmer's switch at level 7.
 *
 * -kernel boots an A/UX COFF kernel without the Mac ROM, as A/UX 0.7's
 * booter did: its sections go to their physical addresses, the VIAs are
 * set as the ROM leaves them (no overlay, the RAM size bits) and the CPU
 * starts at the entry point with the MMU off.
 *
 * The memory map, the RAM banking and the VIA port bits follow MAME's
 * src/mame/apple/macii.cpp (BSD-3-Clause, copyright-holders: Nathan
 * Woods, Raphael Nabet, R. Belmont, O. Galibert) and Apple's Guide to the
 * Macintosh Family Hardware.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "cpu.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/or-irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/char/escc.h"
#include "hw/misc/mac_via.h"
#include "hw/input/adb.h"
#include "hw/audio/asc.h"
#include "hw/nubus/mac-nubus-bridge.h"
#include "hw/scsi/scsi.h"
#include "net/net.h"
#include "system/system.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/qtest.h"

#define MACII_ROM_BASE      0x40000000
#define MACII_ROM_SIZE      (256 * KiB)
#define MACII_ROM_MIRRORS   64          /* to 0x40ffffff */
#define MACII_RAM_SPACE     (1 * GiB)

#define MACII_IO_BASE       0x50000000
#define MACII_IO_SLICE      0x00100000
#define MACII_IO_MIRRORS    16          /* to 0x50ffffff */

#define VIA1_OFS            0x00000
#define VIA2_OFS            0x02000
#define SCC_OFS             0x04000
#define SCSI_PDMA2_OFS      0x06000
#define SCSI_OFS            0x10000
#define SCSI_PDMA_OFS       0x12000
#define ASC_OFS             0x14000
#define IWM_OFS             0x16000
#define VIA1_ALIAS_OFS      0x40000

#define MAC_CLOCK           3686418

#define TYPE_MACII_MACHINE  MACHINE_TYPE_NAME("macii")
OBJECT_DECLARE_SIMPLE_TYPE(MacIIMachineState, MACII_MACHINE)

enum {
    IRQ_VIA1,
    IRQ_VIA2,
    IRQ_SCC,
    IRQ_NMI,
    IRQ_MAX
};

static const int irq_level[IRQ_MAX] = { 1, 2, 4, 7 };

struct MacIIMachineState {
    MachineState parent_obj;

    M68kCPU *cpu;
    qemu_irq *irqs;
    uint32_t irq_state;

    /* memory */
    MemoryRegion ram_space;
    MemoryRegion overlay;
    MemoryRegion ram_empty;
    MemoryRegion rom;
    MemoryRegion rom_mirror[MACII_ROM_MIRRORS];
    MemoryRegion io;
    MemoryRegion io_mirror[MACII_IO_MIRRORS];
    MemoryRegion via1_alias;
    MemoryRegion scc_alias;
    MemoryRegion pdma2;
    MemoryRegion iwm;
    GPtrArray *ram_alias;
    uint8_t *rom_ptr;
    uint32_t bank_a, bank_b;
    int ramsize;
    bool overlay_on;

    /* devices */
    DeviceState *via1;
    DeviceState *via2;
    DeviceState *escc;
    DeviceState *scsi;
    DeviceState *asc;
    DeviceState *nubus;
    DeviceState *video;

    /* the IWM, without drives */
    uint8_t iwm_lines;
    uint8_t iwm_mode;

    /* options */
    char *vrom;
    char *video_card;
    uint8_t monitor;

    /* -kernel: an A/UX COFF kernel */
    GPtrArray *ksect;
    uint32_t kentry;
};

typedef struct MacIIKernelSection {
    uint32_t pa;
    uint32_t size;
    uint8_t *data;      /* NULL: .bss, cleared */
} MacIIKernelSection;

/* ---- interrupts ---- */

static void macii_irq(void *opaque, int n, int level)
{
    MacIIMachineState *s = opaque;
    int ipl = 0;

    if (level) {
        s->irq_state |= 1 << n;
    } else {
        s->irq_state &= ~(1 << n);
    }
    for (int i = 0; i < IRQ_MAX; i++) {
        if ((s->irq_state & (1 << i)) && irq_level[i] > ipl) {
            ipl = irq_level[i];
        }
    }
    m68k_set_irq_level(s->cpu, ipl, ipl ? 24 + ipl : 0);
}

/* ---- RAM, the ROM overlay ---- */

static void macii_ram_add(MacIIMachineState *s, uint32_t ofs, uint32_t size,
                          hwaddr at)
{
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    memory_region_init_alias(mr, NULL, "macii.ram-bank",
                             MACHINE(s)->ram, ofs, size);
    memory_region_add_subregion(&s->ram_space, at, mr);
    g_ptr_array_add(s->ram_alias, mr);
}

/*
 * The RAM is two banks of four SIMMs, bank A with the larger ones. The
 * RAM size bits (VIA2 PA7-PA6) give bank A's size, 1, 4, 16 or 64 MB,
 * and the GLUE switches to bank B there. A bank smaller than that repeats
 * up to it; the two banks then repeat through the RAM space. The ROM's
 * RAM test sizes the banks by these wraps.
 */
static void macii_map_ram(MacIIMachineState *s)
{
    uint32_t boundary = 1 * MiB << (2 * s->ramsize);

    memory_region_transaction_begin();
    while (s->ram_alias->len) {
        MemoryRegion *mr = g_ptr_array_steal_index(s->ram_alias,
                                                   s->ram_alias->len - 1);

        memory_region_del_subregion(&s->ram_space, mr);
        object_unparent(OBJECT(mr));
        g_free(mr);
    }
    memory_region_set_enabled(&s->overlay, s->overlay_on);
    if (!s->overlay_on) {
        for (hwaddr base = 0; base < MACII_RAM_SPACE; base += 2 * boundary) {
            if (s->bank_a >= boundary) {
                macii_ram_add(s, 0, boundary, base);
            } else {
                for (uint32_t o = 0; o < boundary; o += s->bank_a) {
                    macii_ram_add(s, 0, s->bank_a, base + o);
                }
            }
            if (!s->bank_b) {
                continue;
            }
            if (s->bank_b >= boundary) {
                macii_ram_add(s, s->bank_a, boundary, base + boundary);
            } else {
                for (uint32_t o = 0; o < boundary; o += s->bank_b) {
                    macii_ram_add(s, s->bank_a, s->bank_b,
                                  base + boundary + o);
                }
            }
        }
    }
    memory_region_transaction_commit();
}

static void macii_overlay_cb(void *opaque, int n, int level)
{
    MacIIMachineState *s = opaque;

    if (s->overlay_on != !!level) {
        s->overlay_on = level;
        macii_map_ram(s);
    }
}

static void macii_ramsize_cb(void *opaque, int n, int level)
{
    MacIIMachineState *s = opaque;

    if (s->ramsize != level) {
        s->ramsize = level & 3;
        if (!s->overlay_on) {
            macii_map_ram(s);
        }
    }
}

/*
 * The GLUE answers in all of the RAM space, so an empty bank B gives no bus
 * error: nothing drives the data lines. The ROM's RAM test counts on it.
 */
static uint64_t ram_empty_read(void *opaque, hwaddr addr, unsigned size)
{
    return UINT32_MAX;
}

static void ram_empty_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
}

static const MemoryRegionOps ram_empty_ops = {
    .read = ram_empty_read,
    .write = ram_empty_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* With the overlay on, the ROM is all of the RAM space */
static uint64_t overlay_read(void *opaque, hwaddr addr, unsigned size)
{
    MacIIMachineState *s = opaque;

    addr &= MACII_ROM_SIZE - 1;
    switch (size) {
    case 1:
        return s->rom_ptr[addr];
    case 2:
        return lduw_be_p(s->rom_ptr + addr);
    default:
        return ldl_be_p(s->rom_ptr + addr);
    }
}

static void overlay_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
}

static const MemoryRegionOps overlay_ops = {
    .read = overlay_read,
    .write = overlay_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .valid.unaligned = true,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- the IWM floppy controller, with no drive on it ---- */

#define IWM_Q6      0x40
#define IWM_Q7      0x80
#define IWM_ENABLE  0x10

static void iwm_access(MacIIMachineState *s, hwaddr addr)
{
    int line = (addr >> 10) & 7;

    if (addr & 0x200) {
        s->iwm_lines |= 1 << line;
    } else {
        s->iwm_lines &= ~(1 << line);
    }
}

static uint64_t iwm_read(void *opaque, hwaddr addr, unsigned size)
{
    MacIIMachineState *s = opaque;
    uint8_t v;

    iwm_access(s, addr);
    switch (s->iwm_lines & (IWM_Q6 | IWM_Q7)) {
    case IWM_Q6:
        /* status: sense high (no drive), enable, the mode */
        v = 0x80 | (s->iwm_lines & IWM_ENABLE ? 0x20 : 0) |
            (s->iwm_mode & 0x1f);
        break;
    case IWM_Q7:
        v = 0xc0;           /* handshake: ready, no underrun */
        break;
    default:
        v = 0xff;
        break;
    }
    return v * 0x0101;
}

static void iwm_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    MacIIMachineState *s = opaque;

    iwm_access(s, addr);
    if ((s->iwm_lines & (IWM_Q6 | IWM_Q7)) == (IWM_Q6 | IWM_Q7) &&
        !(s->iwm_lines & IWM_ENABLE)) {
        s->iwm_mode = val & 0x1f;
    }
}

static const MemoryRegionOps iwm_ops = {
    .read = iwm_read,
    .write = iwm_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 2,
};

/* ---- reset ---- */

static void macii_cpu_reset(void *opaque)
{
    MacIIMachineState *s = opaque;
    CPUState *cs = CPU(s->cpu);

    cpu_reset(cs);
    s->cpu->env.aregs[7] = ldl_be_p(s->rom_ptr);
    s->cpu->env.pc = ldl_be_p(s->rom_ptr + 4);
}

/* ---- -kernel: A/UX COFF ---- */

#define COFF_MAGIC_M68K     0x0150      /* 0520: mc68k, A/UX */
#define COFF_STYP_TEXT      0x20
#define COFF_STYP_DATA      0x40
#define COFF_STYP_BSS       0x80

static void macii_load_kernel(MacIIMachineState *s, const char *file)
{
    g_autofree uint8_t *d = NULL;
    gsize len;
    uint16_t nscns, opthdr;
    g_autoptr(GError) err = NULL;

    if (!g_file_get_contents(file, (gchar **)&d, &len, &err)) {
        error_report("macii: cannot read the kernel %s: %s", file,
                     err->message);
        exit(1);
    }
    if (len < 20 || lduw_be_p(d) != COFF_MAGIC_M68K) {
        error_report("macii: %s is not an A/UX COFF kernel (magic 0520)",
                     file);
        exit(1);
    }
    nscns = lduw_be_p(d + 2);
    opthdr = lduw_be_p(d + 16);
    if (opthdr < 28 || len < 20 + opthdr + nscns * 40) {
        error_report("macii: %s: the COFF headers are short", file);
        exit(1);
    }
    s->kentry = ldl_be_p(d + 20 + 16);
    s->ksect = g_ptr_array_new();
    for (int i = 0; i < nscns; i++) {
        const uint8_t *h = d + 20 + opthdr + i * 40;
        uint32_t pa = ldl_be_p(h + 8), size = ldl_be_p(h + 16);
        uint32_t off = ldl_be_p(h + 20), flags = ldl_be_p(h + 36);
        MacIIKernelSection *ks;

        /* MODULES and the like (STYP_COPY) are for the tools, not RAM */
        if (!(flags & (COFF_STYP_TEXT | COFF_STYP_DATA | COFF_STYP_BSS)) ||
            !size) {
            continue;
        }
        ks = g_new0(MacIIKernelSection, 1);
        ks->pa = pa;
        ks->size = size;
        if (!(flags & COFF_STYP_BSS)) {
            if (off > len || size > len - off) {
                error_report("macii: %s: a section is past the end", file);
                exit(1);
            }
            ks->data = g_memdup2(d + off, size);
        }
        g_ptr_array_add(s->ksect, ks);
    }
}

/* VIA register n of the VIA at ofs, as the CPU writes it */
static void macii_via_write(hwaddr ofs, int reg, uint8_t val)
{
    address_space_stb(&address_space_memory, MACII_IO_BASE + ofs + reg * 0x200,
                      val, MEMTXATTRS_UNSPECIFIED, NULL);
}

/* After a reset: what the ROM and A/UX 0.7's booter leave for the kernel */
static void macii_boot_kernel(MacIIMachineState *s)
{
    CPUM68KState *env = &s->cpu->env;
    int ramsize = 0;

    while ((1 * MiB << (2 * ramsize)) < s->bank_a) {
        ramsize++;
    }
    /*
     * VIA2 PA7-PA6: the RAM size; the slot IRQ inputs read high. The
     * direction first: the 6522 model takes port writes on outputs only.
     */
    macii_via_write(VIA2_OFS, 3, 0xc0);
    macii_via_write(VIA2_OFS, 15, ramsize << 6 | 0x3f);
    /* VIA1 PA4 low: the ROM overlay goes */
    macii_via_write(VIA1_OFS, 3, 0x10);
    macii_via_write(VIA1_OFS, 15, 0x00);

    for (int i = 0; i < s->ksect->len; i++) {
        MacIIKernelSection *ks = g_ptr_array_index(s->ksect, i);
        g_autofree uint8_t *zero = NULL;

        if (!ks->data) {
            zero = g_malloc0(ks->size);
        }
        address_space_write(&address_space_memory, ks->pa,
                            MEMTXATTRS_UNSPECIFIED, ks->data ?: zero,
                            ks->size);
    }
    env->pc = s->kentry;
    env->aregs[7] = 0x400;      /* below the booter's auto_data */
}

static void macii_machine_reset(MachineState *machine, ResetType type)
{
    MacIIMachineState *s = MACII_MACHINE(machine);

    s->iwm_lines = 0;
    s->iwm_mode = 0;
    qemu_devices_reset(type);
    s->overlay_on = true;
    macii_map_ram(s);
    if (s->ksect) {
        macii_boot_kernel(s);
    }
}

/*
 * The RESET instruction drives the board's /RESET: the VIAs (so the ROM
 * overlay comes back), the IWM and the 5380, not the SCC or the cards.
 */
static void macii_reset_insn(void *opaque, int n, int level)
{
    MacIIMachineState *s = opaque;

    if (!level) {
        return;
    }
    if (s->ksect) {
        /*
         * A/UX 0.7 reboots so: RESET, then the ROM's entry point. With
         * -kernel no booter in the ROM loads the kernel again, so reset
         * the machine, which does.
         */
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    device_cold_reset(s->via1);
    device_cold_reset(s->via2);
    device_cold_reset(s->scsi);
    s->iwm_lines = 0;
    s->iwm_mode = 0;
}

/* ---- the machine ---- */

static void macii_io_map(MacIIMachineState *s, DeviceState *dev, int n,
                         hwaddr ofs)
{
    memory_region_add_subregion(&s->io, ofs,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(dev),
                                                       n));
}

static bool macii_bank_ok(uint32_t mb)
{
    return mb == 0 || mb == 1 || mb == 4 || mb == 16 || mb == 64;
}

static void macii_init(MachineState *machine)
{
    MacIIMachineState *s = MACII_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    const char *bios = machine->firmware ?: "97221136.rom";
    g_autofree char *path = NULL;
    uint32_t mb = machine->ram_size / MiB;
    DeviceState *dev, *orgate;
    SysBusDevice *sbd;
    BusState *adb_bus;
    NubusBus *nubus;
    DriveInfo *dinfo;
    int size, i;

    /* bank A takes the largest SIMMs that fit, bank B the rest */
    s->bank_a = 1;
    while (s->bank_a < 64 && s->bank_a * 4 <= mb) {
        s->bank_a *= 4;
    }
    s->bank_b = mb - s->bank_a;
    if (machine->ram_size % MiB || s->bank_b > s->bank_a ||
        !macii_bank_ok(s->bank_b)) {
        error_report("macii: the RAM must be 1, 4, 5, 8, 16, 17, 20, 32, "
                     "64, 65, 68, 80 or 128 MB");
        exit(1);
    }
    s->bank_a *= MiB;
    s->bank_b *= MiB;

    s->cpu = M68K_CPU(cpu_create(machine->cpu_type));
    qemu_register_reset(macii_cpu_reset, s);
    qdev_connect_gpio_out_named(DEVICE(s->cpu), "reset-out", 0,
                                qemu_allocate_irq(macii_reset_insn, s, 0));
    s->irqs = qemu_allocate_irqs(macii_irq, s, IRQ_MAX);

    /* ROM */
    memory_region_init_rom(&s->rom, NULL, "macii.rom", MACII_ROM_SIZE,
                           &error_fatal);
    s->rom_ptr = memory_region_get_ram_ptr(&s->rom);
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, bios);
    size = path ? load_image_size(path, s->rom_ptr, MACII_ROM_SIZE) : -1;
    if (machine->kernel_filename) {
        /* the kernel needs no ROM: use one only if it was given */
        macii_load_kernel(s, machine->kernel_filename);
        if (machine->firmware && size != MACII_ROM_SIZE) {
            error_report("macii: cannot load the ROM %s", bios);
            exit(1);
        }
    } else if (size != MACII_ROM_SIZE && !qtest_enabled()) {
        error_report("macii: cannot load the ROM %s (256 KB, 97221136 of "
                     "the IIx, IIcx and SE/30)", bios);
        exit(1);
    }
    memory_region_add_subregion(sysmem, MACII_ROM_BASE, &s->rom);
    for (i = 1; i < MACII_ROM_MIRRORS; i++) {
        memory_region_init_alias(&s->rom_mirror[i], NULL, "macii.rom-mirror",
                                 &s->rom, 0, MACII_ROM_SIZE);
        memory_region_add_subregion(sysmem,
                                    MACII_ROM_BASE + i * MACII_ROM_SIZE,
                                    &s->rom_mirror[i]);
    }

    /* RAM, and the ROM over it until the overlay goes */
    memory_region_init(&s->ram_space, NULL, "macii.ram-space",
                       MACII_RAM_SPACE);
    memory_region_add_subregion(sysmem, 0, &s->ram_space);
    memory_region_init_io(&s->overlay, NULL, &overlay_ops, s,
                          "macii.rom-overlay", MACII_RAM_SPACE);
    memory_region_add_subregion_overlap(&s->ram_space, 0, &s->overlay, 1);
    memory_region_init_io(&s->ram_empty, NULL, &ram_empty_ops, s,
                          "macii.ram-empty", MACII_RAM_SPACE);
    memory_region_add_subregion_overlap(&s->ram_space, 0, &s->ram_empty, -1);
    s->ram_alias = g_ptr_array_new();
    s->overlay_on = true;
    macii_map_ram(s);

    /* I/O */
    memory_region_init(&s->io, NULL, "macii.io", MACII_IO_SLICE);
    memory_region_add_subregion(sysmem, MACII_IO_BASE, &s->io);
    for (i = 1; i < MACII_IO_MIRRORS; i++) {
        memory_region_init_alias(&s->io_mirror[i], NULL, "macii.io-mirror",
                                 &s->io, 0, MACII_IO_SLICE);
        memory_region_add_subregion(sysmem,
                                    MACII_IO_BASE + i * MACII_IO_SLICE,
                                    &s->io_mirror[i]);
    }

    /* VIA1: the IIx's ID in port A (PA6 low, PA7 and PA0 high) */
    dev = qdev_new(TYPE_MOS6522_Q800_VIA1);
    s->via1 = dev;
    qdev_prop_set_uint8(dev, "id-mask", 0xc1);
    qdev_prop_set_uint8(dev, "id-bits", 0x81);
    dinfo = drive_get(IF_MTD, 0, 0);
    if (dinfo) {
        qdev_prop_set_drive(dev, "drive", blk_by_legacy_dinfo(dinfo));
    }
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    macii_io_map(s, dev, 1, VIA1_OFS);
    memory_region_init_alias(&s->via1_alias, NULL, "macii.via1-alias",
                             sysbus_mmio_get_region(sbd, 1), 0, VIA_SIZE);
    memory_region_add_subregion(&s->io, VIA1_ALIAS_OFS, &s->via1_alias);
    sysbus_connect_irq(sbd, 0, s->irqs[IRQ_VIA1]);
    qdev_connect_gpio_out_named(dev, "overlay", 0,
                                qemu_allocate_irq(macii_overlay_cb, s, 0));

    adb_bus = qdev_get_child_bus(dev, "adb.0");
    qdev_realize_and_unref(qdev_new(TYPE_ADB_KEYBOARD), adb_bus,
                           &error_fatal);
    qdev_realize_and_unref(qdev_new(TYPE_ADB_MOUSE), adb_bus, &error_fatal);

    /* VIA2: port B inputs as on the IIx, a real 6522 that latches DRQ */
    dev = qdev_new(TYPE_MOS6522_Q800_VIA2);
    s->via2 = dev;
    qdev_prop_set_uint8(dev, "portb-mask", 0xff);
    qdev_prop_set_uint8(dev, "portb-bits", 0x87);
    qdev_prop_set_bit(dev, "live-drq", false);
    qdev_prop_set_bit(dev, "ddrb-power", true);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    macii_io_map(s, dev, 1, VIA2_OFS);
    sysbus_connect_irq(sbd, 0, s->irqs[IRQ_VIA2]);
    qdev_connect_gpio_out_named(dev, "ram-size", 0,
                                qemu_allocate_irq(macii_ramsize_cb, s, 0));

    /* SCC: modem port on channel A, printer port on B */
    dev = qdev_new(TYPE_ESCC);
    s->escc = dev;
    qdev_prop_set_uint32(dev, "disabled", 0);
    qdev_prop_set_uint32(dev, "frequency", MAC_CLOCK);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    qdev_prop_set_bit(dev, "bit_swap", true);
    qdev_prop_set_chr(dev, "chrA", serial_hd(0));
    qdev_prop_set_chr(dev, "chrB", serial_hd(1));
    qdev_prop_set_uint32(dev, "chnBtype", 0);
    qdev_prop_set_uint32(dev, "chnAtype", 0);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    orgate = qdev_new(TYPE_OR_IRQ);
    object_property_set_int(OBJECT(orgate), "num-lines", 2, &error_fatal);
    qdev_realize_and_unref(orgate, NULL, &error_fatal);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(orgate, 0));
    sysbus_connect_irq(sbd, 1, qdev_get_gpio_in(orgate, 1));
    qdev_connect_gpio_out(orgate, 0, s->irqs[IRQ_SCC]);
    macii_io_map(s, dev, 0, SCC_OFS);
    memory_region_init_alias(&s->scc_alias, NULL, "macii.scc-alias",
                             sysbus_mmio_get_region(sbd, 0), 0,
                             ESCC_SIZE << 1);
    memory_region_add_subregion(&s->io, SCC_OFS + 0x20, &s->scc_alias);

    /*
     * SCSI: IRQ to VIA2 CB2, DRQ to CA2, both active high (the OSs set
     * them to interrupt on the rising edge)
     */
    dev = qdev_new("macii-scsi");
    s->scsi = dev;
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    macii_io_map(s, dev, 0, SCSI_OFS);
    macii_io_map(s, dev, 1, SCSI_PDMA_OFS);
    memory_region_init_alias(&s->pdma2, NULL, "macii.scsi-pdma2",
                             sysbus_mmio_get_region(sbd, 1), 0, 0x100);
    memory_region_add_subregion(&s->io, SCSI_PDMA2_OFS, &s->pdma2);
    qdev_connect_gpio_out_named(dev, "irq", 0,
                                qdev_get_gpio_in(s->via2, VIA2_IRQ_SCSI_BIT));
    qdev_connect_gpio_out_named(dev, "drq", 0,
                                qdev_get_gpio_in(s->via2,
                                                 VIA2_IRQ_SCSI_DATA_BIT));
    scsi_bus_legacy_handle_cmdline(SCSI_BUS(qdev_get_child_bus(dev,
                                                               "scsi.0")));

    /* ASC: its IRQ to VIA2 CB1, active low */
    dev = qdev_new(TYPE_ASC);
    s->asc = dev;
    qdev_prop_set_uint8(dev, "asctype", ASC_TYPE_ASC);
    if (machine->audiodev) {
        qdev_prop_set_string(dev, "audiodev", machine->audiodev);
    }
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    macii_io_map(s, dev, 0, ASC_OFS);
    sysbus_connect_irq(sbd, 0,
        qemu_irq_invert(qdev_get_gpio_in(s->via2, VIA2_IRQ_ASC_BIT)));

    /* IWM */
    memory_region_init_io(&s->iwm, NULL, &iwm_ops, s, "macii.iwm", 0x2000);
    memory_region_add_subregion(&s->io, IWM_OFS, &s->iwm);

    /* NuBus: slots 9 to E, their IRQs on VIA2 port A */
    dev = qdev_new(TYPE_MAC_NUBUS_BRIDGE);
    s->nubus = dev;
    qdev_prop_set_uint32(dev, "slot-available-mask",
                         MAKE_64BIT_MASK(MAC_NUBUS_FIRST_SLOT,
                                         MAC_NUBUS_SLOT_NB));
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    memory_region_add_subregion(sysmem,
                                MAC_NUBUS_FIRST_SLOT * NUBUS_SUPER_SLOT_SIZE,
                                sysbus_mmio_get_region(sbd, 0));
    memory_region_add_subregion(sysmem,
                                NUBUS_SLOT_BASE +
                                MAC_NUBUS_FIRST_SLOT * NUBUS_SLOT_SIZE,
                                sysbus_mmio_get_region(sbd, 1));
    for (i = 0; i < MAC_NUBUS_SLOT_NB; i++) {
        qdev_connect_gpio_out(dev, MAC_NUBUS_FIRST_SLOT + i,
                              qdev_get_gpio_in_named(s->via2, "nubus-irq",
                                                     VIA2_NUBUS_IRQ_9 + i));
    }
    nubus = NUBUS_BUS(qdev_get_child_bus(dev, "nubus-bus.0"));

    if (s->video_card && !strcmp(s->video_card, "toby")) {
        /* Macintosh II Video Card in slot 9, for A/UX 0.7 */
        dev = qdev_new("nubus-toby");
        s->video = dev;
        qdev_prop_set_int32(dev, "slot", 9);
        qdev_realize_and_unref(dev, BUS(nubus), &error_fatal);
    } else if (s->video_card && !strcmp(s->video_card, "lemufb")) {
        /*
         * LEMU's own card in slot 9, for A/UX 1.1: its kernel does not know
         * the _GetVideoDefault trap that the 8*24's driver calls
         */
        dev = qdev_new("nubus-lemufb");
        s->video = dev;
        qdev_prop_set_int32(dev, "slot", 9);
        qdev_realize_and_unref(dev, BUS(nubus), &error_fatal);
    } else if (s->video_card && strcmp(s->video_card, "mdc824")) {
        error_report("macii: video must be mdc824, toby or lemufb");
        exit(1);
    } else {
        /* Macintosh Display Card 8*24 in slot 9 */
        dev = qdev_new("nubus-mdc824");
        s->video = dev;
        qdev_prop_set_int32(dev, "slot", 9);
        qdev_prop_set_string(dev, "romfile", s->vrom ?: "341-0868.bin");
        qdev_prop_set_uint8(dev, "monitor", s->monitor);
        qdev_realize_and_unref(dev, BUS(nubus), &error_fatal);
    }

    /*
     * Ethernet cards, from slot A on: -nic with model=ae6 (no card
     * without a model, so a guest set up without one keeps its slots)
     */
    qemu_create_nic_bus_devices(BUS(nubus), TYPE_NUBUS_DEVICE, NULL,
                                "ae6", "nubus-ae6");
}

static char *macii_get_video(Object *obj, Error **errp)
{
    return g_strdup(MACII_MACHINE(obj)->video_card);
}

static void macii_set_video(Object *obj, const char *value, Error **errp)
{
    MacIIMachineState *s = MACII_MACHINE(obj);

    g_free(s->video_card);
    s->video_card = g_strdup(value);
}

static char *macii_get_vrom(Object *obj, Error **errp)
{
    return g_strdup(MACII_MACHINE(obj)->vrom);
}

static void macii_set_vrom(Object *obj, const char *value, Error **errp)
{
    MacIIMachineState *s = MACII_MACHINE(obj);

    g_free(s->vrom);
    s->vrom = g_strdup(value);
}

static void macii_get_monitor(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    uint8_t value = MACII_MACHINE(obj)->monitor;

    visit_type_uint8(v, name, &value, errp);
}

static void macii_set_monitor(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    uint8_t value;

    if (visit_type_uint8(v, name, &value, errp)) {
        MACII_MACHINE(obj)->monitor = value;
    }
}

static void macii_instance_init(Object *obj)
{
    MACII_MACHINE(obj)->monitor = 6;
}

static GlobalProperty hw_compat_macii[] = {
    { "scsi-hd", "quirk_mode_page_vendor_specific_apple", "on" },
    { "scsi-hd", "quirk_mode_page_set_block_size", "on" },
    { "scsi-hd", "vendor", " SEAGATE" },
    { "scsi-hd", "product", "          ST225N" },
    { "scsi-hd", "ver", "1.0 " },
    { "nubus-lemufb", "addr24", "on" },
    { "nubus-lemufb", "width", "1024" },
    { "nubus-lemufb", "height", "768" },
    { "scsi-cd", "quirk_mode_page_apple_vendor", "on" },
    { "scsi-cd", "quirk_mode_sense_rom_use_dbd", "on" },
    { "scsi-cd", "quirk_mode_page_vendor_specific_apple", "on" },
    { "scsi-cd", "quirk_mode_page_set_block_size", "on" },
    { "scsi-cd", "quirk_mode_page_truncated", "on" },
    { "scsi-cd", "vendor", "MATSHITA" },
    { "scsi-cd", "product", "CD-ROM CR-8005" },
    { "scsi-cd", "ver", "1.0k" },
};

static void macii_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = {
        M68K_CPU_TYPE_NAME("m68030"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Apple Macintosh IIx (68030)";
    mc->init = macii_init;
    mc->reset = macii_machine_reset;
    mc->default_cpu_type = M68K_CPU_TYPE_NAME("m68030");
    mc->valid_cpu_types = valid_cpu_types;
    mc->max_cpus = 1;
    mc->block_default_type = IF_SCSI;
    mc->default_ram_id = "macii.ram";
    mc->default_ram_size = 8 * MiB;
    machine_add_audiodev_property(mc);
    compat_props_add(mc->compat_props, hw_compat_macii,
                     G_N_ELEMENTS(hw_compat_macii));

    object_class_property_add_str(oc, "video", macii_get_video,
                                  macii_set_video);
    object_class_property_set_description(oc, "video",
        "video card in slot 9: mdc824, the Macintosh Display Card 8*24 "
        "(default), toby, the Macintosh II Video Card of 1987 (640x480, "
        "for A/UX 0.7), or lemufb, LEMU's own card (for A/UX 1.1; its size "
        "with -global nubus-lemufb.width=W and nubus-lemufb.height=H)");
    object_class_property_add_str(oc, "vrom", macii_get_vrom,
                                  macii_set_vrom);
    object_class_property_set_description(oc, "vrom",
        "ROM of the Macintosh Display Card 8*24 in slot 9 (341-0868, "
        "32 KB; default 341-0868.bin)");
    object_class_property_add(oc, "monitor", "uint8", NULL,
                              macii_get_monitor, macii_set_monitor, NULL,
                              NULL);
    object_class_property_set_description(oc, "monitor",
        "monitor on the 8*24 card: 6 Hi-Res 640x480 (default), 0 21\" "
        "colour 1152x870, 2 12\" RGB 512x384, 13 16\" RGB 832x624, "
        "1 Portrait B&W 640x870, 3 Two-Page B&W 1152x870");
}

static const TypeInfo macii_info = {
    .name = TYPE_MACII_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(MacIIMachineState),
    .instance_init = macii_instance_init,
    .class_init = macii_class_init,
};

static void macii_register_types(void)
{
    type_register_static(&macii_info);
}

type_init(macii_register_types)
