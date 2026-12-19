/*
 * Apple Lisa and Lisa 2
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A 68000 at 5 MHz behind a segment MMU; the memory map and the MMU follow
 * the Lisa Hardware Manual, the boot ROM listing (Rev H) and MAME's
 * lisa.cpp and lisammu.cpp (Olivier Galibert, BSD-3-Clause).
 *
 * The MMU splits the 24-bit address into 128 segments of 128 KB.  Each of
 * four contexts (SEG1 and SEG2) has a register pair per segment: the
 * origin (SOR, in 512-byte pages) and the limit and type (SLR).  The
 * supervisor always runs in context 0.  The types are read-only and
 * read/write memory and stack (stacks grow down, so their limit is a
 * floor), I/O space, special I/O (the boot ROM and the MMU registers) and
 * invalid; a bad access is a bus error.  With SETUP on (as at reset)
 * addresses with A14 clear go to the special I/O space whatever their
 * segment, so the ROM runs at 0 and the MMU registers are at
 * segment << 17 | $8000 (SLR) and | $8008 (SOR).
 *
 * The physical memory is 2 MB, with the RAM at its top; reads of empty
 * memory see the last word written, which the boot ROM's sizing expects.
 *
 * Segments start and end on 512-byte pages, so the machine asks QEMU for
 * pages of 512 bytes.  While the parity hardware is being tested, memory
 * is seen through lisa_parity_ops.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/main-loop.h"
#include "qemu/log.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "exec/target_page.h"
#include "system/system.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "target/m68k/cpu.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/char/escc.h"
#include "hw/misc/via6522.h"
#include "hw/display/lisa_video.h"
#include "hw/input/lisa_cops.h"
#include "hw/block/lisa_fdc.h"
#include "hw/block/lisa_profile.h"
#include "hw/audio/lisa_speaker.h"
#include "system/blockdev.h"
#include "system/qtest.h"
#include "exec/cputlb.h"
#include "exec/tb-flush.h"
#include "exec/page-protection.h"
#include "exec/icount.h"
#include "ui/console.h"
#include "migration/vmstate.h"
#include "trace.h"

#define TYPE_LISA_MACHINE MACHINE_TYPE_NAME("lisa-base")
OBJECT_DECLARE_TYPE(LisaState, LisaMachineClass, LISA_MACHINE)

#define LISA_PHYS_SIZE      (2 * MiB)
#define LISA_ROM_SIZE       (16 * KiB)
#define LISA_CPU_HZ         5093760         /* 20.37504 MHz / 4 */
/*
 * The VIAs run on the 68000's E clock, 20.37504 MHz / 40; the 2/10's
 * motherboard and I/O board (I/O ROM 88) clock them at 20.37504 MHz / 16,
 * which LIBHW's timers count on for any I/O ROM of $80 or more but the
 * 2/5's A8.
 */
#define LISA_VIA_HZ         509376          /* 20.37504 MHz / 40 */
#define LISA_VIA_FAST_HZ    1273440         /* 20.37504 MHz / 16 */
#define LISA_SCC_HZ         7833600

/*
 * The physical spaces in the CPU's address space.  The MMU maps segments
 * in 512-byte steps, and so are the machine's pages.
 */
#define LISA_PAGE_BITS      9
#define MEM_WIN             0x10000000
#define IO_WIN              0x30000000
#define SIO_WIN             0x50000000
#define PAR_WIN             0x70000000
#define MEM_SPACE_SIZE      (4 * MiB)       /* 2 MB and its mirror */
#define IO_SPACE_SIZE       (4 * MiB)       /* 64 KB, mirrored */
#define SIO_SPACE_SIZE      (16 * MiB)

/* MMU segment types */
enum {
    SEG_INVALID,
    SEG_RO_STACK,
    SEG_RO,
    SEG_RW_STACK,
    SEG_RW,
    SEG_IO,
    SEG_SPECIAL,
};

static const uint8_t lisa_seg_types[16] = {
    SEG_INVALID, SEG_INVALID, SEG_INVALID, SEG_INVALID,
    SEG_RO_STACK, SEG_RO, SEG_RW_STACK, SEG_RW,
    SEG_INVALID, SEG_IO, SEG_INVALID, SEG_INVALID,
    SEG_INVALID, SEG_INVALID, SEG_INVALID, SEG_SPECIAL,
};

typedef struct LisaSegment {
    uint32_t base;      /* physical origin */
    uint32_t limit;     /* first invalid address, or for stacks the floor */
    uint8_t type;
} LisaSegment;

/* interrupt sources */
enum {
    IRQ_FDIR,
    IRQ_VINT,
    IRQ_PARVIA,
    IRQ_KBDVIA,
    IRQ_SCC_A,
    IRQ_SCC_B,
    IRQ_NMI_KEY,
    IRQ_COUNT,
};

struct LisaMachineClass {
    MachineClass parent_class;

    const char *fdc_rom;
    const char *rom_hi, *rom_lo;    /* the boot ROM's high and low bytes */
    const char *vidstate;           /* the video state ROM */
    bool iwm;               /* the I/O board drives the Sony with an IWM */
    bool widget;            /* the parallel port has the internal Widget */
    uint32_t via_hz;        /* the VIAs' clock */
    uint32_t drive_type;
    uint32_t drives;
};

struct LisaState {
    MachineState parent_obj;

    M68kCPU *cpu;

    MemoryRegion phys;          /* the 2 MB physical memory */
    MemoryRegion mem_space;     /* and it twice */
    MemoryRegion mem_copy[2];
    MemoryRegion empty;         /* where there is no RAM */
    MemoryRegion io_space;
    MemoryRegion io_block;      /* the 64 KB of I/O */
    MemoryRegion io_mirror[IO_SPACE_SIZE / (64 * KiB)];
    MemoryRegion sio_space;
    MemoryRegion rom;
    MemoryRegion rom_alias[128];
    MemoryRegion mmu_regs;
    MemoryRegion mmu_alias[128];
    MemoryRegion ram;
    MemoryRegion ram_phys;      /* the RAM in the physical space */
    MemoryRegion slots, misc_io, fdc_io_alias;
    MemoryRegion scc_alias[32];
    MemoryRegion kbd_via_alias[32];   /* $DC00-$DFFF */
    MemoryRegion par_via_alias[8];    /* $D800-$DBFF */
    MemoryRegion io_unused;
    uint8_t contrast;

    uint32_t ram_base;
    uint16_t open_bus;

    /* MMU */
    uint16_t sor[4][128], slr[4][128];
    LisaSegment seg[4][128];
    uint8_t seg_bits;
    bool setup;

    /* parity */
    bool diag1;             /* force soft errors on writes */
    bool diag2;             /* write wrong parity, force hard errors */
    bool hard_error;
    bool hard_error_mask;   /* parity errors are ignored */
    bool soft_error;
    bool soft_error_mask;   /* soft errors are ignored */
    bool bus_timeout;       /* an access timed out; reading $F000 clears */
    uint32_t bad_parity;    /* the word written with wrong parity, or ~0 */
    uint32_t parity_address;
    bool parity_tracking;
    MemoryRegion parity_space;
    MemoryRegion parity_win[8];

    bool irq[IRQ_COUNT];
    QEMUTimer *nmi_key_timer;

    VIA6522State *kbd_via, *par_via;
    LisaSpeakerState *speaker;
    LisaVideoState *video;
    LisaCopsState *cops;
    LisaFDCState *fdc;
    DeviceState *scc;
    LisaProfileState *profile;
    uint8_t par_pa;         /* what the Lisa puts on the parallel port */
    bool fdc_diag;
};

/* -------- interrupts -------- */

static void lisa_update_irq(LisaState *s)
{
    int level = 0;

    if (s->irq[IRQ_FDIR] || s->irq[IRQ_VINT] || s->irq[IRQ_PARVIA]) {
        level = 1;
    }
    if (s->irq[IRQ_KBDVIA]) {
        level = 2;
    }
    if (s->irq[IRQ_SCC_A] || s->irq[IRQ_SCC_B]) {
        level = 6;
    }
    if ((s->hard_error && !s->hard_error_mask) ||
        (s->soft_error && !s->soft_error_mask) || s->irq[IRQ_NMI_KEY]) {
        level = 7;
    }
    trace_lisa_irq(level, s->irq[IRQ_FDIR], s->irq[IRQ_VINT],
                   s->irq[IRQ_PARVIA], s->irq[IRQ_KBDVIA]);
    m68k_set_irq_level(s->cpu, level, level ? 24 + level : 0);
}

static void lisa_set_irq(void *opaque, int n, int level)
{
    LisaState *s = opaque;

    s->irq[n] = level;
    lisa_update_irq(s);
}

static void lisa_nmi_key_end(void *opaque)
{
    lisa_set_irq(opaque, IRQ_NMI_KEY, 0);
}

static void lisa_nmi_key(void *opaque, int n, int level)
{
    LisaState *s = opaque;

    if (level) {
        /* held long enough for the CPU to see it */
        lisa_set_irq(s, IRQ_NMI_KEY, 1);
        timer_mod(s->nmi_key_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
    }
}

/* -------- MMU -------- */

static void lisa_tlb_flush(LisaState *s)
{
    tlb_flush(CPU(s->cpu));
}

static void lisa_mmu_decode(LisaState *s, int ctx, int seg)
{
    LisaSegment *e = &s->seg[ctx][seg];
    uint16_t sor = s->sor[ctx][seg], slr = s->slr[ctx][seg];

    e->base = (sor & 0xfff) << 9;
    e->type = lisa_seg_types[(slr >> 8) & 15];
    if (e->type == SEG_RO_STACK || e->type == SEG_RW_STACK) {
        e->limit = e->base + ((0xff - (slr & 0xff)) << 9);
    } else {
        e->limit = e->base + ((0x100 - (slr & 0xff)) << 9);
    }
}

static void lisa_flush_segment(LisaState *s, int ctx, int seg)
{
    uint16_t idxmap = 0;

    if (ctx == 0) {
        idxmap |= 1 << MMU_KERNEL_IDX;
    }
    if (ctx == s->seg_bits || ctx == 0) {
        idxmap |= 1 << MMU_USER_IDX;
    }
    tlb_flush_range_by_mmuidx(CPU(s->cpu), seg << 17, 1 << 17, idxmap, 24);
}

static void lisa_parity_update(LisaState *s)
{
    bool track = s->diag1 || s->diag2 || s->bad_parity != ~0u;

    if (track != s->parity_tracking) {
        s->parity_tracking = track;
        lisa_tlb_flush(s);
    }
}

/*
 * DIAG1 and DIAG2 force a soft and a hard memory error on every write
 * cycle, to memory or not, which the CPU sees at once if that kind of
 * error is detected (the hardware manual, 4.7.2; LisaTest's CPUERR).
 */
static void lisa_forced_error(LisaState *s, uint32_t paddr)
{
    bool raise = false;

    if (s->diag1 && !s->soft_error_mask) {
        s->soft_error = raise = true;
    }
    if (s->diag2 && !s->hard_error_mask) {
        s->hard_error = raise = true;
    }
    if (raise) {
        s->parity_address = paddr & ((LISA_PHYS_SIZE - 1) & ~1);
        lisa_update_irq(s);
    }
}

static void lisa_parity_access(LisaState *s, uint32_t paddr, bool write)
{
    paddr &= (LISA_PHYS_SIZE - 1) & ~1;
    if (write) {
        lisa_forced_error(s, paddr);
        if (s->diag2) {
            s->bad_parity = paddr;
        } else if (paddr == s->bad_parity) {
            s->bad_parity = ~0u;
            lisa_parity_update(s);
        }
    } else if (paddr == s->bad_parity && !s->hard_error_mask) {
        s->hard_error = true;
        s->parity_address = paddr;
        lisa_update_irq(s);
    }
}

static bool lisa_mmu_translate(void *opaque, vaddr addr, MMUAccessType type,
                               bool super, bool debug, hwaddr *phys,
                               int *prot, int *lg_page_size)
{
    LisaState *s = opaque;
    uint32_t a = addr & 0xffffff;
    int segno = a >> 17;
    uint32_t off = a & 0x1ffff;
    uint32_t p;
    const LisaSegment *e;

    if (s->setup && !(a & 0x4000)) {
        /*
         * The special I/O space, segment by segment.  The ROM is the same
         * in every segment: use segment 0's, as the ROM's own segment 127
         * does, so that its code has one physical address.
         */
        *phys = SIO_WIN + (off < LISA_ROM_SIZE ? off : a);
        *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        *lg_page_size = LISA_PAGE_BITS;
        return true;
    }

    e = &s->seg[s->setup || super ? 0 : s->seg_bits][segno];
    p = e->base + off;

    switch (e->type) {
    case SEG_RO:
    case SEG_RW:
    case SEG_IO:
    case SEG_SPECIAL:
        if (p >= e->limit) {
            return false;
        }
        break;
    case SEG_RO_STACK:
    case SEG_RW_STACK:
        if (p < e->limit) {
            return false;
        }
        break;
    default:
        return false;
    }
    if (type == MMU_DATA_STORE &&
        (e->type == SEG_RO || e->type == SEG_RO_STACK)) {
        return false;
    }

    *prot = PAGE_READ | PAGE_EXEC;
    if (e->type != SEG_RO && e->type != SEG_RO_STACK) {
        *prot |= PAGE_WRITE;
    }
    *lg_page_size = LISA_PAGE_BITS;

    switch (e->type) {
    case SEG_IO:
        *phys = IO_WIN + p;
        break;
    case SEG_SPECIAL:
        *phys = SIO_WIN + p;
        break;
    default:
        /* while parity is tested, memory goes through lisa_parity_ops */
        *phys = (s->parity_tracking ? PAR_WIN : MEM_WIN) + p;
        break;
    }
    return true;
}

/* The MMU registers, in the special I/O space */
static uint64_t lisa_mmu_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    LisaState *s = opaque;
    int seg = (addr >> 17) & 127;
    uint16_t v = (addr & 8) ? s->sor[s->seg_bits][seg]
                            : s->slr[s->seg_bits][seg];

    v = (v & 0xfff) | (lisa_video_sn(s->video) ? 0x8000 : 0);
    if (size == 1) {
        return (addr & 1) ? (v & 0xff) : (v >> 8);
    }
    return v;
}

static void lisa_mmu_regs_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    LisaState *s = opaque;
    int seg = (addr >> 17) & 127;
    int ctx = s->seg_bits;
    uint16_t *reg = (addr & 8) ? &s->sor[ctx][seg] : &s->slr[ctx][seg];

    if (size == 1) {
        if (addr & 1) {
            *reg = (*reg & 0xff00) | (val & 0xff);
        } else {
            *reg = (*reg & 0x00ff) | ((val & 0xff) << 8);
        }
    } else {
        *reg = val;
    }
    trace_lisa_mmu_write(ctx, seg, (addr & 8) ? "sor" : "slr", *reg);
    lisa_mmu_decode(s, ctx, seg);
    lisa_flush_segment(s, ctx, seg);
}

static const MemoryRegionOps lisa_mmu_regs_ops = {
    .read = lisa_mmu_regs_read,
    .write = lisa_mmu_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 2,
    },
};

/*
 * The physical memory while the parity logic is in use: every access
 * comes here, where it can raise the NMI as it happens.
 */
static MemTxResult lisa_parity_read(void *opaque, hwaddr addr, uint64_t *val,
                                    unsigned size, MemTxAttrs attrs)
{
    LisaState *s = opaque;
    uint32_t p = addr & (LISA_PHYS_SIZE - 1);
    MemTxResult r;

    r = address_space_read(&address_space_memory, MEM_WIN + p, attrs,
                           val, size);
    *val = size == 1 ? ldub_p(val) : size == 2 ? lduw_be_p(val) :
           ldl_be_p(val);
    if (!attrs.debug) {
        lisa_parity_access(s, p, false);
    }
    return r;
}

static MemTxResult lisa_parity_write(void *opaque, hwaddr addr, uint64_t val,
                                     unsigned size, MemTxAttrs attrs)
{
    LisaState *s = opaque;
    uint32_t p = addr & (LISA_PHYS_SIZE - 1);
    uint8_t buf[4];

    if (size == 1) {
        stb_p(buf, val);
    } else if (size == 2) {
        stw_be_p(buf, val);
    } else {
        stl_be_p(buf, val);
    }
    if (!attrs.debug) {
        lisa_parity_access(s, p, true);
    }
    return address_space_write(&address_space_memory, MEM_WIN + p, attrs,
                               buf, size);
}

static const MemoryRegionOps lisa_parity_ops = {
    .read_with_attrs = lisa_parity_read,
    .write_with_attrs = lisa_parity_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/* Where there is no memory: the last word written stays on the bus */
static uint64_t lisa_empty_read(void *opaque, hwaddr addr, unsigned size)
{
    LisaState *s = opaque;

    if (size == 1) {
        return (addr & 1) ? (s->open_bus & 0xff) : (s->open_bus >> 8);
    }
    return s->open_bus;
}

static void lisa_empty_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    LisaState *s = opaque;

    if (size == 1) {
        s->open_bus = (val & 0xff) * 0x101;
    } else {
        s->open_bus = val;
    }
}

static const MemoryRegionOps lisa_empty_ops = {
    .read = lisa_empty_read,
    .write = lisa_empty_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 2,
    },
};

/* -------- the I/O space: strobes, status, slots -------- */

static void lisa_strobe(LisaState *s, hwaddr addr)
{
    bool on = addr & 2;

    trace_lisa_strobe((addr >> 2) & 7, on);
    switch ((addr >> 2) & 7) {
    case 0: /* DIAG1: force soft errors */
        s->diag1 = on;
        lisa_parity_update(s);
        break;
    case 1: /* DIAG2: write wrong parity */
        s->diag2 = on;
        lisa_parity_update(s);
        break;
    case 2: /* SEG1 */
    case 3: /* SEG2 */
        if (((addr >> 2) & 7) == 2) {
            s->seg_bits = (s->seg_bits & ~1) | on;
        } else {
            s->seg_bits = (s->seg_bits & ~2) | (on << 1);
        }
        tlb_flush_by_mmuidx(CPU(s->cpu), 1 << MMU_USER_IDX);
        break;
    case 4: /* SETUP: on at $E010, off at $E012 */
        if (s->setup != !on) {
            s->setup = !on;
            lisa_tlb_flush(s);
        }
        break;
    case 5: /* SERR: $E014 ignores soft errors, $E016 reports them */
        if (!on) {
            s->soft_error = false;
        }
        s->soft_error_mask = !on;
        lisa_update_irq(s);
        break;
    case 6: /* VTMSK: $E018 disables the retrace interrupt */
        lisa_video_set_vtmsk(s->video, !on);
        break;
    case 7: /* HERR: $E01C ignores parity errors, $E01E reports them */
        if (!on) {
            if (s->hard_error) {
                s->hard_error = false;
            }
            s->hard_error_mask = true;
        } else {
            s->hard_error_mask = false;
        }
        lisa_update_irq(s);
        break;
    }
}

static uint64_t lisa_misc_read(void *opaque, hwaddr addr, unsigned size)
{
    LisaState *s = opaque;
    uint16_t v = 0;

    switch (addr & 0x3800) {
    case 0x0000:    /* $E000: strobes */
        if (addr < 0x20) {
            lisa_strobe(s, addr);
        }
        return 0;
    case 0x0800:    /* $E800: the video latch */
        v = lisa_video_get_base(s->video) * 0x101;
        break;
    case 0x1000:    /* $F000: the parity error address */
        v = s->parity_address >> 5;
        s->bus_timeout = false;
        break;
    case 0x1800:    /* $F800: status */
        /*
         * Low bits, active low: soft error, hard error, retrace and bus
         * timeout (LisaTest's CPUERR reads it in its bus error handler).
         */
        v = lisa_video_status(s->video) | (s->soft_error ? 0 : 0x01) |
            (s->hard_error ? 0 : 0x02) | (s->bus_timeout ? 0 : 0x08);
        break;
    }
    if (size == 1) {
        return (addr & 1) ? (v & 0xff) : (v >> 8);
    }
    return v;
}

static void lisa_misc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    LisaState *s = opaque;

    switch (addr & 0x3800) {
    case 0x0000:
        if (addr < 0x20) {
            lisa_strobe(s, addr);
        }
        break;
    case 0x0800:
        lisa_video_set_base(s->video, size == 1 ? val : val >> 8);
        break;
    }
    /* a write cycle, after the strobe it may have set */
    lisa_forced_error(s, addr);
}

static const MemoryRegionOps lisa_misc_ops = {
    .read = lisa_misc_read,
    .write = lisa_misc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 2,
    },
};

/*
 * The rest of the I/O space: the contrast latch at $D01C (decoded all over
 * $D000-$D0FF), and nothing else.  Accesses here are no bus error.
 */
static uint64_t lisa_unused_read(void *opaque, hwaddr addr, unsigned size)
{
    return size == 1 ? 0xff : 0xffff;
}

static void lisa_unused_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    LisaState *s = opaque;

    if ((addr & 0xff00) == 0xd000) {
        s->contrast = val;
    }
}

static const MemoryRegionOps lisa_unused_ops = {
    .read = lisa_unused_read,
    .write = lisa_unused_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 2,
    },
};

/*
 * The expansion slots, empty: a read is a bus error, which is how the boot
 * ROM and the Lisa OS (EXISTS_CARD) tell that no card is there.  Writes
 * are ignored.
 */
/* An empty slot: the access waits for the bus timeout */
static MemTxResult lisa_slots_read(void *opaque, hwaddr addr, uint64_t *val,
                                   unsigned size, MemTxAttrs attrs)
{
    *val = size == 1 ? 0xff : 0xffff;
    if (attrs.debug) {
        return MEMTX_OK;
    }
    icount_add_wait(LISA_BUS_TIMEOUT_NS);
    ((LisaState *)opaque)->bus_timeout = true;
    return MEMTX_ERROR;
}

/*
 * No card answers a write either: the CPU times out and takes a bus error.
 * LisaTest finds the cards by writing their VIAs' registers.
 */
static MemTxResult lisa_slots_write(void *opaque, hwaddr addr, uint64_t val,
                                    unsigned size, MemTxAttrs attrs)
{
    if (attrs.debug) {
        return MEMTX_OK;
    }
    icount_add_wait(LISA_BUS_TIMEOUT_NS);
    ((LisaState *)opaque)->bus_timeout = true;
    return MEMTX_ERROR;
}

static const MemoryRegionOps lisa_slots_ops = {
    .read_with_attrs = lisa_slots_read,
    .write_with_attrs = lisa_slots_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 2,
    },
};

/* -------- the VIAs' pins -------- */

static uint8_t lisa_kbd_via_pa(void *opaque)
{
    LisaState *s = opaque;

    return lisa_cops_pa(s->cops);
}

static uint8_t lisa_kbd_via_pb(void *opaque)
{
    LisaState *s = opaque;
    uint8_t v = 0xff & ~0x50;

    /* PB4: the floppy controller's interrupt; PB6: CRDY */
    if (s->irq[IRQ_FDIR]) {
        v |= 0x10;
    }
    if (lisa_cops_crdy(s->cops)) {
        v |= 0x40;
    }
    return v;
}

static void lisa_kbd_via_write_pa(void *opaque, uint8_t val, uint8_t ddr)
{
    LisaState *s = opaque;

    lisa_cops_pa_written(s->cops, val, ddr);
}

static void lisa_kbd_via_write_pb(void *opaque, uint8_t val, uint8_t ddr)
{
    LisaState *s = opaque;

    /*
     * PB0 low resets the keyboard; PB1-PB3 are the speaker volume; PB7
     * low (CRES) resets the device on the parallel port.
     */
    lisa_cops_kbd_reset(s->cops, (ddr & 1) && !(val & 1));
    if (s->profile && (ddr & 0x80) && !(val & 0x80)) {
        lisa_profile_reset(s->profile);
    }
    lisa_speaker_volume(s->speaker, (val >> 1) & 7);
}

/* the shift register runs free: the speaker sounds it */
static void lisa_kbd_via_sr(void *opaque, uint8_t byte, uint32_t bit_cycles,
                            bool free_running)
{
    LisaState *s = opaque;

    lisa_speaker_tone(s->speaker, byte, free_running ? bit_cycles : 0);
}

static void lisa_kbd_via_ca2(void *opaque, int level)
{
    LisaState *s = opaque;

    lisa_cops_ca2(s->cops, level);
}

static const VIA6522Ports lisa_kbd_via_ports = {
    .read_pa = lisa_kbd_via_pa,
    .read_pb = lisa_kbd_via_pb,
    .write_pa = lisa_kbd_via_write_pa,
    .write_pb = lisa_kbd_via_write_pb,
    .ca2 = lisa_kbd_via_ca2,
    .sr_out = lisa_kbd_via_sr,
};

/*
 * The parallel port: the data on port A; on port B, OCD (low: a cable is
 * connected) and BSY (low: busy) in, the enable (PB2), R/W (PB3, high when
 * the Lisa reads) and CMD (PB4, active low) out; PSTRB is CA2 and BSY also
 * goes to CA1.
 */
static uint8_t lisa_par_via_pa(void *opaque)
{
    LisaState *s = opaque;
    int v = s->profile ? lisa_profile_data(s->profile) : -1;

    return v < 0 ? 0xff : v;
}

static void lisa_par_via_write_pa(void *opaque, uint8_t val, uint8_t ddr)
{
    LisaState *s = opaque;

    s->par_pa = val;
}

static void lisa_par_via_write_pb(void *opaque, uint8_t val, uint8_t ddr)
{
    LisaState *s = opaque;

    if (s->profile) {
        lisa_profile_control(s->profile, (ddr & 0x10) && !(val & 0x10),
                             !(ddr & 0x08) || (val & 0x08), s->par_pa);
    }
}

static void lisa_par_via_ca2(void *opaque, int level)
{
    LisaState *s = opaque;

    if (!level && s->profile) {
        lisa_profile_strobe(s->profile, s->par_pa);
    }
}

static void lisa_profile_bsy(void *opaque, int n, int level)
{
    LisaState *s = opaque;

    via6522_set_ca1(s->par_via, level);
}

static uint8_t lisa_par_via_pb(void *opaque)
{
    LisaState *s = opaque;
    uint8_t v = 0xff;

    if (s->profile) {
        v &= ~0x01;
        if (lisa_profile_busy(s->profile)) {
            v &= ~0x02;
        }
    }

    /* PB6: DSKDIAG, the floppy controller passed its self test */
    if (!s->fdc_diag) {
        v &= ~0x40;
    }
    return v;
}

static const VIA6522Ports lisa_par_via_ports = {
    .read_pa = lisa_par_via_pa,
    .read_pb = lisa_par_via_pb,
    .write_pa = lisa_par_via_write_pa,
    .write_pb = lisa_par_via_write_pb,
    .ca2 = lisa_par_via_ca2,
};

static void lisa_bus_timeout(void *opaque, int n, int level)
{
    LisaState *s = opaque;

    if (level) {
        s->bus_timeout = true;
    }
}

static void lisa_fdc_diag(void *opaque, int n, int level)
{
    LisaState *s = opaque;

    s->fdc_diag = level;
}

static void lisa_fdc_fdir(void *opaque, int n, int level)
{
    LisaState *s = opaque;

    lisa_set_irq(s, IRQ_FDIR, level);
}

/* -------- machine -------- */

static bool lisa_load_rom(LisaState *s, MachineState *machine, Error **errp)
{
    uint8_t *rom = memory_region_get_ram_ptr(&s->rom);
    g_autofree char *path = NULL;

    if (machine->firmware) {
        /* one 16 KB image, high and low bytes interleaved */
        path = qemu_find_file(QEMU_FILE_TYPE_BIOS, machine->firmware);
        if (!path || load_image_size(path, rom, LISA_ROM_SIZE) !=
            LISA_ROM_SIZE) {
            error_setg(errp, "lisa: cannot load the 16 KB boot ROM '%s'",
                       machine->firmware);
            return false;
        }
        return true;
    }

    /* MAME's two halves: 341-0175 has the high bytes, 341-0176 the low */
    {
        LisaMachineClass *lmc = LISA_MACHINE_GET_CLASS(machine);
        g_autofree char *hi = qemu_find_file(QEMU_FILE_TYPE_BIOS,
                                             lmc->rom_hi);
        g_autofree char *lo = qemu_find_file(QEMU_FILE_TYPE_BIOS,
                                             lmc->rom_lo);
        g_autofree uint8_t *bh = g_malloc(LISA_ROM_SIZE / 2);
        g_autofree uint8_t *bl = g_malloc(LISA_ROM_SIZE / 2);

        if (!hi || !lo ||
            load_image_size(hi, bh, LISA_ROM_SIZE / 2) != LISA_ROM_SIZE / 2 ||
            load_image_size(lo, bl, LISA_ROM_SIZE / 2) != LISA_ROM_SIZE / 2) {
            error_setg(errp, "lisa: no boot ROM: give -bios, or put "
                       "%s and %s where -L points", lmc->rom_hi, lmc->rom_lo);
            return false;
        }
        for (int i = 0; i < LISA_ROM_SIZE / 2; i++) {
            rom[2 * i] = bh[i];
            rom[2 * i + 1] = bl[i];
        }
    }
    return true;
}

static int lisa_post_load(void *opaque, int version_id)
{
    LisaState *s = opaque;

    /* the context indexes sor[] and slr[] */
    if (s->seg_bits > 3) {
        return -EINVAL;
    }
    for (int c = 0; c < 4; c++) {
        for (int i = 0; i < 128; i++) {
            lisa_mmu_decode(s, c, i);
        }
    }
    tlb_flush(CPU(s->cpu));
    lisa_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_lisa = {
    .name = "lisa",
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = lisa_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_2DARRAY(sor, LisaState, 4, 128),
        VMSTATE_UINT16_2DARRAY(slr, LisaState, 4, 128),
        VMSTATE_UINT8(seg_bits, LisaState),
        VMSTATE_BOOL(setup, LisaState),
        VMSTATE_BOOL(diag1, LisaState),
        VMSTATE_BOOL(diag2, LisaState),
        VMSTATE_BOOL(hard_error, LisaState),
        VMSTATE_BOOL(hard_error_mask, LisaState),
        VMSTATE_BOOL(soft_error, LisaState),
        VMSTATE_BOOL(soft_error_mask, LisaState),
        VMSTATE_BOOL(bus_timeout, LisaState),
        VMSTATE_UINT32(bad_parity, LisaState),
        VMSTATE_UINT32(parity_address, LisaState),
        VMSTATE_BOOL(parity_tracking, LisaState),
        VMSTATE_BOOL_ARRAY(irq, LisaState, IRQ_COUNT),
        VMSTATE_UINT16(open_bus, LisaState),
        VMSTATE_UINT8(par_pa, LisaState),
        VMSTATE_UINT8(contrast, LisaState),
        VMSTATE_BOOL(fdc_diag, LisaState),
        VMSTATE_TIMER_PTR(nmi_key_timer, LisaState),
        VMSTATE_END_OF_LIST()
    }
};

/* The 68000's HALT line resets the Lisa: the OS reboots by halting it */
static void lisa_cpu_halted(void *opaque)
{
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

static void lisa_reset(MachineState *machine, ResetType type)
{
    LisaState *s = LISA_MACHINE(machine);
    CPUState *cs = CPU(s->cpu);
    uint8_t *rom = memory_region_get_ram_ptr(&s->rom);

    qemu_devices_reset(type);
    cpu_reset(cs);

    for (int c = 0; c < 4; c++) {
        for (int i = 0; i < 128; i++) {
            s->sor[c][i] = 0;
            s->slr[c][i] = 0;
            lisa_mmu_decode(s, c, i);
        }
    }
    s->seg_bits = 0;
    s->setup = true;
    s->diag1 = false;
    s->diag2 = false;
    s->hard_error = false;
    s->hard_error_mask = true;
    s->soft_error = false;
    s->soft_error_mask = true;
    s->bus_timeout = false;
    s->bad_parity = ~0u;
    s->parity_tracking = false;
    s->open_bus = 0;
    memset(s->irq, 0, sizeof(s->irq));
    lisa_update_irq(s);
    tlb_flush(cs);
    /*
     * RAM is seen through several views (see lisa_init), and a write
     * through one does not drop code translated through another: after a
     * reboot loads new code at the same addresses, drop it all.
     */
    queue_tb_flush(cs);

    /* the reset vector comes from the ROM, at 0 in setup mode */
    s->cpu->env.aregs[7] = ldl_be_p(rom);
    s->cpu->env.pc = ldl_be_p(rom + 4);
}

static void lisa_init(MachineState *machine)
{
    LisaState *s = LISA_MACHINE(machine);
    LisaMachineClass *lmc = LISA_MACHINE_GET_CLASS(machine);
    MemoryRegion *sysmem = get_system_memory();
    SysBusDevice *sbd;
    DeviceState *dev;
    DriveInfo *dinfo;
    g_autofree uint8_t *vprom = NULL;
    g_autofree char *vpath = NULL;
    Error *err = NULL;
    int vsize;

    if (machine->ram_size > LISA_PHYS_SIZE ||
        machine->ram_size % (128 * KiB)) {
        error_report("lisa: memory is in 128 KB steps up to 2 MB");
        exit(1);
    }

    s->cpu = M68K_CPU(cpu_create(machine->cpu_type));
    m68k_cpu_set_board_mmu(s->cpu, lisa_mmu_translate, s);
    /* the 68000 waits for the E clock when it reaches the VIAs */
    icount_enable_wait_states();
    m68k_cpu_set_board_halt(s->cpu, lisa_cpu_halted, s);
    s->nmi_key_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lisa_nmi_key_end, s);
    vmstate_register(NULL, 0, &vmstate_lisa, s);


    /* physical memory: the RAM at the top of 2 MB, mirrored above */
    s->ram_base = LISA_PHYS_SIZE - machine->ram_size;
    memory_region_init(&s->phys, NULL, "lisa-phys", LISA_PHYS_SIZE);
    memory_region_init_io(&s->empty, NULL, &lisa_empty_ops, s, "lisa-empty",
                          LISA_PHYS_SIZE);
    memory_region_add_subregion(&s->phys, 0, &s->empty);
    memory_region_init_ram(&s->ram, NULL, "lisa.ram",
                           machine->ram_size, &error_fatal);
    memory_region_init_alias(&s->ram_phys, NULL, "lisa.ram-phys", &s->ram, 0,
                             machine->ram_size);
    memory_region_add_subregion_overlap(&s->phys, s->ram_base, &s->ram_phys,
                                        1);
    memory_region_init(&s->mem_space, NULL, "lisa-mem", MEM_SPACE_SIZE);
    for (int i = 0; i < 2; i++) {
        memory_region_init_alias(&s->mem_copy[i], NULL, "lisa-phys-copy",
                                 &s->phys, 0, LISA_PHYS_SIZE);
        memory_region_add_subregion(&s->mem_space, i * LISA_PHYS_SIZE,
                                    &s->mem_copy[i]);
    }

    /* the special I/O space: ROM and MMU registers in every segment */
    memory_region_init_rom(&s->rom, NULL, "lisa.rom", LISA_ROM_SIZE,
                           &error_fatal);
    /* qtest runs without the ROMs, which are not in the tree */
    if (!lisa_load_rom(s, machine, &err)) {
        if (!qtest_enabled()) {
            error_report_err(err);
            exit(1);
        }
        error_free(err);
        err = NULL;
    }
    memory_region_init_io(&s->mmu_regs, NULL, &lisa_mmu_regs_ops, s,
                          "lisa-mmu", SIO_SPACE_SIZE);
    memory_region_init(&s->sio_space, NULL, "lisa-special", SIO_SPACE_SIZE);
    for (int i = 0; i < 128; i++) {
        g_autofree char *name = g_strdup_printf("lisa.rom-%d", i);
        g_autofree char *mname = g_strdup_printf("lisa-mmu-%d", i);

        memory_region_init_alias(&s->rom_alias[i], NULL, name, &s->rom, 0,
                                 LISA_ROM_SIZE);
        memory_region_add_subregion(&s->sio_space, i << 17,
                                    &s->rom_alias[i]);
        memory_region_init_alias(&s->mmu_alias[i], NULL, mname, &s->mmu_regs,
                                 (i << 17) + 0x8000, 0x4000);
        memory_region_add_subregion(&s->sio_space, (i << 17) + 0x8000,
                                    &s->mmu_alias[i]);
    }

    /* the I/O space: 64 KB, mirrored */
    memory_region_init(&s->io_block, NULL, "lisa-io", 64 * KiB);
    memory_region_init_io(&s->io_unused, NULL, &lisa_unused_ops, s,
                          "lisa-io-unused", 64 * KiB);
    memory_region_add_subregion_overlap(&s->io_block, 0, &s->io_unused, -1);
    memory_region_init_io(&s->slots, NULL, &lisa_slots_ops, s, "lisa-slots",
                          0xc000);
    memory_region_add_subregion(&s->io_block, 0, &s->slots);
    memory_region_init_io(&s->misc_io, NULL, &lisa_misc_ops, s, "lisa-misc",
                          0x2000);
    memory_region_add_subregion(&s->io_block, 0xe000, &s->misc_io);
    memory_region_init(&s->io_space, NULL, "lisa-io-space", IO_SPACE_SIZE);
    for (int i = 0; i < ARRAY_SIZE(s->io_mirror); i++) {
        memory_region_init_alias(&s->io_mirror[i], NULL, "lisa-io-mirror",
                                 &s->io_block, 0, 64 * KiB);
        memory_region_add_subregion(&s->io_space, i * 64 * KiB,
                                    &s->io_mirror[i]);
    }

    memory_region_init_io(&s->parity_space, NULL, &lisa_parity_ops, s,
                          "lisa-parity", MEM_SPACE_SIZE);

    memory_region_add_subregion(sysmem, MEM_WIN, &s->mem_space);
    memory_region_add_subregion(sysmem, IO_WIN, &s->io_space);
    memory_region_add_subregion(sysmem, SIO_WIN, &s->sio_space);
    memory_region_add_subregion(sysmem, PAR_WIN, &s->parity_space);

    /* the video, with its state ROM */
    vprom = g_malloc0(256);
    vpath = qemu_find_file(QEMU_FILE_TYPE_BIOS, lmc->vidstate);
    vsize = vpath ? load_image_size(vpath, vprom, 256) : -1;
    if (vsize != 256) {
        if (!qtest_enabled()) {
            error_report("lisa: no video state ROM: put %s where -L points",
                         lmc->vidstate);
            exit(1);
        }
        /* for qtest, a frame of one line of 64 steps */
        memset(vprom, 0, 256);
        vprom[63] = 0x09;
    }
    dev = qdev_new(TYPE_LISA_VIDEO);
    s->video = LISA_VIDEO(dev);
    lisa_video_set_rom(s->video, vprom);
    object_property_set_link(OBJECT(dev), "ram", OBJECT(&s->ram_phys),
                             &error_abort);
    qdev_prop_set_uint32(dev, "ram-base", s->ram_base);
    qdev_prop_set_uint64(dev, "phys-window", MEM_WIN);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qemu_allocate_irq(lisa_set_irq, s, IRQ_VINT));

    /* the keyboard VIA, at $FCDC01, and the parallel VIA, at $FCD801 */
    /* the speaker, on the keyboard VIA's shift register */
    dev = qdev_new(TYPE_LISA_SPEAKER);
    s->speaker = LISA_SPEAKER(dev);
    qdev_prop_set_uint32(dev, "clock", lmc->via_hz);
    if (machine->audiodev) {
        qdev_prop_set_string(dev, "audiodev", machine->audiodev);
    }
    object_property_add_child(OBJECT(machine), "speaker", OBJECT(dev));
    qdev_realize_and_unref(dev, NULL, &error_fatal);

    dev = qdev_new(TYPE_VIA6522);
    s->kbd_via = VIA6522(dev);
    qdev_prop_set_uint32(dev, "frequency", lmc->via_hz);
    qdev_prop_set_uint8(dev, "reg-shift", 1);
    qdev_prop_set_bit(dev, "odd-only", true);
    qdev_prop_set_bit(dev, "e-sync", true);
    object_property_add_child(OBJECT(machine), "kbd-via", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    via6522_set_ports(s->kbd_via, &lisa_kbd_via_ports, s);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qemu_allocate_irq(lisa_set_irq, s, IRQ_KBDVIA));
    /* only A1-A4 decode: it is all over $DC00-$DFFF ($DD81 in the ROM) */
    for (int i = 0; i < ARRAY_SIZE(s->kbd_via_alias); i++) {
        memory_region_init_alias(&s->kbd_via_alias[i], NULL, "lisa-kbd-via",
                                 sysbus_mmio_get_region(SYS_BUS_DEVICE(dev),
                                                        0), 0, 0x20);
        memory_region_add_subregion(&s->io_block, 0xdc00 + i * 0x20,
                                    &s->kbd_via_alias[i]);
    }

    dev = qdev_new(TYPE_VIA6522);
    s->par_via = VIA6522(dev);
    qdev_prop_set_uint32(dev, "frequency", lmc->via_hz);
    qdev_prop_set_uint8(dev, "reg-shift", 3);
    qdev_prop_set_bit(dev, "odd-only", true);
    qdev_prop_set_bit(dev, "e-sync", true);
    object_property_add_child(OBJECT(machine), "par-via", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    via6522_set_ports(s->par_via, &lisa_par_via_ports, s);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qemu_allocate_irq(lisa_set_irq, s, IRQ_PARVIA));
    /* only A3-A6 decode: it is all over $D800-$DBFF ($D901 in the ROM) */
    for (int i = 0; i < ARRAY_SIZE(s->par_via_alias); i++) {
        memory_region_init_alias(&s->par_via_alias[i], NULL, "lisa-par-via",
                                 sysbus_mmio_get_region(SYS_BUS_DEVICE(dev),
                                                        0), 0, 0x80);
        memory_region_add_subregion(&s->io_block, 0xd800 + i * 0x80,
                                    &s->par_via_alias[i]);
    }

    /* a ProFile on the parallel port: the first hard disk (-hda) */
    dinfo = drive_get(IF_IDE, 0, 0);
    if (dinfo) {
        dev = qdev_new(TYPE_LISA_PROFILE);
        s->profile = LISA_PROFILE(dev);
        qdev_prop_set_drive_err(dev, "drive", blk_by_legacy_dinfo(dinfo),
                                &error_fatal);
        /* the Lisa 2/10's parallel port holds its internal Widget */
        qdev_prop_set_bit(dev, "widget", lmc->widget);
        object_property_add_child(OBJECT(machine), "profile", OBJECT(dev));
        qdev_realize_and_unref(dev, NULL, &error_fatal);
        qdev_connect_gpio_out_named(dev, "bsy", 0,
                                    qemu_allocate_irq(lisa_profile_bsy, s,
                                                      0));
        via6522_set_ca1(s->par_via, 1);
    }

    /* the COPS */
    dev = qdev_new(TYPE_LISA_COPS);
    s->cops = LISA_COPS(dev);
    object_property_set_link(OBJECT(dev), "via", OBJECT(s->kbd_via),
                             &error_abort);
    object_property_add_child(OBJECT(machine), "cops", OBJECT(dev));
    qdev_realize_and_unref(dev, NULL, &error_fatal);
    qdev_connect_gpio_out_named(dev, "nmi", 0,
                                qemu_allocate_irq(lisa_nmi_key, s, 0));

    /* the floppy controller, its shared RAM at $FCC001 */
    dev = qdev_new(TYPE_LISA_FDC);
    s->fdc = LISA_FDC(dev);
    qdev_prop_set_string(dev, "rom", lmc->fdc_rom);
    qdev_prop_set_bit(dev, "iwm", lmc->iwm);
    /*
     * The Lisa 1's two Twiggy drives are on DR1 (upper) and DR2 (lower);
     * the Lisa 2's one Sony drive is on DR2.
     */
    qdev_prop_set_uint32(dev, "drive0-type",
                         lmc->drives > 1 ? lmc->drive_type : LISA_DRIVE_NONE);
    qdev_prop_set_uint32(dev, "drive1-type", lmc->drive_type);
    for (int i = 0; i < lmc->drives; i++) {
        int slot = lmc->drives > 1 ? i : 1;

        dinfo = drive_get(IF_FLOPPY, 0, i);
        if (dinfo) {
            qdev_prop_set_drive_err(dev, slot ? "drive1" : "drive0",
                                    blk_by_legacy_dinfo(dinfo),
                                    &error_fatal);
        }
    }
    object_property_add_child(OBJECT(machine), "fdc", OBJECT(dev));
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    qdev_connect_gpio_out_named(dev, "fdir", 0,
                                qemu_allocate_irq(lisa_fdc_fdir, s, 0));
    qdev_connect_gpio_out_named(dev, "diag", 0,
                                qemu_allocate_irq(lisa_fdc_diag, s, 0));
    qdev_connect_gpio_out_named(dev, "bus-timeout", 0,
                                qemu_allocate_irq(lisa_bus_timeout, s, 0));
    memory_region_add_subregion(&s->io_block, 0xc000,
                                sysbus_mmio_get_region(sbd, 0));

    /* the SCC: B control, A control, B data, A data at $FCD241 (or $D201) */
    dev = qdev_new(TYPE_ESCC);
    s->scc = dev;
    qdev_prop_set_uint32(dev, "disabled", 0);
    qdev_prop_set_uint32(dev, "frequency", LISA_SCC_HZ);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    qdev_prop_set_bit(dev, "bit_swap", true);
    qdev_prop_set_bit(dev, "vector-readback", true);
    qdev_prop_set_chr(dev, "chrA", serial_hd(0));
    qdev_prop_set_chr(dev, "chrB", serial_hd(1));
    qdev_prop_set_uint32(dev, "chnBtype", 0);
    qdev_prop_set_uint32(dev, "chnAtype", 0);
    object_property_add_child(OBJECT(machine), "scc", OBJECT(dev));
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, qemu_allocate_irq(lisa_set_irq, s, IRQ_SCC_B));
    sysbus_connect_irq(sbd, 1, qemu_allocate_irq(lisa_set_irq, s, IRQ_SCC_A));
    /* it decodes only A1 and A2: it is all over $D200-$D2FF */
    for (int i = 0; i < ARRAY_SIZE(s->scc_alias); i++) {
        memory_region_init_alias(&s->scc_alias[i], NULL, "lisa-scc",
                                 sysbus_mmio_get_region(sbd, 0), 0, 8);
        memory_region_add_subregion(&s->io_block, 0xd200 + i * 8,
                                    &s->scc_alias[i]);
    }
}

static void lisa_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    LisaMachineClass *lmc = LISA_MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        M68K_CPU_TYPE_NAME("m68000"),
        NULL
    };

    mc->init = lisa_init;
    mc->reset = lisa_reset;
    mc->default_cpu_type = M68K_CPU_TYPE_NAME("m68000");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 1 * MiB;
    mc->max_cpus = 1;
    mc->minimum_page_bits = LISA_PAGE_BITS;
    /* -hda is the ProFile, -fda the floppy */
    mc->block_default_type = IF_IDE;
    mc->no_cdrom = 1;
    machine_add_audiodev_property(mc);
    lmc->rom_hi = "341-0175-h";
    lmc->rom_lo = "341-0176-h";
    lmc->vidstate = "vidstate.rom";
    lmc->via_hz = LISA_VIA_HZ;
}

static void lisa1_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    LisaMachineClass *lmc = LISA_MACHINE_CLASS(oc);

    mc->desc = "Apple Lisa (two Twiggy drives)";
    lmc->fdc_rom = "341-0138f.bin";
    lmc->drive_type = LISA_DRIVE_TWIGGY;
    lmc->drives = 2;
}

static void lisa2_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    LisaMachineClass *lmc = LISA_MACHINE_CLASS(oc);

    mc->desc = "Apple Lisa 2/5 (one 400K drive)";
    lmc->fdc_rom = "341-0290-b";
    lmc->drive_type = LISA_DRIVE_SONY;
    lmc->drives = 1;
}

static void lisa210_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    LisaMachineClass *lmc = LISA_MACHINE_CLASS(oc);

    mc->desc = "Apple Lisa 2/10 (one 400K drive, internal hard disk)";
    lmc->fdc_rom = "341-0281-d";
    lmc->iwm = true;
    lmc->widget = true;
    lmc->via_hz = LISA_VIA_FAST_HZ;
    lmc->drive_type = LISA_DRIVE_SONY;
    lmc->drives = 1;
}

/*
 * The Macintosh XL: a Lisa 2/10 with boot ROM 3A (341-0347-A, 341-0346-A)
 * and the screen kit, whose video state ROM (341-0348-A, no serial number
 * in it) gives square pixels on a 608x431 screen.  It runs MacWorks XL.
 */
static void macxl_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    LisaMachineClass *lmc = LISA_MACHINE_CLASS(oc);

    lisa210_machine_class_init(oc, data);
    mc->desc = "Apple Macintosh XL (Lisa 2/10 with boot ROM 3A and the "
               "screen kit)";
    lmc->rom_hi = "341-0347-a";
    lmc->rom_lo = "341-0346-a";
    lmc->vidstate = "341-0348-a";
}

static const TypeInfo lisa_machine_types[] = {
    {
        .name = TYPE_LISA_MACHINE,
        .parent = TYPE_MACHINE,
        .abstract = true,
        .instance_size = sizeof(LisaState),
        .class_size = sizeof(LisaMachineClass),
        .class_init = lisa_machine_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("lisa"),
        .parent = TYPE_LISA_MACHINE,
        .class_init = lisa1_machine_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("lisa2"),
        .parent = TYPE_LISA_MACHINE,
        .class_init = lisa2_machine_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("lisa210"),
        .parent = TYPE_LISA_MACHINE,
        .class_init = lisa210_machine_class_init,
    }, {
        .name = MACHINE_TYPE_NAME("macxl"),
        .parent = TYPE_LISA_MACHINE,
        .class_init = macxl_machine_class_init,
    },
};

DEFINE_TYPES(lisa_machine_types)
