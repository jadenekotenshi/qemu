/*
 * Acorn MEMC1a memory controller.
 *
 * The MEMC sits between the ARM2/ARM3 and everything else.  It maps the
 * 32 MB logical space onto physical RAM through its CAM (one entry per
 * physical page), checks the page protection, decodes the ROM, VIDC and
 * I/O areas, and holds the DMA address generators for video, cursor and
 * sound.  Here it is the CPU's external MMU (hw/arm/ext-mmu.h).
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the Acorn MEMC datasheet, MAME (acorn_memc.cpp) and
 * Arculator (memc.c, mem.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/arm/acorn.h"
#include "hw/arm/ext-mmu.h"
#include "migration/vmstate.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "hw/core/cpu.h"
#include "trace.h"

static void acorn_memc_flush(AcornMEMCState *s)
{
    CPUState *cs;

    CPU_FOREACH(cs) {
        tlb_flush(cs);
    }
}

/*
 * The CAM entry is written by a store to 0x3800000 + the encoded entry:
 *
 *    4K page: 11 1LLL LLLL LLLL LLAA MPPP PPPP
 *    8K page: 11 1LLL LLLL LLLM LLAA MPPP PPPP
 *   16K page: 11 1LLL LLLL LLxM LLAA MPPP PPPP
 *   32K page: 11 1LLL LLLL LxxM LLAA MPPP PPPP
 *
 * L is the logical page (bits 11 and 10 are its top two bits), P the
 * physical page, A the protection level and M the MEMC number on
 * machines with several MEMCs (the A540).
 */
static void acorn_memc_cam_write(AcornMEMCState *s, uint32_t a)
{
    uint32_t log = 0, phys = 0, memc = 0;
    unsigned npages = ACORN_LOGICAL_SIZE >> s->page_shift;

    switch (s->page_shift) {
    case 12:
        phys = extract32(a, 0, 7);
        log = extract32(a, 12, 11) | (extract32(a, 10, 2) << 11);
        memc = extract32(a, 7, 1);
        break;
    case 13:
        phys = extract32(a, 1, 6) | (extract32(a, 0, 1) << 6);
        log = extract32(a, 13, 10) | (extract32(a, 10, 2) << 10);
        memc = extract32(a, 7, 1) | (extract32(a, 12, 1) << 1);
        break;
    case 14:
        phys = extract32(a, 2, 5) | (extract32(a, 0, 2) << 5);
        log = extract32(a, 14, 9) | (extract32(a, 10, 2) << 9);
        memc = extract32(a, 7, 1) | (extract32(a, 12, 1) << 1);
        break;
    case 15:
        phys = extract32(a, 3, 4) | (extract32(a, 0, 1) << 4) |
               (extract32(a, 2, 1) << 5) | (extract32(a, 1, 1) << 6);
        log = extract32(a, 15, 8) | (extract32(a, 10, 2) << 8);
        memc = extract32(a, 7, 1) | (extract32(a, 12, 1) << 1);
        break;
    }
    /* Entries for slave MEMCs that are not fitted go nowhere. */
    if (memc >= s->memc_count) {
        return;
    }
    phys += memc * 0x80;
    log &= npages - 1;

    /* A physical page answers to one logical page only. */
    for (unsigned i = 0; i < npages; i++) {
        if (s->pages[i] == (int)phys) {
            s->pages[i] = -1;
        }
    }
    s->pages[log] = phys;
    s->ppl[log] = extract32(a, 8, 2);
    trace_acorn_memc_cam(log, phys, s->ppl[log], 1u << s->page_shift);
    s->latchrom = false;
    acorn_memc_flush(s);
}

static void acorn_memc_reg_write(AcornMEMCState *s, uint32_t a)
{
    uint32_t val = extract32(a, 2, 15) * 16;

    trace_acorn_memc_reg(extract32(a, 17, 3),
                         extract32(a, 17, 3) == 7 ? a & 0x1ffc : val);
    switch (extract32(a, 17, 3)) {
    case 0:
        s->vinit = val;
        break;
    case 1:
        s->vstart = val;
        break;
    case 2:
        s->vend = val;
        break;
    case 3:
        s->cinit = val;
        break;
    case 4:
        /*
         * Sound start of the next buffer, taken when the current one
         * ends.  The buffer counts as ready once Send is written too.
         */
        s->sstart = val;
        s->snext = s->snext == 1 ? 2 : 1;
        qemu_irq_lower(s->sirq);
        break;
    case 5:
        s->send = val;
        s->snext = s->snext == 1 ? 2 : 1;
        break;
    case 6:
        /* Sound pointer reset: play the next buffer now */
        s->spos = s->scur_start = s->sstart;
        s->scur_end = s->send;
        s->snext = 0;
        qemu_irq_raise(s->sirq);
        break;
    case 7: {
        unsigned old_shift = s->page_shift;
        bool old_os = s->os_mode;

        s->control = a & 0x1ffc;
        s->page_shift = 12 + extract32(a, 2, 2);
        s->os_mode = extract32(a, 12, 1);
        if (old_shift != s->page_shift || old_os != s->os_mode) {
            acorn_memc_flush(s);
        }
        break;
    }
    }
}

static uint64_t acorn_memc_high_read(void *opaque, hwaddr addr, unsigned size)
{
    /* Not reached: the ROM device answers reads from its RAM. */
    return 0;
}

static void acorn_memc_high_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size)
{
    AcornMEMCState *s = opaque;
    uint32_t a = ACORN_HIGH_BASE + addr;

    if (a < ACORN_MEMC_REG_BASE) {
        if (s->vidc) {
            acorn_vidc_write(ACORN_VIDC(s->vidc), val);
        }
    } else if (a < ACORN_ROM_HIGH_BASE) {
        acorn_memc_reg_write(s, a);
    } else {
        /*
         * RISC OS writes each CAM entry with STR Rn, [Rn] to the unaligned
         * address of the entry.  Bits 1 and 0 of the address hold physical
         * page bits, but our word stores are aligned: take them from the
         * data, which is the same address (as MAME does).
         */
        acorn_memc_cam_write(s, (a & ~3) | (size == 4 ? val & 3 : a & 3));
    }
}

static const MemoryRegionOps acorn_memc_high_ops = {
    .read = acorn_memc_high_read,
    .write = acorn_memc_high_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static uint64_t acorn_memc_sink_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void acorn_memc_sink_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size)
{
}

static const MemoryRegionOps acorn_memc_sink_ops = {
    .read = acorn_memc_sink_read,
    .write = acorn_memc_sink_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

void acorn_memc_set_rom(AcornMEMCState *s, const uint8_t *data, uint32_t size)
{
    uint8_t *p = memory_region_get_ram_ptr(&s->high);
    uint32_t high = ACORN_HIGH_SIZE - (ACORN_ROM_HIGH_BASE - ACORN_HIGH_BASE);

    /* Low ROM (0x3400000-0x37fffff) is empty on these machines. */
    memset(p, 0xff, ACORN_ROM_HIGH_BASE - ACORN_HIGH_BASE);
    p += ACORN_ROM_HIGH_BASE - ACORN_HIGH_BASE;
    for (uint32_t off = 0; off < high; off += size) {
        memcpy(p + off, data, MIN(size, high - off));
    }
    memory_region_set_dirty(&s->high, 0, ACORN_HIGH_SIZE);
}

/*
 * Protection levels of a logical page (PPL), per privilege:
 * supervisor may do anything; OS mode may read every page and write
 * pages of level 0 and 1; user mode may write level 0, read level 0
 * and 1, and touch nothing else.
 */
static int acorn_memc_page_prot(AcornMEMCState *s, unsigned ppl, bool user)
{
    if (!user) {
        return PAGE_READ | PAGE_WRITE | PAGE_EXEC;
    }
    if (s->os_mode) {
        return ppl <= 1 ? PAGE_READ | PAGE_WRITE | PAGE_EXEC
                        : PAGE_READ | PAGE_EXEC;
    }
    switch (ppl) {
    case 0:
        return PAGE_READ | PAGE_WRITE | PAGE_EXEC;
    case 1:
        return PAGE_READ | PAGE_EXEC;
    default:
        return 0;
    }
}

static bool acorn_memc_translate(ArmExternalMMU *mmu, uint32_t addr,
                                 MMUAccessType access, bool user, bool debug,
                                 hwaddr *phys, int *prot, int *lg_page_size)
{
    AcornMEMCState *s = ACORN_MEMC(mmu);
    int need = access == MMU_DATA_STORE ? PAGE_WRITE :
               access == MMU_INST_FETCH ? PAGE_EXEC : PAGE_READ;

    addr &= 0x03ffffff;

    if (addr < ACORN_LOGICAL_SIZE) {
        if (s->latchrom) {
            /* After reset the ROM answers everywhere in logical space. */
            *lg_page_size = 12;
            if (access == MMU_DATA_STORE) {
                *phys = ACORN_SINK_BASE + (addr & (ACORN_SINK_SIZE - 1));
                *prot = PAGE_WRITE;
            } else {
                *phys = ACORN_ROM_HIGH_BASE + (addr & 0x7fffff);
                *prot = PAGE_READ | PAGE_EXEC;
            }
            return true;
        } else {
            unsigned page = addr >> s->page_shift;
            int ppage = s->pages[page];

            if (ppage < 0) {
                trace_acorn_memc_fault(addr, access, user);
                return false;
            }
            *prot = acorn_memc_page_prot(s, s->ppl[page], user);
            if (!(*prot & need)) {
                trace_acorn_memc_fault(addr, access, user);
                return false;
            }
            *phys = ACORN_PHYS_RAM_BASE + ((hwaddr)ppage << s->page_shift) +
                    (addr & ((1u << s->page_shift) - 1));
            *lg_page_size = s->page_shift;
            return true;
        }
    }

    /*
     * An access above the logical space unmaps the boot ROM; a debugger's
     * look there does not.
     */
    if (s->latchrom && !debug) {
        s->latchrom = false;
        acorn_memc_flush(s);
    }

    *lg_page_size = 12;
    *phys = addr;
    if (addr < ACORN_IO_BASE) {
        /* Physical RAM: supervisor only, and OS mode may read it */
        *prot = !user ? PAGE_READ | PAGE_WRITE | PAGE_EXEC :
                s->os_mode ? PAGE_READ | PAGE_EXEC : 0;
    } else if (addr < ACORN_HIGH_BASE) {
        /* I/O: supervisor only */
        *prot = user ? 0 : PAGE_READ | PAGE_WRITE;
    } else {
        /* ROM may be read by anyone; the registers are written by SVC */
        *prot = PAGE_READ | PAGE_EXEC | (user ? 0 : PAGE_WRITE);
    }
    return (*prot & need) != 0;
}

uint32_t acorn_memc_sound_next(AcornMEMCState *s)
{
    uint32_t pos = s->spos & 0x7fff0;

    if (s->spos == s->scur_end) {
        if (s->snext == 2) {
            s->scur_start = s->sstart;
            s->scur_end = s->send;
            s->snext = 0;
        }
        s->spos = s->scur_start;
        qemu_irq_raise(s->sirq);
    } else {
        s->spos = (s->spos + 16) & 0x7fff0;
    }
    return pos;
}

bool acorn_memc_video_dma(AcornMEMCState *s)
{
    return extract32(s->control, 10, 1);
}

bool acorn_memc_sound_dma(AcornMEMCState *s)
{
    return extract32(s->control, 11, 1);
}

static void acorn_memc_reset(DeviceState *dev)
{
    AcornMEMCState *s = ACORN_MEMC(dev);

    s->latchrom = true;
    s->control = 0;
    s->page_shift = 12;
    s->os_mode = false;
    s->vinit = s->vstart = s->vend = s->cinit = 0;
    s->sstart = s->send = 0;
    s->spos = s->scur_start = s->scur_end = 0;
    s->snext = 0;
    for (int i = 0; i < ACORN_MEMC_PAGES; i++) {
        s->pages[i] = -1;
        s->ppl[i] = 0;
    }
    acorn_memc_flush(s);
}

static void acorn_memc_realize(DeviceState *dev, Error **errp)
{
    AcornMEMCState *s = ACORN_MEMC(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    if (!memory_region_init_rom_device(&s->high, OBJECT(dev),
                                       &acorn_memc_high_ops, s,
                                       "acorn.rom", ACORN_HIGH_SIZE, errp)) {
        return;
    }
    memory_region_init_io(&s->sink, OBJECT(dev), &acorn_memc_sink_ops, s,
                          "acorn.rom-latch-sink", ACORN_SINK_SIZE);
    sysbus_init_mmio(sbd, &s->high);
    sysbus_init_mmio(sbd, &s->sink);
    sysbus_init_irq(sbd, &s->sirq);
}

/* A saved state is the guest's to shape: keep its indices in range */
static int acorn_memc_post_load(void *opaque, int version_id)
{
    AcornMEMCState *s = opaque;

    if (s->page_shift < 12 || s->page_shift > 15) {
        return -EINVAL;
    }

    return 0;
}

static const VMStateDescription vmstate_acorn_memc = {
    .name = "acorn-memc",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = acorn_memc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_INT16_ARRAY(pages, AcornMEMCState, ACORN_MEMC_PAGES),
        VMSTATE_UINT8_ARRAY(ppl, AcornMEMCState, ACORN_MEMC_PAGES),
        VMSTATE_UINT32(control, AcornMEMCState),
        VMSTATE_BOOL(latchrom, AcornMEMCState),
        VMSTATE_BOOL(os_mode, AcornMEMCState),
        VMSTATE_UINT32(page_shift, AcornMEMCState),
        VMSTATE_UINT32(vinit, AcornMEMCState),
        VMSTATE_UINT32(vstart, AcornMEMCState),
        VMSTATE_UINT32(vend, AcornMEMCState),
        VMSTATE_UINT32(cinit, AcornMEMCState),
        VMSTATE_UINT32(sstart, AcornMEMCState),
        VMSTATE_UINT32(send, AcornMEMCState),
        VMSTATE_UINT32(spos, AcornMEMCState),
        VMSTATE_UINT32(scur_start, AcornMEMCState),
        VMSTATE_UINT32(scur_end, AcornMEMCState),
        VMSTATE_UINT32(snext, AcornMEMCState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property acorn_memc_properties[] = {
    DEFINE_PROP_LINK("vidc", AcornMEMCState, vidc, TYPE_DEVICE,
                     DeviceState *),
    /* MEMCs fitted, each with 4 MB: 1, or 4 on the A540 */
    DEFINE_PROP_UINT32("memc-count", AcornMEMCState, memc_count, 1),
};

static void acorn_memc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ArmExternalMMUClass *mc = ARM_EXTERNAL_MMU_CLASS(oc);

    dc->realize = acorn_memc_realize;
    device_class_set_legacy_reset(dc, acorn_memc_reset);
    dc->vmsd = &vmstate_acorn_memc;
    device_class_set_props(dc, acorn_memc_properties);
    mc->translate = acorn_memc_translate;
}

static const TypeInfo acorn_memc_info = {
    .name = TYPE_ACORN_MEMC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AcornMEMCState),
    .class_init = acorn_memc_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_ARM_EXTERNAL_MMU },
        { }
    },
};

static void acorn_memc_register_types(void)
{
    type_register_static(&acorn_memc_info);
}

type_init(acorn_memc_register_types)
