/*
 * SGI MC: memory controller of the Indy, with its GIO DMA engine
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/display/sgi_newport.h"
#include "hw/mips/sgi_indy.h"
#include "hw/nvram/eeprom93xx.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/runstate.h"
#include "qapi/error.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(SGIMCState, SGI_MC)

#define MC_SIZE             0x20000

#define REG_CPUCTRL0        0x0000
#define REG_CPUCTRL1        0x0008
#define REG_DOGC            0x0010
#define REG_SYSID           0x0018
#define REG_RPSS_DIVIDER    0x0028
#define REG_EEROM           0x0030
#define REG_CTRLD           0x0040
#define REG_REF_CTR         0x0048
#define REG_GIO64_ARB       0x0080
#define REG_CPU_TIME        0x0088
#define REG_LB_TIME         0x0098
#define REG_MEMCFG0         0x00c0
#define REG_MEMCFG1         0x00c8
#define REG_CPU_MEMACC      0x00d0
#define REG_GIO_MEMACC      0x00d8
#define REG_CPU_ERROR_ADDR  0x00e0
#define REG_CPU_ERROR_STAT  0x00e8
#define REG_GIO_ERROR_ADDR  0x00f0
#define REG_GIO_ERROR_STAT  0x00f8
#define REG_SYS_SEMAPHORE   0x0100
#define REG_DMA_GIO_MASK    0x0150
#define REG_DMA_GIO_SUB     0x0158
#define REG_DMA_CAUSE       0x0160
#define REG_DMA_CTL         0x0168
#define REG_DMA_TLB         0x0180
#define REG_DMA_TLB_END     0x01c0
#define REG_RPSS_CTR        0x1000
#define REG_DMA_MEMADR      0x2000
#define REG_DMA_MEMADRD     0x2008
#define REG_DMA_SIZE        0x2010
#define REG_DMA_STRIDE      0x2018
#define REG_DMA_GIO_ADR     0x2020
#define REG_DMA_GIO_ADRS    0x2028
#define REG_DMA_MODE        0x2030
#define REG_DMA_COUNT       0x2038
#define REG_DMA_STDMA       0x2040
#define REG_DMA_RUN         0x2048
#define REG_DMA_MEMADRDS    0x2070
#define REG_SEMAPHORE_0     0x10000
#define REG_SEMAPHORE_END   0x1f000

#define CPUCTRL0_SIN        (1 << 9)    /* system initialization */
#define CPUCTRL0_WR         (1 << 16)   /* warm reset of the CPU */
#define CPUCTRL0_CR         (1 << 19)
#define CPUCTRL1_ABORT_EN   (1 << 4)

/*
 * Rev C.  Bit 4 says "EISA bus" in the data sheet, but the IRIX 5.3 vino
 * driver wants it set on an Indy.
 */
#define SYSID_VALUE         0x13

#define ERROR_STAT_TIME     (1 << 10)

#define EEROM_CS            (1 << 1)
#define EEROM_SCK           (1 << 2)
#define EEROM_TO_EEPROM     (1 << 3)
#define EEROM_FROM_EEPROM   (1 << 4)
#define EEPROM_WORDS        128
#define EEPROM_CACHSZ       0x11    /* secondary cache size in 4 KB pages */

#define DMA_CAUSE_FAULT     0x01
#define DMA_CAUSE_TLB_MISS  0x02
#define DMA_CAUSE_CLEAN     0x04
#define DMA_CAUSE_COMPLETE  0x08
#define DMA_CTL_PTE8        (1 << 0)
#define DMA_CTL_PAGE16K     (1 << 1)
#define DMA_CTL_IE          (1 << 4)
#define DMA_CTL_XLATE       (1 << 8)
#define DMA_MODE_TO_HOST    (1 << 1)
#define DMA_MODE_FILL       (1 << 3)
#define DMA_MODE_DIR        (1 << 4)
#define DMA_RUN_RUN         0x40

#define MC_CLOCK_HZ         50000000

#define LOMEM_BASE          0x08000000
#define LOMEM_SIZE          0x10000000
#define HIMEM_BASE          0x20000000
#define HIMEM_SIZE          0x10000000
#define LOW_ALIAS_SIZE      0x00080000
#define BANK_SIZE           0x08000000
#define MIN_BANK            (8 * MiB)
#define BANK_VIEWS          (BANK_SIZE / MIN_BANK)

typedef struct SGIMCBank {
    uint32_t mb;
    uint64_t ram_offset;
    MemoryRegion view[BANK_VIEWS];
    bool mapped[BANK_VIEWS];
} SGIMCBank;

struct SGIMCState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    MemoryRegion lomem, himem, low;
    MemoryRegion *ram;
    qemu_irq dma_irq;
    eeprom_t *eeprom;
    bool scache;
    SGIMCBank bank[SGI_MC_BANKS];

    uint32_t cpuctrl0, cpuctrl1;
    uint32_t dogc;
    uint32_t rpss_divider;
    uint32_t eerom;
    uint32_t ctrld, ref_ctr;
    uint32_t gio64_arb, cpu_time, lb_time;
    uint32_t memcfg[2];
    uint32_t cpu_memacc, gio_memacc;
    uint32_t cpu_error_addr, cpu_error_stat;
    uint32_t gio_error_addr, gio_error_stat;
    uint32_t rpss_ctr;
    bool sys_semaphore;
    uint16_t user_semaphores;

    /* the counters run on the MC clock since last_ns */
    int64_t last_ns;
    uint64_t clock_acc;
    uint64_t rpss_acc;

    /* GIO DMA */
    uint32_t gio_mask, gio_sub, cause, ctl;
    uint32_t tlb_hi[4], tlb_lo[4];
    uint32_t memadr, size, stride, gio_adr, mode, count, run, stdma;
};

/* ---- counters ---- */

static void mc_update_counters(SGIMCState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t ns = now > s->last_ns ? now - s->last_ns : 0;
    uint64_t ticks, reload, bursts, div;

    s->last_ns = now;
    /* 50 MHz: 20 ns each */
    s->clock_acc += ns;
    ticks = s->clock_acc / (NANOSECONDS_PER_SECOND / MC_CLOCK_HZ);
    s->clock_acc %= NANOSECONDS_PER_SECOND / MC_CLOCK_HZ;
    if (!ticks) {
        return;
    }

    /* the refresh counter; the watchdog counts its bursts */
    reload = s->ctrld & 0xffff;
    if (ticks < s->ref_ctr) {
        s->ref_ctr -= ticks;
    } else {
        uint64_t rest = ticks - s->ref_ctr;

        bursts = 1;
        if (reload) {
            bursts += rest / reload;
            s->ref_ctr = reload - rest % reload;
        } else {
            s->ref_ctr = 0;
        }
        s->dogc = (s->dogc + bursts) & 0xfffff;
    }

    /* RPSS counts INC every DIV + 1 clocks */
    div = (s->rpss_divider & 0xff) + 1;
    s->rpss_acc += ticks;
    s->rpss_ctr += s->rpss_acc / div * extract32(s->rpss_divider, 8, 8);
    s->rpss_acc %= div;
}

/* ---- RAM banks ---- */

/* Installed size in the MEMCFG format: 4 MiB units per subbank less one */
static bool mc_bank_size(uint32_t mb, uint32_t *field, uint32_t *rank)
{
    switch (mb) {
    case 8:
        *field = 0;
        *rank = 1;
        return true;
    case 16:
        *field = 3;
        *rank = 0;
        return true;
    case 32:
        *field = 3;
        *rank = 1;
        return true;
    case 64:
        *field = 15;
        *rank = 0;
        return true;
    case 128:
        *field = 15;
        *rank = 1;
        return true;
    }
    return false;
}

static uint16_t mc_encode_bank(uint32_t base, uint32_t mb)
{
    uint32_t field, rank;

    if (!mc_bank_size(mb, &field, &rank)) {
        return 0;
    }
    return (base >> 22) | field << 8 | 1 << 13 | rank << 14;
}

static void mc_map_bank(SGIMCState *s, int n, uint16_t cfg)
{
    SGIMCBank *b = &s->bank[n];
    uint32_t base = (cfg & 0xff) << 22;
    uint32_t conf_rank = extract32(cfg, 14, 1);
    uint64_t conf_size = ((uint64_t)extract32(cfg, 8, 5) + 1) << 22;
    uint32_t field, rank;
    uint64_t period, limit, off, in;
    MemoryRegion *space;
    int i;

    for (i = 0; i < BANK_VIEWS; i++) {
        if (b->mapped[i]) {
            memory_region_del_subregion(b->view[i].container, &b->view[i]);
            object_unparent(OBJECT(&b->view[i]));
            b->mapped[i] = false;
        }
    }
    if (!(cfg & (1 << 13)) || !mc_bank_size(b->mb, &field, &rank)) {
        return;
    }
    if (base >= LOMEM_BASE && base < LOMEM_BASE + LOMEM_SIZE) {
        space = &s->lomem;
        in = base - LOMEM_BASE;
    } else if (base >= HIMEM_BASE && base < HIMEM_BASE + HIMEM_SIZE) {
        space = &s->himem;
        in = base - HIMEM_BASE;
    } else {
        return;
    }

    /*
     * A bank repeats inside its slot.  With BNK clear, the period is one
     * subbank: the PROM finds the size of a bank from that.
     */
    period = conf_rank ? b->mb * MiB : ((uint64_t)field + 1) << (22 - rank);
    limit = (conf_size >> conf_rank) << (conf_rank & rank);
    limit = MIN(limit, 0x10000000 - in);
    trace_sgi_mc_bank(n, base, period, limit);
    for (i = 0, off = 0; off < limit && i < BANK_VIEWS; i++, off += period) {
        g_autofree char *name = g_strdup_printf("sgi.bank%d.%d", n, i);

        memory_region_init_alias(&b->view[i], OBJECT(s), name, s->ram,
                                 b->ram_offset, MIN(period, limit - off));
        memory_region_add_subregion_overlap(space, in + off, &b->view[i],
                                            SGI_MC_BANKS - n);
        b->mapped[i] = true;
    }
}

static void mc_map_banks(SGIMCState *s)
{
    memory_region_transaction_begin();
    mc_map_bank(s, 0, s->memcfg[0] >> 16);
    mc_map_bank(s, 1, s->memcfg[0]);
    mc_map_bank(s, 2, s->memcfg[1] >> 16);
    mc_map_bank(s, 3, s->memcfg[1]);
    memory_region_transaction_commit();
}

/*
 * The Indy PROM sizes banks 0 and 1 only.  Once it has mapped them, give
 * the configured banks 2 and 3 their place too, so IRIX sees them.
 */
static void mc_memcfg_changed(SGIMCState *s)
{
    if ((s->memcfg[0] & 0x20002000) == 0x20002000) {
        if (s->bank[2].mb && !(s->memcfg[1] & 0x20000000)) {
            s->memcfg[1] = deposit32(s->memcfg[1], 16, 16,
                                     mc_encode_bank(HIMEM_BASE,
                                                    s->bank[2].mb));
        }
        if (s->bank[3].mb && !(s->memcfg[1] & 0x2000)) {
            s->memcfg[1] = deposit32(s->memcfg[1], 0, 16,
                                     mc_encode_bank(HIMEM_BASE + BANK_SIZE,
                                                    s->bank[3].mb));
        }
    }
    mc_map_banks(s);
}

/* ---- errors ---- */

bool sgi_mc_gio_timeout(DeviceState *dev, uint32_t addr)
{
    SGIMCState *s = SGI_MC(dev);
    bool abort_en = s->cpuctrl1 & CPUCTRL1_ABORT_EN;

    trace_sgi_mc_gio_timeout(addr, abort_en);
    s->gio_error_addr = addr;
    if (abort_en) {
        s->gio_error_stat = ERROR_STAT_TIME;
    }
    return abort_en;
}

void sgi_mc_cpu_error(DeviceState *dev, uint32_t addr)
{
    SGIMCState *s = SGI_MC(dev);

    trace_sgi_mc_cpu_error(addr);
    s->cpu_error_addr = addr;
    s->cpu_error_stat = ERROR_STAT_TIME;
}

/* ---- GIO DMA ---- */

static void dma_fault(SGIMCState *s, uint32_t cause, uint32_t vaddr)
{
    trace_sgi_mc_dma_fault(vaddr, cause);
    s->cause |= cause;
    qemu_irq_raise(s->dma_irq);
}

static uint32_t dma_page_mask(SGIMCState *s)
{
    return s->ctl & DMA_CTL_PAGE16K ? 0x3fff : 0xfff;
}

/*
 * Translate through the four TLB entries.  Each points at a page of PTEs:
 * 4 KiB of 4-byte PTEs map 4 MiB, of 8-byte PTEs 2 MiB.
 */
static bool dma_translate(SGIMCState *s, uint32_t vaddr, bool writing,
                          uint32_t *paddr)
{
    uint32_t page_mask = dma_page_mask(s);
    int page_shift = s->ctl & DMA_CTL_PAGE16K ? 14 : 12;
    int pte_shift = s->ctl & DMA_CTL_PTE8 ? 3 : 2;
    uint32_t seg_mask = s->ctl & DMA_CTL_PTE8 ? 0xffe00000 : 0xffc00000;
    uint32_t pte_addr, pte;
    MemTxResult r;
    int i;

    if (!(s->ctl & DMA_CTL_XLATE)) {
        *paddr = vaddr;
        return true;
    }
    for (i = 0; i < 4; i++) {
        if ((vaddr & seg_mask) == (s->tlb_hi[i] & seg_mask)) {
            break;
        }
    }
    if (i == 4 || !(s->tlb_lo[i] & 2)) {
        dma_fault(s, DMA_CAUSE_TLB_MISS, vaddr);
        return false;
    }
    pte_addr = ((s->tlb_lo[i] & 0x03ffffc0) << 6) +
               (((vaddr & ~seg_mask) >> page_shift) << pte_shift);
    pte = address_space_ldl_be(&address_space_memory, pte_addr,
                               MEMTXATTRS_UNSPECIFIED, &r);
    if (r != MEMTX_OK) {
        return false;
    }
    if (!(pte & 2)) {
        dma_fault(s, DMA_CAUSE_FAULT, vaddr);
        return false;
    }
    if (writing && !(pte & 4)) {
        dma_fault(s, DMA_CAUSE_CLEAN, vaddr);
        return false;
    }
    *paddr = (pte & 0x03ffffc0) << 6 | (vaddr & page_mask);
    return true;
}

/*
 * Move len ascending bytes between buf and guest memory, a page at a time.
 * *vaddr stops at the page that faulted.
 */
static bool dma_mem_rw(SGIMCState *s, uint32_t *vaddr, uint8_t *buf,
                       uint32_t len, bool write)
{
    uint32_t page_mask = dma_page_mask(s);

    while (len) {
        uint32_t n = MIN(len, page_mask + 1 - (*vaddr & page_mask));
        uint32_t paddr;

        if (!dma_translate(s, *vaddr, write, &paddr)) {
            return false;
        }
        address_space_rw(&address_space_memory, paddr, MEMTXATTRS_UNSPECIFIED,
                         buf, n, write);
        *vaddr += n;
        buf += n;
        len -= n;
    }
    return true;
}

/*
 * One line of byte_count bytes.  The GIO side is a port: it doesn't advance,
 * and always takes whole transactions, 64 or 32 bits wide.
 */
static bool dma_line(SGIMCState *s, uint32_t *vaddr, uint32_t count,
                     uint32_t gio, int width, uint8_t *buf)
{
    AddressSpace *as = &address_space_memory;
    MemTxAttrs attrs = SGI_NEWPORT_DMA_ATTRS;
    bool to_host = s->mode & DMA_MODE_TO_HOST;
    bool up = s->mode & DMA_MODE_DIR;
    uint32_t done = 0, i;

    while (done < count) {
        uint32_t n = MIN(count - done, 4096);
        uint32_t whole = ROUND_UP(n, width);

        if (to_host) {
            for (i = 0; i < whole; i += width) {
                if (width == 8) {
                    stq_be_p(buf + i, address_space_ldq_be(as, gio, attrs,
                                                           NULL));
                } else {
                    stl_be_p(buf + i, address_space_ldl_be(as, gio, attrs,
                                                           NULL));
                }
            }
            if (up) {
                if (!dma_mem_rw(s, vaddr, buf, n, true)) {
                    return false;
                }
            } else {
                for (i = 0; i < n; i++) {
                    if (!dma_mem_rw(s, vaddr, buf + i, 1, true)) {
                        return false;
                    }
                    *vaddr -= 2;
                }
            }
        } else {
            memset(buf + n, 0, whole - n);
            if (up) {
                if (!dma_mem_rw(s, vaddr, buf, n, false)) {
                    return false;
                }
            } else {
                for (i = 0; i < n; i++) {
                    if (!dma_mem_rw(s, vaddr, buf + i, 1, false)) {
                        return false;
                    }
                    *vaddr -= 2;
                }
            }
            for (i = 0; i < whole; i += width) {
                if (width == 8) {
                    address_space_stq_be(as, gio, ldq_be_p(buf + i), attrs,
                                         NULL);
                } else {
                    address_space_stl_be(as, gio, ldl_be_p(buf + i), attrs,
                                         NULL);
                }
            }
        }
        done += n;
    }
    return true;
}

/* Fill: the GIO address register is the word to store */
static bool dma_fill_line(SGIMCState *s, uint32_t *vaddr, uint32_t count,
                          uint8_t *buf)
{
    bool up = (s->mode & DMA_MODE_DIR) || !(s->ctl & DMA_CTL_XLATE);
    uint32_t pattern = s->gio_adr & ~7;
    uint32_t i;

    count = ROUND_UP(count, 4);
    if (!up) {
        for (; count; count -= 4) {
            uint8_t word[4];

            stl_be_p(word, pattern);
            if (!dma_mem_rw(s, vaddr, word, 4, true)) {
                return false;
            }
            *vaddr -= 8;
        }
        return true;
    }
    for (i = 0; i < MIN(count, 4096); i += 4) {
        stl_be_p(buf + i, pattern);
    }
    while (count) {
        uint32_t n = MIN(count, 4096);

        if (!dma_mem_rw(s, vaddr, buf, n, true)) {
            return false;
        }
        count -= n;
    }
    return true;
}

/* The GIO64 slot's width, as the OS programmed it */
static int dma_gio_width(SGIMCState *s, uint32_t addr)
{
    int bit;

    switch (addr) {
    case 0x1f000000 ... 0x1f3fffff:
        bit = 1;
        break;
    case 0x1f400000 ... 0x1f5fffff:
        bit = 2;
        break;
    case 0x1f600000 ... 0x1f9fffff:
        bit = 3;
        break;
    default:
        return 8;
    }
    return s->gio64_arb & (1 << bit) ? 8 : 4;
}

static void dma_start(SGIMCState *s)
{
    uint8_t buf[4096 + 8];
    uint32_t lines = s->size >> 16;
    uint32_t line_width = s->size & 0xffff;
    uint32_t line_zoom = extract32(s->stride, 16, 10);
    int32_t stride = (int16_t)s->stride;
    uint32_t zoom = extract32(s->count, 16, 10);
    uint32_t count = s->count & 0xffff;
    bool fill = (s->mode & DMA_MODE_FILL) && (s->mode & DMA_MODE_TO_HOST);
    bool up = (s->mode & DMA_MODE_DIR) || (fill && !(s->ctl & DMA_CTL_XLATE));
    int width = dma_gio_width(s, s->gio_adr);
    uint32_t gio = s->gio_adr & -width;
    uint32_t vaddr = s->memadr;
    bool ok = true;

    trace_sgi_mc_dma(s->memadr, s->gio_adr, s->size, s->stride, s->count,
                     s->mode, s->ctl);
    /*
     * The transfer ends here and now, but the PROM wants to see it run:
     * the first read of the run register still says so.
     */
    s->run |= DMA_RUN_RUN;

    while (lines && ok) {
        lines--;
        while (zoom && ok) {
            zoom--;
            ok = fill ? dma_fill_line(s, &vaddr, count, buf)
                      : dma_line(s, &vaddr, count, gio, width, buf);
            count = line_width;
            if (ok && zoom) {
                vaddr += up ? -line_width : line_width;
            }
        }
        if (ok) {
            zoom = line_zoom;
            vaddr += stride;
        }
    }

    s->memadr = vaddr;
    s->size &= 0xffff;
    s->count = 0;
    if (ok) {
        s->cause |= DMA_CAUSE_COMPLETE;
        if (s->ctl & DMA_CTL_IE) {
            qemu_irq_raise(s->dma_irq);
        }
    }
    s->run |= s->cause & 0xf;
}

/* ---- registers ---- */

static uint64_t mc_read(void *opaque, hwaddr addr, unsigned size)
{
    SGIMCState *s = opaque;
    uint32_t off = addr & ~7;
    uint32_t val = 0;

    mc_update_counters(s);

    switch (off) {
    case REG_CPUCTRL0:
        val = s->cpuctrl0;
        break;
    case REG_CPUCTRL1:
        val = s->cpuctrl1;
        break;
    case REG_DOGC:
        val = s->dogc;
        break;
    case REG_SYSID:
        val = SYSID_VALUE;
        break;
    case REG_RPSS_DIVIDER:
        val = s->rpss_divider;
        break;
    case REG_EEROM:
        val = s->eerom & ~EEROM_FROM_EEPROM;
        if (eeprom93xx_read(s->eeprom)) {
            val |= EEROM_FROM_EEPROM;
        }
        break;
    case REG_CTRLD:
        val = s->ctrld;
        break;
    case REG_REF_CTR:
        val = s->ref_ctr;
        break;
    case REG_GIO64_ARB:
        val = s->gio64_arb;
        break;
    case REG_CPU_TIME:
        val = s->cpu_time;
        break;
    case REG_LB_TIME:
        val = s->lb_time;
        break;
    case REG_MEMCFG0:
        val = s->memcfg[0];
        break;
    case REG_MEMCFG1:
        val = s->memcfg[1];
        break;
    case REG_CPU_MEMACC:
        val = s->cpu_memacc;
        break;
    case REG_GIO_MEMACC:
        val = s->gio_memacc;
        break;
    case REG_CPU_ERROR_ADDR:
        val = s->cpu_error_addr;
        break;
    case REG_CPU_ERROR_STAT:
        val = s->cpu_error_stat;
        break;
    case REG_GIO_ERROR_ADDR:
        val = s->gio_error_addr;
        break;
    case REG_GIO_ERROR_STAT:
        val = s->gio_error_stat;
        break;
    case REG_SYS_SEMAPHORE:
        val = s->sys_semaphore;
        s->sys_semaphore = true;
        break;
    case REG_DMA_GIO_MASK:
        val = s->gio_mask;
        break;
    case REG_DMA_GIO_SUB:
        val = s->gio_sub;
        break;
    case REG_DMA_CAUSE:
        val = s->cause;
        break;
    case REG_DMA_CTL:
        val = s->ctl;
        break;
    case REG_DMA_TLB ... REG_DMA_TLB_END - 1:
        val = off & 8 ? s->tlb_lo[(off - REG_DMA_TLB) >> 4]
                      : s->tlb_hi[(off - REG_DMA_TLB) >> 4];
        break;
    case REG_RPSS_CTR:
        val = s->rpss_ctr;
        break;
    case REG_DMA_MEMADR:
        val = s->memadr;
        break;
    case REG_DMA_SIZE:
        val = s->size;
        break;
    case REG_DMA_STRIDE:
        val = s->stride;
        break;
    case REG_DMA_GIO_ADR:
        val = s->gio_adr;
        break;
    case REG_DMA_MODE:
        val = s->mode;
        break;
    case REG_DMA_COUNT:
        val = s->count;
        break;
    case REG_DMA_STDMA:
        val = s->stdma;
        break;
    case REG_DMA_RUN:
        val = s->run;
        s->run &= ~DMA_RUN_RUN;
        break;
    case REG_SEMAPHORE_0 ... REG_SEMAPHORE_END:
        if (!(off & 0xfff)) {
            int n = (off - REG_SEMAPHORE_0) >> 12;

            val = extract32(s->user_semaphores, n, 1);
            s->user_semaphores |= 1 << n;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sgi-mc: read of register 0x%x\n", off);
        break;
    }
    if (off != REG_RPSS_CTR) {
        trace_sgi_mc_read(off, val);
    }
    return val;
}

static void mc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    SGIMCState *s = opaque;
    uint32_t off = addr & ~7;
    uint32_t val = value;

    trace_sgi_mc_write(off, val);
    mc_update_counters(s);

    switch (off) {
    case REG_CPUCTRL0:
        s->cpuctrl0 = val;
        if (val & (CPUCTRL0_SIN | CPUCTRL0_WR | CPUCTRL0_CR)) {
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        }
        break;
    case REG_CPUCTRL1:
        s->cpuctrl1 = val;
        break;
    case REG_DOGC:
        s->dogc = 0;
        break;
    case REG_RPSS_DIVIDER:
        s->rpss_divider = val;
        break;
    case REG_EEROM:
        s->eerom = val;
        eeprom93xx_write(s->eeprom, !!(val & EEROM_CS), !!(val & EEROM_SCK),
                         !!(val & EEROM_TO_EEPROM));
        break;
    case REG_CTRLD:
        s->ctrld = val;
        break;
    case REG_REF_CTR:
        s->ref_ctr = val;
        break;
    case REG_GIO64_ARB:
        s->gio64_arb = val;
        break;
    case REG_CPU_TIME:
        s->cpu_time = val;
        break;
    case REG_LB_TIME:
        s->lb_time = val;
        break;
    case REG_MEMCFG0:
        s->memcfg[0] = val;
        mc_memcfg_changed(s);
        break;
    case REG_MEMCFG1:
        s->memcfg[1] = val;
        mc_memcfg_changed(s);
        break;
    case REG_CPU_MEMACC:
        s->cpu_memacc = val;
        break;
    case REG_GIO_MEMACC:
        s->gio_memacc = val;
        break;
    case REG_CPU_ERROR_ADDR:
        s->cpu_error_addr = val;
        break;
    case REG_CPU_ERROR_STAT:
        s->cpu_error_stat = 0;
        s->cpu_error_addr = 0;
        break;
    case REG_GIO_ERROR_ADDR:
        s->gio_error_addr = val;
        break;
    case REG_GIO_ERROR_STAT:
        s->gio_error_stat = 0;
        s->gio_error_addr = 0;
        break;
    case REG_SYS_SEMAPHORE:
        s->sys_semaphore = val & 1;
        break;
    case REG_DMA_GIO_MASK:
        s->gio_mask = val;
        break;
    case REG_DMA_GIO_SUB:
        s->gio_sub = val;
        break;
    case REG_DMA_CAUSE:
        s->cause = val;
        s->run = (s->run & ~0xf) | (val & 0xf);
        if (!val) {
            qemu_irq_lower(s->dma_irq);
        }
        break;
    case REG_DMA_CTL:
        s->ctl = val;
        break;
    case REG_DMA_TLB ... REG_DMA_TLB_END - 1:
        if (off & 8) {
            s->tlb_lo[(off - REG_DMA_TLB) >> 4] = val;
        } else {
            s->tlb_hi[(off - REG_DMA_TLB) >> 4] = val;
        }
        break;
    case REG_DMA_MEMADR:
        s->memadr = val;
        break;
    case REG_DMA_MEMADRD:
        /* with the defaults for the other registers */
        s->memadr = val;
        s->size = 1 << 16 | 0xc;
        s->stride = 1 << 16;
        s->count = 1 << 16 | 0xc;
        s->mode = DMA_MODE_FILL;
        break;
    case REG_DMA_SIZE:
        s->size = val;
        s->count = deposit32(s->count, 0, 16, val);
        break;
    case REG_DMA_STRIDE:
        s->stride = val;
        s->count = (s->count & 0xffff) | (val & 0x03ff0000);
        break;
    case REG_DMA_GIO_ADR:
        s->gio_adr = val;
        break;
    case REG_DMA_GIO_ADRS:
        s->gio_adr = val;
        dma_start(s);
        break;
    case REG_DMA_MODE:
        s->mode = val;
        break;
    case REG_DMA_COUNT:
        s->count = val;
        break;
    case REG_DMA_STDMA:
        s->stdma = val;
        if (val & 1) {
            dma_start(s);
        }
        break;
    case REG_DMA_MEMADRDS:
        s->memadr = val;
        dma_start(s);
        break;
    case REG_SYSID:
    case REG_RPSS_CTR:
    case REG_DMA_RUN:
        break;
    case REG_SEMAPHORE_0 ... REG_SEMAPHORE_END:
        if (!(off & 0xfff)) {
            s->user_semaphores = deposit32(s->user_semaphores,
                                           (off - REG_SEMAPHORE_0) >> 12, 1,
                                           val & 1);
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sgi-mc: write of register 0x%x = 0x%x\n",
                      off, val);
        break;
    }
}

static const MemoryRegionOps mc_ops = {
    .read = mc_read,
    .write = mc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* RAM space with no SIMM behind it reads 0 */
static uint64_t mc_noram_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void mc_noram_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
}

static const MemoryRegionOps mc_noram_ops = {
    .read = mc_noram_read,
    .write = mc_noram_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl.max_access_size = 8,
};

static void mc_reset_enter(Object *obj, ResetType type)
{
    SGIMCState *s = SGI_MC(obj);

    s->cpuctrl0 = 0x00100012;
    s->cpuctrl1 = 0xc;
    s->dogc = 0;
    s->rpss_divider = 3 << 8 | 9;
    s->eerom = 0;
    s->ctrld = 0xc30;
    s->ref_ctr = 0xc30;
    s->gio64_arb = 0x400;
    s->cpu_time = 0x100;
    s->lb_time = 0x200;
    s->memcfg[0] = 0;
    s->memcfg[1] = 0;
    s->cpu_memacc = 0x01454333;
    s->gio_memacc = 0x4333;
    s->cpu_error_addr = 0;
    s->cpu_error_stat = 0;
    s->gio_error_addr = 0;
    s->gio_error_stat = 0;
    s->rpss_ctr = 0;
    s->sys_semaphore = false;
    s->user_semaphores = 0;
    s->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->clock_acc = 0;
    s->rpss_acc = 0;
    s->gio_mask = 0;
    s->gio_sub = 0;
    s->cause = 0;
    s->ctl = 0;
    memset(s->tlb_hi, 0, sizeof(s->tlb_hi));
    memset(s->tlb_lo, 0, sizeof(s->tlb_lo));
    s->memadr = 0;
    s->size = 0;
    s->stride = 0;
    s->gio_adr = 0;
    s->mode = 0;
    s->count = 0;
    s->run = 0;
    s->stdma = 0;
}

static void mc_reset_hold(Object *obj, ResetType type)
{
    SGIMCState *s = SGI_MC(obj);

    mc_map_banks(s);
    qemu_irq_lower(s->dma_irq);
}

void sgi_mc_set_ram(DeviceState *dev, MemoryRegion *ram,
                    const uint32_t bank_mb[SGI_MC_BANKS])
{
    SGIMCState *s = SGI_MC(dev);
    uint64_t off = 0;
    int i;

    s->ram = ram;
    for (i = 0; i < SGI_MC_BANKS; i++) {
        s->bank[i].mb = bank_mb[i];
        s->bank[i].ram_offset = off;
        off += bank_mb[i] * MiB;
    }
}

static void mc_realize(DeviceState *dev, Error **errp)
{
    SGIMCState *s = SGI_MC(dev);
    MemoryRegion *sysmem = get_system_memory();
    uint16_t *data;
    int i;

    if (!s->ram) {
        error_setg(errp, "sgi-mc: no RAM");
        return;
    }
    memory_region_init_io(&s->lomem, OBJECT(s), &mc_noram_ops, s, "sgi.lomem",
                          LOMEM_SIZE);
    memory_region_add_subregion(sysmem, LOMEM_BASE, &s->lomem);
    memory_region_init_io(&s->himem, OBJECT(s), &mc_noram_ops, s, "sgi.himem",
                          HIMEM_SIZE);
    memory_region_add_subregion(sysmem, HIMEM_BASE, &s->himem);
    memory_region_init_alias(&s->low, OBJECT(s), "sgi.low", &s->lomem, 0,
                             LOW_ALIAS_SIZE);
    memory_region_add_subregion(sysmem, 0, &s->low);

    /* the CPU module's EEPROM, erased */
    s->eeprom = eeprom93xx_new(dev, EEPROM_WORDS);
    data = eeprom93xx_data(s->eeprom);
    for (i = 0; i < EEPROM_WORDS; i++) {
        data[i] = 0xffff;
    }
    /* the PROM and IRIX look here if Config says no secondary cache */
    if (!s->scache) {
        data[EEPROM_CACHSZ] = 0;
    }
}

static void mc_init(Object *obj)
{
    SGIMCState *s = SGI_MC(obj);

    memory_region_init_io(&s->mmio, obj, &mc_ops, s, "sgi-mc", MC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->dma_irq);
}

static int mc_post_load(void *opaque, int version_id)
{
    mc_map_banks(opaque);
    return 0;
}

static const VMStateDescription vmstate_mc = {
    .name = "sgi-mc",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cpuctrl0, SGIMCState),
        VMSTATE_UINT32(cpuctrl1, SGIMCState),
        VMSTATE_UINT32(dogc, SGIMCState),
        VMSTATE_UINT32(rpss_divider, SGIMCState),
        VMSTATE_UINT32(eerom, SGIMCState),
        VMSTATE_UINT32(ctrld, SGIMCState),
        VMSTATE_UINT32(ref_ctr, SGIMCState),
        VMSTATE_UINT32(gio64_arb, SGIMCState),
        VMSTATE_UINT32(cpu_time, SGIMCState),
        VMSTATE_UINT32(lb_time, SGIMCState),
        VMSTATE_UINT32_ARRAY(memcfg, SGIMCState, 2),
        VMSTATE_UINT32(cpu_memacc, SGIMCState),
        VMSTATE_UINT32(gio_memacc, SGIMCState),
        VMSTATE_UINT32(cpu_error_addr, SGIMCState),
        VMSTATE_UINT32(cpu_error_stat, SGIMCState),
        VMSTATE_UINT32(gio_error_addr, SGIMCState),
        VMSTATE_UINT32(gio_error_stat, SGIMCState),
        VMSTATE_UINT32(rpss_ctr, SGIMCState),
        VMSTATE_BOOL(sys_semaphore, SGIMCState),
        VMSTATE_UINT16(user_semaphores, SGIMCState),
        VMSTATE_INT64(last_ns, SGIMCState),
        VMSTATE_UINT64(clock_acc, SGIMCState),
        VMSTATE_UINT64(rpss_acc, SGIMCState),
        VMSTATE_UINT32(gio_mask, SGIMCState),
        VMSTATE_UINT32(gio_sub, SGIMCState),
        VMSTATE_UINT32(cause, SGIMCState),
        VMSTATE_UINT32(ctl, SGIMCState),
        VMSTATE_UINT32_ARRAY(tlb_hi, SGIMCState, 4),
        VMSTATE_UINT32_ARRAY(tlb_lo, SGIMCState, 4),
        VMSTATE_UINT32(memadr, SGIMCState),
        VMSTATE_UINT32(size, SGIMCState),
        VMSTATE_UINT32(stride, SGIMCState),
        VMSTATE_UINT32(gio_adr, SGIMCState),
        VMSTATE_UINT32(mode, SGIMCState),
        VMSTATE_UINT32(count, SGIMCState),
        VMSTATE_UINT32(run, SGIMCState),
        VMSTATE_UINT32(stdma, SGIMCState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property mc_properties[] = {
    /* does the CPU module have a secondary cache? */
    DEFINE_PROP_BOOL("scache", SGIMCState, scache, true),
};

static void mc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "SGI MC memory controller";
    dc->realize = mc_realize;
    dc->vmsd = &vmstate_mc;
    device_class_set_props(dc, mc_properties);
    dc->user_creatable = false;
    rc->phases.enter = mc_reset_enter;
    rc->phases.hold = mc_reset_hold;
}

static const TypeInfo mc_info = {
    .name = TYPE_SGI_MC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SGIMCState),
    .instance_init = mc_init,
    .class_init = mc_class_init,
};

static void mc_register_types(void)
{
    type_register_static(&mc_info);
}

type_init(mc_register_types)
