/*
 * MC68030 paged memory management unit
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * The 68030 has its own MMU, not the 68040's: a translation control
 * register (TC), CPU and supervisor root pointers (CRP, SRP), two
 * transparent translation registers (TT0, TT1) and a status register
 * (MMUSR), reached with PMOVE. Tables have up to four levels (A to D),
 * optionally after a level indexed by the function code, with short
 * (4-byte) or long (8-byte) descriptors; a page descriptor above the
 * last level ends the walk early, and an indirect descriptor at the last
 * level points at the page descriptor (by an address in bits 31-2, with
 * no status bits: HP-UX uses them). Written from the MC68030 User's
 * Manual, chapter 9.
 *
 * QEMU's TLB caches the translations, so PFLUSH and changes to the
 * registers flush it. A page goes into the TLB writable only once its
 * modified bit is set, so that the first write sets it.
 *
 * This code is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published
 * by the Free Software Foundation; either version 2 of the License,
 * or (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "exec/target_page.h"
#include "accel/tcg/cpu-ldst.h"
#include "accel/tcg/cpu-loop.h"
#include "system/memory.h"
#include "exec/helper-proto.h"
#include "qemu/log.h"

/* TC */
#define TC_E            0x80000000u
#define TC_SRE          0x02000000u
#define TC_FCL          0x01000000u

/* root pointers and long descriptors, upper long word */
#define RP_LU           0x80000000u
#define DESC_S          0x00000100u

/* descriptor bits */
#define DESC_CI         0x00000040u
#define DESC_M          0x00000010u
#define DESC_U          0x00000008u
#define DESC_WP         0x00000004u

#define DT_INVALID      0
#define DT_PAGE         1
#define DT_SHORT        2
#define DT_LONG         3

/* TTx */
#define TT_E            0x00008000u
#define TT_CI           0x00000400u
#define TT_RW           0x00000200u
#define TT_RWM          0x00000100u

/* MMUSR */
#define MMUSR_B         0x8000
#define MMUSR_L         0x4000
#define MMUSR_S         0x2000
#define MMUSR_W         0x0800
#define MMUSR_I         0x0400
#define MMUSR_M         0x0200
#define MMUSR_T         0x0040

/* 68030 special status word, in the format $A and $B frames */
#define SSW030_FC       0x8000
#define SSW030_FB       0x4000
#define SSW030_RB       0x1000
#define SSW030_DF       0x0100
#define SSW030_RW       0x0040
#define SSW030_SIZE_BYTE 0x0010
#define SSW030_SIZE_WORD 0x0020

bool m68k_mmu030_enabled(CPUM68KState *env)
{
    return env->mmu030.tc & TC_E;
}

static int mmu030_fc(int access_type)
{
    return ((access_type & ACCESS_SUPER) ? 4 : 0) |
           ((access_type & ACCESS_CODE) ? 2 : 1);
}

static bool mmu030_tt_match(uint32_t tt, uint32_t addr, int fc, bool read)
{
    uint32_t mask = (tt >> 16) & 0xff;

    if (!(tt & TT_E)) {
        return false;
    }
    if (((addr >> 24) ^ (tt >> 24)) & ~mask & 0xff) {
        return false;
    }
    if ((fc ^ (tt >> 4)) & ~tt & 7) {
        return false;
    }
    return (tt & TT_RWM) || !!(tt & TT_RW) == read;
}

static bool mmu030_read(CPUM68KState *env, hwaddr addr, uint32_t *val)
{
    MemTxResult res;

    *val = address_space_ldl(env_cpu(env)->as, addr, MEMTXATTRS_UNSPECIFIED,
                             &res);
    return res == MEMTX_OK;
}

static void mmu030_write(CPUM68KState *env, hwaddr addr, uint32_t val)
{
    address_space_stl(env_cpu(env)->as, addr, val, MEMTXATTRS_UNSPECIFIED,
                      NULL);
}

/*
 * A TC the MMU can work with: a page of 256 bytes or more, and the
 * initial shift, the table indexes up to the first that is 0, and the
 * page size together cover the 32 bits of an address
 */
static bool mmu030_tc_valid(uint32_t tc)
{
    int bits = ((tc >> 16) & 15) + ((tc >> 20) & 15);

    if (((tc >> 20) & 15) < 8) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        int w = (tc >> (12 - 4 * i)) & 15;

        if (!w) {
            break;
        }
        bits += w;
    }
    return bits == 32;
}

/*
 * Translate addr. Returns the MMUSR the walk ends with: 0 (or only the
 * level count, the M and T bits) means the access may go on. max_level
 * limits the walk for PTEST (7: the whole table); *desc gets the address
 * of the last descriptor read. update says whether to set the U and M
 * bits in the tables.
 */
static uint16_t mmu030_walk(CPUM68KState *env, uint32_t addr, int access_type,
                            int max_level, bool update, hwaddr *phys,
                            int *prot, target_ulong *page_size,
                            uint32_t *desc)
{
    uint32_t tc = env->mmu030.tc;
    bool super = access_type & ACCESS_SUPER;
    bool write = access_type & ACCESS_STORE;
    int fc = mmu030_fc(access_type);
    uint64_t root = (super && (tc & TC_SRE)) ? env->mmu030.srp
                                             : env->mmu030.crp;
    uint32_t upper = root >> 32;
    uint32_t table = (uint32_t)root & 0xFFFFFFF0;
    int dt = upper & 3;
    bool have_limit = true;     /* the root pointer has a limit */
    uint32_t limit_word = upper;
    int ps = (tc >> 20) & 15;
    int is = (tc >> 16) & 15;
    int widths[5], nlevels = 0;
    int shift = 32 - is;        /* bits of addr still to be indexed */
    bool wp = false, sonly = false;
    uint16_t mmusr = 0;
    uint32_t page = 0;
    bool ci = false, modified = false;
    uint32_t page_desc_addr = 0;
    int level = 0;

    *desc = 0;
    if (!mmu030_tc_valid(tc)) {
        /* PTEST with a TC that PMOVE would not take */
        mmusr = MMUSR_I;
        goto done;
    }
    if (tc & TC_FCL) {
        widths[nlevels++] = 3;      /* the function code level */
    }
    for (int i = 0; i < 4; i++) {
        int w = (tc >> (12 - 4 * i)) & 15;

        if (!w) {
            break;
        }
        widths[nlevels++] = w;
    }

    for (int l = 0; l < nlevels; l++) {
        uint32_t index, d0, d1 = 0, da;
        int size;
        bool fcl = (tc & TC_FCL) && l == 0;

        if (dt == DT_PAGE || dt == DT_INVALID) {
            break;
        }
        if (level >= max_level) {
            break;
        }
        if (fcl) {
            index = fc;
        } else {
            shift -= widths[l];
            index = extract32(addr, shift, widths[l]);
        }
        /* limit of the descriptor that points at this table */
        if (have_limit) {
            uint32_t lim = (limit_word >> 16) & 0x7fff;

            if ((limit_word & RP_LU) ? index < lim : index > lim) {
                mmusr |= MMUSR_L | MMUSR_I;
                goto done;
            }
        }
        size = dt == DT_LONG ? 8 : 4;
        da = table + index * size;
        *desc = da;
        level++;
        if (!mmu030_read(env, da, &d0) ||
            (size == 8 && !mmu030_read(env, da + 4, &d1))) {
            mmusr |= MMUSR_B | MMUSR_I;
            goto done;
        }
        dt = d0 & 3;
        if (dt == DT_INVALID) {
            mmusr |= MMUSR_I;
            goto done;
        }
        if (dt != DT_PAGE && l == nlevels - 1) {
            /*
             * Indirect: the descriptor holds only the address of the page
             * descriptor (bits 31-2) and its size (DT); no U or WP bits
             */
            int psize = dt == DT_LONG ? 8 : 4;
            uint32_t pa = (size == 8 ? d1 : d0) & 0xFFFFFFFC;

            *desc = pa;
            if (!mmu030_read(env, pa, &d0) ||
                (psize == 8 && !mmu030_read(env, pa + 4, &d1))) {
                mmusr |= MMUSR_B | MMUSR_I;
                goto done;
            }
            if ((d0 & 3) != DT_PAGE) {
                mmusr |= MMUSR_I;
                goto done;
            }
            wp |= d0 & DESC_WP;
            if (psize == 8) {
                sonly |= d0 & DESC_S;
            }
            if (update && !(d0 & DESC_U)) {
                mmu030_write(env, pa, d0 | DESC_U);
                d0 |= DESC_U;
            }
            page = psize == 8 ? d1 : d0;
            ci = d0 & DESC_CI;
            modified = d0 & DESC_M;
            page_desc_addr = pa;
            dt = DT_PAGE;
            break;
        }
        wp |= d0 & DESC_WP;
        if (size == 8) {
            sonly |= d0 & DESC_S;
            have_limit = true;
            limit_word = d0;
        } else {
            have_limit = false;
        }
        if (update && !(d0 & DESC_U)) {
            mmu030_write(env, da, d0 | DESC_U);
            d0 |= DESC_U;
        }
        if (dt == DT_PAGE) {
            page = size == 8 ? d1 : d0;
            ci = d0 & DESC_CI;
            modified = d0 & DESC_M;
            page_desc_addr = da;
            break;
        }
        table = (size == 8 ? d1 : d0) & 0xFFFFFFF0;
    }

    if (dt == DT_INVALID) {
        mmusr |= MMUSR_I;
        goto done;
    }
    if (dt != DT_PAGE) {
        /* PTEST stopped above the page */
        goto done;
    }
    if (level == 0) {
        /* the root pointer is the page descriptor */
        page = table;
    }

    if (sonly && !super) {
        mmusr |= MMUSR_S;
    }
    if (wp) {
        mmusr |= MMUSR_W;
    }
    if (mmusr & MMUSR_S || (write && wp)) {
        goto done;
    }
    if (update && write && !modified && page_desc_addr) {
        uint32_t d0;

        if (mmu030_read(env, page_desc_addr, &d0)) {
            mmu030_write(env, page_desc_addr, d0 | DESC_M | DESC_U);
        }
        modified = true;
    }
    if (modified) {
        mmusr |= MMUSR_M;
    }

    /* what the walk did not index is offset in the page */
    if (shift < ps) {
        shift = ps;
    }
    {
        uint32_t off_mask = shift >= 32 ? 0xFFFFFFFF : (1u << shift) - 1;

        *phys = (page & ~off_mask) | (addr & off_mask);
        /* QEMU's TLB needs no more than this for one entry */
        *page_size = 1u << MIN(shift, 24);
    }
    *prot = PAGE_READ | PAGE_EXEC;
    if (!wp && modified) {
        *prot |= PAGE_WRITE;
    }
    (void)ci;

done:
    return mmusr | (level & 7);
}

/* Returns true when the access may go on */
static bool mmu030_translate(CPUM68KState *env, uint32_t addr,
                             int access_type, bool update, hwaddr *phys,
                             int *prot, target_ulong *page_size,
                             uint16_t *mmusr_out)
{
    bool read = !(access_type & ACCESS_STORE);
    int fc = mmu030_fc(access_type);
    uint32_t desc;
    uint16_t mmusr;

    for (int i = 0; i < 2; i++) {
        if (mmu030_tt_match(env->mmu030.tt[i], addr, fc, read)) {
            *phys = addr;
            *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
            *page_size = TARGET_PAGE_SIZE;
            if (mmusr_out) {
                *mmusr_out = MMUSR_T;
            }
            return true;
        }
    }
    mmusr = mmu030_walk(env, addr, access_type, 7, update, phys, prot,
                        page_size, &desc);
    if (mmusr_out) {
        *mmusr_out = mmusr;
    }
    if (mmusr & (MMUSR_B | MMUSR_L | MMUSR_S | MMUSR_I)) {
        return false;
    }
    if ((mmusr & MMUSR_W) && !read) {
        return false;
    }
    return true;
}

bool m68k_mmu030_get_phys(CPUM68KState *env, uint32_t addr, int access_type,
                          hwaddr *phys)
{
    int prot;
    target_ulong page_size;

    if (!m68k_mmu030_enabled(env)) {
        *phys = addr;
        return true;
    }
    return mmu030_translate(env, addr, access_type, false, phys, &prot,
                            &page_size, NULL);
}

/*
 * A fault handler that does the data cycle itself clears DF in the frame,
 * puts the data of a read in the data input buffer, and returns. The 68030
 * then goes on after the cycle. QEMU restarts the whole instruction, so
 * the restarted access to the fault address is mapped, once, to a page of
 * the CPU's address space 1, which gives the read the buffer's data and
 * drops the write. Atari System V does this for user reads of page 0.
 *
 * The data output buffer of the frame is always 0 here, so a handler that
 * did a write has put a 0 there. The restarted instruction has the data: if
 * its write is possible by now, it goes to the memory. UniOS does the write
 * that got a SIGSEGV when the signal handler returns, and its Bourne shell
 * takes more memory in this way.
 */
static MemTxResult mmu030_df_read(void *opaque, hwaddr addr, uint64_t *data,
                                  unsigned size, MemTxAttrs attrs)
{
    CPUM68KState *env = &((M68kCPU *)opaque)->env;

    if (!env->mmu030.df_on || env->mmu030.df_write ||
        addr != (env->mmu030.df_addr & ~TARGET_PAGE_MASK)) {
        return MEMTX_DECODE_ERROR;
    }
    env->mmu030.df_on = false;
    *data = extract32(env->mmu030.df_data, 0, size * 8);
    return MEMTX_OK;
}

static MemTxResult mmu030_df_write(void *opaque, hwaddr addr, uint64_t data,
                                   unsigned size, MemTxAttrs attrs)
{
    CPUM68KState *env = &((M68kCPU *)opaque)->env;

    if (!env->mmu030.df_on || !env->mmu030.df_write ||
        addr != (env->mmu030.df_addr & ~TARGET_PAGE_MASK)) {
        return MEMTX_DECODE_ERROR;
    }
    env->mmu030.df_on = false;
    return MEMTX_OK;
}

static const MemoryRegionOps mmu030_df_ops = {
    .read_with_attrs = mmu030_df_read,
    .write_with_attrs = mmu030_df_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4,
               .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4,
              .unaligned = true },
};

void m68k_mmu030_df_init(M68kCPU *cpu)
{
    cpu->df_mr = g_new0(MemoryRegion, 1);
    memory_region_init_io(cpu->df_mr, OBJECT(cpu), &mmu030_df_ops, cpu,
                          "m68k-df", TARGET_PAGE_SIZE);
}

/* the page of the last cleared-DF cycle goes back to the MMU */
void m68k_mmu030_df_flush(CPUM68KState *env)
{
    if (env->mmu030.df_mapped) {
        tlb_flush_page(env_cpu(env), env->mmu030.df_addr);
        env->mmu030.df_mapped = false;
    }
    env->mmu030.df_on = false;
}

/* RTE of a format $B frame */
void m68k_mmu030_df_rte(CPUM68KState *env, uint16_t ssw, uint32_t addr,
                        uint32_t dib)
{
    if (ssw & (SSW030_FC | SSW030_FB | SSW030_DF)) {
        return;
    }
    env->mmu030.df_on = true;
    env->mmu030.df_write = !(ssw & SSW030_RW);
    env->mmu030.df_user = !(ssw & 4);
    env->mmu030.df_addr = addr;
    env->mmu030.df_data = dib;
    /* the restarted access must come to the TLB fill, also where RAM is */
    tlb_flush_page(env_cpu(env), addr);
}

static bool mmu030_df_fill(CPUState *cs, vaddr address,
                           MMUAccessType qemu_access_type, int mmu_idx)
{
    CPUM68KState *env = cpu_env(cs);
    MemTxAttrs attrs = { .secure = 1 };
    hwaddr phys;

    if (!env->mmu030.df_on ||
        ((address ^ env->mmu030.df_addr) & TARGET_PAGE_MASK) ||
        qemu_access_type != (env->mmu030.df_write ? MMU_DATA_STORE
                                                  : MMU_DATA_LOAD) ||
        (mmu_idx == MMU_USER_IDX) != env->mmu030.df_user) {
        return false;
    }
    if (env->mmu030.df_write &&
        m68k_mmu030_get_phys(env, address, ACCESS_DATA | ACCESS_STORE |
                             (env->mmu030.df_user ? 0 : ACCESS_SUPER),
                             &phys)) {
        env->mmu030.df_on = false;
        return false;
    }
    tlb_set_page_with_attrs(cs, address & TARGET_PAGE_MASK, 0, attrs,
                            env->mmu030.df_write ? PAGE_WRITE : PAGE_READ,
                            mmu_idx, TARGET_PAGE_SIZE);
    env->mmu030.df_mapped = true;
    return true;
}

void m68k_mmu030_fault_ssw(CPUM68KState *env, uint32_t addr, int size,
                           MMUAccessType qemu_access_type, int mmu_idx)
{
    uint32_t ssw;
    /* the function code of the access: MOVES uses the user's */
    int fc = (mmu_idx != MMU_USER_IDX ? 4 : 0) |
             (qemu_access_type == MMU_INST_FETCH ? 2 : 1);

    if (qemu_access_type == MMU_INST_FETCH) {
        ssw = SSW030_FB | SSW030_RB | fc;
    } else {
        ssw = SSW030_DF | fc;
        if (qemu_access_type == MMU_DATA_LOAD) {
            ssw |= SSW030_RW;
        }
        if (size == 1) {
            ssw |= SSW030_SIZE_BYTE;
        } else if (size == 2) {
            ssw |= SSW030_SIZE_WORD;
        }
    }
    env->mmu.ssw = ssw;
    env->mmu.ar = addr;
}

/* See atc_limit in struct ArchCPU */
static void mmu030_atc_add(CPUState *cs, vaddr address, int mmu_idx)
{
    M68kCPU *cpu = M68K_CPU(cs);
    uint32_t tag = (address & TARGET_PAGE_MASK) | mmu_idx;
    uint32_t old;

    for (int i = 0; i < M68030_ATC_ENTRIES; i++) {
        if (cpu->atc[i] == tag) {
            return;
        }
    }
    old = cpu->atc[cpu->atc_next];
    cpu->atc[cpu->atc_next] = tag;
    cpu->atc_next = (cpu->atc_next + 1) % M68030_ATC_ENTRIES;
    tlb_flush_page_by_mmuidx(cs, old & TARGET_PAGE_MASK,
                             1 << (old & ~TARGET_PAGE_MASK));
}

bool m68k_mmu030_tlb_fill(CPUState *cs, vaddr address, int size,
                          MMUAccessType qemu_access_type, int mmu_idx,
                          bool probe, uintptr_t retaddr)
{
    CPUM68KState *env = cpu_env(cs);
    int access_type;
    hwaddr phys;
    int prot;
    target_ulong page_size;
    uint16_t mmusr;

    if (!probe && mmu030_df_fill(cs, address, qemu_access_type, mmu_idx)) {
        return true;
    }
    if (!m68k_mmu030_enabled(env)) {
        tlb_set_page(cs, address & TARGET_PAGE_MASK,
                     address & TARGET_PAGE_MASK,
                     PAGE_READ | PAGE_WRITE | PAGE_EXEC,
                     mmu_idx, TARGET_PAGE_SIZE);
        return true;
    }

    access_type = qemu_access_type == MMU_INST_FETCH ? ACCESS_CODE
                                                     : ACCESS_DATA;
    if (qemu_access_type == MMU_DATA_STORE) {
        access_type |= ACCESS_STORE;
    }
    if (mmu_idx != MMU_USER_IDX) {
        access_type |= ACCESS_SUPER;
    }

    if (mmu030_translate(env, address, access_type, !probe, &phys, &prot,
                         &page_size, &mmusr)) {
        if (M68K_CPU(cs)->atc_limit && !(mmusr & MMUSR_T)) {
            mmu030_atc_add(cs, address, mmu_idx);
        }
        /*
         * The QEMU page of address, at the physical address it maps to:
         * QEMU looks a page smaller than its own up again on each access.
         */
        tlb_set_page(cs, address & TARGET_PAGE_MASK,
                     phys - (address & ~TARGET_PAGE_MASK), prot, mmu_idx,
                     page_size);
        return true;
    }
    if (probe) {
        return false;
    }

    if (qemu_loglevel_mask(CPU_LOG_MMU)) {
        uint32_t desc;

        mmusr = mmu030_walk(env, address, access_type, 7, false, &phys, &prot,
                            &page_size, &desc);
        qemu_log("mmu030: fault %08x type %x pc %08x mmusr %04x desc %08x "
                 "tc %08x crp %016" PRIx64 " srp %016" PRIx64 "\n",
                 (uint32_t)address, access_type, env->pc, mmusr, desc,
                 env->mmu030.tc, env->mmu030.crp, env->mmu030.srp);
    }
    m68k_mmu030_fault_ssw(env, address, size, qemu_access_type, mmu_idx);
    cs->exception_index = EXCP_ACCESS;
    cpu_loop_exit_restore(cs, retaddr);
}

/* ---- instructions ---- */

static int mmu030_ext_fc(CPUM68KState *env, uint16_t ext)
{
    int f = ext & 0x1f;

    if (f & 0x10) {
        return f & 7;
    }
    if (f & 0x08) {
        return env->dregs[f & 7] & 7;
    }
    return f ? env->dfc & 7 : env->sfc & 7;
}

/*
 * The MMU configuration exception, after the PMOVE as a trap: a format
 * $2 frame with the PMOVE's address, returning to the next instruction
 */
static G_NORETURN void mmu030_config_exception(CPUM68KState *env,
                                               uint32_t next_pc,
                                               uintptr_t ra)
{
    CPUState *cs = env_cpu(env);

    cs->exception_index = EXCP_MMU_CONF;
    cpu_restore_state(cs, ra);
    env->cc_op = CC_OP_FLAGS;
    env->mmu.ar = env->pc;
    env->pc = next_pc;
    cpu_loop_exit(cs);
}

/*
 * PMOVE: ext gives the register and the direction; addr the memory;
 * next_pc is the instruction after it
 */
/* PMOVE into an MMU register: val holds the 16, 32 or 64 bits */
static void mmu030_pmove_load(CPUM68KState *env, uint32_t ext, uint64_t val,
                              uint32_t next_pc, uintptr_t ra)
{
    CPUState *cs = env_cpu(env);
    bool flush = !(ext & 0x0100);
    int type = ext >> 13;
    int preg = (ext >> 10) & 7;

    switch (type) {
    case 0:     /* TT0, TT1 */
        if (preg != 2 && preg != 3) {
            break;
        }
        env->mmu030.tt[preg - 2] = val;
        if (flush) {
            tlb_flush(cs);
        }
        return;
    case 2:     /* TC, SRP, CRP */
        if (preg == 0) {
            env->mmu030.tc = val;
            tlb_flush(cs);
            if ((env->mmu030.tc & TC_E) && !mmu030_tc_valid(env->mmu030.tc)) {
                /* the MMU stays off */
                env->mmu030.tc &= ~TC_E;
                mmu030_config_exception(env, next_pc, ra);
            }
            return;
        }
        if (preg == 2 || preg == 3) {
            *(preg == 2 ? &env->mmu030.srp : &env->mmu030.crp) = val;
            if (flush) {
                tlb_flush(cs);
            }
            return;
        }
        break;
    case 3:     /* MMUSR */
        env->mmu030.mmusr = val;
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "pmove: unknown register (ext %04x)\n",
                  ext);
}

void HELPER(pmove)(CPUM68KState *env, uint32_t ext, uint32_t addr,
                   uint32_t next_pc)
{
    uintptr_t ra = GETPC();
    int type = ext >> 13;
    int preg = (ext >> 10) & 7;
    uint64_t val;

    if (!(ext & 0x0200)) {
        if (type == 3) {
            val = cpu_lduw_be_data_ra(env, addr, ra);
        } else if (type == 2 && preg >= 2) {
            val = (uint64_t)cpu_ldl_be_data_ra(env, addr, ra) << 32;
            val |= cpu_ldl_be_data_ra(env, addr + 4, ra);
        } else {
            val = cpu_ldl_be_data_ra(env, addr, ra);
        }
        mmu030_pmove_load(env, ext, val, next_pc, ra);
        return;
    }
    switch (type) {
    case 0:     /* TT0, TT1 */
        if (preg != 2 && preg != 3) {
            break;
        }
        cpu_stl_be_data_ra(env, addr, env->mmu030.tt[preg - 2], ra);
        return;
    case 2:     /* TC, SRP, CRP */
        if (preg == 0) {
            cpu_stl_be_data_ra(env, addr, env->mmu030.tc, ra);
            return;
        }
        if (preg == 2 || preg == 3) {
            uint64_t rp = preg == 2 ? env->mmu030.srp : env->mmu030.crp;

            cpu_stl_be_data_ra(env, addr, rp >> 32, ra);
            cpu_stl_be_data_ra(env, addr + 4, rp, ra);
            return;
        }
        break;
    case 3:     /* MMUSR */
        cpu_stw_be_data_ra(env, addr, env->mmu030.mmusr, ra);
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "pmove: unknown register (ext %04x)\n",
                  ext);
}

/*
 * PMOVE #imm into an MMU register: the 68851 has it, the 68030 does not.
 * A/UX 0.7, written for the 68851, loads the TC so.
 */
void HELPER(pmove_imm)(CPUM68KState *env, uint32_t ext, uint32_t hi,
                       uint32_t lo, uint32_t next_pc)
{
    mmu030_pmove_load(env, ext, (uint64_t)hi << 32 | lo, next_pc, GETPC());
}

/* PFLUSH and PLOAD */
void HELPER(pflush030)(CPUM68KState *env, uint32_t ext, uint32_t addr)
{
    CPUState *cs = env_cpu(env);

    if ((ext >> 10) & 7) {
        tlb_flush(cs);
        return;
    }
    /*
     * PLOAD walks the tables and puts the result in the cache of
     * translations, in the place of an older one for that page. QEMU walks
     * when the page is used, but the older one has to go: NEWS-OS clears and
     * copies physical pages through one PTE that it changes, with a PLOAD
     * and no PFLUSH.
     */
    if (env->mmu030.tc & TC_E) {
        uint32_t page = 1u << extract32(env->mmu030.tc, 20, 4);

        page = MAX(page, TARGET_PAGE_SIZE);
        addr &= -page;
        for (uint32_t i = 0; i < page; i += TARGET_PAGE_SIZE) {
            tlb_flush_page(cs, addr + i);
        }
    }
}

/* PTEST: walk the tables for addr and leave the result in the MMUSR */
void HELPER(ptest030)(CPUM68KState *env, uint32_t ext, uint32_t addr)
{
    int level = (ext >> 10) & 7;
    bool read = ext & 0x0200;
    int fc = mmu030_ext_fc(env, ext);
    int access_type = (fc & 4 ? ACCESS_SUPER : 0) |
                      ((fc & 3) == 2 ? ACCESS_CODE : ACCESS_DATA) |
                      (read ? 0 : ACCESS_STORE);
    uint16_t mmusr = 0;
    uint32_t desc = 0;
    hwaddr phys;
    int prot;
    target_ulong page_size;

    if (level == 0) {
        /* the cache of translations: answer as for a full walk */
        level = 7;
    }
    for (int i = 0; i < 2; i++) {
        if (mmu030_tt_match(env->mmu030.tt[i], addr, fc, read)) {
            mmusr = MMUSR_T;
            goto out;
        }
    }
    mmusr = mmu030_walk(env, addr, access_type, level, false, &phys, &prot,
                        &page_size, &desc);
out:
    env->mmu030.mmusr = mmusr;
    if (ext & 0x0100) {
        env->aregs[(ext >> 5) & 7] = desc;
    }
}
