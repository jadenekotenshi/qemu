/*
 * Motorola MC88200 cache and memory management unit (CMMU)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * An MC88100 has one or more of these chips on its code bus and on its data
 * bus. Each translates the addresses of its bus with its own area pointers,
 * and has registers in the page of the physical address space that its ID
 * selects.
 *
 * The softmmu TLB of the CPU takes the place of the page address translation
 * cache. That is larger than the 56 entries of the chip, but software can't
 * rely on an entry being replaced: it has to invalidate the entries which it
 * changes, and those commands flush the TLB.
 *
 * All memory accesses go straight to memory, so the cache commands have
 * nothing to do, and a snooping cache is always coherent.
 *
 * Reference: MC88200 Cache/Memory Management Unit User's Manual, second
 * edition.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "exec/cputlb.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev-properties.h"
#include "hw/m88k/mc88200.h"
#include "migration/vmstate.h"
#include "trace.h"

/* System interface */
#define R_IDR           0x000
#define R_SCR           0x004
#define R_SSR           0x008
#define R_SAR           0x00c
#define R_SCTR          0x104
#define R_PFSR          0x108
#define R_PFAR          0x10c
#define R_SAPR          0x200
#define R_UAPR          0x204
#define R_BWP0          0x400
#define R_CDP0          0x800
#define R_CTP0          0x840
#define R_CSSP          0x880

#define IDR_ID          0xff000000
#define IDR_TYPE_88200  0x00a00000
#define IDR_VERSION     0x00090000

/* SSR, and the same bits in the descriptors and in the area pointers */
#define DESC_V          0x00000001
#define SSR_BH          0x00000002
#define DESC_WP         0x00000004
#define DESC_U          0x00000008
#define DESC_M          0x00000010
#define DESC_CI         0x00000040
#define DESC_G          0x00000080
#define DESC_SP         0x00000100
#define DESC_WT         0x00000200
#define SSR_BE          0x00004000
#define SSR_CE          0x00008000
#define DESC_ADDR       0xfffff000

#define PAGE_BYTES      0x00001000
#define SEGMENT_BYTES   0x00400000

#define APR_TE          0x00000001
#define APR_MASK        (DESC_ADDR | DESC_WT | DESC_G | DESC_CI | APR_TE)
#define SSR_MASK        0x0000c3df
#define SCTR_MASK       0x0000e000

#define BATC_V          0x00000001
#define BATC_WP         0x00000002
#define BATC_CI         0x00000004
#define BATC_G          0x00000008
#define BATC_WT         0x00000010
#define BATC_S          0x00000020
#define BATC_PBA        0x0007ffc0
#define BATC_LBA        0xfff80000
#define BATC_BLOCK      0x00080000

#define CSSP_VV_MASK    0x000ff000      /* line valid, all four invalid */
#define CSSP_VV(line)   (3 << (12 + 2 * (line)))
#define CSSP_MASK       0x3ffff000

/* The two hard-wired BATC entries map the top 1 MB, with the CMMUs, 1:1 */
#define HARDWIRED_BASE  0xfff00000
#define HARDWIRED_8     0xfff7ffb5
#define HARDWIRED_9     0xfffffff5

void mc88200_set_cpu(MC88200State *s, CPUState *cpu,
                     MMUIdxMap user_idx, MMUIdxMap super_idx)
{
    assert(!qdev_is_realized(DEVICE(s)));
    s->cpu = cpu;
    s->user_idx = user_idx;
    s->super_idx = super_idx;
}

void mc88200_set_fault(MC88200State *s, uint32_t pfsr, uint32_t pfar)
{
    trace_mc88200_fault(s->idr >> 24, pfsr >> 16, pfar);
    s->pfsr = pfsr;
    s->pfar = pfar;
}

static bool mc88200_batc_lookup(MC88200State *s, uint32_t addr, bool super,
                                uint32_t *entry)
{
    for (int i = 0; i < MC88200_NR_BATC; i++) {
        uint32_t e = s->batc[i];

        if ((e & BATC_V) && !!(e & BATC_S) == super &&
            !((e ^ addr) & BATC_LBA)) {
            *entry = e;
            return true;
        }
    }
    return false;
}

bool mc88200_translate(MC88200State *s, uint32_t addr, bool super, bool write,
                       bool debug, MC88200Result *res)
{
    uint32_t apr = super ? s->sapr : s->uapr;
    uint32_t desc_addr, desc, status, batc;
    MemTxResult r;

    *res = (MC88200Result) { .phys = addr, .writable = true };
    status = apr & (DESC_WT | DESC_G | DESC_CI);

    /* The hard-wired entries map 1:1, so they are the same as no translation */
    if (!(apr & APR_TE)) {
        res->status = status | DESC_V;
        return true;
    }

    if (mc88200_batc_lookup(s, addr, super, &batc)) {
        if (write && (batc & BATC_WP)) {
            res->pfsr = PFSR_WRITE;
            return false;
        }
        res->phys = ((batc & BATC_PBA) << 13) | (addr & (BATC_BLOCK - 1));
        res->writable = !(batc & BATC_WP);
        res->status = status | DESC_V | SSR_BH |
                      (batc & BATC_WP ? DESC_WP : 0) |
                      (batc & BATC_CI ? DESC_CI : 0) |
                      (batc & BATC_G ? DESC_G : 0) |
                      (batc & BATC_WT ? DESC_WT : 0);
        return true;
    }

    /* The segment descriptor */
    desc_addr = (apr & DESC_ADDR) | ((addr >> 22) << 2);
    desc = address_space_ldl_be(&address_space_memory, desc_addr,
                                MEMTXATTRS_UNSPECIFIED, &r);
    if (r != MEMTX_OK) {
        goto bus_error;
    }
    if (!(desc & DESC_V)) {
        res->pfsr = PFSR_SEGMENT_FAULT;
        res->pfar = desc_addr;
        return false;
    }
    if ((desc & DESC_SP) && !super) {
        goto supervisor;
    }
    status |= desc & (DESC_WT | DESC_SP | DESC_G | DESC_CI | DESC_WP);

    /* The page descriptor */
    desc_addr = (desc & DESC_ADDR) | (((addr >> 12) & 0x3ff) << 2);
    desc = address_space_ldl_be(&address_space_memory, desc_addr,
                                MEMTXATTRS_UNSPECIFIED, &r);
    if (r != MEMTX_OK) {
        goto bus_error;
    }
    if (!(desc & DESC_V)) {
        res->pfsr = PFSR_PAGE_FAULT;
        res->pfar = desc_addr;
        return false;
    }
    if ((desc & DESC_SP) && !super) {
        goto supervisor;
    }
    status |= desc & (DESC_WT | DESC_SP | DESC_G | DESC_CI | DESC_WP);

    if (write && (status & DESC_WP)) {
        res->pfsr = PFSR_WRITE;
        return false;
    }

    if (!debug && (!(desc & DESC_U) || (write && !(desc & DESC_M)))) {
        desc |= DESC_U | (write ? DESC_M : 0);
        address_space_stl_be(&address_space_memory, desc_addr, desc,
                             MEMTXATTRS_UNSPECIFIED, &r);
        if (r != MEMTX_OK) {
            goto bus_error;
        }
    }

    res->phys = (desc & DESC_ADDR) | (addr & ~DESC_ADDR);
    res->writable = (desc & DESC_M) && !(status & DESC_WP);
    res->status = status | (desc & (DESC_U | DESC_M)) | DESC_V;
    return true;

 supervisor:
    res->pfsr = PFSR_SUPERVISOR;
    res->pfar = desc_addr;
    return false;

 bus_error:
    res->pfsr = PFSR_BUS_ERROR;
    res->pfar = desc_addr;
    return false;
}

static void mc88200_flush_work(CPUState *cs, run_on_cpu_data data)
{
    tlb_flush_by_mmuidx(cs, data.host_int);
}

/*
 * Flush the TLB for [addr, addr + len), or all of it if len is 0. Almost
 * always the CPU on the P bus writes the command itself.
 */
static void mc88200_flush(MC88200State *s, MMUIdxMap idx, uint32_t addr,
                          uint32_t len)
{
    if (!s->cpu) {
        return;
    }
    if (!qemu_cpu_is_self(s->cpu)) {
        async_run_on_cpu(s->cpu, mc88200_flush_work, RUN_ON_CPU_HOST_INT(idx));
    } else if (!len) {
        tlb_flush_by_mmuidx(s->cpu, idx);
    } else if (len == PAGE_BYTES) {
        tlb_flush_page_by_mmuidx(s->cpu, addr, idx);
    } else {
        tlb_flush_range_by_mmuidx(s->cpu, addr, len, idx,
                                  32);
    }
}

/* Cache commands: all lines are always clean, so only invalidate matters */
static void mc88200_cache_command(MC88200State *s, uint32_t cmd)
{
    static const uint32_t mask[] = {
        DESC_ADDR, DESC_ADDR, -SEGMENT_BYTES, 0
    };
    unsigned first = 0, last = MC88200_CACHE_SETS - 1;

    if (!(cmd & 4)) {
        return;
    }
    if ((cmd & 3) == 0) {
        first = last = extract32(s->sar, 4, 8);
    }
    for (unsigned set = first; set <= last; set++) {
        for (unsigned line = 0; line < MC88200_CACHE_LINES; line++) {
            uint32_t tag = s->tag[set * MC88200_CACHE_LINES + line];

            if (!((tag ^ s->sar) & mask[cmd & 3])) {
                s->cssp[set] |= CSSP_VV(line);
            }
        }
    }
}

static void mc88200_command(MC88200State *s, uint32_t cmd)
{
    bool super = cmd & 4;
    MC88200Result res;

    trace_mc88200_command(s->idr >> 24, cmd, s->sar);
    s->scr = cmd;

    switch (cmd) {
    case 0x14 ... 0x1f:
        mc88200_cache_command(s, cmd);
        break;

    case 0x20 ... 0x2f:
        /* Probe: the physical address replaces the logical one */
        if (mc88200_translate(s, s->sar, super, false, true, &res)) {
            s->sar = res.phys;
            s->ssr = res.status;
        } else {
            s->ssr = res.pfsr == PFSR_BUS_ERROR ? SSR_BE :
                     res.pfsr == PFSR_SUPERVISOR ? DESC_V | DESC_SP : 0;
        }
        break;

    case 0x30 ... 0x3f:
        /* Invalidate entries of the page address translation cache */
        switch (cmd & 3) {
        case 1:
            mc88200_flush(s, super ? s->super_idx : s->user_idx,
                          s->sar & DESC_ADDR, PAGE_BYTES);
            break;
        case 2:
            mc88200_flush(s, super ? s->super_idx : s->user_idx,
                          s->sar & -SEGMENT_BYTES, SEGMENT_BYTES);
            break;
        default:
            mc88200_flush(s, super ? s->super_idx : s->user_idx, 0, 0);
            break;
        }
        break;
    }
}

static void mc88200_write_apr(MC88200State *s, bool super, uint32_t val)
{
    uint32_t *apr = super ? &s->sapr : &s->uapr;
    uint32_t old = *apr;

    trace_mc88200_apr(s->idr >> 24, super, val);
    *apr = val & APR_MASK;

    /*
     * Software invalidates the PATC itself when it changes the tables. But
     * an address which was not translated was never in the PATC.
     */
    if ((old ^ val) & APR_TE) {
        mc88200_flush(s, super ? s->super_idx : s->user_idx, 0, 0);
    }
}

static void mc88200_write_batc(MC88200State *s, unsigned n, uint32_t val)
{
    uint32_t old = s->batc[n];

    trace_mc88200_batc(s->idr >> 24, n, val);

    /* A block is in one entry only */
    if (val & BATC_V) {
        for (int i = 0; i < MC88200_NR_BATC; i++) {
            if (i != n && !((s->batc[i] ^ val) &
                            (BATC_LBA | BATC_S | BATC_V))) {
                if (i >= 8) {
                    val &= ~BATC_V;
                } else {
                    s->batc[i] &= ~BATC_V;
                }
            }
        }
    }
    s->batc[n] = val;

    if (old & BATC_V) {
        mc88200_flush(s, old & BATC_S ? s->super_idx : s->user_idx,
                      old & BATC_LBA, BATC_BLOCK);
    }
    if (val & BATC_V) {
        mc88200_flush(s, val & BATC_S ? s->super_idx : s->user_idx,
                      val & BATC_LBA, BATC_BLOCK);
    }
}

static hwaddr mc88200_address(MC88200State *s)
{
    return HARDWIRED_BASE | ((s->idr & IDR_ID) >> 12);
}

static void mc88200_write_idr(MC88200State *s, uint32_t val)
{
    s->idr = (val & IDR_ID) | IDR_TYPE_88200 | IDR_VERSION;
    sysbus_mmio_map(SYS_BUS_DEVICE(s), 0, mc88200_address(s));
}

static unsigned mc88200_cache_index(MC88200State *s, hwaddr addr)
{
    return extract32(s->sar, 4, 8) * MC88200_CACHE_LINES +
           extract32(addr, 2, 2);
}

static uint64_t mc88200_read(void *opaque, hwaddr addr, unsigned size)
{
    MC88200State *s = opaque;

    switch (addr) {
    case R_IDR:
        return s->idr;
    case R_SCR:
        return s->scr;
    case R_SSR:
        return s->ssr;
    case R_SAR:
        return s->sar;
    case R_SCTR:
        return s->sctr;
    case R_PFSR:
        return s->pfsr;
    case R_PFAR:
        return s->pfar;
    case R_SAPR:
        return s->sapr;
    case R_UAPR:
        return s->uapr;
    case R_CDP0 ... R_CDP0 + 0x3f:
        return s->data[mc88200_cache_index(s, addr) * MC88200_CACHE_WORDS +
                       extract32(s->sar, 2, 2)];
    case R_CTP0 ... R_CTP0 + 0x3f:
        return s->tag[mc88200_cache_index(s, addr)];
    case R_CSSP ... R_CSSP + 0x3f:
        return s->cssp[extract32(s->sar, 4, 8)];
    }
    qemu_log_mask(LOG_GUEST_ERROR, "mc88200: read of 0x%03" HWADDR_PRIx "\n",
                  addr);
    return 0xffffffff;
}

static void mc88200_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    MC88200State *s = opaque;

    switch (addr) {
    case R_IDR:
        mc88200_write_idr(s, val);
        break;
    case R_SCR:
        mc88200_command(s, val & 0x3f);
        break;
    case R_SSR:
        s->ssr = val & SSR_MASK;
        break;
    case R_SAR:
        s->sar = val;
        break;
    case R_SCTR:
        s->sctr = val & SCTR_MASK;
        break;
    case R_PFSR:
        s->pfsr = val & PFSR_MASK;
        break;
    case R_PFAR:
        s->pfar = val;
        break;
    case R_SAPR:
        mc88200_write_apr(s, true, val);
        break;
    case R_UAPR:
        mc88200_write_apr(s, false, val);
        break;
    case R_BWP0 ... R_BWP0 + 0x3f:
        mc88200_write_batc(s, extract32(addr, 2, 3), val);
        break;
    case R_CDP0 ... R_CDP0 + 0x3f:
        s->data[mc88200_cache_index(s, addr) * MC88200_CACHE_WORDS +
                extract32(s->sar, 2, 2)] = val;
        break;
    case R_CTP0 ... R_CTP0 + 0x3f:
        s->tag[mc88200_cache_index(s, addr)] = val & DESC_ADDR;
        break;
    case R_CSSP ... R_CSSP + 0x3f:
        s->cssp[extract32(s->sar, 4, 8)] = val & CSSP_MASK;
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "mc88200: write of 0x%08" PRIx64 " to 0x%03"
                      HWADDR_PRIx "\n", val, addr);
    }
}

static const MemoryRegionOps mc88200_ops = {
    .read = mc88200_read,
    .write = mc88200_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void mc88200_reset_hold(Object *obj, ResetType type)
{
    MC88200State *s = MC88200(obj);

    s->scr = 0;
    s->ssr = 0;
    s->sar = 0;
    s->sctr = 0;
    s->pfsr = 0;
    s->pfar = 0;
    s->sapr = DESC_CI;
    s->uapr = DESC_CI;
    memset(s->batc, 0, sizeof(s->batc));
    s->batc[8] = HARDWIRED_8;
    s->batc[9] = HARDWIRED_9;
    for (int i = 0; i < MC88200_CACHE_SETS; i++) {
        s->cssp[i] = CSSP_VV_MASK;
    }
    mc88200_write_idr(s, (uint32_t)s->reset_id << 24);

    if (s->cpu) {
        mc88200_flush(s, s->user_idx | s->super_idx, 0, 0);
    }
}

static void mc88200_realize(DeviceState *dev, Error **errp)
{
    MC88200State *s = MC88200(dev);

    if (!s->cpu) {
        error_setg(errp, "mc88200: no CPU on the P bus");
        return;
    }
    mc88200_write_idr(s, (uint32_t)s->reset_id << 24);
}

static void mc88200_init(Object *obj)
{
    MC88200State *s = MC88200(obj);

    memory_region_init_io(&s->iomem, obj, &mc88200_ops, s, "mc88200", 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
}

static int mc88200_post_load(void *opaque, int version_id)
{
    MC88200State *s = opaque;

    sysbus_mmio_map(SYS_BUS_DEVICE(s), 0, mc88200_address(s));
    return 0;
}

static const VMStateDescription vmstate_mc88200 = {
    .name = "mc88200",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mc88200_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(idr, MC88200State),
        VMSTATE_UINT32(scr, MC88200State),
        VMSTATE_UINT32(ssr, MC88200State),
        VMSTATE_UINT32(sar, MC88200State),
        VMSTATE_UINT32(sctr, MC88200State),
        VMSTATE_UINT32(pfsr, MC88200State),
        VMSTATE_UINT32(pfar, MC88200State),
        VMSTATE_UINT32(sapr, MC88200State),
        VMSTATE_UINT32(uapr, MC88200State),
        VMSTATE_UINT32_ARRAY(batc, MC88200State, MC88200_NR_BATC),
        VMSTATE_UINT32_ARRAY(cssp, MC88200State, MC88200_CACHE_SETS),
        VMSTATE_UINT32_ARRAY(tag, MC88200State,
                             MC88200_CACHE_SETS * MC88200_CACHE_LINES),
        VMSTATE_UINT32_ARRAY(data, MC88200State,
                             MC88200_CACHE_SETS * MC88200_CACHE_LINES *
                             MC88200_CACHE_WORDS),
        VMSTATE_END_OF_LIST()
    }
};

static const Property mc88200_properties[] = {
    DEFINE_PROP_UINT8("id", MC88200State, reset_id, 0),
};

static void mc88200_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Motorola MC88200 CMMU";
    dc->realize = mc88200_realize;
    dc->vmsd = &vmstate_mc88200;
    device_class_set_props(dc, mc88200_properties);
    RESETTABLE_CLASS(klass)->phases.hold = mc88200_reset_hold;
}

static const TypeInfo mc88200_types[] = {
    {
        .name = TYPE_MC88200,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MC88200State),
        .instance_init = mc88200_init,
        .class_init = mc88200_class_init,
    },
};

DEFINE_TYPES(mc88200_types)
