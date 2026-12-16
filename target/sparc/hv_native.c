/*
 * Native sun4v hypervisor: guest-only CPU mode
 *
 * In the "sun4v-ldom" machine QEMU itself is the hypervisor.  There is no
 * hypervisor binary and the CPU never enters hyperprivileged mode: HPSTATE
 * stays 0 and the sun4v hypervisor API (Tcc >= 0x80, trap types
 * 0x180..0x1ff) is implemented by the machine through env->hv_hcall.
 *
 * What the guest sees follows the public sun4v hypervisor API (guest states,
 * trap model) and UltraSPARC Architecture 2005:
 *
 *  - entry state of the boot CPU (sparc_hv_native_reset()): TL = MAXPTL = 2,
 *    GL = MAXPGL = 2, PIL = 0xf, %asi = ASI_REAL, MMU off, %i0/%i1 = real
 *    address base/size of the partition RAM, entry at RTBA + 32 * tt;
 *  - hypercalls resume at the next instruction, as DONE does;
 *  - a trap taken at TL = MAXPTL is delivered as a guest watchdog_reset
 *    (TT = the cause, TL stays MAXPTL, MMU off, vector RTBA + 2 * 32);
 *  - every other trap is an ordinary privileged trap through %tba (+ 0x4000
 *    when the trap comes from TL > 0), using the GL register scheme;
 *  - the four interrupt queues (cpu mondo, device mondo, resumable and
 *    non-resumable error) and their registers, ASI_QUEUE 0x3c0..0x3f8.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/main-loop.h"
#include "qemu/plugin.h"
#include "cpu.h"
#include "asi.h"
#include "accel/tcg/cpu-ops.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "exec/cputlb.h"
#include "hw/core/cpu.h"
#include "system/memory.h"
#include "exec/tlb-flags.h"
#include "exec/page-protection.h"

/* Status returned in %o0 for an unassigned hypercall (API section 2.3) */
#define HV_EBADTRAP 7

/* sun4v slow MMU-miss traps (the fast ones are TT_TMISS / TT_DMISS) */
#define HV_TT_IMMU_MISS     0x09
#define HV_TT_DMMU_MISS     0x31

/* MMU fault types of the fault status area (spec 3.0 table 14.3) */
#define HV_FT_MISS          3
#define HV_FT_INVALID_RA    4
#define HV_FT_PRIVILEGE     5
#define HV_FT_PROT          6       /* instruction fetch without execute permission */
#define HV_FT_NFO           7       /* NFO page, not reached by a non-faulting load */
#define HV_FT_SO            8       /* non-faulting load of a side-effect (E) page */
#define HV_FT_NCATOMIC      11      /* atomic access to a non-cacheable page */
#define HV_FT_INVALID_VA    9
#define HV_FT_INVALID_ASI   10
#define HV_FT_PAGESIZE      15
#define HV_FT_INVALID_TSBE  16      /* T1: a TSB entry holding an invalid RA */

/* fault status area layout */
#define HV_FA_SIZE          0x80
#define HV_FA_ALIGN         0x40
#define HV_FA_DATA          0x40    /* data block; the instruction block is at 0 */

/* sun4v TTE (spec 3.0 figure 14.1) */
#define HV_TTE_V            (1ULL << 63)
#define HV_TTE_RA_MASK      0x00ffffffffffe000ULL
#define HV_TTE_NFO          (1ULL << 62)
#define HV_TTE_IE           (1ULL << 12)
#define HV_TTE_E            (1ULL << 11)
#define HV_TTE_CP           (1ULL << 10)    /* CV is bit 9 */
#define HV_TTE_P            (1ULL << 8)
#define HV_TTE_X            (1ULL << 7)
#define HV_TTE_W            (1ULL << 6)
#define HV_TTE_SZ(tte)      ((tte) & 0xf)

/*
 * The state every virtual CPU has when the hypervisor lets it loose, whether
 * it is the boot CPU (power-on or software reset) or one that cpu_start
 * launches (API 3.0 chapter 3, T2 hypervisor launch_vcpu / launch_non_boot_cpu):
 * privileged, TSO, MMU off, nothing pending, empty queues, %i0 = real address
 * base, %i1 = size, the scratchpad CPUID register (VA 0x8, "set by HV" in
 * Solaris' machasi.h) = the CPU id.  Timers are not touched: %stick is one
 * clock shared by all CPUs.  The caller sets the trap level, pc and %tba.
 *
 * cpu_reset() has already run (it clears everything before end_reset_fields),
 * but most of the sparc64 state lives after that marker and is preserved, so
 * every register the entry state defines is set explicitly here.
 */
static void hv_cpu_enter_state(CPUSPARCState *env, uint64_t ra_base,
                               uint64_t ram_size)
{
    CPUState *cs = env_cpu(env);

    env->hv_atomic = 0;
    env->hpstate = 0;                   /* QEMU is the hypervisor */
    env->pstate = PS_PRIV;              /* PRIV | TSO, everything else 0 */
    env->fprs = 0;
    env->asi = ASI_REAL;
    env->tl = 0;
    env->gl = SPARC_HV_MAXPGL;
    memset(env->ts, 0, sizeof(env->ts));
    memset(env->htstate, 0, sizeof(env->htstate));

    /* All globals of every level are zero */
    memset(env->gregs, 0, sizeof(env->gregs));
    memset(env->glregs, 0, sizeof(env->glregs));

    /*
     * Register windows: CWP 0, CANSAVE = CLEANWIN = NWINDOWS - 2.  QEMU
     * numbers windows the V8 way (rdpr %cwp reports nwindows - 1 - cwp), and
     * cpu_reset() leaves its internal cwp at 0, which reads back as
     * nwindows - 1: set the architectural value through the V9 accessor.
     * This must precede the %i0/%i1 setup below, which goes through regwptr.
     */
    cpu_put_cwp64(env, 0);
    env->cansave = env->nwindows - 2;
    env->cleanwin = env->nwindows - 2;
    env->canrestore = 0;
    env->otherwin = 0;
    env->wstate = 0;

    /* Interrupts: nothing pending, PIL = 0xf, no timer interrupts */
    env->psrpil = 0xf;
    env->softint = 0;
    env->pil_in = 0;
    env->interrupt_index = 0;
    env->ivec_status = 0;
    memset(env->ivec_data, 0, sizeof(env->ivec_data));
    env->tick_cmpr = TICK_INT_DIS;
    env->stick_cmpr = TICK_INT_DIS;
    env->hstick_cmpr = TICK_INT_DIS;
    cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);

    /* %tick and %stick run with NPT = 0 */
    if (env->tick) {
        env->tick->npt = 0;
    }
    if (env->stick) {
        env->stick->npt = 0;
    }

    /* MMU off, no translations, contexts 0, scratchpads 0 but the CPU id */
    env->lsu = 0;
    memset(&env->hv_mmu, 0, sizeof(env->hv_mmu));
    env->hv_mmu.ra_base = ra_base;
    env->hv_mmu.ra_size = ram_size;
    memset(&env->immu, 0, sizeof(env->immu));
    memset(&env->dmmu, 0, sizeof(env->dmmu));
    memset(env->itlb, 0, sizeof(env->itlb));
    memset(env->dtlb, 0, sizeof(env->dtlb));
    memset(env->scratch, 0, sizeof(env->scratch));
    env->scratch[1] = cs->cpu_index;
    tlb_flush(cs);

    env->regwptr[WREG_I0] = ra_base;
    env->regwptr[WREG_I1] = ram_size;
    memset(env->hv_queue, 0, sizeof(env->hv_queue));
}

/* The boot CPU: enters at the reset trap's entry of RTBA = the RAM base. */
void sparc_hv_native_reset(CPUSPARCState *env, uint64_t ra_base,
                           uint64_t ram_size, int reset_tt)
{
    hv_cpu_enter_state(env, ra_base, ram_size);
    env->tl = SPARC_HV_MAXPTL;
    cpu_tsptr(env)->tt = reset_tt;
    env->hv_rtba = ra_base;
    env->tbr = ra_base;
    env->pc = ra_base + (uint64_t)reset_tt * 32;
    env->npc = env->pc + 4;
}

/*
 * cpu_start: the CPU runs at TL 0 at @pc with %o0 = @arg and @rtba as its real
 * trap base (API 13.2.1; the T2 hypervisor's launch_non_boot_cpu enters the
 * guest with TSTATE = PRIV | TSO, GL = MAXPGL).
 */
void sparc_hv_native_start(CPUSPARCState *env, uint64_t ra_base,
                           uint64_t ram_size, uint64_t pc, uint64_t rtba,
                           uint64_t arg)
{
    hv_cpu_enter_state(env, ra_base, ram_size);
    env->regwptr[WREG_O0] = arg;
    env->hv_rtba = rtba;
    env->tbr = rtba;
    env->pc = pc;
    env->npc = pc + 4;
}

/*
 * The stopped state (power-on state of a CPU that is not the boot CPU, and
 * the state after cpu_stop): the CPU executes nothing, its queues and MMU are
 * clean, its timers do not fire; interrupts cannot wake it because nothing
 * can be pending on queues that are not configured.
 */
void sparc_hv_native_stop(CPUSPARCState *env, uint64_t ra_base,
                          uint64_t ram_size)
{
    hv_cpu_enter_state(env, ra_base, ram_size);
    env_cpu(env)->halted = 1;
}

/* traps that report through the MMU fault status area */
static bool hv_trap_uses_fault_area(int tt)
{
    switch (tt) {
    case TT_TFAULT:
    case HV_TT_IMMU_MISS:
    case TT_DFAULT:
    case HV_TT_DMMU_MISS:
    case TT_UNALIGNED:
    case 0x35:                  /* LDDF_mem_address_not_aligned */
    case 0x36:                  /* STDF_mem_address_not_aligned */
    case TT_PRIV_ACT:
    case TT_TMISS:
    case TT_DMISS:
    case TT_DPROT:
        return true;
    default:
        return false;
    }
}

static uint64_t hv_priv_action_addr(CPUSPARCState *env);

bool sparc_hv_native_do_interrupt(CPUState *cs)
{
    CPUSPARCState *env = cpu_env(cs);
    int intno = cs->exception_index;
    unsigned int tl_before;
    trap_state *tsptr;
    uint32_t pstate;

    if (!env->hv_native) {
        return false;
    }

    env->hv_atomic = 0;                 /* an atomic that trapped is over */

    if (intno >= TT_HTRAP && intno < TT_HTRAP + 128) {
        /*
         * Hypercall.  Run it with the BQL held (cpu_handle_exception()
         * takes it around do_interrupt).  Resume at the next instruction
         * first, the way DONE does, so that a call that redirects the CPU
         * (mmu_enable, cpu_start, ...) simply overwrites pc/npc.
         */
        env->pc = env->npc;
        env->npc = env->pc + 4;
        if (env->hv_hcall) {
            env->hv_hcall(env->hv_opaque, env, intno - TT_HTRAP);
        } else {
            env->regwptr[WREG_O0] = HV_EBADTRAP;
        }
        cs->exception_index = -1;
        return true;
    }

    if (intno == TT_PRIV_ACT && env->hv_mmu.fault_area) {
        /* table 14.4: DFA and DFC are updated (the T1 hardware writes SFAR) */
        SparcHvFault f = {
            .addr = hv_priv_action_addr(env),
            .ctx = env->tl ? 0 : env->dmmu.mmu_primary_context & SPARC_HV_CTX_MASK,
        };

        sparc_hv_mmu_fault(env, &f);
    }

    if (env->tl >= SPARC_HV_MAXPTL ||
        (hv_trap_uses_fault_area(intno) && !env->hv_mmu.fault_area)) {
        /*
         * A trap at TL = MAXPTL, or an MMU-class trap with no fault status
         * area to describe it in (the real hypervisor can do nothing else):
         * guest watchdog_reset.  TT records the trap that caused it, TL is
         * (or becomes) MAXPTL, the MMU is switched off and the guest is
         * entered at the watchdog_reset (tt 2) entry of its real trap
         * table.  The other trap-state registers keep the values of the trap
         * that was being handled, or of the trapping instruction when TL
         * was lower.
         */
        if (env->tl < SPARC_HV_MAXPTL) {
            env->tl = SPARC_HV_MAXPTL;
            tsptr = cpu_tsptr(env);
            tsptr->tstate = sparc64_tstate(env);
            tsptr->tpc = env->pc;
            tsptr->tnpc = env->npc;
        }
        cpu_tsptr(env)->tt = intno;
        env->lsu &= ~(DMMU_E | IMMU_E);
        tlb_flush(cs);
        if (env->gl != SPARC_HV_MAXPGL) {
            cpu_gl_switch_gregs(env, SPARC_HV_MAXPGL);
            env->gl = SPARC_HV_MAXPGL;
        }
        cpu_change_pstate(env, PS_PEF | PS_PRIV);
        env->pc = env->hv_rtba + 2 * 32;
        env->npc = env->pc + 4;
        cs->exception_index = -1;
        qemu_plugin_vcpu_exception_cb(cs, env->pc);
        return true;
    }

    /* Ordinary privileged trap */
    tl_before = env->tl;
    env->tl++;
    tsptr = cpu_tsptr(env);
    tsptr->tstate = sparc64_tstate(env);
    tsptr->tpc = env->pc;
    tsptr->tnpc = env->npc;
    tsptr->tt = intno;
    env->htstate[env->tl] = env->hpstate;      /* DONE/RETRY restore it */

    if (env->gl < SPARC_HV_MAXPGL) {
        cpu_gl_switch_gregs(env, env->gl + 1);
        env->gl++;
    }

    /* PSTATE.PRIV = 1, IE = 0, AM = 0, PEF = 1, CLE = TLE, TLE kept */
    pstate = PS_PEF | PS_PRIV;
    if (env->pstate & PS_TLE) {
        pstate |= PS_TLE | PS_CLE;
    }
    cpu_change_pstate(env, pstate);

    if (intno == TT_CLRWIN) {
        cpu_set_cwp(env, cpu_cwp_dec(env, env->cwp - 1));
    } else if ((intno & 0x1c0) == TT_SPILL) {
        cpu_set_cwp(env, cpu_cwp_dec(env, env->cwp - env->cansave - 2));
    } else if ((intno & 0x1c0) == TT_FILL) {
        cpu_set_cwp(env, cpu_cwp_inc(env, env->cwp + 1));
    }

    env->pc = (env->tbr & ~0x7fffULL) | (tl_before > 0 ? 1 << 14 : 0) |
              ((uint64_t)intno << 5);
    env->npc = env->pc + 4;
    cs->exception_index = -1;

    switch (intno) {
    case TT_EXTINT:
    case TT_IVEC:
        qemu_plugin_vcpu_interrupt_cb(cs, tsptr->tpc);
        break;
    default:
        qemu_plugin_vcpu_exception_cb(cs, tsptr->tpc);
    }
    return true;
}

/*
 * Interrupt queues.
 *
 * Each queue has a head and a tail, byte offsets from its base, in 64-byte
 * steps.  The guest reads both registers and writes only the head, through
 * ASI_QUEUE (0x25) at 0x3c0 + 16 * queue (+ 8 for the tail); writing a tail
 * is a data_access_exception.  The hypervisor produces reports at the tail.
 * A queue is empty when head == tail, full when one more entry would make
 * the tail equal to the head.
 *
 * cpu_mondo (tt 0x7c) and dev_mondo (tt 0x7d) are pending exactly while their
 * queue is not empty: a disrupting trap gated by PSTATE.IE only (not by PIL)
 * and above all interrupt_level_n.  Deriving it from head != tail makes it
 * clear itself the instant the guest advances the head, with no separate
 * acknowledge.  The resumable/non-resumable error queues (tt 0x7e/0x7f) have
 * no producer yet and raise nothing.
 */
#define HV_QUEUE_REG_BASE 0x3c0
#define HV_QUEUE_REG_LAST 0x3f8

void sparc_hv_queue_config(CPUSPARCState *env, unsigned int q, uint64_t base,
                           uint32_t entries)
{
    SparcHvQueue *queue = &env->hv_queue[q];

    queue->base = entries ? base : 0;
    queue->entries = entries;
    queue->head = queue->tail = 0;
    cpu_check_irqs(env);                /* it may have been non-empty */
}

uint64_t sparc_hv_queue_reg_read(CPUSPARCState *env, uint64_t addr, bool *ok)
{
    SparcHvQueue *queue;

    if (addr < HV_QUEUE_REG_BASE || addr > HV_QUEUE_REG_LAST || (addr & 7)) {
        *ok = false;
        return 0;
    }
    *ok = true;
    queue = &env->hv_queue[(addr - HV_QUEUE_REG_BASE) >> 4];
    /*
     * The tail is published by sparc_hv_queue_push() on another vCPU thread
     * after it wrote the record: acquire it before the guest reads the record.
     */
    return (addr & 8) ? qatomic_load_acquire(&queue->tail) : queue->head;
}

bool sparc_hv_queue_reg_write(CPUSPARCState *env, uint64_t addr, uint64_t val)
{
    SparcHvQueue *queue;

    if (addr < HV_QUEUE_REG_BASE || addr > HV_QUEUE_REG_LAST || (addr & 7)) {
        return false;
    }
    if (addr & 8) {
        return false;                   /* tail: read-only to the guest */
    }
    queue = &env->hv_queue[(addr - HV_QUEUE_REG_BASE) >> 4];
    if (queue->entries) {
        /* bits 5:0 are ignored; the offset wraps inside the queue */
        queue->head = val & (queue->entries * 64 - 1) & ~0x3fULL;
    }
    return true;
}

/*
 * The guest wrote a queue head, which frees entries.  A device interrupt that
 * found the dev mondo queue full is waiting in the machine (state RECEIVED);
 * without this call it would be retried only at the guest's next INTR
 * hypercall.  Needs the BQL: the machine may push to the queue again.
 */
void sparc_hv_queue_head_written(CPUSPARCState *env, uint64_t addr)
{
    if (env->hv_queue_freed) {
        env->hv_queue_freed(env->hv_opaque, env,
                            (addr - HV_QUEUE_REG_BASE) >> 4);
    }
}

int sparc_hv_pending_mondo(CPUSPARCState *env)
{
    unsigned int q;

    for (q = 0; q < 2; q++) {
        SparcHvQueue *queue = &env->hv_queue[q];

        if (queue->entries && queue->head != queue->tail) {
            return TT_CPU_MONDO + q;
        }
    }
    return 0;
}

/*
 * Would an interrupt trap if PSTATE.IE were set?  cpu_yield returns at once
 * when one is pending, and a strand it halted wakes for one, with interrupts
 * disabled as well: the Solaris idle loop disables them around the yield, so
 * a mondo that arrived just before the call must not be slept through.
 */
bool sparc_hv_irq_pending(CPUSPARCState *env)
{
    uint32_t softint = qatomic_read(&env->softint);
    uint32_t pil = env->pil_in |
                   (softint & ~(SOFTINT_TIMER | SOFTINT_STIMER));

    if (sparc_hv_pending_mondo(env)) {
        return true;
    }
    if (softint & (SOFTINT_TIMER | SOFTINT_STIMER)) {
        pil |= 1 << 14;
    }
    return pil >= (2 << env->psrpil);
}

bool sparc_hv_queue_push(CPUSPARCState *env, unsigned int q,
                         const uint64_t report[8])
{
    CPUState *cs = env_cpu(env);
    SparcHvQueue *queue = &env->hv_queue[q];
    uint32_t next;
    uint64_t buf[8];
    int i;

    if (!queue->entries) {
        return false;
    }
    next = (queue->tail + 64) & (queue->entries * 64 - 1);
    if (next == queue->head) {
        return false;                   /* full */
    }
    for (i = 0; i < 8; i++) {
        buf[i] = cpu_to_be64(report[i]);
    }
    address_space_write(cs->as, queue->base + queue->tail,
                        MEMTXATTRS_UNSPECIFIED, buf, sizeof(buf));
    qatomic_store_release(&queue->tail, next);  /* record first, then tail */

    /* wake the CPU from cpu_yield and take the trap as soon as IE allows */
    cs->halted = 0;
    cpu_check_irqs(env);
    qemu_cpu_kick(cs);
    return true;
}

/* ---- MMU ---------------------------------------------------------------- */

static inline uint64_t hv_pagemask(unsigned int sz)
{
    return (8192ULL << (3 * sz)) - 1;
}

static inline bool hv_size_ok(uint64_t sz)
{
    return sz < 8 && ((SPARC_HV_PGSZ_MASK >> sz) & 1);
}

/* is [ra, ra + len) inside the partition's RAM? */
static bool hv_ra_in_ram(const SparcHvMmu *m, uint64_t ra, uint64_t len)
{
    return ra >= m->ra_base && len <= m->ra_size &&
           ra - m->ra_base <= m->ra_size - len;
}

/*
 * The permissions (bit 0 read, bit 1 write) of the real page at ra (8 KB
 * aligned) when it is not RAM of the partition but a page the machine backs
 * and the guest has mapped in (ldc_mapin); 0 when there is no such page.
 * Such a page is data only: the real hypervisor has no instruction side for
 * it (ldc_dmmu_mapin_ra, ldc_dtsb_hit: "need equivalent for immu"), and it
 * takes the exporter's 8 KB page size, anything else is a page size error.
 */
static unsigned int hv_extra_ra_perms(CPUSPARCState *env, uint64_t ra)
{
    return env->hv_ra_extra ? env->hv_ra_extra(env->hv_opaque, ra) : 0;
}

/* virtual addresses must be the sign extension of bit (VA_BITS - 1) */
static bool hv_va_ok(uint64_t va)
{
    return (uint64_t)((int64_t)(va << (64 - SPARC_HV_VA_BITS)) >>
                      (64 - SPARC_HV_VA_BITS)) == va;
}

static uint64_t hv_ctx_of(CPUSPARCState *env, int mmu_idx)
{
    switch (mmu_idx) {
    case MMU_USER_IDX:
    case MMU_KERNEL_IDX:
        return env->dmmu.mmu_primary_context & SPARC_HV_CTX_MASK;
    case MMU_USER_SECONDARY_IDX:
    case MMU_KERNEL_SECONDARY_IDX:
        return env->dmmu.mmu_secondary_context & SPARC_HV_CTX_MASK;
    default:
        return 0;               /* nucleus */
    }
}

static inline bool hv_map_covers(const SparcHvMap *e, uint64_t va)
{
    return va - e->va <= hv_pagemask(HV_TTE_SZ(e->tte));
}

/* TSB walk: the direct-mapped TTE for @va in @t, if its tag matches */
static bool hv_tsb_lookup(CPUSPARCState *env, const SparcHvTsb *t, uint64_t va,
                          uint64_t ctx, uint64_t *tte)
{
    uint64_t idx = (va >> (13 + 3 * t->idxpgsz)) & (t->nentries - 1);
    uint64_t want = (va >> 22) & ((1ULL << 42) - 1);
    uint64_t buf[2];

    if (t->ctx_index == 0xffffffff) {
        want |= ctx << 48;      /* context-match: the TTE carries the context */
    }
    if (address_space_read(env_cpu(env)->as, t->base + 16 * idx,
                           MEMTXATTRS_UNSPECIFIED, buf, sizeof(buf))
        != MEMTX_OK) {
        return false;
    }
    if (be64_to_cpu(buf[0]) != want || !(be64_to_cpu(buf[1]) & HV_TTE_V)) {
        return false;
    }
    *tte = be64_to_cpu(buf[1]);
    return true;
}

/*
 * Translate @va.  On success *pa / *prot / *bswap describe the page (QEMU
 * keeps 8 KB granules whatever the guest's page size).  On failure *f says
 * which trap to take and what to tell the guest; nothing is modified, so the
 * debugger paths can call this too.
 */
/*
 * @nofault: the access is a load with one of the non-faulting ASIs (0x82, 0x83,
 * 0x8a, 0x8b).  Such a load may read an NFO page and faults on a side-effect
 * page; every other access faults on an NFO page, and an instruction fetch
 * from one faults too.
 */
static bool hv_translate(CPUSPARCState *env, vaddr va, MMUAccessType type,
                         int mmu_idx, bool nofault, hwaddr *pa, int *prot,
                         bool *bswap, SparcHvFault *f)
{
    const SparcHvMmu *m = &env->hv_mmu;
    const bool insn = type == MMU_INST_FETCH;
    const bool store = type == MMU_DATA_STORE;
    const unsigned int side = insn;
    const uint8_t sideflag = insn ? SPARC_HV_MAP_I : SPARC_HV_MAP_D;
    const bool is_user = mmu_idx == MMU_USER_IDX ||
                         mmu_idx == MMU_USER_SECONDARY_IDX;
    const int access_exc = insn ? TT_TFAULT : TT_DFAULT;
    uint64_t ctx = 0, tte = 0, ra, pm;
    unsigned int cls, i;
    bool from_tsb = false, found = false;
    unsigned int sz;

    *f = (SparcHvFault){ .insn = insn, .addr = va };

    if (mmu_idx == MMU_PHYS_IDX) {      /* MMU off, or a real-address ASI */
        unsigned int xp = 0;

        if (!hv_ra_in_ram(m, va & ~0x1fffULL, 0x2000) &&
            (insn || !(xp = hv_extra_ra_perms(env, va & ~0x1fffULL)))) {
            /*
             * Both real hypervisors answer a real address that is not the
             * guest's with an access exception, FT 4, and report the 8 KB
             * aligned real address (T1 mmu.s rdmmu_miss_not_found, T2 huron
             * mmu.s rdmmu_miss / rimmu_miss): not the nonresumable_error the
             * spec text of the real-address ASIs (4.4.1) says.
             */
            f->tt = access_exc;
            f->ft = HV_FT_INVALID_RA;
            f->addr = va & ~0x1fffULL;
            return false;
        }
        *pa = va;
        *prot = xp ? PAGE_READ | ((xp & 2) ? PAGE_WRITE : 0)
                   : PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        *bswap = false;
        return true;
    }

    ctx = hv_ctx_of(env, mmu_idx);
    f->ctx = ctx;
    if (!hv_va_ok(va)) {
        f->tt = access_exc;
        f->ft = HV_FT_INVALID_VA;
        return false;
    }

    /* permanent mappings (context 0 only), then mmu_map_addr entries */
    if (ctx == 0) {
        for (i = 0; i < SPARC_HV_NPERM && !found; i++) {
            const SparcHvMap *e = &m->perm[i];

            if ((e->flags & sideflag) && hv_map_covers(e, va)) {
                tte = e->tte;
                found = true;
            }
        }
    }
    for (i = 0; i < SPARC_HV_NMAP && !found; i++) {
        const SparcHvMap *e = &m->map[side][i];

        if (e->flags && e->ctx == ctx && hv_map_covers(e, va)) {
            tte = e->tte;
            found = true;
        }
    }

    /* the TSBs of the access's context class */
    cls = ctx != 0;
    for (i = 0; i < m->ntsb[cls] && !found; i++) {
        if (hv_tsb_lookup(env, &m->tsb[cls][i], va, ctx, &tte)) {
            if (insn && !(tte & HV_TTE_X)) {
                /*
                 * The table walk found a TTE with the execute permission
                 * clear: instruction_access_exception, "protection
                 * violation" (spec table 14.4; T2 hardware walk, trap 0x0b,
                 * huron traptable.s IMMU_ERR_RV(MMU_FT_PROT)).  The T1
                 * hypervisor's software walk called it a plain miss
                 * (mmu.s itsbhit: btst TTE_X -> itsbmiss).
                 */
                f->tt = access_exc;
                f->ft = HV_FT_PROT;
                return false;
            }
            found = true;
            from_tsb = true;
        }
    }

    if (!found) {
        const bool slow = m->ntsb[cls] != 0;

        if (insn) {
            f->tt = slow ? HV_TT_IMMU_MISS : TT_TMISS;
            f->addr = slow ? va : (va & ~0x1fffULL);
        } else {
            f->tt = slow ? HV_TT_DMMU_MISS : TT_DMISS;
            f->addr = va & ~0x1fffULL;
        }
        f->ft = slow ? HV_FT_MISS : 0;      /* a fast miss leaves xFT alone */
        return false;
    }

    sz = HV_TTE_SZ(tte);
    if (!hv_size_ok(sz)) {
        f->tt = access_exc;
        f->ft = HV_FT_PAGESIZE;
        return false;
    }
    pm = hv_pagemask(sz);
    ra = ((tte & HV_TTE_RA_MASK) & ~pm) | (va & pm);
    if (!hv_ra_in_ram(m, ra & ~0x1fffULL, 0x2000)) {
        unsigned int xp = insn ? 0 : hv_extra_ra_perms(env, ra & ~0x1fffULL);

        if (!xp) {
            f->tt = access_exc;
            f->ft = from_tsb ? HV_FT_INVALID_TSBE : HV_FT_INVALID_RA;
            return false;
        }
        if (sz != 0) {                  /* the exporter's pages are 8 KB */
            f->tt = access_exc;
            f->ft = HV_FT_PAGESIZE;
            return false;
        }
        if (!(xp & 2)) {
            tte &= ~HV_TTE_W;           /* no write permission: read only */
        }
    }
    if ((tte & HV_TTE_P) && is_user) {
        f->tt = access_exc;
        f->ft = HV_FT_PRIVILEGE;
        return false;
    }
    /*
     * The data access exceptions that depend on the TTE.  The sun4v spec and
     * the T2 hardware report ONE cause, in this order after the privilege
     * check above: atomic on a non-cacheable page, side-effect page for a
     * non-faulting load, NFO page.  All of them beat the write
     * protection test below (T2 RTL lsu_dcc_ctl.v: the protection trap is
     * suppressed by any data_access_exception cause) and, on the instruction
     * side, privilege beats NFO (ifu_ftu_agc_ctl.v: nfo_tlb_exception).
     */
    if (!insn && env->hv_atomic && !(tte & HV_TTE_CP)) {
        /*
         * ldstub / swap / casa / casxa on a page with CP = 0 (UA2005 and the
         * API spec; T2 RTL lsu_dcc_ctl.v: atomic_uncache_b).  Reported as
         * "NC atomic" (FT 11), which is what the T2 hypervisor makes of it.
         */
        f->tt = access_exc;
        f->ft = HV_FT_NCATOMIC;
        return false;
    }
    if (nofault && (tte & HV_TTE_E)) {
        f->tt = access_exc;
        f->ft = HV_FT_SO;
        return false;
    }
    if ((tte & HV_TTE_NFO) && !nofault) {
        f->tt = access_exc;
        f->ft = HV_FT_NFO;
        return false;
    }
    if (store && !(tte & HV_TTE_W)) {
        /* always the fast protection trap; xFT is not written */
        f->tt = TT_DPROT;
        f->addr = va & ~0x1fffULL;
        f->flush = true;
        return false;
    }

    *pa = ra;
    f->uncached = !(tte & HV_TTE_CP);
    f->big = from_tsb && pm > 0x1fffULL;
    *prot = insn ? PAGE_EXEC : PAGE_READ | ((tte & HV_TTE_W) ? PAGE_WRITE : 0);
    *bswap = !insn && (tte & HV_TTE_IE);
    return true;
}

bool sparc_hv_mmu_translate(CPUSPARCState *env, vaddr va, MMUAccessType type,
                            int mmu_idx, hwaddr *pa, int *prot, bool *bswap,
                            SparcHvFault *f)
{
    return hv_translate(env, va, type, mmu_idx, false, pa, prot, bswap, f);
}

/*
 * A load with a non-faulting ASI (ASI_PRIMARY_NO_FAULT[_LITTLE], ASI_SECONDARY_
 * NO_FAULT[_LITTLE]).  It reads the physical memory directly instead of going
 * through QEMU's TLB: an NFO page must never sit in the TLB, where a normal
 * access would hit it without the fault.  Returns false with @f filled in when
 * the load takes an MMU trap (a miss, privilege, side-effect page ...).
 * @secondary: the secondary context's ASI; @little: the ASI is little endian.
 */
bool sparc_hv_mmu_nofault_load(CPUSPARCState *env, vaddr va, unsigned size,
                               bool secondary, bool little, uint64_t *val,
                               SparcHvFault *f)
{
    CPUState *cs = env_cpu(env);
    int mmu_idx = cpu_mmu_index(cs, false);
    MemTxResult res;
    hwaddr pa;
    int prot;
    bool bswap;
    uint64_t v;

    if (secondary) {
        /* the nucleus has no secondary context: same index as for primary */
        if (mmu_idx == MMU_KERNEL_IDX) {
            mmu_idx = MMU_KERNEL_SECONDARY_IDX;
        } else if (mmu_idx == MMU_USER_IDX) {
            mmu_idx = MMU_USER_SECONDARY_IDX;
        }
    }
    if (!hv_translate(env, va, MMU_DATA_LOAD, mmu_idx, true, &pa, &prot,
                      &bswap, f)) {
        return false;
    }
    switch (size) {
    case 1:
        v = address_space_ldub(cs->as, pa, MEMTXATTRS_UNSPECIFIED, &res);
        break;
    case 2:
        v = address_space_lduw_be(cs->as, pa, MEMTXATTRS_UNSPECIFIED, &res);
        if (bswap != little) {
            v = bswap16(v);
        }
        break;
    case 4:
        v = address_space_ldl_be(cs->as, pa, MEMTXATTRS_UNSPECIFIED, &res);
        if (bswap != little) {
            v = bswap32(v);
        }
        break;
    case 8:
        v = address_space_ldq_be(cs->as, pa, MEMTXATTRS_UNSPECIFIED, &res);
        if (bswap != little) {
            v = bswap64(v);
        }
        break;
    default:
        g_assert_not_reached();
    }
    *val = res == MEMTX_OK ? v : 0;
    return true;
}

/*
 * data_access_exception, "invalid ASI" (FT 10), for an instruction the ASI
 * cannot serve (an atomic on a non-atomic ASI): DFT, DFA = the access address,
 * DFC = the context.
 */
void sparc_hv_note_invalid_asi(CPUSPARCState *env, uint64_t addr)
{
    SparcHvFault f = {
        .tt = TT_DFAULT,
        .ft = HV_FT_INVALID_ASI,
        .addr = addr,
        .ctx = env->tl ? 0 : env->dmmu.mmu_primary_context & SPARC_HV_CTX_MASK,
    };

    sparc_hv_mmu_fault(env, &f);
}

/*
 * The data fault address of a privileged_action trap: the effective address of
 * the alternate-space access that was refused.  The hardware reports it (T1
 * RTL: SFAR is written, the fault type zeroed) and Solaris reads it
 * (DMMU_EXC_AG_PRIV).  QEMU raises the trap before that address exists - the
 * translator knows the ASI statically - so it is rebuilt from the instruction:
 * the word at %pc is read without any side effect (translate and read, no TLB
 * fill, no trap) and the registers it names are added up.  0 if the
 * instruction cannot be read or is not a load / store.
 */
static uint64_t hv_insn_reg(CPUSPARCState *env, unsigned int r)
{
    if (r == 0) {
        return 0;
    }
    return r < 8 ? env->gregs[r] : env->regwptr[r - 8];  /* o0..o7, l0.., i0.. */
}

static uint64_t hv_priv_action_addr(CPUSPARCState *env)
{
    CPUState *cs = env_cpu(env);
    SparcHvFault f;
    MemTxResult res;
    hwaddr pa;
    int prot;
    bool bswap;
    uint32_t insn;
    uint64_t ea;

    if (!hv_translate(env, env->pc, MMU_INST_FETCH, cpu_mmu_index(cs, true),
                      false, &pa, &prot, &bswap, &f)) {
        return 0;
    }
    insn = address_space_ldl_be(cs->as, pa, MEMTXATTRS_UNSPECIFIED, &res);
    if (res != MEMTX_OK || (insn >> 30) != 3) {
        return 0;
    }
    ea = hv_insn_reg(env, (insn >> 14) & 31);               /* rs1 */
    switch ((insn >> 19) & 0x3f) {
    case 0x3c:                          /* casa, casxa: [rs1], rs2 is data */
    case 0x3e:
        break;
    default:
        ea += (insn & 0x2000) ? (uint64_t)sextract32(insn, 0, 13)
                              : hv_insn_reg(env, insn & 31);
        break;
    }
    return (env->pstate & PS_AM) ? (uint32_t)ea : ea;
}

/* Tell the guest about a fault; false if it has no fault status area */
bool sparc_hv_mmu_fault(CPUSPARCState *env, const SparcHvFault *f)
{
    CPUState *cs = env_cpu(env);
    uint64_t fa = env->hv_mmu.fault_area;
    uint64_t v[3];

    if (f->flush) {
        tlb_flush_page(cs, f->addr & ~0x1fffULL);   /* spec 4.7 */
    }
    if (!fa) {
        return false;
    }
    if (!f->insn) {
        fa += HV_FA_DATA;
    }
    if (f->ft) {
        v[0] = cpu_to_be64(f->ft);
        address_space_write(cs->as, fa, MEMTXATTRS_UNSPECIFIED, &v[0], 8);
    }
    v[1] = cpu_to_be64(f->addr);
    v[2] = cpu_to_be64(f->ctx);
    address_space_write(cs->as, fa + 8, MEMTXATTRS_UNSPECIFIED, &v[1], 16);
    return true;
}

/* mem_address_not_aligned: DFA and DFC only (table 14.4) */
void sparc_hv_mmu_note_dfault(CPUSPARCState *env, uint64_t addr, int mmu_idx)
{
    SparcHvFault f = {
        .addr = addr,
        .ctx = mmu_idx == MMU_PHYS_IDX ? 0 : hv_ctx_of(env, mmu_idx),
    };

    sparc_hv_mmu_fault(env, &f);
}

/* ---- hypercall side of the MMU ------------------------------------------ */

static void hv_flush_range(CPUSPARCState *env, uint64_t va, uint64_t len)
{
    CPUState *cs = env_cpu(env);

    if (len <= 0x2000) {
        tlb_flush_page(cs, va & ~0x1fffULL);
    } else {
        env->hv_mmu.big_cached = false;
        tlb_flush(cs);          /* big pages are demapped rarely */
    }
}

/*
 * Drop the translation of @va from QEMU's TLB when the mapping behind it is
 * not known to the model.  QEMU keeps 8 KB granules whatever the guest's page
 * size, so a 64 KB .. 4 MB page resolved from a TSB leaves up to 511 granules
 * in the TLB that no m->map entry records, and by the time the guest demaps
 * the page the TSB entry is usually gone, so its size is unknown.  Flushing
 * only the granule at @va would leave the others serving the old translation.
 * The flag is set by hv_tlb_fill() for exactly those fills, so the common
 * case (no large TSB page cached) stays a single-page flush.
 */
static void hv_flush_unknown(CPUSPARCState *env, uint64_t va)
{
    CPUState *cs = env_cpu(env);

    if (env->hv_mmu.big_cached) {
        env->hv_mmu.big_cached = false;
        tlb_flush(cs);
    } else {
        tlb_flush_page(cs, va & ~0x1fffULL);
    }
}

static bool hv_flags_ok(uint64_t flags)
{
    return flags != 0 && !(flags & ~(uint64_t)(SPARC_HV_MAP_D | SPARC_HV_MAP_I));
}

static void hv_clear_maps(CPUSPARCState *env, uint8_t sides, bool all_ctx,
                          uint64_t ctx)
{
    SparcHvMmu *m = &env->hv_mmu;
    unsigned int s, i;

    for (s = 0; s < 2; s++) {
        if (!(sides & (s ? SPARC_HV_MAP_I : SPARC_HV_MAP_D))) {
            continue;
        }
        for (i = 0; i < SPARC_HV_NMAP; i++) {
            if (all_ctx || m->map[s][i].ctx == ctx) {
                m->map[s][i].flags = 0;
            }
        }
    }
}

/* mmu_map_addr: a non-permanent mapping on the data and/or instruction side */
int sparc_hv_mmu_map_addr(CPUSPARCState *env, uint64_t va, uint64_t ctx,
                          uint64_t tte, uint64_t flags)
{
    SparcHvMmu *m = &env->hv_mmu;
    unsigned int s, i, victim, sz;
    uint64_t pm, ra;

    if (!hv_flags_ok(flags) || ctx > SPARC_HV_CTX_MASK || !hv_va_ok(va)) {
        return SPARC_HV_EINVAL;
    }
    sz = HV_TTE_SZ(tte);
    if (!hv_size_ok(sz)) {
        return SPARC_HV_EBADPGSZ;
    }
    pm = hv_pagemask(sz);
    ra = (tte & HV_TTE_RA_MASK) & ~pm;
    if (!hv_ra_in_ram(m, ra, pm + 1) &&
        (sz != 0 || (flags & SPARC_HV_MAP_I) ||
         !hv_extra_ra_perms(env, ra))) {
        /* neither RAM nor a mapped-in 8 KB page for the data side */
        return SPARC_HV_ENORADDR;
    }
    /*
     * A TTE with the valid bit clear: "undefined behavior" in the spec
     * (14.8.6), and not an error in the real hypervisors - mmu_map_addr never
     * tests V (OpenSPARC T1 hcall.s, T2 huron/ontario hcall_mmu.s: size and
     * real address are checked, the TTE goes into the TLB data-in register,
     * where it is an invalid entry) and answers EOK.  The Solaris miss handler
     * panics on any other status, and can hand it such a TTE when it loses a
     * race against another CPU's TSB update.  No mapping results: the access
     * misses again.  (mmu_map_perm_addr is different: the real one fails an
     * invalid TTE with EINVAL, and so does this model.)
     */
    if (!(tte & HV_TTE_V)) {
        return SPARC_HV_EOK;
    }
    if ((flags & SPARC_HV_MAP_I) && !(tte & HV_TTE_X)) {
        return SPARC_HV_EINVAL;     /* an instruction mapping needs X */
    }

    for (s = 0; s < 2; s++) {
        if (!(flags & (s ? SPARC_HV_MAP_I : SPARC_HV_MAP_D))) {
            continue;
        }
        victim = SPARC_HV_NMAP;
        for (i = 0; i < SPARC_HV_NMAP; i++) {
            const SparcHvMap *e = &m->map[s][i];

            if (e->flags && e->ctx == ctx &&
                (va & ~pm) - e->va <= hv_pagemask(HV_TTE_SZ(e->tte))) {
                victim = i;             /* same translation: replace it */
                hv_flush_range(env, e->va, hv_pagemask(HV_TTE_SZ(e->tte)) + 1);
                break;
            }
        }
        if (victim == SPARC_HV_NMAP) {
            for (i = 0; i < SPARC_HV_NMAP; i++) {
                if (!m->map[s][i].flags) {
                    victim = i;
                    break;
                }
            }
        }
        if (victim == SPARC_HV_NMAP) {  /* full: evict round-robin */
            const SparcHvMap *ev;

            victim = m->map_next[s]++ % SPARC_HV_NMAP;
            ev = &m->map[s][victim];
            /* its granules would otherwise outlive the entry in QEMU's TLB */
            hv_flush_range(env, ev->va, hv_pagemask(HV_TTE_SZ(ev->tte)) + 1);
        }
        m->map[s][victim] = (SparcHvMap){
            .va = va & ~pm,
            .tte = (tte & ~HV_TTE_RA_MASK) | ra,
            .ctx = ctx,
            .flags = s ? SPARC_HV_MAP_I : SPARC_HV_MAP_D,
        };
    }
    hv_flush_unknown(env, va);
    return SPARC_HV_EOK;
}

/* mmu_unmap_addr / mmu_demap_page */
int sparc_hv_mmu_unmap_addr(CPUSPARCState *env, uint64_t va, uint64_t ctx,
                            uint64_t flags)
{
    SparcHvMmu *m = &env->hv_mmu;
    unsigned int s, i;

    if (!hv_flags_ok(flags) || ctx > SPARC_HV_CTX_MASK || !hv_va_ok(va)) {
        return SPARC_HV_EINVAL;
    }
    for (s = 0; s < 2; s++) {
        if (!(flags & (s ? SPARC_HV_MAP_I : SPARC_HV_MAP_D))) {
            continue;
        }
        for (i = 0; i < SPARC_HV_NMAP; i++) {
            SparcHvMap *e = &m->map[s][i];

            if (e->flags && e->ctx == ctx && hv_map_covers(e, va)) {
                hv_flush_range(env, e->va, hv_pagemask(HV_TTE_SZ(e->tte)) + 1);
                e->flags = 0;
            }
        }
    }
    /* translations that came from a TSB are only known to QEMU's TLB */
    hv_flush_unknown(env, va);
    return SPARC_HV_EOK;
}

int sparc_hv_mmu_demap_ctx(CPUSPARCState *env, uint64_t ctx, uint64_t flags)
{
    if (!hv_flags_ok(flags) || ctx > SPARC_HV_CTX_MASK) {
        return SPARC_HV_EINVAL;
    }
    hv_clear_maps(env, flags, false, ctx);
    tlb_flush(env_cpu(env));
    return SPARC_HV_EOK;
}

int sparc_hv_mmu_demap_all(CPUSPARCState *env, uint64_t flags)
{
    if (!hv_flags_ok(flags)) {
        return SPARC_HV_EINVAL;
    }
    hv_clear_maps(env, flags, true, 0);     /* permanent mappings survive */
    tlb_flush(env_cpu(env));
    return SPARC_HV_EOK;
}

/* mmu_map_perm_addr: at most 8, context 0, never evicted */
int sparc_hv_mmu_map_perm(CPUSPARCState *env, uint64_t va, uint64_t ctx,
                          uint64_t tte, uint64_t flags)
{
    SparcHvMmu *m = &env->hv_mmu;
    unsigned int i, slot, sz;
    uint64_t pm, ra;

    if (ctx != 0 || !hv_va_ok(va) || !hv_flags_ok(flags) || !(tte & HV_TTE_V)) {
        return SPARC_HV_EINVAL;
    }
    if ((flags & SPARC_HV_MAP_I) && !(tte & HV_TTE_X)) {
        return SPARC_HV_EINVAL;
    }
    sz = HV_TTE_SZ(tte);
    if (!hv_size_ok(sz)) {
        return SPARC_HV_EBADPGSZ;
    }
    pm = hv_pagemask(sz);
    if (va & pm) {
        return SPARC_HV_EINVAL;             /* VA not page aligned */
    }
    ra = (tte & HV_TTE_RA_MASK) & ~pm;
    if (!hv_ra_in_ram(m, ra, pm + 1)) {
        return SPARC_HV_ENORADDR;
    }

    slot = SPARC_HV_NPERM;
    for (i = 0; i < SPARC_HV_NPERM; i++) {
        SparcHvMap *e = &m->perm[i];

        if (e->flags) {
            uint64_t epm = hv_pagemask(HV_TTE_SZ(e->tte));

            if (va <= e->va + epm && e->va <= va + pm) {    /* overlap */
                e->tte = (tte & ~HV_TTE_RA_MASK) | ra;
                e->va = va;
                e->flags |= flags;
                slot = i;
                break;
            }
        } else if (slot == SPARC_HV_NPERM) {
            slot = i;
        }
    }
    if (slot == SPARC_HV_NPERM) {
        return SPARC_HV_ETOOMANY;
    }
    if (!m->perm[slot].flags || m->perm[slot].va != va) {
        m->perm[slot] = (SparcHvMap){
            .va = va, .tte = (tte & ~HV_TTE_RA_MASK) | ra, .flags = flags,
        };
    }
    /* "automatic demap of conflicting non-permanent mappings" */
    hv_clear_maps(env, SPARC_HV_MAP_D | SPARC_HV_MAP_I, false, 0);
    tlb_flush(env_cpu(env));
    return SPARC_HV_EOK;
}

int sparc_hv_mmu_unmap_perm(CPUSPARCState *env, uint64_t va, uint64_t ctx,
                            uint64_t flags)
{
    SparcHvMmu *m = &env->hv_mmu;
    unsigned int i;

    if (ctx != 0 || !hv_va_ok(va) || !hv_flags_ok(flags)) {
        return SPARC_HV_EINVAL;
    }
    for (i = 0; i < SPARC_HV_NPERM; i++) {
        SparcHvMap *e = &m->perm[i];

        if (e->flags && hv_map_covers(e, va)) {
            e->flags &= ~flags;
            tlb_flush(env_cpu(env));
            return SPARC_HV_EOK;
        }
    }
    return SPARC_HV_ENOMAP;
}

/* mmu_tsb_ctx0 (cls 0) / mmu_tsb_ctxnon0 (cls 1): validated like the T1's */
int sparc_hv_mmu_set_tsbs(CPUSPARCState *env, int cls, uint64_t n, uint64_t ptr)
{
    SparcHvMmu *m = &env->hv_mmu;
    CPUState *cs = env_cpu(env);
    SparcHvTsb t[SPARC_HV_MAXTSB];
    unsigned int i;

    m->ntsb[cls] = 0;               /* a failed call leaves no TSBs */
    tlb_flush(cs);
    if (n == 0) {
        return SPARC_HV_EOK;
    }
    if (n > SPARC_HV_MAXTSB) {
        return SPARC_HV_EINVAL;
    }
    if (ptr & 7) {
        return SPARC_HV_EBADALIGN;
    }
    if (!hv_ra_in_ram(m, ptr, 32 * n)) {
        return SPARC_HV_ENORADDR;
    }
    for (i = 0; i < n; i++) {
        uint64_t raw[4], rsvd;
        uint64_t bytes;
        uint32_t size, mask;
        uint16_t idxpgsz, assoc;

        address_space_read(cs->as, ptr + 32 * i, MEMTXATTRS_UNSPECIFIED,
                           raw, sizeof(raw));
        idxpgsz = be64_to_cpu(raw[0]) >> 48;
        assoc = (be64_to_cpu(raw[0]) >> 32) & 0xffff;
        size = be64_to_cpu(raw[0]);
        t[i].ctx_index = be64_to_cpu(raw[1]) >> 32;
        mask = be64_to_cpu(raw[1]);
        t[i].base = be64_to_cpu(raw[2]);
        rsvd = be64_to_cpu(raw[3]);

        if (idxpgsz >= 8 || !hv_size_ok(idxpgsz)) {
            return SPARC_HV_EBADPGSZ;
        }
        if (!((mask >> idxpgsz) & 1) || (mask & ((1u << idxpgsz) - 1))) {
            return SPARC_HV_EINVAL;     /* not the smallest size in the mask */
        }
        if (assoc != 1) {
            return SPARC_HV_EBADTSB;
        }
        if (size & (size - 1) || size < 512 || size > (512u << 15)) {
            return SPARC_HV_EBADTSB;
        }
        if (t[i].ctx_index != 0xffffffff && t[i].ctx_index != 0) {
            return SPARC_HV_EINVAL;
        }
        if (rsvd) {
            return SPARC_HV_EINVAL;
        }
        bytes = 16ULL * size;
        if (!hv_ra_in_ram(m, t[i].base, bytes)) {
            return SPARC_HV_ENORADDR;
        }
        if (t[i].base & (bytes - 1)) {
            return SPARC_HV_EBADALIGN;
        }
        t[i].idxpgsz = idxpgsz;
        t[i].assoc = assoc;
        t[i].nentries = size;
        t[i].pgszmask = mask;
    }
    for (i = 0; i < n; i++) {
        m->tsb[cls][i] = t[i];
    }
    m->ntsb[cls] = n;
    return SPARC_HV_EOK;
}

/* mmu_tsb_ctx0_info / mmu_tsb_ctxnon0_info: *n is always the configured count */
int sparc_hv_mmu_get_tsbs(CPUSPARCState *env, int cls, uint64_t max,
                          uint64_t ptr, uint64_t *n)
{
    const SparcHvMmu *m = &env->hv_mmu;
    unsigned int i;

    *n = m->ntsb[cls];
    if (!*n) {
        return SPARC_HV_EOK;
    }
    if (*n > max) {
        return SPARC_HV_EINVAL;
    }
    if (ptr & 7) {
        return SPARC_HV_EBADALIGN;
    }
    if (!hv_ra_in_ram(m, ptr, 32 * *n)) {
        return SPARC_HV_ENORADDR;
    }
    for (i = 0; i < *n; i++) {
        const SparcHvTsb *t = &m->tsb[cls][i];
        uint64_t raw[4] = {
            cpu_to_be64(((uint64_t)t->idxpgsz << 48) |
                        ((uint64_t)t->assoc << 32) | t->nentries),
            cpu_to_be64(((uint64_t)t->ctx_index << 32) | t->pgszmask),
            cpu_to_be64(t->base),
            0,
        };

        address_space_write(env_cpu(env)->as, ptr + 32 * i,
                            MEMTXATTRS_UNSPECIFIED, raw, sizeof(raw));
    }
    return SPARC_HV_EOK;
}

/* mmu_fault_area_conf: 0 clears; *old is the previous area */
int sparc_hv_mmu_fault_area_conf(CPUSPARCState *env, uint64_t ra, uint64_t *old)
{
    SparcHvMmu *m = &env->hv_mmu;

    if (ra & (HV_FA_ALIGN - 1)) {
        return SPARC_HV_EBADALIGN;
    }
    if (ra && !hv_ra_in_ram(m, ra, HV_FA_SIZE)) {
        return SPARC_HV_ENORADDR;
    }
    *old = m->fault_area;
    m->fault_area = ra;
    return SPARC_HV_EOK;
}

/* mmu_enable: the guest continues AT @target in the new mode */
int sparc_hv_mmu_enable(CPUSPARCState *env, uint64_t enable, uint64_t target)
{
    const uint32_t bits = DMMU_E | IMMU_E;
    bool on = env->lsu & bits;

    if (target & 3) {
        return SPARC_HV_EBADALIGN;
    }
    if (enable) {
        if (on) {
            return SPARC_HV_EINVAL;
        }
        env->lsu |= bits;
    } else {
        if (!on) {
            return SPARC_HV_EINVAL;
        }
        if (!hv_ra_in_ram(&env->hv_mmu, target, 4)) {
            return SPARC_HV_ENORADDR;
        }
        env->lsu &= ~bits;
    }
    tlb_flush(env_cpu(env));
    env->pc = target;
    env->npc = target + 4;
    return SPARC_HV_EOK;
}
