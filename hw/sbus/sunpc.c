/*
 * SunPC card (501-4230): a PC's 133 MHz 5x86 on an SBus card
 *
 * The card has the processor, its cache and one chip, "Limbo". The PC's
 * memory is in the Sun: Limbo turns the 5x86's memory cycles into DVMA. It
 * has the master interrupt controller and the timer of a PC. For everything
 * else (a "cycle fault") it stops the 5x86 in the middle of the bus cycle,
 * interrupts the Sun and waits until Sun's SunPC program has done the work.
 *
 * There is no documentation. The registers are what SunPC 4.2's driver and
 * program use, and the names of the fault bits are the ones that it prints.
 *
 * The 5x86 is 86Box's interpreter in a thread of its own, see sunpc86/.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "hw/core/qdev-properties.h"
#include "hw/sbus/sbus_card.h"
#include "migration/blocker.h"
#include "system/dma.h"
#include "system/memory.h"
#include "trace.h"
#include "sunpc86/sunpc_cpu.h"

#define TYPE_SUNPC "sun-sunpc-sbus"
OBJECT_DECLARE_SIMPLE_TYPE(SunPCState, SUNPC)

#define CREGS_OFFSET        0x10000
#define SREGS_OFFSET        0x20000
#define TREGS_OFFSET        0x30000
#define CREGS_SIZE          0x80
#define SREGS_SIZE          0x68
#define TREGS_SIZE          0x0c

/* cregs */
#define CTL                 0x00
#define     CTL_A20_MASK        0x20000000
#define     CTL_HOLD            0x10000000
#define     CTL_RUN             0x08000000
#define     CTL_VECTOR_SHIFT    17
#define     CTL_STEP            0x00004000
#define HSK                 0x04
#define     HSK_FAULT           0x80000000
#define     HSK_FAULT_CLR       0x40000000
#define     HSK_FERR            0x04000000      /* the program raises IRQ 13 */
#define     HSK_IRQ_EN          0x02000000
#define     HSK_IRQ_DIS         0x01000000
#define     HSK_EVENTS          0xac810000
#define     HSK_INT             0x00040000      /* INTR with CTL's vector */
#define     HSK_INT_CLR         0x00020000
#define     HSK_TIMER2          0x00010000
#define     HSK_GPIO_REQ        0x00002000
#define     HSK_GPIO_REL        0x00001000
#define     HSK_GPIO_GRANT      0x00000800
#define     HSK_VIDEO_REQ       0x00000200
#define     HSK_VIDEO_REL       0x00000100
#define     HSK_VIDEO_GRANT     0x00000080
#define FAULT               0x08
#define     FAULT_SPECIAL       0x04000000
#define     FAULT_TRAP_ALL      0x02000000
#define     FAULT_PIC_INIT      0x00800000
#define     FAULT_SR            0x00400000
#define     FAULT_GR            0x00200000
#define     FAULT_IO            0x00010000
#define CACHE               0x0c
#define     CACHE_FLUSHING      0x08000000
#define CACHE_TAG           0x14
#define CYCLE_ADDR          0x20
#define CYCLE               0x24
#define     CYCLE_BE_SHIFT      28
#define     CYCLE_MEM           0x08000000
#define     CYCLE_DATA          0x04000000
#define     CYCLE_WRITE         0x02000000
#define     CYCLE_HLDA          0x00000080
#define WRITE_DATA          0x28
#define READ_DATA           0x38
#define IOCTL               0x40
#define     IOCTL_TIMER         0x80000000
#define     IOCTL_T2_MANY       0x40000000
#define     IOCTL_T2_ONCE       0x20000000
#define     IOCTL_T2_INT        0x10000000
#define     IOCTL_PIC           0x08000000
#define     IOCTL_GPIO_ACK      0x00800000
#define VIDEO               0x48
#define     VIDEO_BASE          0xfffe0000
#define     VIDEO_ON            0x00008000
#define     VIDEO_LINEAR        0x00000800      /* graphics register 5 */
#define     VIDEO_WRITE_MODE_SHIFT 9
#define     VIDEO_READ_MODE     0x00000100
#define REVISION            0x7c

/* sregs */
#define MEM_MASK            0x00
#define MEM_BASE            0x04
#define TIMER0              0x10
#define TIMER2              0x18
#define TMODE0              0x1c
#define TMODE2              0x24
#define TIMER_CTL           0x38
#define     TIMER_CTL_GATE2     0x80000000
#define PIC_MASK            0x3c
#define PIC_STATE           0x40        /* ISR 31-24, IRR 23-16 */
#define PIC_REQ             0x48        /* IRR 31-24, slave vector, base */
#define VGA0                0x4c
#define VGA1                0x50
#define VGA_LATCH           0x54

#define PIT_HZ              1193182
#define PAGE_BITS           12
#define PAGES               (64 * MiB >> PAGE_BITS)
#define A20                 0x00100000
#define VGA_START           0xa0000
#define VGA_END             0xc0000
#define SLICE               4000

typedef struct SunPCTimer {
    uint16_t latch;             /* what the count starts from */
    uint16_t held;              /* by a latch command */
    uint8_t mode;               /* the control word */
    bool is_held;
    bool write_msb, read_msb;
    int64_t start;
} SunPCTimer;

typedef struct SunPCVideoPage {
    uint32_t tag;
    uint8_t *p;
} SunPCVideoPage;

struct SunPCState {
    SBusCard parent_obj;

    MemoryRegion cregs_mr, sregs_mr, tregs_mr;
    QemuThread thread;
    QEMUBH *irq_bh;
    QEMUTimer *tick;
    Error *blocker;

    /*
     * The lock is for all that follows; it is taken inside of the BQL. For
     * the 5x86's memory cycles it would be too slow: they read MEM_MASK,
     * MEM_BASE and VIDEO without it, see pc_page() and video_on().
     */
    QemuMutex lock;
    QemuCond wake;              /* for the thread */
    QemuCond parked;            /* from it */
    uint32_t cregs[CREGS_SIZE / 4];
    uint32_t sregs[SREGS_SIZE / 4];
    bool quit;
    bool reset;                 /* begin at the reset vector */
    bool stopped;               /* no cycle is in progress */
    uint8_t irr, isr, imr;
    bool ferr_seen;             /* IRQ 13 is requested, or port 0xf0 written */
    bool read_isr;
    SunPCTimer pit[3];

    /* the thread's own */
    bool abandon;               /* a reset came during this instruction */
    bool booted;
    uint8_t boot_code[16];
    uint8_t *page[PAGES];
    SunPCVideoPage video[256];
};

static bool cpu_wanted(SunPCState *s)
{
    return (s->cregs[CTL / 4] & (CTL_RUN | CTL_HOLD)) == CTL_RUN;
}

/* The Sun's interrupt line; the thread has no BQL to set it itself */

static void sunpc_irq_bh(void *opaque)
{
    SunPCState *s = opaque;
    uint32_t hsk;

    WITH_QEMU_LOCK_GUARD(&s->lock) {
        hsk = s->cregs[HSK / 4];
    }
    sbus_card_set_irq(&s->parent_obj, 0, 4,
                      (hsk & HSK_IRQ_EN) && (hsk & HSK_EVENTS));
}

/*
 * The master interrupt controller. Its requests are edges, from Sun's program
 * or the timer.
 */

static int pic_pending(SunPCState *s)
{
    unsigned irr = s->irr & ~s->imr;

    if (!(s->cregs[IOCTL / 4] & IOCTL_PIC) || !irr) {
        return -1;
    }
    if (s->isr && ctz32(s->isr) <= ctz32(irr)) {
        return -1;
    }
    return ctz32(irr);
}

static void pic_update(SunPCState *s)
{
    sunpc_cpu_set_intr((s->cregs[HSK / 4] & HSK_INT) || pic_pending(s) >= 0);
    qemu_cond_broadcast(&s->wake);
}

/*
 * The FERR# pin. The program raises IRQ 13 each time it sees HSK_FERR and never
 * clears the bit. It follows the pin until that request comes: a real 5x86 is
 * in its handler before the program looks again, but this one's thread may not
 * be, and one error would raise several. That a write to port 0xf0 ends it too,
 * and lets the 5x86 go on with IGNNE#, is how a PC does it: the program has
 * nothing at that port. Called with the lock.
 */
static void ferr_update(SunPCState *s)
{
    uint32_t hsk = s->cregs[HSK / 4];
    bool level = sunpc_cpu_ferr() && !s->ferr_seen;

    if (level == !!(hsk & HSK_FERR)) {
        return;
    }
    s->cregs[HSK / 4] = hsk ^ HSK_FERR;
    trace_sunpc_ferr(level);
    qemu_bh_schedule(s->irq_bh);
}

static int sunpc_intack(void *opaque)
{
    SunPCState *s = opaque;
    uint32_t req;
    int vector = -1, irq;

    QEMU_LOCK_GUARD(&s->lock);
    if (s->cregs[HSK / 4] & HSK_INT) {
        s->cregs[HSK / 4] &= ~HSK_INT;
        vector = (s->cregs[CTL / 4] >> CTL_VECTOR_SHIFT) & 0xff;
    } else {
        irq = pic_pending(s);
        if (irq >= 0) {
            req = s->sregs[PIC_REQ / 4];
            s->irr &= ~(1 << irq);
            if (!(req & 4)) {                   /* not automatic EOI */
                s->isr |= 1 << irq;
            }
            vector = irq == 2 ? (req >> 8) & 0xff : (req & 0xf8) | irq;
        }
    }
    pic_update(s);
    trace_sunpc_intack(vector);
    return vector;
}

static void pic_write(SunPCState *s, unsigned port, uint8_t val)
{
    if (port & 1) {
        s->imr = val;
    } else if (val & 8) {
        if (val & 2) {
            s->read_isr = val & 1;
        }
    } else if ((val & 0x60) == 0x60) {
        s->isr &= ~(1 << (val & 7));
    } else if (val & 0x20) {
        s->isr &= s->isr - 1;
    }
    pic_update(s);
}

/* The timer */

static uint32_t pit_period(SunPCTimer *t)
{
    return t->latch ? t->latch : 0x10000;
}

static uint16_t pit_count(SunPCTimer *t)
{
    uint64_t n = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->start,
                          PIT_HZ, NANOSECONDS_PER_SECOND);
    uint32_t period = pit_period(t);

    switch ((t->mode >> 1) & 3) {
    case 2:
        return period - n % period;
    case 3:
        return (period - n * 2 % period) & ~1;
    default:
        return period - n;
    }
}

static void pit_arm(SunPCState *s)
{
    SunPCTimer *t = &s->pit[0];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t len = muldiv64(pit_period(t), NANOSECONDS_PER_SECOND, PIT_HZ);

    if (!(s->cregs[IOCTL / 4] & IOCTL_TIMER)) {
        timer_del(s->tick);
    } else if (t->mode & 4) {
        timer_mod(s->tick, t->start + ((now - t->start) / len + 1) * len);
    } else if (now < t->start + len) {
        timer_mod(s->tick, t->start + len);
    }
}

static void sunpc_tick(void *opaque)
{
    SunPCState *s = opaque;

    QEMU_LOCK_GUARD(&s->lock);
    s->irr |= 1;
    pic_update(s);
    pit_arm(s);
}

static void pit_write(SunPCState *s, unsigned port, uint8_t val)
{
    SunPCTimer *t;
    unsigned access, n = port & 3;

    if (n == 3) {
        n = val >> 6;
        if (n == 3) {
            return;
        }
        t = &s->pit[n];
        if (!(val & 0x30)) {
            if (!t->is_held) {
                t->held = pit_count(t);
                t->is_held = true;
            }
            return;
        }
        t->mode = val & 0x3f;
        t->is_held = t->write_msb = t->read_msb = false;
        if (n != 1) {
            s->sregs[(n ? TMODE2 : TMODE0) / 4] =
                (val & 0x0e) << 2 | (val & 0x30) << 2;
        }
        return;
    }
    t = &s->pit[n];
    access = (t->mode >> 4) & 3;
    if (access == 2 || (access == 3 && t->write_msb)) {
        t->latch = access == 2 ? val << 8 : (t->latch & 0xff) | val << 8;
        t->write_msb = false;
    } else {
        t->latch = access == 3 ? (t->latch & 0xff00) | val : val;
        t->write_msb = access == 3;
    }
    if (t->write_msb) {
        return;
    }
    t->start = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (n == 0) {
        s->sregs[TIMER0 / 4] = t->latch;
        pit_arm(s);
    } else if (n == 2) {
        s->sregs[TIMER2 / 4] = t->latch;
        if ((s->cregs[IOCTL / 4] & IOCTL_T2_INT) &&
            (s->cregs[IOCTL / 4] & (IOCTL_T2_MANY | IOCTL_T2_ONCE))) {
            s->cregs[IOCTL / 4] &= ~IOCTL_T2_ONCE;
            s->cregs[HSK / 4] |= HSK_TIMER2;
            qemu_bh_schedule(s->irq_bh);
        }
    }
}

static uint8_t pit_read(SunPCState *s, unsigned port)
{
    SunPCTimer *t;
    unsigned access;
    uint16_t count;
    bool msb;

    if ((port & 3) == 3) {
        return 0xff;
    }
    t = &s->pit[port & 3];
    access = (t->mode >> 4) & 3;
    count = t->is_held ? t->held : pit_count(t);
    msb = access == 2 || (access == 3 && t->read_msb);
    if (access == 3) {
        t->read_msb = !t->read_msb;
    }
    if (access != 3 || msb) {
        t->is_held = false;
    }
    return msb ? count >> 8 : count;
}

/*
 * The 5x86's side, in its thread
 */

/* Stop in the middle of a cycle until Sun's program has completed it */
static uint32_t cycle_fault(SunPCState *s, uint32_t flag, uint32_t type,
                            uint32_t addr, uint32_t data, unsigned size)
{
    unsigned lane = addr & 3;
    uint32_t be = MAKE_64BIT_MASK(lane, size) & 0xf;
    uint32_t ret;

    QEMU_LOCK_GUARD(&s->lock);
    if (s->abandon) {
        return 0xffffffff;
    }
    ferr_update(s);
    s->cregs[CYCLE_ADDR / 4] = addr;
    s->cregs[CYCLE / 4] = be << CYCLE_BE_SHIFT | type;
    s->cregs[WRITE_DATA / 4] = data << (lane * 8);
    s->cregs[FAULT / 4] = flag;
    s->cregs[HSK / 4] |= HSK_FAULT;
    trace_sunpc_fault(flag, s->cregs[CYCLE / 4], addr, data);
    qemu_bh_schedule(s->irq_bh);
    qemu_cond_broadcast(&s->parked);
    while (s->cregs[HSK / 4] & HSK_FAULT) {
        if (s->quit || s->reset || !(s->cregs[CTL / 4] & CTL_RUN)) {
            s->cregs[HSK / 4] &= ~HSK_FAULT;
            s->abandon = true;
            sunpc_cpu_stop();
            return 0xffffffff;
        }
        qemu_cond_wait(&s->wake, &s->lock);
    }
    s->cregs[FAULT / 4] = 0;
    /* what the cycle did may be to switch A20 */
    sunpc_cpu_mask_a20(s->cregs[CTL / 4] & CTL_A20_MASK);
    ret = s->cregs[READ_DATA / 4] >> (lane * 8);
    trace_sunpc_fault_done(ret);
    return size == 4 ? ret : extract32(ret, 0, size * 8);
}

/* A cycle of up to 4 bytes that may cross a dword is two */
static uint32_t bus_cycle(SunPCState *s, uint32_t flag, uint32_t type,
                          uint32_t addr, uint32_t data, unsigned size)
{
    unsigned first = MIN(size, 4 - (addr & 3));
    uint32_t ret;

    ret = cycle_fault(s, flag, type, addr, data, first);
    if (first < size) {
        ret |= cycle_fault(s, flag, type, addr + first, data >> (first * 8),
                           size - first) << (first * 8);
    }
    return ret;
}

/*
 * A page of the Sun's memory. The program locks the PC's memory for as long as
 * it has the card open, so the pointer is good until the next reset. NULL for
 * what is not RAM: that has a bounce buffer, which goes away with the unmap.
 */
static uint8_t *dvma_page(SunPCState *s, uint32_t dvma)
{
    dma_addr_t len = 1 << PAGE_BITS;
    ram_addr_t offset;
    bool is_ram;
    uint8_t *p;

    RCU_READ_LOCK_GUARD();

    p = dma_memory_map(&s->parent_obj.dma_as,
                       dvma & ~MAKE_64BIT_MASK(0, PAGE_BITS), &len,
                       DMA_DIRECTION_FROM_DEVICE, MEMTXATTRS_UNSPECIFIED);
    if (!p) {
        return NULL;
    }
    is_ram = memory_region_from_host(p, &offset);
    dma_memory_unmap(&s->parent_obj.dma_as, p, len, DMA_DIRECTION_FROM_DEVICE,
                     0);
    return is_ram && len == 1 << PAGE_BITS ? p : NULL;
}

/*
 * The page that is at the 5x86's address. This is without the lock: the program
 * sets the two registers only while it holds the 5x86 in reset, and starting it
 * again takes the lock and empties page[].
 */
static uint8_t *pc_page(SunPCState *s, uint32_t addr)
{
    unsigned n = addr >> PAGE_BITS;

    if (n >= PAGES || (addr & qatomic_read(&s->sregs[MEM_MASK / 4]))) {
        return NULL;
    }
    if (!s->page[n]) {
        s->page[n] = dvma_page(s, qatomic_read(&s->sregs[MEM_BASE / 4]) + addr);
    }
    return s->page[n];
}

/*
 * The VGA's memory, when the card does the VGA's work. That is in the Sun too,
 * but the four planes are not apart there: a VGA address is 4 bytes with 8
 * pixels of 4 bits, the leftmost one first. In 256 color modes a pixel is a
 * byte.
 */

static uint8_t *video_ptr(SunPCState *s, uint32_t offset)
{
    uint32_t dvma = (s->cregs[VIDEO / 4] & VIDEO_BASE) + offset;
    uint32_t tag = dvma >> PAGE_BITS;
    SunPCVideoPage *v = &s->video[tag % ARRAY_SIZE(s->video)];

    if (!v->p || v->tag != tag) {
        v->tag = tag;
        v->p = dvma_page(s, dvma);
        if (!v->p) {
            return NULL;
        }
    }
    return v->p + extract32(dvma, 0, PAGE_BITS);
}

/* 0xff for each plane whose bit is set */
static uint32_t plane_mask(unsigned planes)
{
    return ((planes & 1) | (planes & 2) << 7 | (planes & 4) << 14 |
            (planes & 8) << 21) * 0xff;
}

/* From 8 pixels of 4 bits to a byte for each plane, and back */
static uint32_t to_planes(uint32_t pixels)
{
    uint32_t planes = 0;

    for (unsigned i = 0; i < 32; i++) {
        planes |= ((pixels >> i) & 1) << ((i & 3) * 8 + (i >> 2));
    }
    return planes;
}

static uint32_t to_pixels(uint32_t planes)
{
    uint32_t pixels = 0;

    for (unsigned i = 0; i < 32; i++) {
        pixels |= ((planes >> ((i & 3) * 8 + (i >> 2))) & 1) << i;
    }
    return pixels;
}

static uint8_t video_read_byte(SunPCState *s, uint32_t offset)
{
    uint32_t ctl = s->cregs[VIDEO / 4];
    uint32_t v0 = s->sregs[VGA0 / 4], v1 = s->sregs[VGA1 / 4];
    uint32_t latch, diff;
    uint8_t *p;

    if (ctl & VIDEO_LINEAR) {
        p = video_ptr(s, offset);
        return p ? *p : 0xff;
    }
    p = video_ptr(s, offset * 4);
    if (!p) {
        return 0xff;
    }
    latch = to_planes(ldl_be_p(p));
    s->sregs[VGA_LATCH / 4] = latch;
    if (!(ctl & VIDEO_READ_MODE)) {
        return latch >> (((v1 >> 24) & 3) * 8);
    }
    diff = (latch ^ plane_mask(v0 & 0xf)) & plane_mask((v1 >> 20) & 0xf);
    diff |= diff >> 16;
    return ~(diff | diff >> 8);
}

static void video_write_byte(SunPCState *s, uint32_t offset, uint8_t val)
{
    uint32_t ctl = s->cregs[VIDEO / 4];
    uint32_t v0 = s->sregs[VGA0 / 4], v1 = s->sregs[VGA1 / 4];
    uint32_t latch = s->sregs[VGA_LATCH / 4];
    uint32_t planes = plane_mask((v0 >> 16) & 0xf);
    uint32_t set = plane_mask((v0 >> 8) & 0xf);
    uint32_t enable = plane_mask((v0 >> 4) & 0xf);
    unsigned rotate = (v1 >> 26) & 7;
    uint8_t bits = v1 >> 12;
    uint32_t data;
    uint8_t *p;

    if (ctl & VIDEO_LINEAR) {
        p = video_ptr(s, offset);
        if (p) {
            *p = val;
        }
        return;
    }
    p = video_ptr(s, offset * 4);
    if (!p) {
        return;
    }
    switch ((ctl >> VIDEO_WRITE_MODE_SHIFT) & 3) {
    case 1:
        data = latch;
        bits = 0xff;
        break;
    case 2:
        data = plane_mask(val & 0xf);
        break;
    case 3:
        bits &= val >> rotate | val << (8 - rotate);
        data = set;
        break;
    default:
        val = val >> rotate | val << (8 - rotate);
        data = ((val * 0x01010101u) & ~enable) | (set & enable);
        break;
    }
    if (((ctl >> VIDEO_WRITE_MODE_SHIFT) & 3) != 1) {
        switch ((v1 >> 29) & 3) {
        case 1:
            data &= latch;
            break;
        case 2:
            data |= latch;
            break;
        case 3:
            data ^= latch;
            break;
        }
    }
    data = (data & (bits * 0x01010101u)) | (latch & ~(bits * 0x01010101u));
    planes = to_pixels(planes);
    stl_be_p(p, (ldl_be_p(p) & ~planes) | (to_pixels(data) & planes));
}

/* Without the lock, for the speed of what is not video memory */
static bool video_on(SunPCState *s, uint32_t addr)
{
    return addr >= VGA_START && addr < VGA_END &&
           (qatomic_read(&s->cregs[VIDEO / 4]) & VIDEO_ON);
}

static uint32_t video_read(SunPCState *s, uint32_t addr, unsigned size)
{
    uint32_t val = 0;

    QEMU_LOCK_GUARD(&s->lock);
    for (unsigned i = 0; i < size; i++) {
        val |= video_read_byte(s, addr + i - VGA_START) << (i * 8);
    }
    return val;
}

static void video_write(SunPCState *s, uint32_t addr, uint32_t val,
                        unsigned size)
{
    trace_sunpc_video_write(addr, val, size);
    QEMU_LOCK_GUARD(&s->lock);
    for (unsigned i = 0; i < size; i++) {
        video_write_byte(s, addr + i - VGA_START, val >> (i * 8));
    }
}

/*
 * The sequencer's and the graphics controller's registers, a byte. Limbo keeps
 * the index and what it needs for the memory; false if the program has to do
 * the rest.
 */
static bool vga_port(SunPCState *s, uint16_t port, uint8_t *val, bool write)
{
    /* the bits of graphics registers 0 to 8: register, shift, length */
    static const uint8_t gr[9][3] = {
        { VGA0, 8, 4 }, { VGA0, 4, 4 }, { VGA0, 0, 4 }, { VGA1, 26, 5 },
        { VGA1, 24, 2 }, { 0 }, { 0 }, { VGA1, 20, 4 }, { VGA1, 12, 8 },
    };
    unsigned reg = VGA0, shift, len, index;

    QEMU_LOCK_GUARD(&s->lock);
    switch (port) {
    case 0x3c4:
        shift = 20;
        len = 8;
        break;
    case 0x3c5:
        if (extract32(s->sregs[VGA0 / 4], 20, 8) != 2) {
            return false;
        }
        shift = 16;
        len = 4;
        break;
    case 0x3ce:
        shift = 12;
        len = 4;
        break;
    case 0x3cf:
        index = extract32(s->sregs[VGA0 / 4], 12, 4);
        if (index >= ARRAY_SIZE(gr) || !gr[index][2]) {
            return false;
        }
        reg = gr[index][0];
        shift = gr[index][1];
        len = gr[index][2];
        break;
    default:
        return false;
    }
    if (write) {
        qatomic_set(&s->sregs[reg / 4],
                    deposit32(s->sregs[reg / 4], shift, len, *val));
    } else {
        *val = extract32(s->sregs[reg / 4], shift, len);
    }
    return true;
}

/* After a reset the program feeds 16 bytes at the top of memory to the 5x86 */
static void boot_fetch(SunPCState *s)
{
    s->booted = true;
    for (unsigned i = 0; i < sizeof(s->boot_code); i += 4) {
        stl_le_p(s->boot_code + i,
                 cycle_fault(s, FAULT_TRAP_ALL, CYCLE_MEM,
                             0xfffffff0 + i, 0, 4));
    }
}

static uint32_t sunpc_mem_read(void *opaque, uint32_t addr, unsigned size)
{
    SunPCState *s = opaque;
    uint8_t *p;

    if (video_on(s, addr)) {
        return video_read(s, addr, size);
    }
    p = pc_page(s, addr);
    if (p) {
        return ldn_le_p(p + extract32(addr, 0, PAGE_BITS), size);
    }
    if ((addr | A20) >= 0xfffffff0) {
        /*
         * The program has A20 masked when it has given the last word. The
         * 5x86 has all 16 bytes by then.
         */
        if (!s->booted) {
            boot_fetch(s);
        }
        size = MIN(size, 16 - (addr & 15));
        return ldn_le_p(s->boot_code + (addr & 15), size);
    }
    return bus_cycle(s, FAULT_TRAP_ALL, CYCLE_MEM | CYCLE_DATA, addr, 0, size);
}

static void sunpc_mem_write(void *opaque, uint32_t addr, uint32_t val,
                            unsigned size)
{
    SunPCState *s = opaque;
    uint8_t *p;

    if (video_on(s, addr)) {
        video_write(s, addr, val, size);
        return;
    }
    p = pc_page(s, addr);
    if (p) {
        stn_le_p(p + extract32(addr, 0, PAGE_BITS), size, val);
        return;
    }
    bus_cycle(s, FAULT_TRAP_ALL, CYCLE_MEM | CYCLE_DATA | CYCLE_WRITE, addr,
              val, size);
}

/* The ports that Limbo has itself; a byte */
static bool own_port(SunPCState *s, uint16_t port, uint8_t *val, bool write)
{
    uint32_t ioctl = s->cregs[IOCTL / 4];

    if (port >= 0x20 && port < 0x40 && (ioctl & IOCTL_PIC)) {
        if (!write) {
            *val = port & 1 ? s->imr : s->read_isr ? s->isr : s->irr;
        } else if (!(port & 1) && (*val & 0x10)) {
            return false;                       /* ICW1 */
        } else {
            pic_write(s, port, *val);
        }
        return true;
    }
    if (port >= 0x40 && port < 0x44 && (ioctl & IOCTL_TIMER)) {
        if (write) {
            pit_write(s, port, *val);
        } else {
            *val = pit_read(s, port);
        }
        return true;
    }
    return false;
}

static bool vga_ports(SunPCState *s, uint16_t port)
{
    return (qatomic_read(&s->cregs[VIDEO / 4]) & VIDEO_ON) &&
           (port == 0x3c4 || port == 0x3c5 || port == 0x3ce || port == 0x3cf);
}

static uint32_t vga_flag(uint16_t port)
{
    switch (port) {
    case 0x3c5:
        return FAULT_SR;
    case 0x3cf:
        return FAULT_GR;
    default:
        return FAULT_IO;
    }
}

static uint32_t sunpc_io_read(void *opaque, uint16_t port, unsigned size)
{
    SunPCState *s = opaque;
    uint8_t val;

    if (port >= 0x20 && port < 0x44) {
        WITH_QEMU_LOCK_GUARD(&s->lock) {
            if (own_port(s, port, &val, false)) {
                return 0xffffff00 | val;
            }
        }
    }
    if (vga_ports(s, port)) {
        /* index and data are apart */
        uint32_t ret = 0;

        for (unsigned i = 0; i < size; i++) {
            if (!vga_port(s, port + i, &val, false)) {
                val = bus_cycle(s, vga_flag(port + i), CYCLE_DATA, port + i, 0,
                                1);
            }
            ret |= val << (i * 8);
        }
        return ret;
    }
    return bus_cycle(s, FAULT_IO, CYCLE_DATA, port, 0, size);
}

static void sunpc_io_write(void *opaque, uint16_t port, uint32_t val,
                           unsigned size)
{
    SunPCState *s = opaque;
    uint32_t flag = FAULT_IO;
    uint8_t byte = val;

    if (port >= 0x20 && port < 0x44) {
        WITH_QEMU_LOCK_GUARD(&s->lock) {
            if (own_port(s, port, &byte, true)) {
                return;
            }
            if (port < 0x40 && (s->cregs[IOCTL / 4] & IOCTL_PIC)) {
                flag = FAULT_PIC_INIT;
            }
        }
    }
    if (vga_ports(s, port)) {
        for (unsigned i = 0; i < size; i++) {
            byte = val >> (i * 8);
            if (!vga_port(s, port + i, &byte, true)) {
                bus_cycle(s, vga_flag(port + i), CYCLE_DATA | CYCLE_WRITE,
                          port + i, byte, 1);
            }
        }
        return;
    }
    if (port == 0xf0) {
        WITH_QEMU_LOCK_GUARD(&s->lock) {
            s->ferr_seen = true;
            sunpc_cpu_ignne();
            ferr_update(s);
        }
    }
    bus_cycle(s, flag, CYCLE_DATA | CYCLE_WRITE, port, val, size);
}

static void sunpc_halt(void *opaque)
{
    SunPCState *s = opaque;

    QEMU_LOCK_GUARD(&s->lock);
    ferr_update(s);
    s->stopped = true;
    qemu_cond_broadcast(&s->parked);
    while (!s->quit && !s->reset && (s->cregs[CTL / 4] & CTL_RUN)) {
        if (cpu_wanted(s) && sunpc_cpu_intr_enabled() &&
            ((s->cregs[HSK / 4] & HSK_INT) || pic_pending(s) >= 0)) {
            break;
        }
        qemu_cond_wait(&s->wake, &s->lock);
    }
    s->stopped = false;
}

/* The pin goes active; that it is inactive again the next slice or cycle sees */
static void sunpc_ferr(void *opaque)
{
    SunPCState *s = opaque;

    QEMU_LOCK_GUARD(&s->lock);
    s->ferr_seen = false;
    ferr_update(s);
}

static void *sunpc_thread(void *opaque)
{
    static const SunPCCPUOps ops = {
        .mem_read = sunpc_mem_read,
        .mem_write = sunpc_mem_write,
        .io_read = sunpc_io_read,
        .io_write = sunpc_io_write,
        .intack = sunpc_intack,
        .halt = sunpc_halt,
        .ferr = sunpc_ferr,
    };
    SunPCState *s = opaque;

    rcu_register_thread();
    sunpc_cpu_init(&ops, s);
    qemu_mutex_lock(&s->lock);
    while (!s->quit) {
        ferr_update(s);
        if (!cpu_wanted(s)) {
            s->stopped = true;
            qemu_cond_broadcast(&s->parked);
            qemu_cond_wait(&s->wake, &s->lock);
            continue;
        }
        s->stopped = false;
        s->abandon = false;
        if (s->reset) {
            s->reset = false;
            s->booted = false;
            s->ferr_seen = false;
            memset(s->page, 0, sizeof(s->page));
            memset(s->video, 0, sizeof(s->video));
            sunpc_cpu_reset();
            ferr_update(s);
            pic_update(s);
        }
        sunpc_cpu_mask_a20(s->cregs[CTL / 4] & CTL_A20_MASK);
        qemu_mutex_unlock(&s->lock);
        sunpc_cpu_run(SLICE);
        qemu_mutex_lock(&s->lock);
    }
    qemu_mutex_unlock(&s->lock);
    rcu_unregister_thread();
    return NULL;
}

/*
 * The Sun's side
 */

/*
 * Wait until the 5x86 has stopped, or hangs in a cycle that cannot end. That
 * takes microseconds; the limit is for a Sun program that has the card's DVMA
 * go to a device, which needs the BQL that we have.
 */
static void sunpc_park(SunPCState *s)
{
    qemu_cond_broadcast(&s->wake);
    while (!s->stopped && !(s->cregs[HSK / 4] & HSK_FAULT)) {
        if (!qemu_cond_timedwait(&s->parked, &s->lock, 200)) {
            qemu_log_mask(LOG_GUEST_ERROR, "sunpc: the 5x86 does not stop\n");
            break;
        }
    }
}

static void sunpc_ctl_write(SunPCState *s, uint32_t val)
{
    uint32_t old = s->cregs[CTL / 4];

    s->cregs[CTL / 4] = val;
    if ((old ^ val) & CTL_RUN) {
        s->reset = true;
        s->cregs[HSK / 4] &= ~HSK_FAULT;
        qemu_cond_broadcast(&s->wake);
    }
    if (val & CTL_STEP) {
        s->cregs[CYCLE / 4] |= CYCLE_MEM;
    }
    if ((val & CTL_HOLD) || !(val & CTL_RUN)) {
        sunpc_park(s);
    } else {
        qemu_cond_broadcast(&s->wake);
    }
}

static void sunpc_hsk_write(SunPCState *s, uint32_t val)
{
    uint32_t hsk = s->cregs[HSK / 4];

    /* most bits are pairs: one to set, the next lower one to clear */
    hsk &= ~((val & 0x55555555 & ~0x04000000) << 1);
    if (val & HSK_INT) {
        hsk |= HSK_INT;
    }
    if (val & HSK_INT_CLR) {
        hsk &= ~HSK_INT;
    }
    if (val & 0x8000) {
        hsk &= ~HSK_TIMER2;
    }
    if (val & HSK_IRQ_EN) {
        hsk |= HSK_IRQ_EN;
    }
    if (val & HSK_GPIO_REL) {
        hsk &= ~HSK_GPIO_GRANT;
    } else if (val & HSK_GPIO_REQ) {
        hsk |= HSK_GPIO_GRANT;
    }
    if (val & HSK_VIDEO_REL) {
        hsk &= ~HSK_VIDEO_GRANT;
    } else if (val & HSK_VIDEO_REQ) {
        hsk |= HSK_VIDEO_GRANT;
    }
    s->cregs[HSK / 4] = hsk;
    pic_update(s);
}

static uint64_t sunpc_cregs_read(void *opaque, hwaddr addr, unsigned size)
{
    SunPCState *s = opaque;
    uint32_t val;

    QEMU_LOCK_GUARD(&s->lock);
    val = s->cregs[addr / 4];
    switch (addr) {
    case CYCLE:
        val &= ~CYCLE_HLDA;
        if ((s->cregs[CTL / 4] & CTL_HOLD) && s->stopped) {
            val |= CYCLE_HLDA;
        }
        break;
    case CACHE:
        val &= ~CACHE_FLUSHING;
        break;
    case REVISION:
        val = 2;
        break;
    }
    trace_sunpc_cregs_read(addr, val);
    return val;
}

static void sunpc_cregs_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    SunPCState *s = opaque;
    uint32_t old;

    if (addr < CACHE_TAG || addr > CACHE_TAG + 4) {
        trace_sunpc_cregs_write(addr, val);
    }
    WITH_QEMU_LOCK_GUARD(&s->lock) {
        old = s->cregs[addr / 4];
        switch (addr) {
        case CTL:
            sunpc_ctl_write(s, val);
            break;
        case HSK:
            sunpc_hsk_write(s, val);
            break;
        case IOCTL:
            s->cregs[IOCTL / 4] = val & ~IOCTL_GPIO_ACK;
            if ((old ^ val) & IOCTL_TIMER) {
                pit_arm(s);
            }
            pic_update(s);
            break;
        case FAULT:
        case CYCLE_ADDR:
        case CYCLE:
        case WRITE_DATA:
        case REVISION:
            break;
        default:
            qatomic_set(&s->cregs[addr / 4], val);
            break;
        }
    }
    sunpc_irq_bh(s);
}

static uint64_t sunpc_sregs_read(void *opaque, hwaddr addr, unsigned size)
{
    SunPCState *s = opaque;
    uint32_t val;

    QEMU_LOCK_GUARD(&s->lock);
    val = s->sregs[addr / 4];
    switch (addr) {
    case PIC_MASK:
        val = deposit32(val, 24, 8, s->imr);
        break;
    case PIC_STATE:
        val = deposit32(deposit32(val, 24, 8, s->isr), 16, 8, s->irr);
        break;
    case PIC_REQ:
        val = deposit32(val, 24, 8, s->irr);
        break;
    }
    trace_sunpc_sregs_read(addr, val);
    return val;
}

static void sunpc_sregs_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    SunPCState *s = opaque;

    trace_sunpc_sregs_write(addr, val);
    QEMU_LOCK_GUARD(&s->lock);
    qatomic_set(&s->sregs[addr / 4], val);
    switch (addr) {
    case PIC_MASK:
        s->imr = val >> 24;
        pic_update(s);
        break;
    case PIC_STATE:
        s->isr = val >> 24;
        s->irr &= val >> 16;
        pic_update(s);
        break;
    case PIC_REQ:
        s->irr |= val >> 24;
        if ((val & 0x04000000) && extract32(val, 8, 3) == 5) {
            s->ferr_seen = true;                /* IRQ 13 */
            ferr_update(s);
        }
        pic_update(s);
        break;
    }
}

/* The cache's tags: there is no cache to flush */
static uint64_t sunpc_tregs_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void sunpc_tregs_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
}

#define SUNPC_OPS(which)                                        \
    static const MemoryRegionOps sunpc_##which##_ops = {        \
        .read = sunpc_##which##_read,                           \
        .write = sunpc_##which##_write,                         \
        .endianness = DEVICE_BIG_ENDIAN,                        \
        .valid = { .min_access_size = 4, .max_access_size = 4 }, \
    }
SUNPC_OPS(cregs);
SUNPC_OPS(sregs);
SUNPC_OPS(tregs);

static void sunpc_reset(DeviceState *dev)
{
    SunPCState *s = SUNPC(dev);

    WITH_QEMU_LOCK_GUARD(&s->lock) {
        s->cregs[CTL / 4] = 0;
        s->cregs[HSK / 4] = 0;
        sunpc_park(s);
        memset(s->cregs, 0, sizeof(s->cregs));
        memset(s->sregs, 0, sizeof(s->sregs));
        memset(s->pit, 0, sizeof(s->pit));
        s->irr = s->isr = s->imr = 0;
        s->read_isr = false;
        s->reset = true;
        timer_del(s->tick);
    }
    sunpc_irq_bh(s);
}

static void sunpc_card_realize(SBusCard *card, Error **errp)
{
    SunPCState *s = SUNPC(card);
    static bool taken;
    static const uint32_t regs[][2] = {
        { CREGS_OFFSET, CREGS_SIZE },
        { SREGS_OFFSET, SREGS_SIZE },
        { TREGS_OFFSET, TREGS_SIZE },
    };

    if (taken) {
        error_setg(errp, "there can be only one SunPC card");
        return;
    }
    error_setg(&s->blocker, "the SunPC card does not support migration");
    if (migrate_add_blocker(&s->blocker, errp) < 0) {
        return;
    }
    taken = true;

    memory_region_init_io(&s->cregs_mr, OBJECT(s), &sunpc_cregs_ops, s,
                          "sunpc.cregs", CREGS_SIZE);
    memory_region_init_io(&s->sregs_mr, OBJECT(s), &sunpc_sregs_ops, s,
                          "sunpc.sregs", SREGS_SIZE);
    memory_region_init_io(&s->tregs_mr, OBJECT(s), &sunpc_tregs_ops, s,
                          "sunpc.tregs", TREGS_SIZE);
    memory_region_add_subregion(&card->slot_mr, CREGS_OFFSET, &s->cregs_mr);
    memory_region_add_subregion(&card->slot_mr, SREGS_OFFSET, &s->sregs_mr);
    memory_region_add_subregion(&card->slot_mr, TREGS_OFFSET, &s->tregs_mr);

    sbus_fcode_name(card, "SUNW,SunPC");
    sbus_fcode_reg(card, regs, ARRAY_SIZE(regs));
    sbus_fcode_interrupts(card, 4);

    qemu_mutex_init(&s->lock);
    qemu_cond_init(&s->wake);
    qemu_cond_init(&s->parked);
    s->irq_bh = qemu_bh_new(sunpc_irq_bh, s);
    s->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, sunpc_tick, s);
    s->reset = true;
    qemu_thread_create(&s->thread, "sunpc-5x86", sunpc_thread, s,
                       QEMU_THREAD_DETACHED);
}

static void sunpc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SBusCardClass *cc = SBUS_CARD_CLASS(klass);

    dc->desc = "SunPC card: a PC's 5x86 for Sun's SunPC software";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    device_class_set_legacy_reset(dc, sunpc_reset);
    cc->card_realize = sunpc_card_realize;
}

static const TypeInfo sunpc_info = {
    .name          = TYPE_SUNPC,
    .parent        = TYPE_SBUS_CARD,
    .instance_size = sizeof(SunPCState),
    .class_init    = sunpc_class_init,
};

static void sunpc_register_types(void)
{
    type_register_static(&sunpc_info);
}

type_init(sunpc_register_types)
