/*
 * MIPS R2000/R3000 caches
 *
 * The R2000 and R3000 have direct-mapped, physically tagged caches with
 * one word per line. The data cache is write-through: a word store
 * updates the line, a byte or halfword store that hits reloads it, and a
 * load that misses fills it. Uncached stores (kseg1) and DMA do not
 * update it, so a cached load can return stale data. Power-on tests
 * check this, so the data cache is modelled: cached loads and stores
 * (MMU_DC_KERNEL_IDX, MMU_DC_USER_IDX) go through the region at
 * R3000_DC_BASE. Instruction fetches do not: TCG reads code from memory.
 * This is slow, and only power-on tests need it: at the first data
 * access of a user program, cached accesses go straight to memory, until
 * the next reset (property r3000-dcache-user keeps the model).
 *
 * With Status.IsC set, loads and stores reach only the cache (the region
 * at R3000_ISC_BASE, MMU_ISC_IDX). Kernels size the caches this way and
 * invalidate lines with byte stores. Status.SwC swaps the caches, so the
 * same accesses reach the instruction cache. Since fetches are not
 * modelled, an instruction cache line that was not written or
 * invalidated while isolated holds what memory holds, as if the code
 * there had just run. And a word stored in the isolated instruction
 * cache is the instruction that runs at that address (kseg0), until the
 * line is written or invalidated again: power-on tests run code that
 * they put in the cache this way.
 *
 * Memory has a parity bit per byte, even parity. With Status.PZ set,
 * stores write the parity bits as zero, so a byte with an odd number of
 * ones gets bad parity, and a later load of it is a bus error. Power-on
 * tests check this. Only such bytes are tracked (r3000_bad). While there
 * are any, data accesses that bypass the cache reach their pages through
 * the region at R3000_UC_BASE (see mips_cpu_tlb_fill), and cache refills
 * check them too. Stores by devices (DMA) do not fix the parity.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "cpu.h"
#include "internal.h"
#include "exec/cputlb.h"
#include "exec/tb-flush.h"
#include "exec/translation-block.h"
#include "system/address-spaces.h"
#include "system/memory.h"

/*
 * Line tags: the physical address of the word | R3000_TAG_VALID, or
 * R3000_TAG_UNTOUCHED, or an invalid tag: R3000_TAG_INVALID with the
 * isolation generation in the upper bits.
 */
#define R3000_TAG_VALID     1
#define R3000_TAG_UNTOUCHED 0
#define R3000_TAG_INVALID   2

typedef struct R3000Line {
    uint32_t *data;
    uint32_t *tag;
    bool icache;        /* the instruction cache, whatever SwC says */
} R3000Line;

static R3000Line r3000_line(MIPSCPU *cpu, hwaddr addr)
{
    unsigned c = (cpu->env.CP0_Status >> R3000St_SwC) & 1;
    uint32_t idx = (addr & (cpu->r3000_cache_size[c] - 1)) >> 2;

    return (R3000Line) {
        .data = &cpu->r3000_data[c][idx],
        .tag = &cpu->r3000_tag[c][idx],
        .icache = c,
    };
}

static inline uint32_t r3000_tag_of(hwaddr addr)
{
    return (addr & 0xfffffffc) | R3000_TAG_VALID;
}

static inline uint32_t r3000_invalid_tag(MIPSCPU *cpu)
{
    return (cpu->r3000_iso_gen << 2) | R3000_TAG_INVALID;
}

static unsigned r3000_shift(MIPSCPU *cpu, hwaddr addr, unsigned size)
{
    unsigned byte = addr & 3;

    return 8 * (cpu->is_big_endian ? 4 - size - byte : byte);
}

static MemTxResult r3000_mem_ldl(MIPSCPU *cpu, hwaddr addr, MemTxAttrs attrs,
                                 uint32_t *val)
{
    MemTxResult res;

    addr &= 0xfffffffc;
    if (cpu->is_big_endian) {
        *val = address_space_ldl_be(&address_space_memory, addr, attrs, &res);
    } else {
        *val = address_space_ldl_le(&address_space_memory, addr, attrs, &res);
    }
    return res;
}

static int r3000_bad_find(MIPSCPU *cpu, hwaddr word)
{
    unsigned i;

    for (i = 0; i < cpu->r3000_nbad; i++) {
        if (cpu->r3000_bad[i].addr == word) {
            return i;
        }
    }
    return -1;
}

/* does this page hold a byte with bad parity? */
bool r3000_parity_page(MIPSCPU *cpu, hwaddr addr)
{
    unsigned i;

    for (i = 0; i < cpu->r3000_nbad; i++) {
        if (!((cpu->r3000_bad[i].addr ^ addr) & ~(hwaddr)0xfff)) {
            return true;
        }
    }
    return false;
}

static bool r3000_parity_ok(MIPSCPU *cpu, hwaddr addr, unsigned size)
{
    int i = cpu->r3000_nbad ? r3000_bad_find(cpu, addr & ~3) : -1;

    return i < 0 ||
           !(cpu->r3000_bad[i].bytes & (((1 << size) - 1) << (addr & 3)));
}

/* a store sets the parity of the bytes it writes */
static void r3000_parity_store(MIPSCPU *cpu, hwaddr addr, unsigned size,
                               uint64_t val)
{
    hwaddr word = addr & ~3;
    uint8_t mask = ((1 << size) - 1) << (addr & 3);
    uint8_t bad = 0;
    int i = r3000_bad_find(cpu, word);
    unsigned n;

    if (cpu->env.CP0_Status & (1 << R3000St_PZ)) {
        for (n = 0; n < size; n++) {
            uint8_t b = cpu->is_big_endian ? val >> (8 * (size - 1 - n))
                                           : val >> (8 * n);

            if (ctpop8(b) & 1) {
                bad |= 1 << ((addr & 3) + n);
            }
        }
    }
    if (i < 0) {
        bool new_page;

        if (!bad) {
            return;
        }
        if (cpu->r3000_nbad == ARRAY_SIZE(cpu->r3000_bad)) {
            qemu_log_mask(LOG_UNIMP, "r3000: too many words with bad parity, "
                          "0x%" HWADDR_PRIx " stays good\n", word);
            return;
        }
        new_page = !r3000_parity_page(cpu, word);
        cpu->r3000_bad[cpu->r3000_nbad].addr = word;
        cpu->r3000_bad[cpu->r3000_nbad].bytes = bad;
        cpu->r3000_nbad++;
        if (new_page) {
            tlb_flush(CPU(cpu));
        }
        return;
    }
    cpu->r3000_bad[i].bytes = (cpu->r3000_bad[i].bytes & ~mask) | bad;
    if (!cpu->r3000_bad[i].bytes) {
        cpu->r3000_bad[i] = cpu->r3000_bad[--cpu->r3000_nbad];
        if (!r3000_parity_page(cpu, word)) {
            tlb_flush(CPU(cpu));
        }
    }
}

static MemTxResult r3000_uc_read(void *opaque, hwaddr addr, uint64_t *val,
                                 unsigned size, MemTxAttrs attrs)
{
    MIPSCPU *cpu = opaque;
    uint8_t buf[8];                 /* room for all that ld/stn_*_p take */
    MemTxResult res;

    if (!r3000_parity_ok(cpu, addr, size)) {
        return MEMTX_ERROR;
    }
    res = address_space_read(&address_space_memory, addr, attrs, buf, size);
    *val = cpu->is_big_endian ? ldn_be_p(buf, size) : ldn_le_p(buf, size);
    return res;
}

static MemTxResult r3000_uc_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size, MemTxAttrs attrs)
{
    MIPSCPU *cpu = opaque;
    uint8_t buf[8];                 /* room for all that ld/stn_*_p take */
    MemTxResult res;

    if (cpu->is_big_endian) {
        stn_be_p(buf, size, val);
    } else {
        stn_le_p(buf, size, val);
    }
    res = address_space_write(&address_space_memory, addr, attrs, buf, size);
    if (res == MEMTX_OK) {
        r3000_parity_store(cpu, addr, size, val);
    }
    return res;
}

static MemTxResult r3000_dc_read(void *opaque, hwaddr addr, uint64_t *val,
                                 unsigned size, MemTxAttrs attrs)
{
    MIPSCPU *cpu = opaque;
    R3000Line l = r3000_line(cpu, addr);

    if (*l.tag != r3000_tag_of(addr)) {
        MemTxResult res = r3000_parity_ok(cpu, addr & ~3, 4) ?
                          r3000_mem_ldl(cpu, addr, attrs, l.data) : MEMTX_ERROR;

        if (res != MEMTX_OK) {
            *l.tag = r3000_invalid_tag(cpu);
            return res;
        }
        *l.tag = r3000_tag_of(addr);
    }
    *val = extract32(*l.data, r3000_shift(cpu, addr, size), size * 8);
    return MEMTX_OK;
}

static MemTxResult r3000_dc_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size, MemTxAttrs attrs)
{
    MIPSCPU *cpu = opaque;
    R3000Line l = r3000_line(cpu, addr);
    bool be = cpu->is_big_endian;
    MemTxResult res;

    /* write through */
    switch (size) {
    case 4:
        if (be) {
            address_space_stl_be(&address_space_memory, addr, val, attrs, &res);
        } else {
            address_space_stl_le(&address_space_memory, addr, val, attrs, &res);
        }
        break;
    case 2:
        if (be) {
            address_space_stw_be(&address_space_memory, addr, val, attrs, &res);
        } else {
            address_space_stw_le(&address_space_memory, addr, val, attrs, &res);
        }
        break;
    default:
        address_space_stb(&address_space_memory, addr, val, attrs, &res);
        break;
    }
    if (res != MEMTX_OK) {
        return res;
    }
    if (cpu->r3000_nbad || (cpu->env.CP0_Status & (1 << R3000St_PZ))) {
        r3000_parity_store(cpu, addr, size, val);
    }

    if (size == 4) {
        *l.data = val;
        *l.tag = r3000_tag_of(addr);
    } else if (*l.tag == r3000_tag_of(addr)) {
        /* an R2000/R3000 reloads the line for a partial-word store hit */
        if (r3000_mem_ldl(cpu, addr, attrs, l.data) != MEMTX_OK) {
            *l.tag = r3000_invalid_tag(cpu);
        }
    }
    return MEMTX_OK;
}

/* drop the translated code for this physical word */
static void r3000_invalidate_code(MIPSCPU *cpu, hwaddr addr)
{
    MemoryRegion *mr;
    hwaddr xlat, len = 4;

    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, addr & ~3, &xlat,
                                 &len, false, MEMTXATTRS_UNSPECIFIED);
    if (memory_region_is_ram(mr)) {
        ram_addr_t ra = memory_region_get_ram_addr(mr) + xlat;

        tb_invalidate_phys_range(CPU(cpu), ra, ra + 3);
    }
}

static void r3000_set_override(MIPSCPU *cpu, R3000Line l, bool on)
{
    uint32_t idx = l.tag - cpu->r3000_tag[1];

    if (cpu->r3000_iover[idx]) {
        cpu->r3000_iover[idx] = false;
        cpu->r3000_noverride--;
        r3000_invalidate_code(cpu, *l.tag);
    }
    if (on) {
        cpu->r3000_iover[idx] = true;
        cpu->r3000_noverride++;
        r3000_invalidate_code(cpu, *l.tag);
    }
}

uint32_t r3000_icache_fetch(MIPSCPU *cpu, target_ulong pc, uint32_t insn)
{
    uint32_t idx;

    if (!cpu->r3000_noverride || ((uint32_t)pc >> 29) != 4 ||
        (cpu->env.CP0_Status & (1 << R3000St_SwC))) {
        return insn;
    }
    idx = (pc & (cpu->r3000_cache_size[1] - 1)) >> 2;
    if (cpu->r3000_iover[idx] &&
        cpu->r3000_tag[1][idx] == r3000_tag_of(pc & 0x1fffffff)) {
        return cpu->r3000_data[1][idx];
    }
    return insn;
}

static uint64_t r3000_isc_read(void *opaque, hwaddr addr, unsigned size)
{
    MIPSCPU *cpu = opaque;
    R3000Line l = r3000_line(cpu, addr);
    bool hit = *l.tag == r3000_tag_of(addr);

    /* a word stored since IsC was set stays, also for other addresses */
    if (l.icache && !hit && *l.tag != r3000_invalid_tag(cpu) &&
        cpu->r3000_iwgen[l.tag - cpu->r3000_tag[1]] !=
        cpu->r3000_iso_gen + 1 &&
        r3000_mem_ldl(cpu, addr, MEMTXATTRS_UNSPECIFIED, l.data) == MEMTX_OK) {
        /* fetches are not modelled: the line holds the code that ran */
        *l.tag = r3000_tag_of(addr);
        hit = true;
    }
    /* Status.CM tells whether the line held this address */
    if (hit) {
        cpu->env.CP0_Status &= ~(1 << R3000St_CM);
    } else {
        cpu->env.CP0_Status |= 1 << R3000St_CM;
    }
    return extract32(*l.data, r3000_shift(cpu, addr, size), size * 8);
}

static void r3000_isc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    MIPSCPU *cpu = opaque;
    R3000Line l = r3000_line(cpu, addr);

    if (l.icache) {
        r3000_set_override(cpu, l, false);
    }
    if (size == 4) {
        *l.data = val;
        *l.tag = r3000_tag_of(addr);
        if (l.icache) {
            r3000_set_override(cpu, l, true);
            cpu->r3000_iwgen[l.tag - cpu->r3000_tag[1]] =
                cpu->r3000_iso_gen + 1;
        }
    } else {
        /* a partial-word store invalidates the line */
        *l.tag = r3000_invalid_tag(cpu);
    }
}

#define R3000_OPS(e) {                          \
    .read = r3000_isc_read,                     \
    .write = r3000_isc_write,                   \
    .endianness = e,                            \
    .valid.min_access_size = 1,                 \
    .valid.max_access_size = 4,                 \
}
static const MemoryRegionOps r3000_isc_ops[2] = {
    R3000_OPS(DEVICE_LITTLE_ENDIAN), R3000_OPS(DEVICE_BIG_ENDIAN),
};
#undef R3000_OPS

#define R3000_OPS(e) {                          \
    .read_with_attrs = r3000_dc_read,           \
    .write_with_attrs = r3000_dc_write,         \
    .endianness = e,                            \
    .valid.min_access_size = 1,                 \
    .valid.max_access_size = 4,                 \
}
static const MemoryRegionOps r3000_dc_ops[2] = {
    R3000_OPS(DEVICE_LITTLE_ENDIAN), R3000_OPS(DEVICE_BIG_ENDIAN),
};
#undef R3000_OPS

#define R3000_OPS(e) {                          \
    .read_with_attrs = r3000_uc_read,           \
    .write_with_attrs = r3000_uc_write,         \
    .endianness = e,                            \
    .valid.min_access_size = 1,                 \
    .valid.max_access_size = 4,                 \
}
static const MemoryRegionOps r3000_uc_ops[2] = {
    R3000_OPS(DEVICE_LITTLE_ENDIAN), R3000_OPS(DEVICE_BIG_ENDIAN),
};
#undef R3000_OPS

/* Status.IsC went from 1 to 0 */
void r3000_cache_unisolate(MIPSCPU *cpu)
{
    /*
     * Instruction cache lines invalidated until now count as refilled
     * when the code there runs again; see r3000_isc_read.
     */
    cpu->r3000_iso_gen = (cpu->r3000_iso_gen + 1) & 0x3fffffff;
}

static void r3000_dcache_stop(CPUState *cs, run_on_cpu_data data)
{
    MIPSCPU *cpu = MIPS_CPU(cs);

    if (cpu->r3000_dcache_stopping) {
        cpu->r3000_dcache_stopping = false;
        cpu->env.r3000_dcache = false;
        /* translated code holds the MMU index of its data accesses */
        tlb_flush(cs);
        tb_flush__exclusive_or_serial();
    }
}

/* the first data access in user mode while the data cache is modelled */
void r3000_dcache_user_access(MIPSCPU *cpu)
{
    if (cpu->r3000_dcache_user || cpu->r3000_dcache_stopping) {
        return;
    }
    cpu->r3000_dcache_stopping = true;
    async_safe_run_on_cpu(CPU(cpu), r3000_dcache_stop, RUN_ON_CPU_NULL);
}

void r3000_cache_reset(MIPSCPU *cpu)
{
    int c;

    for (c = 0; c < 2; c++) {
        memset(cpu->r3000_tag[c], 0, cpu->r3000_cache_size[c]);
    }
    memset(cpu->r3000_iover, 0, cpu->r3000_cache_size[1] / 4);
    memset(cpu->r3000_iwgen, 0, cpu->r3000_cache_size[1]);
    cpu->r3000_noverride = 0;
    cpu->r3000_nbad = 0;
    cpu->r3000_dcache_stopping = false;
    if (cpu->env.r3000_dcache != cpu->r3000_dcache) {
        cpu->env.r3000_dcache = cpu->r3000_dcache;
        queue_tb_flush(CPU(cpu));
    }
}

void r3000_cache_init(MIPSCPU *cpu)
{
    CPUState *cs = CPU(cpu);
    int c;

    for (c = 0; c < 2; c++) {
        /* 32 KiB each, as on the RC2030 and most R3000 boards */
        if (!cpu->r3000_cache_size[c]) {
            cpu->r3000_cache_size[c] = 32 * KiB;
        }
        cpu->r3000_data[c] = g_new0(uint32_t, cpu->r3000_cache_size[c] / 4);
        cpu->r3000_tag[c] = g_new0(uint32_t, cpu->r3000_cache_size[c] / 4);
    }
    cpu->r3000_iover = g_new0(bool, cpu->r3000_cache_size[1] / 4);
    cpu->r3000_iwgen = g_new0(uint32_t, cpu->r3000_cache_size[1] / 4);
    memory_region_init_io(&cpu->r3000_isc, OBJECT(cpu),
                          &r3000_isc_ops[cpu->is_big_endian], cpu,
                          "r3000-isolated-cache", 4 * GiB);
    memory_region_add_subregion(cs->memory, R3000_ISC_BASE, &cpu->r3000_isc);
    memory_region_init_io(&cpu->r3000_dc, OBJECT(cpu),
                          &r3000_dc_ops[cpu->is_big_endian], cpu,
                          "r3000-data-cache", 4 * GiB);
    /* only this CPU's state: no need for the BQL */
    memory_region_enable_lockless_io(&cpu->r3000_dc);
    memory_region_add_subregion(cs->memory, R3000_DC_BASE, &cpu->r3000_dc);
    memory_region_init_io(&cpu->r3000_uc, OBJECT(cpu),
                          &r3000_uc_ops[cpu->is_big_endian], cpu,
                          "r3000-uncached-parity", 4 * GiB);
    memory_region_enable_lockless_io(&cpu->r3000_uc);
    memory_region_add_subregion(cs->memory, R3000_UC_BASE, &cpu->r3000_uc);
}
