/*
 * NCR Tower 32/200
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A UNIX system of 1987: a 68020 behind two memory management chips of
 * NCR's own (the VMMU and the PMMU), up to two banks of RAM, a WD33C93 SCSI
 * controller, a Winchester and a floppy controller, two Z8530 with four
 * serial ports, an 8254 for the clock interrupt and an MSM6242 with the
 * time.  Three "ByteRouters", each with a uPD71071, do the DMA.  There is
 * no manual of the board here: all of this is from the installation tape of
 * NCR UNIX System V.3 1.01.00, which has the kernel, its headers and the
 * loader.
 *
 * Address map:
 *
 *   00000000-3fffffff  the paged space, for the user and the supervisor
 *   40000000           RAM, bank 0; bank 1 is at 40400000
 *   60000000           VMMU error register
 *   64000000           VMMU control register
 *   68000000           VMMU: forget the translation of one address
 *   70000000           PMMU; the kernel uses only the segment base
 *   80000000           the PROM, and its RAM with a battery at 80200000
 *   a0000000           the P-bus: control, cache parity, cache, status
 *   c0000000           ALM: status (read) and control (write)
 *   c8000000           MPCC, a communications processor: not there
 *   e0000000           8254
 *   e2000000           MSM6242
 *   e4000000           A/D converter
 *   e6000000, e8000000 I/O bus control 1 and 2
 *   f4000000           uPD71071 3
 *   f6000000           ByteRouter 3, WD33C93 at 10, Ethernet at 20
 *   f8000000           uPD71071 2
 *   fa000000           ByteRouter 2, Winchester at 10, floppy at 20,
 *                      printer at 30
 *   fc000000           uPD71071 1
 *   fe000000           ByteRouter 1, Z8530 at 10 and 14, their lines at 20
 *
 * The MMU: pages of 4 KB, a segment table with 256 entries for 4 MB each
 * and page tables with 1024 entries, all in RAM.  The VMMU sets the
 * modified and the accessed bit of a page table entry.  The protection is
 * for the user: the supervisor writes to its u area, which the user can
 * read.  Copy on write is for both.
 *
 * The PROM of the real machine (NCR's "SUS", the start-up subsystem) is not
 * needed: this file does what it did.  It starts the kernel of a tape, or
 * the ISL, the loader of a disk, and it serves the calls that the ISL and
 * the kernel make to the PROM.  Their entry points are in two tables: one at
 * the start of the RAM for the kernel (the "SIA") and one in the PROM's RAM
 * for the ISL.  Here each points to an instruction that the 68020 does not
 * have, followed by an RTS: tower32_prom_call() does the work.
 *
 * Not modelled: the drives of the Winchester controller (it answers that no
 * drive is ready), the floppy, the printer, Ethernet, the caches and the
 * parity check.
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "exec/target_page.h"
#include "exec/tb-flush.h"
#include "hw/char/escc.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/rtc/msm6242.h"
#include "hw/scsi/scsi.h"
#include "hw/scsi/wd33c93.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/m68k/cpu.h"
#include "trace.h"

#define TYPE_TOWER32_MACHINE MACHINE_TYPE_NAME("tower32")
OBJECT_DECLARE_SIMPLE_TYPE(Tower32State, TOWER32_MACHINE)

#define PAGE_BITS           12
#define RAM_BASE            0x40000000
#define RAM_BANK1           0x40400000
#define BANK_SIZE           (4 * MiB)

#define VMMU_ERROR          0x60000000
#define VMMU_CONTROL        0x64000000
#define VMMU_TBIS           0x68000000
#define PMMU_BASE           0x70000000
#define PROM_BASE           0x80000000
#define PROM_SIZE           (64 * KiB)
#define SRAM_BASE           0x80200000
#define SRAM_SIZE           (64 * KiB)
#define PBUS_BASE           0xa0000000
#define ALM_BASE            0xc0000000
#define PIT_BASE            0xe0000000
#define TOD_BASE            0xe2000000
#define ADC_BASE            0xe4000000
#define IOBUS1_BASE         0xe6000000
#define IOBUS2_BASE         0xe8000000
#define DMA3_BASE           0xf4000000
#define ROUTER3_BASE        0xf6000000
#define DMA2_BASE           0xf8000000
#define ROUTER2_BASE        0xfa000000
#define DMA1_BASE           0xfc000000
#define ROUTER1_BASE        0xfe000000
#define SCC_BASE            (ROUTER1_BASE + 0x10)

/* the VMMU's control register */
#define VMMU_CR_FLUSH       0x20000000

/* and its error register: why it refused an access */
#define VMMU_STE_INVALID    0x80000000
#define VMMU_STE_ABSENT     0x40000000
#define VMMU_PTE_INVALID    0x20000000
#define VMMU_PTE_ABSENT     0x10000000
#define VMMU_PRIVILEGE      0x08000000
#define VMMU_COPY_ON_WRITE  0x04000000

#define STE_VALID           0x80000000
#define STE_RESIDENT        0x40000000
#define STE_WRITE           0x20000000
#define STE_TABLE           0x0003ffff

#define PTE_VALID           0x80000000
#define PTE_RESIDENT        0x40000000
#define PTE_READ            0x20000000
#define PTE_WRITE           0x10000000
#define PTE_MODIFIED        0x08000000
#define PTE_ACCESSED        0x04000000
#define PTE_COPY_ON_WRITE   0x02000000
#define PTE_FRAME           0x0003ffff

/* the ALM control register */
#define CR_BUS_TIMEOUT      0x00800000
#define CR_LEDS             0x000f0000
#define CR_PROG_INTERRUPT   0x00001000
#define CR_USER_IO          0x00000800
#define CR_TICK_1MHZ        0x00000080
#define CR_TICK_ENABLE      0x00000040
#define CR_SWITCH_DISABLE   0x00000006
#define CR_POWER_ON         0x00000001

/* and the status register */
#define SR_BUS_TIMEOUT      0x80000000
#define SR_NO_BANK0         0x00800000
#define SR_BANK0_SHIFT      21
#define SR_NO_BANK1         0x00080000
#define SR_BANK1_SHIFT      17
#define SR_FPU              0x00008000
#define SR_NOT_PRESSED      0x00004000
#define SR_NOT_RELEASED     0x00001000
#define BANK_1M             1
#define BANK_2M             3
#define BANK_4M             2

#define IOBUS2_SCSI_RESET   0x10

/* a channel of a ByteRouter */
#define CH_ENABLE           0x80
#define CH_ACTIVE           0x40
#define CH_DONE             0x20
#define CH_AUTO             0x10
#define CH_TO_MEMORY        0x80    /* in the second byte */

/* the Winchester controller, a uPD7261: status and auxiliary commands */
#define HDC_NORMAL_END      0x40
#define HDC_AUX_CLEAR_END   0x08
#define HDC_AUX_RESET       0x01

/* the interrupts */
enum {
    IRQ_TOD,            /* level 1 */
    IRQ_PROGRAM,
    IRQ_SCSI,           /* level 3 */
    IRQ_WINCHESTER,
    IRQ_ROUTER1,        /* level 4 */
    IRQ_ROUTER2,
    IRQ_ROUTER3,
    IRQ_POWER,          /* level 5 */
    IRQ_SCC1,
    IRQ_SCC2,
    IRQ_CLOCK,          /* level 6 */
    IRQ_COUNT,
};

#define VECTOR_SPURIOUS     24

static const struct {
    uint8_t level, vector;
} tower32_irqs[IRQ_COUNT] = {
    [IRQ_TOD] = { 1, 72 },
    [IRQ_PROGRAM] = { 1, 75 },
    [IRQ_SCSI] = { 3, 89 },
    [IRQ_WINCHESTER] = { 3, 90 },
    [IRQ_ROUTER1] = { 4, 97 },
    [IRQ_ROUTER2] = { 4, 98 },
    [IRQ_ROUTER3] = { 4, 100 },
    [IRQ_POWER] = { 5, 104 },
    [IRQ_SCC1] = { 5, 0 },      /* the chips have their vectors */
    [IRQ_SCC2] = { 5, 0 },
    [IRQ_CLOCK] = { 6, 118 },
};

typedef struct Tower32Channel {
    uint8_t reg[4];
    uint32_t addr;
    uint32_t left;
    bool running;
} Tower32Channel;

typedef struct Tower32Router {
    Tower32Channel ch[4];
    uint8_t dma_channel;        /* the uPD71071's selected channel */
    uint8_t dma_mask;
    uint32_t dma_addr[4];
    uint8_t dma_mode[4];
} Tower32Router;

typedef struct Tower32Counter {
    uint8_t control;
    uint16_t reload;
    int64_t start;
    uint16_t latch;
    bool latched;
    bool read_high, write_high;
} Tower32Counter;

struct Tower32State {
    MachineState parent_obj;

    M68kCPU *cpu;
    ESCCState *scc[2];
    WD33C93State *scsi;

    MemoryRegion bank[2];
    MemoryRegion nothing;
    MemoryRegion vmmu;
    MemoryRegion pmmu;
    MemoryRegion prom;
    MemoryRegion sram;
    MemoryRegion pbus;
    MemoryRegion alm;
    MemoryRegion pit;
    MemoryRegion adc;
    MemoryRegion iobus[2];
    MemoryRegion dma[3];
    MemoryRegion router[3];
    MemoryRegion scsi_regs;
    MemoryRegion io2;
    MemoryRegion scc_lines;

    uint32_t segment_base;
    uint32_t vmmu_control;
    uint32_t vmmu_error;
    uint32_t alm_control;
    uint32_t bank_status;
    bool bus_timeout;
    uint8_t iobus_control[2];
    uint8_t lines;
    uint8_t hdc_status;

    Tower32Router routers[3];
    QEMUBH *scc_bh;

    Tower32Counter counter[3];
    QEMUTimer *tick;

    bool irq[IRQ_COUNT];
    bool switch_pressed;
    QEMUTimer *switch_timer;
    Notifier powerdown;

    /* the PROM */
    bool reboot;
    uint8_t reboot_record[26];
    uint8_t line_length;
    char *kernel_path;
};

/* -------- the MMU -------- */

static bool tower32_translate(void *opaque, vaddr va, MMUAccessType type,
                              bool super, bool debug, hwaddr *phys, int *prot,
                              int *lg_page_size)
{
    Tower32State *s = opaque;
    AddressSpace *as = &address_space_memory;
    uint32_t addr = va;
    bool store = type == MMU_DATA_STORE;
    uint32_t ste, pte, ste_addr, pte_addr, error = 0;

    *lg_page_size = PAGE_BITS;
    if (addr >= RAM_BASE) {
        if (super || (addr >= ALM_BASE && (s->alm_control & CR_USER_IO))) {
            *phys = addr;
            *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
            return true;
        }
        error = VMMU_STE_INVALID;
        goto refuse;
    }

    ste_addr = RAM_BASE | (s->segment_base & 0x3ffffc00) | (addr >> 22) << 2;
    ste = address_space_ldl_be(as, ste_addr, MEMTXATTRS_UNSPECIFIED, NULL);
    if (!(ste & STE_VALID)) {
        error = VMMU_STE_INVALID;
        goto refuse;
    }
    if (!(ste & STE_RESIDENT)) {
        error = VMMU_STE_ABSENT;
        goto refuse;
    }
    pte_addr = RAM_BASE | (ste & STE_TABLE) << PAGE_BITS |
               extract32(addr, 12, 10) << 2;
    pte = address_space_ldl_be(as, pte_addr, MEMTXATTRS_UNSPECIFIED, NULL);
    if (!(pte & PTE_VALID)) {
        error = VMMU_PTE_INVALID;
        goto refuse;
    }
    if (!(pte & PTE_RESIDENT)) {
        error = VMMU_PTE_ABSENT;
        goto refuse;
    }
    if (store && (pte & PTE_COPY_ON_WRITE)) {
        error = VMMU_COPY_ON_WRITE;
        goto refuse;
    }
    if (!super && (!(pte & PTE_READ) ||
                   (store && !((pte & PTE_WRITE) && (ste & STE_WRITE))))) {
        error = VMMU_PRIVILEGE;
        goto refuse;
    }

    if (!debug) {
        uint32_t new = pte | PTE_ACCESSED | (store ? PTE_MODIFIED : 0);

        if (new != pte) {
            address_space_stl_be(as, pte_addr, new, MEMTXATTRS_UNSPECIFIED,
                                 NULL);
            pte = new;
        }
    }
    *phys = RAM_BASE | (pte & PTE_FRAME) << PAGE_BITS | (addr & 0xfff);
    *prot = PAGE_READ | PAGE_EXEC;
    /* the first write to a page comes back here, to set the modified bit */
    if ((pte & PTE_MODIFIED) && !(pte & PTE_COPY_ON_WRITE) &&
        (super || ((pte & PTE_WRITE) && (ste & STE_WRITE)))) {
        *prot |= PAGE_WRITE;
    }
    return true;

refuse:
    if (!debug) {
        s->vmmu_error = error;
        trace_tower32_refuse(addr, store, super, error);
    }
    return false;
}

static uint64_t tower32_vmmu_read(void *opaque, hwaddr addr, unsigned size)
{
    Tower32State *s = opaque;

    switch (addr + VMMU_ERROR) {
    case VMMU_ERROR:
        return s->vmmu_error;
    case VMMU_CONTROL:
        return s->vmmu_control;
    }
    return 0;
}

static void tower32_vmmu_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    Tower32State *s = opaque;

    switch (addr + VMMU_ERROR) {
    case VMMU_CONTROL:
        s->vmmu_control = val;
        if (val & VMMU_CR_FLUSH) {
            tlb_flush(CPU(s->cpu));
        }
        break;
    case VMMU_TBIS:
        /* the address comes shifted by two bits */
        tlb_flush_page(CPU(s->cpu), (val >> 2) & 0x3ffff000);
        break;
    }
}

static const MemoryRegionOps tower32_vmmu_ops = {
    .read = tower32_vmmu_read,
    .write = tower32_vmmu_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t tower32_pmmu_read(void *opaque, hwaddr addr, unsigned size)
{
    Tower32State *s = opaque;

    if (addr == 0xf100) {
        return s->segment_base;
    }
    qemu_log_mask(LOG_UNIMP, "tower32: PMMU read at 0x%05x\n",
                  (unsigned)addr);
    return 0;
}

static void tower32_pmmu_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    Tower32State *s = opaque;

    if (addr == 0xe000) {
        s->segment_base = val;
        tlb_flush(CPU(s->cpu));
        return;
    }
    qemu_log_mask(LOG_UNIMP, "tower32: PMMU write 0x%08x at 0x%05x\n",
                  (unsigned)val, (unsigned)addr);
}

static const MemoryRegionOps tower32_pmmu_ops = {
    .read = tower32_pmmu_read,
    .write = tower32_pmmu_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* -------- the interrupts -------- */

static void tower32_update_irq(Tower32State *s)
{
    int level = 0;

    for (int i = 0; i < IRQ_COUNT; i++) {
        if (s->irq[i]) {
            level = tower32_irqs[i].level;
        }
    }
    m68k_set_irq_level(s->cpu, level, VECTOR_SPURIOUS);
}

static void tower32_set_irq(void *opaque, int n, int level)
{
    Tower32State *s = opaque;

    if (s->irq[n] != !!level) {
        trace_tower32_irq(n, level);
        s->irq[n] = level;
        tower32_update_irq(s);
    }
}

static int tower32_iack(void *opaque, int level)
{
    Tower32State *s = opaque;

    for (int i = 0; i < IRQ_COUNT; i++) {
        if (s->irq[i] && tower32_irqs[i].level == level) {
            if (i == IRQ_SCC1 || i == IRQ_SCC2) {
                return escc_iack(s->scc[i - IRQ_SCC1]);
            }
            return tower32_irqs[i].vector;
        }
    }
    return VECTOR_SPURIOUS;
}

/* Each chip has two lines, one per channel */
static void tower32_set_scc(void *opaque, int n, int level)
{
    Tower32State *s = opaque;

    s->lines = deposit32(s->lines, n, 1, !!level);
    tower32_set_irq(s, IRQ_SCC1 + n / 2, extract32(s->lines, n & 2, 2));
}

/* -------- the ByteRouters -------- */

static void tower32_router_irq(Tower32State *s, int n)
{
    bool done = false;

    for (int i = 0; i < 4; i++) {
        done |= s->routers[n].ch[i].reg[0] & CH_DONE;
    }
    tower32_set_irq(s, IRQ_ROUTER1 + n, done);
}

/* Move bytes between a device and the memory; returns how many */
static int tower32_dma(Tower32State *s, int router, int channel, uint8_t *buf,
                       int len, bool to_memory)
{
    Tower32Channel *ch = &s->routers[router].ch[channel];

    if (!ch->running || !!(ch->reg[1] & CH_TO_MEMORY) != to_memory) {
        return 0;
    }
    len = MIN(len, ch->left);
    address_space_rw(&address_space_memory, ch->addr, MEMTXATTRS_UNSPECIFIED,
                     buf, len, to_memory);
    ch->addr += len;
    ch->left -= len;
    if (!ch->left) {
        trace_tower32_dma_done(router + 1, channel);
        ch->running = false;
        ch->reg[0] = (ch->reg[0] & ~(CH_ACTIVE | CH_ENABLE | CH_AUTO)) |
                     CH_DONE;
        tower32_router_irq(s, router);
    }
    return len;
}

/*
 * SCSI has two channels: while one interrupts, the other goes on.  The
 * driver starts each when the other is done.
 */
static int tower32_scsi_dma(void *opaque, uint8_t *buf, int len, bool to_mem)
{
    Tower32State *s = opaque;
    int channel = s->routers[2].ch[0].running ? 0 : 1;

    return tower32_dma(s, 2, channel, buf, len, to_mem);
}

/* The Z8530 take all that the program has for them at once */
static void tower32_scc_transmit(void *opaque)
{
    Tower32State *s = opaque;

    for (int i = 0; i < 4; i++) {
        uint8_t byte;

        while (tower32_dma(s, 0, i, &byte, 1, false)) {
            address_space_stb(&address_space_memory, SCC_BASE + 2 * i + 1,
                              byte, MEMTXATTRS_UNSPECIFIED, NULL);
        }
    }
}

static void tower32_channel_start(Tower32State *s, int router, int channel)
{
    Tower32Router *r = &s->routers[router];
    Tower32Channel *ch = &r->ch[channel];

    ch->left = (ch->reg[1] & 3) << 16 | ch->reg[2] << 8 | ch->reg[3];
    ch->addr = RAM_BASE | (r->dma_addr[channel] << 2 & 0x3fffffff) |
               extract32(ch->reg[1], 2, 2);
    ch->running = true;
    ch->reg[0] |= CH_ACTIVE;
    trace_tower32_dma(router + 1, channel, ch->addr, ch->left,
                      !!(ch->reg[1] & CH_TO_MEMORY));
    if (router == 0) {
        if (ch->reg[1] & CH_TO_MEMORY) {
            qemu_log_mask(LOG_UNIMP, "tower32: DMA from a serial port\n");
        }
        qemu_bh_schedule(s->scc_bh);
    } else if (router == 2 && channel < 2) {
        wd33c93_dma_kick(s->scsi);
    } else {
        qemu_log_mask(LOG_UNIMP, "tower32: DMA with ByteRouter %d channel "
                      "%d\n", router + 1, channel);
    }
}

static uint64_t tower32_router_read(void *opaque, int n, hwaddr addr)
{
    Tower32State *s = opaque;

    return s->routers[n].ch[addr >> 2].reg[addr & 3];
}

static void tower32_router_write(void *opaque, int n, hwaddr addr,
                                 uint64_t val)
{
    Tower32State *s = opaque;
    int channel = addr >> 2;
    Tower32Channel *ch = &s->routers[n].ch[channel];

    if (addr & 3) {
        ch->reg[addr & 3] = val;
        return;
    }
    ch->running = false;
    ch->reg[0] = val & (CH_ENABLE | CH_AUTO);
    tower32_router_irq(s, n);
    if (ch->reg[0]) {
        tower32_channel_start(s, n, channel);
    }
}

static uint64_t tower32_upd71071_read(void *opaque, int n, hwaddr addr)
{
    Tower32State *s = opaque;
    Tower32Router *r = &s->routers[n];

    switch (addr) {
    case 0x1:
        return 1 << r->dma_channel;
    case 0x4 ... 0x7:
        return r->dma_addr[r->dma_channel] >> 8 * (addr - 4);
    case 0xa:
        return r->dma_mode[r->dma_channel];
    case 0xf:
        return r->dma_mask;
    }
    return 0;
}

static void tower32_upd71071_write(void *opaque, int n, hwaddr addr,
                                   uint64_t val)
{
    Tower32State *s = opaque;
    Tower32Router *r = &s->routers[n];

    switch (addr) {
    case 0x1:
        r->dma_channel = val & 3;
        break;
    case 0x4 ... 0x7:
        r->dma_addr[r->dma_channel] =
            deposit32(r->dma_addr[r->dma_channel], 8 * (addr - 4), 8, val);
        break;
    case 0xa:
        r->dma_mode[r->dma_channel] = val;
        break;
    case 0xf:
        r->dma_mask = val & 0x0f;
        break;
    }
}

#define ROUTER_OPS(n)                                                       \
static uint64_t router##n##_read(void *opaque, hwaddr addr, unsigned size)  \
{                                                                           \
    return tower32_router_read(opaque, n, addr);                            \
}                                                                           \
static void router##n##_write(void *opaque, hwaddr addr, uint64_t val,      \
                              unsigned size)                                \
{                                                                           \
    tower32_router_write(opaque, n, addr, val);                             \
}                                                                           \
static uint64_t upd71071_##n##_read(void *opaque, hwaddr addr,              \
                                    unsigned size)                          \
{                                                                           \
    return tower32_upd71071_read(opaque, n, addr);                          \
}                                                                           \
static void upd71071_##n##_write(void *opaque, hwaddr addr, uint64_t val,   \
                                 unsigned size)                             \
{                                                                           \
    tower32_upd71071_write(opaque, n, addr, val);                           \
}

ROUTER_OPS(0)
ROUTER_OPS(1)
ROUTER_OPS(2)

#define BYTE_OPS(r, w) {                                                    \
    .read = r,                                                              \
    .write = w,                                                             \
    .endianness = DEVICE_BIG_ENDIAN,                                        \
    .impl = { .min_access_size = 1, .max_access_size = 1 },                 \
}

static const MemoryRegionOps tower32_router_ops[3] = {
    BYTE_OPS(router0_read, router0_write),
    BYTE_OPS(router1_read, router1_write),
    BYTE_OPS(router2_read, router2_write),
};

static const MemoryRegionOps tower32_upd71071_ops[3] = {
    BYTE_OPS(upd71071_0_read, upd71071_0_write),
    BYTE_OPS(upd71071_1_read, upd71071_1_write),
    BYTE_OPS(upd71071_2_read, upd71071_2_write),
};

/* -------- the 8254, with counter 2 for the clock interrupt -------- */

static uint16_t tower32_count(Tower32Counter *c)
{
    int64_t gone = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - c->start) /
                   SCALE_US;
    uint32_t reload = c->reload ?: 0x10000;

    return reload - gone % reload;
}

static void tower32_arm_tick(Tower32State *s)
{
    Tower32Counter *c = &s->counter[2];
    int64_t period = (int64_t)(c->reload ?: 0x10000) * SCALE_US;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->alm_control & CR_TICK_ENABLE) {
        timer_mod(s->tick, now + period - (now - c->start) % period);
    } else {
        timer_del(s->tick);
    }
}

static void tower32_tick(void *opaque)
{
    Tower32State *s = opaque;

    tower32_set_irq(s, IRQ_CLOCK, 1);
    tower32_arm_tick(s);
}

static uint64_t tower32_pit_read(void *opaque, hwaddr addr, unsigned size)
{
    Tower32State *s = opaque;
    Tower32Counter *c;
    uint16_t val;
    int rw;

    if (addr == 3) {
        return 0xff;
    }
    c = &s->counter[addr];
    val = c->latched ? c->latch : tower32_count(c);
    rw = extract32(c->control, 4, 2);
    if (rw != 3) {
        c->latched = false;
        return rw == 2 ? val >> 8 : val & 0xff;
    }
    c->read_high = !c->read_high;
    if (c->read_high) {
        return val & 0xff;
    }
    c->latched = false;
    return val >> 8;
}

static void tower32_pit_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Tower32State *s = opaque;
    Tower32Counter *c;
    int rw;

    if (addr == 3) {
        if (extract32(val, 6, 2) == 3) {
            return;             /* the read-back command */
        }
        c = &s->counter[extract32(val, 6, 2)];
        if (!extract32(val, 4, 2)) {
            if (!c->latched) {
                c->latch = tower32_count(c);
                c->latched = true;
                c->read_high = false;
            }
            return;
        }
        c->control = val;
        c->latched = c->read_high = c->write_high = false;
        return;
    }
    c = &s->counter[addr];
    rw = extract32(c->control, 4, 2);
    if (rw == 3) {
        c->reload = c->write_high ? deposit32(c->reload, 8, 8, val) : val;
        c->write_high = !c->write_high;
        if (c->write_high) {
            return;
        }
    } else {
        c->reload = rw == 2 ? val << 8 : val;
    }
    c->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (addr == 2) {
        tower32_arm_tick(s);
    }
}

static const MemoryRegionOps tower32_pit_ops =
    BYTE_OPS(tower32_pit_read, tower32_pit_write);

/* -------- the ALM, the board's own registers -------- */

static uint64_t tower32_alm_read(void *opaque, hwaddr addr, unsigned size)
{
    Tower32State *s = opaque;

    return s->bank_status | (s->bus_timeout ? SR_BUS_TIMEOUT : 0) | SR_FPU |
           (s->switch_pressed ? SR_NOT_RELEASED : SR_NOT_PRESSED);
}

static void tower32_alm_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Tower32State *s = opaque;
    uint32_t changed = s->alm_control ^ val;

    s->alm_control = val;
    if (!(val & CR_BUS_TIMEOUT)) {
        s->bus_timeout = false;
    }
    if (!(val & CR_TICK_ENABLE)) {
        tower32_set_irq(s, IRQ_CLOCK, 0);
    }
    if (changed & CR_TICK_ENABLE) {
        tower32_arm_tick(s);
    }
    if (val & CR_SWITCH_DISABLE) {
        tower32_set_irq(s, IRQ_POWER, 0);
    }
    if (changed & CR_LEDS) {
        trace_tower32_leds(extract32(val, 16, 4));
    }
    if (changed & CR_USER_IO) {
        tlb_flush(CPU(s->cpu));
    }
    tower32_set_irq(s, IRQ_PROGRAM, !!(val & CR_PROG_INTERRUPT));
    if ((changed & CR_POWER_ON) && !(val & CR_POWER_ON)) {
        /*
         * The power goes away.  When the program has set the counter for it
         * (at a slower pace than the clock's), it comes back on its own.
         */
        if ((val & CR_TICK_ENABLE) && !(val & CR_TICK_1MHZ)) {
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        } else {
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        }
    }
}

static const MemoryRegionOps tower32_alm_ops = {
    .read = tower32_alm_read,
    .write = tower32_alm_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* The power switch interrupts when it is pressed and when it is released */
static void tower32_powerdown(Notifier *n, void *opaque)
{
    Tower32State *s = container_of(n, Tower32State, powerdown);

    s->switch_pressed = true;
    tower32_set_irq(s, IRQ_POWER, 1);
    timer_mod(s->switch_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 500);
}

static void tower32_switch_released(void *opaque)
{
    Tower32State *s = opaque;

    s->switch_pressed = false;
    tower32_set_irq(s, IRQ_POWER, 1);
}

static uint64_t tower32_iobus1_read(void *opaque, hwaddr addr, unsigned size)
{
    return TOWER32_MACHINE(opaque)->iobus_control[0];
}

static void tower32_iobus1_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    TOWER32_MACHINE(opaque)->iobus_control[0] = val;
}

static uint64_t tower32_iobus2_read(void *opaque, hwaddr addr, unsigned size)
{
    return TOWER32_MACHINE(opaque)->iobus_control[1];
}

static void tower32_iobus2_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    Tower32State *s = opaque;

    s->iobus_control[1] = val;
    wd33c93_set_reset(s->scsi, val & IOBUS2_SCSI_RESET);
}

static const MemoryRegionOps tower32_iobus_ops[2] = {
    BYTE_OPS(tower32_iobus1_read, tower32_iobus1_write),
    BYTE_OPS(tower32_iobus2_read, tower32_iobus2_write),
};

/* The P-bus, the A/D converter and the lines of the serial ports: nothing */
static uint64_t tower32_zero_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void tower32_zero_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
}

static const MemoryRegionOps tower32_zero_ops = {
    .read = tower32_zero_read,
    .write = tower32_zero_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* No answer on the bus: a watchdog ends the cycle with a bus error */
static MemTxResult tower32_nothing_read(void *opaque, hwaddr addr,
                                        uint64_t *data, unsigned size,
                                        MemTxAttrs attrs)
{
    Tower32State *s = opaque;

    *data = 0;
    if (!attrs.debug) {
        trace_tower32_bus_timeout(addr, false);
        s->bus_timeout = true;
    }
    return MEMTX_DECODE_ERROR;
}

static MemTxResult tower32_nothing_write(void *opaque, hwaddr addr,
                                         uint64_t data, unsigned size,
                                         MemTxAttrs attrs)
{
    Tower32State *s = opaque;

    trace_tower32_bus_timeout(addr, true);
    s->bus_timeout = true;
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps tower32_nothing_ops = {
    .read_with_attrs = tower32_nothing_read,
    .write_with_attrs = tower32_nothing_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* -------- SCSI, Winchester, floppy, printer -------- */

static uint64_t tower32_scsi_read(void *opaque, hwaddr addr, unsigned size)
{
    return wd33c93_read(TOWER32_MACHINE(opaque)->scsi, addr);
}

static void tower32_scsi_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    wd33c93_write(TOWER32_MACHINE(opaque)->scsi, addr, val);
}

static const MemoryRegionOps tower32_scsi_ops =
    BYTE_OPS(tower32_scsi_read, tower32_scsi_write);

static uint64_t tower32_io2_read(void *opaque, hwaddr addr, unsigned size)
{
    Tower32State *s = opaque;

    switch (addr) {
    case 0x0:
        return 0;               /* the state of a drive: not ready */
    case 0x1:
        return s->hdc_status;
    default:
        qemu_log_mask(LOG_UNIMP, "tower32: read of floppy or printer "
                      "register 0x%02x\n", (unsigned)addr + 0x10);
        return 0;
    }
}

static void tower32_io2_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    Tower32State *s = opaque;

    switch (addr) {
    case 0x0:
        break;
    case 0x1:
        if (val & 0xf0) {
            s->hdc_status = HDC_NORMAL_END;
        } else if (val & (HDC_AUX_CLEAR_END | HDC_AUX_RESET)) {
            s->hdc_status = 0;
        }
        tower32_set_irq(s, IRQ_WINCHESTER, !!s->hdc_status);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "tower32: write 0x%02x to floppy or "
                      "printer register 0x%02x\n", (unsigned)val,
                      (unsigned)addr + 0x10);
        break;
    }
}

static const MemoryRegionOps tower32_io2_ops =
    BYTE_OPS(tower32_io2_read, tower32_io2_write);

/* -------- the PROM -------- */

/* what the PROM and the kernel share, at the start of the RAM */
#define SIA(offset)             (RAM_BASE + (offset))
#define SIA_WARM                SIA(0x000)
#define SIA_TOD_VALID           SIA(0x008)
#define SIA_MEMORY_MAP          SIA(0x00a)
#define SIA_BOOT_DEVICE         SIA(0x08a)
#define SIA_CONSOLE             SIA(0x08e)
#define SIA_CONSOLE_BAUD        SIA(0x0a2)
#define SIA_BOOT_FILE           SIA(0x0a4)
#define SIA_REBOOT_RECORD       SIA(0x0be)
#define SIA_ERROR_LOGGER        SIA(0x0d8)
#define SIA_DISK_DRIVER         SIA(0x0dc)
#define SIA_TTY_DRIVER          SIA(0x0e0)
#define SIA_ERROR_LOG_BUILD     SIA(0x0e4)
#define SIA_OS_LOAD             SIA(0x0e8)
#define SIA_REBOOT              SIA(0x0ec)
#define SIA_FLAG                SIA(0x0f6)
#define SIA_WRITE_ERROR_LOG     SIA(0x26e)
#define SIA_PRINTF              SIA(0x272)
#define SIA_READ_ERROR_LOG      SIA(0x276)
#define SIA_MONITOR             SIA(0x6ae)
#define SIA_DEVICE_TABLE        SIA(0x6be)
#define SIA_STATUS              SIA(0x7d4)
#define SIA_VERSION             SIA(0x7dc)
#define SIA_DUMP                SIA(0x89e)
#define SIA_SIZE                0x3000

#define FLAG_FPU                0x0001
#define FIRST_FRAME             3       /* after the SIA */
#define MAP_ENTRIES             8

/* what the PROM and the ISL share, in the PROM's RAM */
#define SRAM_VECTORS            0x8020a000
#define SRAM_BANK0              0x8020a40e
#define SRAM_ERROR_LOGGER       0x8020a4a4
#define SRAM_DISK_DRIVER        0x8020a4a8
#define SRAM_TTY_DRIVER         0x8020a4ac
#define SRAM_ERROR_LOG_BUILD    0x8020a4b4
#define SRAM_SIA                0x8020a4ba
#define SRAM_FAULT              0x8020a4be
/* the error log: a ring of records, and how many went in and out */
#define SRAM_LOG                0x80208000
#define SRAM_LOG_IN             0x80209ff8
#define SRAM_LOG_OUT            0x80209ffc
#define LOG_RECORDS             31
#define LOG_RECORD_SIZE         256
#define SRAM_DEVICE             0x8020c000
#define SRAM_REBOOT             0x8020c040
#define SRAM_BOOT_BLOCK         0x8020c200
#define PROM_STACK              0x80210000

/*
 * The release of the PROM.  Up to 0x20 the serial ports' lines are the
 * other way round, from 0x57 there is a dump of the memory at a crash, and
 * NCR's installation wants more than 100.
 */
#define PROM_VERSION            0x100

#define SECTOR                  512
#define BOOT_ISL_BLOCK          0x14
#define BOOT_ISL_COUNT          0x18
#define BOOT_ISL_ENTRY          0x1a
#define BOOT_ISL_ADDRESS        0x1e
#define BOOT_MAGIC              0x50
#define BOOT_MAGIC_VALUE        0x55aa66cc

#define DISK_ID                 0
#define TAPE_ID                 3

enum {
    CALL_BOOT,
    CALL_ISL_DONE,
    CALL_ANY_KEY,
    CALL_NOTHING,
    CALL_DISK,
    CALL_CONSOLE,
    CALL_GET_CHAR,
    CALL_READ_LINE,
    CALL_OS_LOAD,
    CALL_REBOOT,
    CALL_WRITE_LOG,
    CALL_READ_LOG,
    CALL_DUMP,
    CALL_COUNT,
};

#define CALL_ENTRY(n)           (PROM_BASE + 0x400 + 32 * (n))

/* what the ISL is to do */
enum {
    ISL_UNIX,
    ISL_INSTALL,
    ISL_PATH,
    ISL_ASK,
};

static void tower32_poke8(uint32_t addr, uint8_t val)
{
    address_space_stb(&address_space_memory, addr, val,
                      MEMTXATTRS_UNSPECIFIED, NULL);
}

static void tower32_poke16(uint32_t addr, uint16_t val)
{
    address_space_stw_be(&address_space_memory, addr, val,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

static void tower32_poke32(uint32_t addr, uint32_t val)
{
    address_space_stl_be(&address_space_memory, addr, val,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

static void tower32_poke(uint32_t addr, const void *buf, uint32_t len)
{
    address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                        buf, len);
}

static void tower32_peek(uint32_t addr, void *buf, uint32_t len)
{
    address_space_read(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                       buf, len);
}

static void G_GNUC_PRINTF(1, 2) tower32_say(const char *fmt, ...)
{
    g_autofree char *text = NULL;
    va_list ap;

    va_start(ap, fmt);
    text = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    for (char *p = text; *p; p++) {
        tower32_poke8(SCC_BASE + 1, *p);
    }
}

static int tower32_getc(void)
{
    uint8_t c;

    tower32_peek(SCC_BASE + 1, &c, 1);
    return c & 0x7f;
}

/* The console: port 0, 9600 baud, 8 bits */
static void tower32_setup_console(void)
{
    static const uint8_t setup[][2] = {
        { 4, 0x44 }, { 3, 0xc1 }, { 5, 0xea }, { 9, 0 }, { 10, 0 },
        { 11, 0x50 }, { 12, 0x0e }, { 13, 0 }, { 14, 0x01 }, { 1, 0 },
    };

    for (int i = 0; i < ARRAY_SIZE(setup); i++) {
        tower32_poke8(SCC_BASE, setup[i][0]);
        tower32_poke8(SCC_BASE, setup[i][1]);
    }
}

static SCSIDevice *tower32_scsi_device(Tower32State *s, int id,
                                       const char *type)
{
    SCSIDevice *dev = scsi_device_find(&s->scsi->bus, 0, id, 0);

    if (!dev || dev->id != id || !dev->conf.blk ||
        !!object_dynamic_cast(OBJECT(dev), "scsi-tape") !=
        !strcmp(type, "tape")) {
        return NULL;
    }
    return dev;
}

/* The disk with a name such as "sd00" */
static SCSIDevice *tower32_disk(Tower32State *s, const char *name)
{
    if (strncmp(name, "sd0", 3) || name[3] < '0' || name[3] > '6') {
        return NULL;
    }
    return tower32_scsi_device(s, name[3] - '0', "disk");
}

static bool tower32_read_boot_block(Tower32State *s, const char *name,
                                    uint8_t *block)
{
    SCSIDevice *dev = tower32_disk(s, name);

    return dev && blk_pread(dev->conf.blk, 0, SECTOR, block, 0) >= 0 &&
           ldl_be_p(block + BOOT_MAGIC) == BOOT_MAGIC_VALUE;
}

/*
 * Read the next file of a tape image: records with their length before and
 * after them, and a length of zero as the filemark.
 */
static GByteArray *tower32_read_tape_file(BlockBackend *blk, int64_t *pos,
                                          uint32_t max)
{
    GByteArray *file = g_byte_array_new();

    for (;;) {
        uint32_t len, old = file->len;

        if (blk_pread(blk, *pos, 4, &len, 0) < 0) {
            break;
        }
        len = le32_to_cpu(len);
        if (!len) {
            *pos += 4;
            return file;
        }
        if (len > max || file->len + len > max) {
            break;
        }
        g_byte_array_set_size(file, old + len);
        if (blk_pread(blk, *pos + 4, len, file->data + old, 0) < 0) {
            break;
        }
        *pos += 8 + ROUND_UP(len, 2);
    }
    g_byte_array_unref(file);
    return NULL;
}

static void tower32_setup_memory(Tower32State *s, const char *device,
                                 const char *file)
{
    MachineState *machine = MACHINE(s);
    g_autofree uint8_t *zero = g_malloc0(SIA_SIZE);
    uint32_t frames0 = memory_region_size(&s->bank[0]) >> PAGE_BITS;
    uint32_t frames1 = (machine->ram_size >> PAGE_BITS) - frames0;
    uint32_t map = SIA_MEMORY_MAP + 8;
    uint32_t table = SIA_DEVICE_TABLE;
    int left = MAP_ENTRIES - 2;

    tower32_poke(RAM_BASE, zero, SIA_SIZE);
    tower32_poke16(SIA_TOD_VALID, 1);
    if (frames0 << PAGE_BITS == BANK_SIZE) {
        /* the banks are one piece */
        frames0 += frames1;
        frames1 = 0;
    }
    tower32_poke32(map, frames0 - FIRST_FRAME);
    tower32_poke32(map + 4, FIRST_FRAME);
    left--;
    if (frames1) {
        tower32_poke32(map + 8, frames1);
        tower32_poke32(map + 12, (RAM_BANK1 - RAM_BASE) >> PAGE_BITS);
        left--;
    }
    tower32_poke32(SIA_MEMORY_MAP, left);

    tower32_poke(SIA_BOOT_DEVICE, device, 4);
    tower32_poke(SIA_CONSOLE, "zt00", 4);
    tower32_poke16(SIA_CONSOLE_BAUD, 0x9600);
    tower32_poke(SIA_BOOT_FILE, file, MIN(strlen(file), 25));
    tower32_poke32(SIA_ERROR_LOGGER, CALL_ENTRY(CALL_NOTHING));
    tower32_poke32(SIA_DISK_DRIVER, CALL_ENTRY(CALL_DISK));
    tower32_poke32(SIA_TTY_DRIVER, CALL_ENTRY(CALL_CONSOLE));
    tower32_poke32(SIA_ERROR_LOG_BUILD, CALL_ENTRY(CALL_NOTHING));
    tower32_poke32(SIA_OS_LOAD, CALL_ENTRY(CALL_OS_LOAD));
    tower32_poke32(SIA_REBOOT, CALL_ENTRY(CALL_REBOOT));
    tower32_poke16(SIA_FLAG, FLAG_FPU);
    tower32_poke32(SIA_STATUS, s->bank_status | SR_FPU);
    tower32_poke32(SIA_WRITE_ERROR_LOG, CALL_ENTRY(CALL_WRITE_LOG));
    tower32_poke32(SIA_PRINTF, CALL_ENTRY(CALL_NOTHING));
    tower32_poke32(SIA_READ_ERROR_LOG, CALL_ENTRY(CALL_READ_LOG));
    tower32_poke32(SIA_MONITOR, CALL_ENTRY(CALL_DUMP));
    tower32_poke32(SIA_VERSION, PROM_VERSION);
    tower32_poke32(SIA_DUMP, CALL_ENTRY(CALL_DUMP));

    /* the names of the drives, and an end mark */
    for (int id = 0; id < 7; id++) {
        char name[5];

        if (tower32_scsi_device(s, id, "disk")) {
            snprintf(name, sizeof(name), "sd0%d", id);
        } else if (tower32_scsi_device(s, id, "tape")) {
            snprintf(name, sizeof(name), "st0%d", id);
        } else {
            continue;
        }
        tower32_poke(table, name, 4);
        table += 4;
    }
    tower32_poke32(table, 0xffffffff);

    for (int i = 0; i < 256; i++) {
        tower32_poke32(SRAM_VECTORS + 4 * i, CALL_ENTRY(CALL_DUMP));
    }
    tower32_poke32(SRAM_BANK0,
                   memory_region_size(&s->bank[0]) >> PAGE_BITS);
    tower32_poke32(SRAM_BANK0 + 4, 0);
    tower32_poke32(SRAM_ERROR_LOGGER, CALL_ENTRY(CALL_NOTHING));
    tower32_poke32(SRAM_DISK_DRIVER, CALL_ENTRY(CALL_DISK));
    tower32_poke32(SRAM_TTY_DRIVER, CALL_ENTRY(CALL_CONSOLE));
    tower32_poke32(SRAM_ERROR_LOG_BUILD, CALL_ENTRY(CALL_NOTHING));
    tower32_poke32(SRAM_SIA, RAM_BASE);
    tower32_poke32(SRAM_FAULT, CALL_ENTRY(CALL_NOTHING));
}

/* The tape has a boot block and the kernel in its first two files */
static uint32_t tower32_boot_tape(Tower32State *s, CPUM68KState *env)
{
    SCSIDevice *dev = tower32_scsi_device(s, TAPE_ID, "tape");
    g_autoptr(GByteArray) block = NULL;
    g_autoptr(GByteArray) kernel = NULL;
    int64_t pos = 0;
    uint32_t address, entry;

    if (!dev || !blk_is_available(dev->conf.blk)) {
        return 0;
    }
    block = tower32_read_tape_file(dev->conf.blk, &pos, 64 * KiB);
    if (!block || block->len < SECTOR ||
        ldl_be_p(block->data + BOOT_MAGIC) != BOOT_MAGIC_VALUE) {
        return 0;
    }
    kernel = tower32_read_tape_file(dev->conf.blk, &pos, 1 * MiB);
    address = RAM_BASE | ldl_be_p(block->data + BOOT_ISL_ADDRESS);
    entry = ldl_be_p(block->data + BOOT_ISL_ENTRY);
    if (!kernel || !kernel->len ||
        address + kernel->len > RAM_BASE +
                                memory_region_size(&s->bank[0])) {
        return 0;
    }
    trace_tower32_boot("st03", address, kernel->len, entry);
    tower32_say("\r\nLoading from the tape\r\n");
    tower32_setup_memory(s, "st03", "/unix");
    tower32_poke(address, kernel->data, kernel->len);
    return entry;
}

static uint32_t tower32_boot_disk(Tower32State *s, CPUM68KState *env,
                                  const char *name, int function,
                                  const char *file)
{
    uint8_t block[SECTOR];
    uint8_t record[16] = { 0 };
    uint8_t reboot[4 + 80] = { 0 };
    g_autofree uint8_t *isl = NULL;
    uint32_t first, count, address, entry;

    if (!tower32_read_boot_block(s, name, block)) {
        return 0;
    }
    first = ldl_be_p(block + BOOT_ISL_BLOCK);
    count = lduw_be_p(block + BOOT_ISL_COUNT);
    entry = ldl_be_p(block + BOOT_ISL_ENTRY);
    address = ldl_be_p(block + BOOT_ISL_ADDRESS);
    trace_tower32_boot(name, address, count * SECTOR, entry);
    if (!first || !count || count > 128) {
        return 0;
    }
    isl = g_malloc(count * SECTOR);
    if (blk_pread(tower32_disk(s, name)->conf.blk, (int64_t)first * SECTOR,
                  count * SECTOR, isl, 0) < 0) {
        return 0;
    }
    address |= RAM_BASE;
    entry |= RAM_BASE;
    tower32_setup_memory(s, name, file);
    tower32_poke(address, isl, count * SECTOR);

    memcpy(record, name, 4);
    tower32_poke(SRAM_DEVICE, record, sizeof(record));
    memcpy(reboot, name, 4);
    g_strlcpy((char *)reboot + 4, file, sizeof(reboot) - 4);
    tower32_poke(SRAM_REBOOT, reboot, sizeof(reboot));
    tower32_poke(SRAM_BOOT_BLOCK, block, sizeof(block));

    env->dregs[0] = function;
    env->aregs[0] = SRAM_DEVICE;
    env->aregs[2] = SRAM_BOOT_BLOCK;
    env->aregs[3] = SRAM_REBOOT;
    env->aregs[7] = PROM_STACK - 4;
    tower32_poke32(PROM_STACK - 4, CALL_ENTRY(CALL_ISL_DONE));
    return entry;
}

static uint32_t tower32_prom_boot(Tower32State *s, CPUM68KState *env)
{
    MachineState *machine = MACHINE(s);
    const char *order = machine->boot_config.order ?: "cd";
    const char *file = s->kernel_path ?: "";
    int function = *file ? ISL_PATH : ISL_UNIX;
    char name[5] = "sd00";
    uint32_t entry = 0;

    tower32_setup_console();
    if (machine->boot_config.has_menu && machine->boot_config.menu) {
        function = ISL_ASK;
    }
    if (s->reboot) {
        /* the kernel has said what comes next */
        char path[sizeof(s->reboot_record) - 3];

        s->reboot = false;
        memcpy(name, s->reboot_record, 4);
        g_strlcpy(path, (char *)s->reboot_record + 4, sizeof(path));
        entry = tower32_boot_disk(s, env, name, *path ? ISL_PATH : ISL_UNIX,
                                  path);
    }
    for (; !entry && *order; order++) {
        if (*order == 'c') {
            entry = tower32_boot_disk(s, env, "sd00", function, file);
        } else if (*order == 'd') {
            entry = tower32_boot_tape(s, env);
        }
    }
    if (!entry) {
        tower32_say("\r\nNo disk and no tape to start from.  Press a key to "
                    "try again.\r\n");
        return CALL_ENTRY(CALL_ANY_KEY);
    }
    return entry;
}

/* a0: the disk's name, the block, the buffer, a count and an operation */
static void tower32_prom_disk(Tower32State *s, CPUM68KState *env)
{
    uint8_t request[16];
    char name[5] = "";
    uint32_t block, buffer, count;
    SCSIDevice *dev;
    g_autofree uint8_t *data = NULL;

    tower32_peek(env->aregs[0], request, sizeof(request));
    memcpy(name, request, 4);
    block = ldl_be_p(request + 4);
    buffer = ldl_be_p(request + 8);
    count = request[12];
    trace_tower32_prom_disk(name, block, count, buffer, request[13]);
    dev = tower32_disk(s, name);
    env->dregs[1] = 1;
    if (!dev || !count) {
        return;
    }
    data = g_malloc(count * SECTOR);
    if (request[13] != 3) {
        qemu_log_mask(LOG_UNIMP, "tower32: PROM disk operation %d\n",
                      request[13]);
    } else if (blk_pread(dev->conf.blk, (int64_t)block * SECTOR,
                         count * SECTOR, data, 0) >= 0) {
        tower32_poke(buffer, data, count * SECTOR);
        env->dregs[1] = 0;
    }
}

/* d0 is the function, a0 the text and d1 its length, 0: up to a zero */
static uint32_t tower32_prom_console(Tower32State *s, CPUM68KState *env,
                                     uint32_t next)
{
    uint32_t len = env->dregs[1] & 0xffff;

    switch (env->dregs[0] & 0xff) {
    case 0x13:
        for (uint32_t i = 0; len ? i < len : i < 1024; i++) {
            uint8_t c;

            tower32_peek(env->aregs[0] + i, &c, 1);
            if (!c && !len) {
                break;
            }
            tower32_poke8(SCC_BASE + 1, c);
        }
        return next;
    case 0x24:
        s->line_length = 0;
        return CALL_ENTRY(CALL_READ_LINE);
    default:
        qemu_log_mask(LOG_UNIMP, "tower32: PROM console call 0x%02x\n",
                      env->dregs[0] & 0xff);
        return next;
    }
}

/* One character of a line for a0, which ends with a zero */
static uint32_t tower32_prom_read_line(Tower32State *s, CPUM68KState *env,
                                       uint32_t next)
{
    int c = tower32_getc();

    if (c == '\r' || c == '\n') {
        c = 0;
        tower32_say("\r\n");
    } else if (c == '\b' || c == 0x7f) {
        if (s->line_length) {
            s->line_length--;
            tower32_say("\b \b");
        }
        return CALL_ENTRY(CALL_READ_LINE);
    } else if (c < ' ' || s->line_length >= 78) {
        return CALL_ENTRY(CALL_READ_LINE);
    } else {
        tower32_say("%c", c);
    }
    tower32_poke8(env->aregs[0] + s->line_length, c);
    s->line_length++;
    return c ? CALL_ENTRY(CALL_READ_LINE) : next;
}

static uint32_t tower32_peek32(uint32_t addr)
{
    return address_space_ldl_be(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, NULL);
}

/* The kernel's error record is on its stack: its length is at 2 */
static void tower32_prom_write_log(Tower32State *s, CPUM68KState *env)
{
    CPUState *cs = CPU(s->cpu);
    uint32_t in = tower32_peek32(SRAM_LOG_IN);
    uint8_t arg[4];
    uint8_t record[LOG_RECORD_SIZE] = { 0 };

    if (cpu_memory_rw_debug(cs, env->aregs[7] + 4, arg, 4, false) ||
        cpu_memory_rw_debug(cs, ldl_be_p(arg), record, 4, false) ||
        cpu_memory_rw_debug(cs, ldl_be_p(arg), record,
                            MIN(lduw_be_p(record + 2), LOG_RECORD_SIZE),
                            false)) {
        return;
    }
    tower32_poke(SRAM_LOG + in % LOG_RECORDS * LOG_RECORD_SIZE, record,
                 LOG_RECORD_SIZE);
    tower32_poke32(SRAM_LOG_IN, in + 1);
}

/* The address of the oldest record that nobody has read, or -1 */
static uint32_t tower32_prom_read_log(void)
{
    uint32_t in = tower32_peek32(SRAM_LOG_IN);
    uint32_t out = tower32_peek32(SRAM_LOG_OUT);

    if (in == out) {
        return -1;
    }
    if (in - out > LOG_RECORDS) {
        out = in - LOG_RECORDS;
    }
    tower32_poke32(SRAM_LOG_OUT, out + 1);
    return SRAM_LOG + out % LOG_RECORDS * LOG_RECORD_SIZE;
}

static bool tower32_prom_call(void *opaque, CPUM68KState *env, int excp)
{
    Tower32State *s = opaque;
    uint32_t off = env->pc - PROM_BASE;
    uint32_t next = env->pc + 2;
    int call;

    if (excp != EXCP_LINEA || off >= PROM_SIZE) {
        return false;
    }
    call = ((uint8_t *)memory_region_get_ram_ptr(&s->prom))[off + 1];
    trace_tower32_prom_call(call, env->dregs[0], env->dregs[1],
                            env->aregs[0]);

    switch (call) {
    case CALL_BOOT:
        next = tower32_prom_boot(s, env);
        break;
    case CALL_ISL_DONE:
        if (env->dregs[1] & 0xffff) {
            tower32_say("\r\nPress a key to try again.\r\n");
            next = CALL_ENTRY(CALL_ANY_KEY);
        } else {
            next = env->aregs[1];
        }
        break;
    case CALL_ANY_KEY:
        tower32_getc();
        next = CALL_ENTRY(CALL_BOOT);
        break;
    case CALL_NOTHING:
        break;
    case CALL_DISK:
        tower32_prom_disk(s, env);
        break;
    case CALL_CONSOLE:
        next = tower32_prom_console(s, env, next);
        break;
    case CALL_GET_CHAR:
        env->dregs[1] = tower32_getc();
        break;
    case CALL_READ_LINE:
        next = tower32_prom_read_line(s, env, next);
        break;
    case CALL_OS_LOAD:
        tower32_peek(SIA_REBOOT_RECORD, s->reboot_record,
                     sizeof(s->reboot_record));
        s->reboot = true;
        /* fall through */
    case CALL_REBOOT:
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        next += 2;              /* to a loop */
        break;
    case CALL_WRITE_LOG:
        tower32_prom_write_log(s, env);
        break;
    case CALL_READ_LOG:
        env->dregs[0] = tower32_prom_read_log();
        break;
    case CALL_DUMP:
        tower32_say("\r\nThe system has stopped.\r\n");
        next += 2;
        break;
    default:
        return false;
    }
    env->pc = next;
    return true;
}

static void tower32_build_prom(Tower32State *s)
{
    uint8_t *rom = memory_region_get_ram_ptr(&s->prom);

    memset(rom, 0xff, PROM_SIZE);
    for (int i = 0; i < CALL_COUNT; i++) {
        uint8_t *p = rom + CALL_ENTRY(i) - PROM_BASE;

        if (i == CALL_ANY_KEY || i == CALL_GET_CHAR || i == CALL_READ_LINE) {
            /* wait: btst #0,SCC_BASE; beq.s wait */
            stw_be_p(p, 0x0839);
            stw_be_p(p + 2, 0);
            stl_be_p(p + 4, SCC_BASE);
            stw_be_p(p + 8, 0x67f6);
            p += 10;
        }
        stw_be_p(p, 0xa000 | i);
        stw_be_p(p + 2, 0x4e75);    /* rts */
        stw_be_p(p + 4, 0x60fe);    /* bra.s to itself */
    }
}

/* -------- the machine -------- */

static void tower32_reset(MachineState *machine, ResetType type)
{
    Tower32State *s = TOWER32_MACHINE(machine);
    CPUState *cs = CPU(s->cpu);

    s->alm_control = CR_POWER_ON;
    s->iobus_control[0] = s->iobus_control[1] = 0;
    qemu_devices_reset(type);
    cpu_reset(cs);
    s->segment_base = 0;
    s->vmmu_control = 0;
    s->vmmu_error = 0;
    s->bus_timeout = false;
    s->lines = 0;
    s->hdc_status = 0;
    s->line_length = 0;
    s->switch_pressed = false;
    timer_del(s->switch_timer);
    memset(s->routers, 0, sizeof(s->routers));
    memset(s->irq, 0, sizeof(s->irq));
    for (int i = 0; i < 3; i++) {
        s->counter[i] = (Tower32Counter) {
            .control = 0x34,
            .start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
        };
    }
    tower32_arm_tick(s);
    tower32_update_irq(s);
    tlb_flush(cs);
    queue_tb_flush(cs);

    s->cpu->env.aregs[7] = PROM_STACK;
    s->cpu->env.pc = CALL_ENTRY(CALL_BOOT);
}

static int tower32_post_load(void *opaque, int version_id)
{
    Tower32State *s = opaque;

    for (int i = 0; i < 3; i++) {
        s->routers[i].dma_channel &= 3;
    }
    tlb_flush(CPU(s->cpu));
    tower32_update_irq(s);
    qemu_bh_schedule(s->scc_bh);
    return 0;
}

static const VMStateDescription vmstate_tower32_channel = {
    .name = "tower32-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(reg, Tower32Channel, 4),
        VMSTATE_UINT32(addr, Tower32Channel),
        VMSTATE_UINT32(left, Tower32Channel),
        VMSTATE_BOOL(running, Tower32Channel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_tower32_router = {
    .name = "tower32-router",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, Tower32Router, 4, 1, vmstate_tower32_channel,
                             Tower32Channel),
        VMSTATE_UINT8(dma_channel, Tower32Router),
        VMSTATE_UINT8(dma_mask, Tower32Router),
        VMSTATE_UINT32_ARRAY(dma_addr, Tower32Router, 4),
        VMSTATE_UINT8_ARRAY(dma_mode, Tower32Router, 4),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_tower32_counter = {
    .name = "tower32-counter",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(control, Tower32Counter),
        VMSTATE_UINT16(reload, Tower32Counter),
        VMSTATE_INT64(start, Tower32Counter),
        VMSTATE_UINT16(latch, Tower32Counter),
        VMSTATE_BOOL(latched, Tower32Counter),
        VMSTATE_BOOL(read_high, Tower32Counter),
        VMSTATE_BOOL(write_high, Tower32Counter),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_tower32 = {
    .name = "tower32",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = tower32_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(segment_base, Tower32State),
        VMSTATE_UINT32(vmmu_control, Tower32State),
        VMSTATE_UINT32(vmmu_error, Tower32State),
        VMSTATE_UINT32(alm_control, Tower32State),
        VMSTATE_BOOL(bus_timeout, Tower32State),
        VMSTATE_UINT8_ARRAY(iobus_control, Tower32State, 2),
        VMSTATE_UINT8(lines, Tower32State),
        VMSTATE_UINT8(hdc_status, Tower32State),
        VMSTATE_STRUCT_ARRAY(routers, Tower32State, 3, 1,
                             vmstate_tower32_router, Tower32Router),
        VMSTATE_STRUCT_ARRAY(counter, Tower32State, 3, 1,
                             vmstate_tower32_counter, Tower32Counter),
        VMSTATE_TIMER_PTR(tick, Tower32State),
        VMSTATE_BOOL_ARRAY(irq, Tower32State, IRQ_COUNT),
        VMSTATE_BOOL(switch_pressed, Tower32State),
        VMSTATE_TIMER_PTR(switch_timer, Tower32State),
        VMSTATE_BOOL(reboot, Tower32State),
        VMSTATE_UINT8_ARRAY(reboot_record, Tower32State, 26),
        VMSTATE_UINT8(line_length, Tower32State),
        VMSTATE_END_OF_LIST()
    }
};

static int tower32_bank_code(uint64_t size)
{
    return size == 4 * MiB ? BANK_4M : size == 2 * MiB ? BANK_2M :
           size == 1 * MiB ? BANK_1M : -1;
}

static void tower32_map_io(Tower32State *s, MemoryRegion *mr,
                           const MemoryRegionOps *ops, const char *name,
                           hwaddr addr, uint64_t size)
{
    memory_region_init_io(mr, OBJECT(s), ops, s, name, size);
    memory_region_add_subregion(get_system_memory(), addr, mr);
}

static void tower32_init(MachineState *machine)
{
    Tower32State *s = TOWER32_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    uint64_t size0 = MIN(machine->ram_size, BANK_SIZE);
    uint64_t size1 = machine->ram_size - size0;
    SysBusDevice *sbd;
    DeviceState *dev;

    if (size0 < 2 * MiB || tower32_bank_code(size0) < 0 ||
        (size1 && tower32_bank_code(size1) < 0)) {
        error_report("tower32: the memory is 2, 4, 5, 6 or 8 MB");
        exit(1);
    }
    if (machine->kernel_filename) {
        error_report("tower32: UNIX starts from a disk or a tape, not with "
                     "-kernel; -machine kernel-path=PATH names another file "
                     "on the disk");
        exit(1);
    }
    s->bank_status = tower32_bank_code(size0) << SR_BANK0_SHIFT |
                     (size1 ? tower32_bank_code(size1) << SR_BANK1_SHIFT :
                      SR_NO_BANK1);

    s->cpu = M68K_CPU(cpu_create(machine->cpu_type));
    m68k_cpu_set_board_mmu(s->cpu, tower32_translate, s);
    s->cpu->iack = tower32_iack;
    s->cpu->iack_opaque = s;
    s->cpu->exc_hook = tower32_prom_call;
    s->cpu->exc_hook_opaque = s;
    vmstate_register(NULL, 0, &vmstate_tower32, s);
    s->powerdown.notify = tower32_powerdown;
    qemu_register_powerdown_notifier(&s->powerdown);
    s->switch_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                   tower32_switch_released, s);
    s->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, tower32_tick, s);
    s->scc_bh = qemu_bh_new(tower32_scc_transmit, s);

    memory_region_init_io(&s->nothing, OBJECT(s), &tower32_nothing_ops, s,
                          "tower32.nothing", 4 * GiB);
    memory_region_add_subregion_overlap(sysmem, 0, &s->nothing, -1);
    memory_region_init_alias(&s->bank[0], OBJECT(s), "tower32.bank0",
                             machine->ram, 0, size0);
    memory_region_add_subregion(sysmem, RAM_BASE, &s->bank[0]);
    if (size1) {
        memory_region_init_alias(&s->bank[1], OBJECT(s), "tower32.bank1",
                                 machine->ram, size0, size1);
        memory_region_add_subregion(sysmem, RAM_BANK1, &s->bank[1]);
    }

    tower32_map_io(s, &s->vmmu, &tower32_vmmu_ops, "tower32.vmmu",
                   VMMU_ERROR, VMMU_TBIS + 4 - VMMU_ERROR);
    tower32_map_io(s, &s->pmmu, &tower32_pmmu_ops, "tower32.pmmu",
                   PMMU_BASE, 64 * KiB);
    memory_region_init_rom(&s->prom, NULL, "tower32.prom", PROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, PROM_BASE, &s->prom);
    tower32_build_prom(s);
    memory_region_init_ram(&s->sram, NULL, "tower32.sram", SRAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, SRAM_BASE, &s->sram);
    tower32_map_io(s, &s->pbus, &tower32_zero_ops, "tower32.pbus",
                   PBUS_BASE, 16);
    tower32_map_io(s, &s->alm, &tower32_alm_ops, "tower32.alm", ALM_BASE, 4);
    tower32_map_io(s, &s->pit, &tower32_pit_ops, "tower32.8254", PIT_BASE, 4);
    tower32_map_io(s, &s->adc, &tower32_zero_ops, "tower32.adc", ADC_BASE, 4);
    tower32_map_io(s, &s->iobus[0], &tower32_iobus_ops[0], "tower32.iobus1",
                   IOBUS1_BASE, 1);
    tower32_map_io(s, &s->iobus[1], &tower32_iobus_ops[1], "tower32.iobus2",
                   IOBUS2_BASE, 1);
    for (int i = 0; i < 3; i++) {
        static const hwaddr router_base[] = {
            ROUTER1_BASE, ROUTER2_BASE, ROUTER3_BASE
        };
        static const hwaddr dma_base[] = { DMA1_BASE, DMA2_BASE, DMA3_BASE };

        tower32_map_io(s, &s->router[i], &tower32_router_ops[i],
                       "tower32.byterouter", router_base[i], 16);
        tower32_map_io(s, &s->dma[i], &tower32_upd71071_ops[i],
                       "tower32.upd71071", dma_base[i], 16);
    }
    tower32_map_io(s, &s->io2, &tower32_io2_ops, "tower32.io2",
                   ROUTER2_BASE + 0x10, 0x30);
    tower32_map_io(s, &s->scsi_regs, &tower32_scsi_ops, "tower32.wd33c93",
                   ROUTER3_BASE + 0x10, 2);
    tower32_map_io(s, &s->scc_lines, &tower32_zero_ops, "tower32.scc-lines",
                   ROUTER1_BASE + 0x20, 1);

    /* the serial ports: 0 and 1, 2 and 3 */
    for (int i = 0; i < 2; i++) {
        dev = qdev_new(TYPE_ESCC);
        s->scc[i] = ESCC(dev);
        qdev_prop_set_uint32(dev, "frequency", 2 * 2457600);
        qdev_prop_set_uint32(dev, "it_shift", 0);
        qdev_prop_set_bit(dev, "vector-readback", true);
        qdev_prop_set_bit(dev, "modem-lines", true);
        qdev_prop_set_uint32(dev, "chnBtype", escc_serial);
        qdev_prop_set_uint32(dev, "chnAtype", escc_serial);
        qdev_prop_set_chr(dev, "chrB", serial_hd(2 * i));
        qdev_prop_set_chr(dev, "chrA", serial_hd(2 * i + 1));
        sbd = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(sbd, &error_fatal);
        for (int j = 0; j < 2; j++) {
            sysbus_connect_irq(sbd, j, qemu_allocate_irq(tower32_set_scc, s,
                                                         2 * i + j));
        }
        memory_region_add_subregion(sysmem, SCC_BASE + 4 * i,
                                    sysbus_mmio_get_region(sbd, 0));
    }

    /* the time */
    dev = qdev_new(TYPE_MSM6242);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, qemu_allocate_irq(tower32_set_irq, s,
                                                 IRQ_TOD));
    memory_region_add_subregion(sysmem, TOD_BASE,
                                sysbus_mmio_get_region(sbd, 0));

    /* SCSI: the disk is unit 0, the tape unit 3 */
    dev = qdev_new(TYPE_WD33C93);
    s->scsi = WD33C93(dev);
    qdev_prop_set_uint64(dev, "dma-burst-ns", 0);
    qdev_prop_set_uint64(dev, "disconnect-ns", 0);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    qdev_connect_gpio_out(dev, 0, qemu_allocate_irq(tower32_set_irq, s,
                                                    IRQ_SCSI));
    wd33c93_set_dma(s->scsi, tower32_scsi_dma, s);
    scsi_bus_legacy_handle_cmdline(&s->scsi->bus);
}

static char *tower32_get_kernel_path(Object *obj, Error **errp)
{
    return g_strdup(TOWER32_MACHINE(obj)->kernel_path);
}

static void tower32_set_kernel_path(Object *obj, const char *value,
                                    Error **errp)
{
    Tower32State *s = TOWER32_MACHINE(obj);

    if (strlen(value) > 78) {
        error_setg(errp, "the path is too long");
        return;
    }
    g_free(s->kernel_path);
    s->kernel_path = g_strdup(value);
}

static void tower32_finalize(Object *obj)
{
    g_free(TOWER32_MACHINE(obj)->kernel_path);
}

static void tower32_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = {
        M68K_CPU_TYPE_NAME("m68020"),
        NULL
    };
    /*
     * The system knows a few disks by name.  This is the largest one, with
     * 822 cylinders, 10 heads and 36 sectors: 151511040 bytes.
     */
    static GlobalProperty disk[] = {
        { "scsi-hd", "vendor", "HITACHI" },
        { "scsi-hd", "product", "SC602E-1" },
        { "scsi-hd", "quirk_format_track", "on" },
    };
    MachineClass *mc = MACHINE_CLASS(oc);

    compat_props_add(mc->compat_props, disk, G_N_ELEMENTS(disk));
    mc->desc = "NCR Tower 32/200";
    mc->init = tower32_init;
    mc->reset = tower32_reset;
    mc->default_cpu_type = M68K_CPU_TYPE_NAME("m68020");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 8 * MiB;
    mc->default_ram_id = "tower32.ram";
    mc->max_cpus = 1;
    mc->minimum_page_bits = PAGE_BITS;
    mc->block_default_type = IF_SCSI;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;

    object_class_property_add_str(oc, "kernel-path", tower32_get_kernel_path,
                                  tower32_set_kernel_path);
    object_class_property_set_description(oc, "kernel-path",
        "the file on the disk to start instead of /unix");
}

static const TypeInfo tower32_types[] = {
    {
        .name = TYPE_TOWER32_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(Tower32State),
        .instance_finalize = tower32_finalize,
        .class_init = tower32_class_init,
    },
};

DEFINE_TYPES(tower32_types)
