/*
 * QEMU Crystal CS4231 audio chip emulation
 *
 * Copyright (c) 2006 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

/*
 * The SPARCstation 5 has the CS4231 codec behind Sun's APC DMA engine.
 * The first 16 bytes are the codec's own registers, the rest the APC's:
 *
 *   0x00 codec index      0x04 codec data       0x08 codec status
 *   0x0c codec PIO data   0x10 APC CSR
 *   0x20 capture VA       0x24 capture count    0x28 next VA   0x2c next count
 *   0x30 playback VA      0x34 playback count   0x38 next VA   0x3c next count
 *
 * Playback: the driver writes the next address and then the next count.
 * When the codec first asks for samples, and again each time the current
 * buffer is done, the APC moves the next buffer into the current
 * registers, sets PD (the next registers are free again) and raises PI.
 * When a buffer ends and no next one is loaded the pipe is
 * empty: PM and PMI. The interrupt bits are cleared by writing 1s. The
 * addresses go through the IOMMU, and the samples are played into the
 * audiodev at the codec's rate, so a driver that waits for the end of its
 * sound (SunOS AUDIO_DRAIN) gets it in real time. The buffers are taken
 * at that rate too, at most 50 ms ahead: the real APC has only a small
 * FIFO, and SunOS loads the next buffer only after PI, so taking a whole
 * buffer at once would leave the pipe empty.
 *
 * What the APC has taken waits in the model's FIFO and goes to the
 * audiodev when the codec clock gets to it. At the end of the last buffer
 * (the pipe ran empty, PMI) all of it is still played: the voice stays on
 * for CS_DRAIN_NS after playback stops, and turning it off at once would
 * drop the last 50 ms of every sound. When the driver stops the DMA
 * before the codec got there (it turns PDMA_GO off or zeroes the count),
 * what lies past the codec's position is dropped, as on the real chip,
 * whose FIFO holds a few samples: Linux stops when its last period has
 * played, with the APC up to 50 ms into the next period of its ring, and
 * those old samples must not be heard. A pause or PEN off alone drops
 * nothing: SunOS pauses and turns PEN off as soon as the pipe shows empty,
 * which is when the APC has taken the last buffer, not when it has been
 * played, and a pause with PEN on goes on where it stopped.
 *
 * SunOS 4.1.4 aborts a play (a signal, or AUDIO_FLUSH) the same way but
 * with buffers still loaded: it pauses the APC, which then reads as empty
 * (PM), reads the counts, turns PEN off and frees the buffers' IOMMU
 * mappings. It never turns PDMA_GO off. At the next open it only unpauses
 * and loads a next buffer. So PEN going off while the APC is paused with a
 * current or next buffer loaded is a stop, as PDMA_GO off is: the buffers
 * and what lies past the codec's position are dropped. Kept, the old
 * current buffer was played at the next open from its unmapped DVMA
 * address, and the IOMMU's level 15 interrupt, which SunOS never clears,
 * froze the machine.
 *
 * The interrupts are not raised when the samples are taken but when the
 * codec clock gets to that point, as on the real chip: PI when the
 * codec starts on the next buffer, PMI when it has played the last one.
 * PMI also waits until the driver has cleared the PI before it. SunOS
 * 4.1.4's audio_4231_cintr looks at PMI before PI and acts on PMI only
 * after a PI has found no next buffer to load; when both come in one
 * interrupt it drops the PMI, the last buffers are never marked played,
 * and a process in AUDIO_DRAIN (SimCity's audiomixer) sleeps for ever.
 * Taking a short buffer ahead would raise both at once.
 *
 * The codec's own interrupt flags, INT in the status register and PI in
 * I24, are set with the APC's playback interrupts (PI and PMI), not by
 * the codec's playback counter (I14/I15, IEN in I10), which is not
 * modelled. Linux reads INT before it looks at the APC CSR and ignores
 * the interrupt without it; it clears the flags by writing I24, and a
 * write to the status register clears them all. SunOS and Solaris never
 * clear them, so they do not drive the interrupt line, which follows
 * the APC CSR only.
 *
 * A playback buffer the APC cannot read (no IOMMU mapping: an SBus error)
 * stops the playback DMA with EI, the error interrupt: the buffers are
 * dropped, and nothing of the failed read is played. The APC does not
 * read the same address again on every audio callback.
 *
 * Capture works the same way with the capture registers: a next buffer
 * loaded while the current one is empty moves into it at once (the next
 * registers are free again, CD), and the codec's samples are written to
 * the current buffer as it records them. When it is full the next one
 * moves in, with CI; with none loaded the pipe runs empty, with CMI, and
 * what the codec records is dropped until another buffer is loaded. A
 * moved buffer's CI comes when its first sample is written: NetBSD and
 * Linux load two buffers before capture starts and count a CI with the
 * next registers free as a full buffer. CI and CMI set the codec's CI
 * in I24 and INT, which Linux needs. The capture DMA off, or CEN off
 * while the capture DMA is paused (NetBSD's halt), drops the buffers. A
 * buffer the APC cannot write stops the capture DMA with EI.
 *
 * The codec itself, its registers, formats and volume and the playback
 * clock with the FIFO the APC fills, is in cs4231-codec.c.
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/audio/cs4231-codec.h"
#include "hw/sparc/sun4m_iommu.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "trace.h"
#include "qom/object.h"

#define CS_SIZE 0x40
#define CS_LATE_NS  (5 * SCALE_MS)      /* a buffer this late leaves no gap */
#define CS_LATE_PI_NS (2 * SCALE_MS)    /* its PI, after it is loaded */
#define CS_REGS 16

/* APC registers, as offset / 4; 0-3 are the codec's */
#define CS_CSR      4       /* APC control and status */
#define CS_CVA      8       /* capture address */
#define CS_CC       9       /* capture count */
#define CS_CNVA     10      /* next capture address */
#define CS_CNC      11      /* next capture count */
#define CS_PVA      12      /* playback address */
#define CS_PC       13      /* playback count */
#define CS_PNVA     14      /* next playback address */
#define CS_PNC      15      /* next playback count */

/* APC CSR */
#define APC_IP      0x00800000  /* an interrupt is pending (read only) */
#define APC_PI      0x00400000  /* playback took the next buffer */
#define APC_CI      0x00200000  /* capture took the next buffer */
#define APC_EI      0x00100000  /* error */
#define APC_IE      0x00080000  /* interrupt enable */
#define APC_PIE     0x00040000  /* PI enable */
#define APC_CIE     0x00020000  /* CI enable */
#define APC_EIE     0x00010000  /* EI enable */
#define APC_PMI     0x00008000  /* playback pipe went empty */
#define APC_PM      0x00004000  /* playback pipe is empty (read only) */
#define APC_PD      0x00002000  /* next playback registers free (read only) */
#define APC_PMIE    0x00001000  /* PMI enable */
#define APC_CM      0x00000800  /* capture pipe is empty (read only) */
#define APC_CD      0x00000400  /* next capture registers free (read only) */
#define APC_CMI     0x00000200  /* capture pipe went empty */
#define APC_CMIE    0x00000100  /* CMI enable */
#define APC_PPAUSE  0x00000080  /* pause playback */
#define APC_CPAUSE  0x00000040  /* pause capture */
#define APC_PDMA_GO 0x00000008  /* playback DMA on */
#define APC_CDMA_GO 0x00000004  /* capture DMA on */
#define APC_RESET   0x00000001

#define APC_INTS    (APC_PI | APC_CI | APC_EI | APC_PMI | APC_CMI)
#define APC_RW      (APC_IE | APC_PIE | APC_CIE | APC_EIE | APC_PMIE | \
                     APC_CMIE | 0xff)

#define TYPE_CS4231 "sun-CS4231"
typedef struct CSState CSState;
DECLARE_INSTANCE_CHECKER(CSState, CS4231,
                         TYPE_CS4231)

struct CSState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    IOMMUState *iommu;      /* sun4m: what DMA addresses refer to */
    MemoryRegion *dma_mr;   /* the same as a memory region, elsewhere */
    AddressSpace dma_as;
    CS4231Codec codec;
    uint32_t regs[CS_REGS]; /* the APC's; 0-3 are in the codec */
    bool play_next;         /* the next playback registers are loaded */
    uint32_t buf_taken;     /* bytes taken from the current buffer */
    bool play_late;         /* taking a buffer loaded just after PMI */
    int64_t pi_at;          /* PI is due then, CS_PI_AT_START, or -1 */
    int64_t pmi_at;         /* PMI is due then, or -1 */
    QEMUTimer *irq_timer;   /* raises them when they are due */
    bool cap_next;          /* the next capture registers are loaded */
    bool cap_moved;         /* the current one moved in, its CI not yet */
};

/*
 * pi_at for a buffer moved from the next registers into empty current
 * ones: its PI is due when the codec starts it, which isn't known yet
 */
#define CS_PI_AT_START INT64_MAX

static AddressSpace *cs_dma_as(CSState *s)
{
    if (s->dma_mr) {
        return &s->dma_as;
    }
    return s->iommu ? &s->iommu->iommu_as : &address_space_memory;
}

static bool cs_play_go(CSState *s)
{
    return (s->regs[CS_CSR] & (APC_PDMA_GO | APC_PPAUSE)) == APC_PDMA_GO;
}

/*
 * The APC fetches only when the codec asks for samples, so it takes no
 * buffer before playback is on in the codec too. SunOS and the BSDs load
 * the first buffer, then write the CSR with PI set to clear old
 * interrupts, and only then set PEN: a buffer taken before that write
 * would lose its PI, and the driver would never load the next one.
 *
 * The codec asks a moment after PEN, here at the next audio callback,
 * not in the register write. SunOS queues the rest of a write in that
 * moment. If the first PI comes before that, its driver thinks the
 * sound has ended, and it plays the first buffer again with the rest.
 */
static bool cs_play_fetch(CSState *s)
{
    return cs_play_go(s) && cs4231_codec_pen(&s->codec);
}

static bool cs_cap_go(CSState *s)
{
    return (s->regs[CS_CSR] & (APC_CDMA_GO | APC_CPAUSE)) == APC_CDMA_GO;
}

/* There is a buffer to play, or one to take. */
static bool cs_play_active(CSState *s)
{
    return cs_play_fetch(s) && (s->regs[CS_PC] != 0 || s->play_next);
}

static uint32_t cs_read_csr(CSState *s)
{
    uint32_t csr = s->regs[CS_CSR];

    if (csr & APC_INTS) {
        csr |= APC_IP;
    }
    /*
     * The next registers are free when the codec gets to the buffer
     * taken from them, with its PI: a driver that loads on PD would
     * otherwise load one more before that PI, and lose a PI.
     */
    if (!s->play_next && s->pi_at < 0) {
        csr |= APC_PD;
    }
    if (!s->play_next) {
        if (s->regs[CS_PC] == 0) {
            csr |= APC_PM;
        }
    }
    if (!cs_play_go(s)) {
        csr |= APC_PM;
    }
    if (!s->cap_next) {
        csr |= APC_CD;
        if (s->regs[CS_CC] == 0) {
            csr |= APC_CM;
        }
    }
    if (!cs_cap_go(s)) {
        csr |= APC_CM;
    }
    return csr;
}

static void cs_update_irq(CSState *s)
{
    uint32_t csr = s->regs[CS_CSR];
    bool level = (csr & APC_IE) &&
                 (((csr & APC_PI) && (csr & APC_PIE)) ||
                  ((csr & APC_PMI) && (csr & APC_PMIE)) ||
                  ((csr & APC_CI) && (csr & APC_CIE)) ||
                  ((csr & APC_CMI) && (csr & APC_CMIE)) ||
                  ((csr & APC_EI) && (csr & APC_EIE)));

    qemu_set_irq(s->irq, level);
}

/* Raise the PI and PMI that are due, and set the timer for the others */
static void cs_play_irqs(CSState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t next = INT64_MAX;
    uint32_t csr = s->regs[CS_CSR];
    bool pi_pending;

    /* paused: nothing moves on until the driver lets it go again */
    if (cs_play_go(s)) {
        if (s->pi_at >= 0) {
            if (now >= s->pi_at) {
                s->regs[CS_CSR] |= APC_PI;
                cs4231_codec_play_irq(&s->codec);
                s->pi_at = -1;
            } else {
                next = s->pi_at;
            }
        }
        /* PMI after the driver has taken the PI before it */
        pi_pending = s->pi_at >= 0 ||
                     ((s->regs[CS_CSR] & APC_PI) &&
                      (csr & APC_IE) && (csr & APC_PIE));
        /* a buffer loaded in time keeps the pipe from running empty */
        if (s->pmi_at >= 0 && !pi_pending && !s->play_next) {
            if (now >= s->pmi_at) {
                s->regs[CS_CSR] |= APC_PMI;
                cs4231_codec_play_irq(&s->codec);
                s->pmi_at = -1;
                trace_cs4231_play_empty();
            } else {
                next = MIN(next, s->pmi_at);
            }
        }
    }
    if (next != INT64_MAX) {
        timer_mod(s->irq_timer, next);
    } else {
        timer_del(s->irq_timer);
    }
    cs_update_irq(s);
}

static void cs_irq_timer(void *opaque)
{
    cs_play_irqs(opaque);
}

/*
 * The current playback buffer is done: take the next one, if any. The
 * codec gets to this point when it has played what was taken before.
 */
static void cs_play_next(CSState *s)
{
    int64_t at = MAX(s->codec.play_end,
                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));

    if (s->play_next) {
        s->regs[CS_PVA] = s->regs[CS_PNVA];
        s->regs[CS_PC] = s->regs[CS_PNC];
        s->buf_taken = 0;
        s->play_next = false;
        /* loaded before the pipe ran empty: no PMI, the PI then */
        s->pmi_at = -1;
        if (s->pi_at < 0) {
            s->pi_at = at + (s->play_late ? CS_LATE_PI_NS : 0);
        }
        if (s->regs[CS_PC] == 0) {
            /* the empty pair of cs_play_end_load: the pipe is empty then */
            s->pmi_at = at;
        }
        trace_cs4231_play_next(s->regs[CS_PVA], s->regs[CS_PC]);
    } else {
        s->pmi_at = at;
    }
    cs_play_irqs(s);
}

/*
 * A next count of 0 written while no next buffer is loaded and the
 * current one is still being taken: the APC loads the empty pair, and
 * takes it at the end of the current buffer like any other: its PI
 * (with PD) when the codec gets there, then PMI once that PI is
 * cleared. Linux 2.2's driver writes the next address and count as 0
 * when it has nothing more to play, and frees the last buffer only on
 * a PI with PD and without PMI: a close, which waits for that, hung
 * when the pipe just ran empty. Known limit: a last buffer that was all
 * taken already (shorter than the codec's FIFO) gets no such PI.
 */
static bool cs_play_end_load(CSState *s)
{
    return cs_play_go(s) && !s->play_next && s->regs[CS_PC] != 0 &&
           s->pi_at != CS_PI_AT_START;
}

static void cs_play_update(CSState *s)
{
    cs4231_codec_play_run(&s->codec, cs_play_active(s),
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    cs_update_irq(s);
}

/*
 * A playback buffer could not be read: the APC stops taking samples, drops
 * the buffers and raises EI. What it took before still plays.
 */
static void cs_play_dma_error(CSState *s)
{
    trace_cs4231_play_dma_error(s->regs[CS_PVA], s->regs[CS_PC]);
    s->regs[CS_CSR] |= APC_EI;
    s->regs[CS_PC] = 0;
    s->play_next = false;
    s->pi_at = -1;
    s->pmi_at = -1;
    cs_update_irq(s);
}

/* Take samples from the DMA buffers into the codec's FIFO */
static void cs_play_feed(void *opaque, int64_t now)
{
    CSState *s = opaque;
    uint8_t in[1024];
    uint32_t unit_in, unit_out;
    uint64_t budget;

    budget = cs4231_codec_play_budget(&s->codec, now);
    cs4231_codec_play_units(&s->codec, &unit_in, &unit_out);
    while (cs_play_fetch(s)) {
        uint32_t pc = s->regs[CS_PC];
        uint32_t units;

        if (pc == 0) {
            /* the first buffer, or one loaded after the pipe ran empty */
            if (!s->play_next) {
                break;
            }
            cs_play_next(s);
            continue;
        }
        if (s->pi_at == CS_PI_AT_START) {
            /*
             * The codec gets to a buffer that was moved into the current
             * registers when it was loaded: its PI then, and the pipe
             * hasn't run empty
             */
            s->pi_at = MAX(s->codec.play_end,
                           qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) +
                       (s->play_late ? CS_LATE_PI_NS : 0);
            s->pmi_at = -1;
            trace_cs4231_play_next(s->regs[CS_PVA], pc);
            cs_play_irqs(s);
        }
        if (pc < unit_in) {
            /* a partial sample at the end of a buffer: skip it */
            s->regs[CS_PVA] += pc;
            s->regs[CS_PC] = 0;
            s->buf_taken += pc;
        } else {
            units = MIN(pc / unit_in, cs4231_codec_play_room(&s->codec));
            units = MIN(units, sizeof(in) / unit_in);
            units = MIN(units, budget);
            if (units == 0) {
                break;
            }
            if (dma_memory_read(cs_dma_as(s), s->regs[CS_PVA], in,
                                units * unit_in,
                                MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                cs_play_dma_error(s);
                break;
            }
            cs4231_codec_play_push(&s->codec, in, units);
            s->regs[CS_PVA] += units * unit_in;
            s->regs[CS_PC] -= units * unit_in;
            s->buf_taken += units * unit_in;
            budget -= units;
        }
        if (s->regs[CS_PC] == 0) {
            cs_play_next(s);
        }
    }
    /* after a gap the clock starts again with the next buffer */
    if (!cs_play_active(s)) {
        cs4231_codec_play_stopped(&s->codec, now);
    }
}

/* The driver stopped playback: drop the buffers and what was taken ahead */
static void cs_play_abort(CSState *s)
{
    s->regs[CS_PC] = 0;
    s->play_next = false;
    s->pi_at = -1;
    s->pmi_at = -1;
    cs4231_codec_play_drop(&s->codec, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

/*
 * Bytes of the current buffer that the APC has taken but the codec has
 * not got to: the address and count registers read as the codec's
 * position, as on the real chip with its small FIFO. Linux takes its
 * playback position from the address, and finishes a drain when that
 * passes the end of its data; read 50 ms ahead it stopped in the middle
 * of its last period.
 */
static uint32_t cs_play_back(CSState *s)
{
    uint32_t unit_in, unit_out, ahead;

    if (!s->codec.voice) {
        return 0;
    }
    cs4231_codec_play_units(&s->codec, &unit_in, &unit_out);
    ahead = cs4231_codec_play_ahead(&s->codec,
                                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    return MIN(ahead * unit_in, s->buf_taken);
}

/* Capture runs while the DMA is on and not paused, and CEN is set */
static void cs_cap_update(CSState *s)
{
    cs4231_codec_capture_run(&s->codec,
                             cs_cap_go(s) && cs4231_codec_cen(&s->codec));
}

static void cs_cap_irq(CSState *s, uint32_t bit)
{
    s->regs[CS_CSR] |= bit;
    cs4231_codec_capture_irq(&s->codec);
    cs_update_irq(s);
}

/* The driver stopped capture: drop the buffers */
static void cs_cap_abort(CSState *s)
{
    s->regs[CS_CC] = 0;
    s->cap_next = false;
    s->cap_moved = false;
}

/* The current capture buffer is full: the next one moves in, or none */
static void cs_cap_next(CSState *s)
{
    if (s->cap_next) {
        s->regs[CS_CVA] = s->regs[CS_CNVA];
        s->regs[CS_CC] = s->regs[CS_CNC];
        s->cap_next = false;
        trace_cs4231_capture_next(s->regs[CS_CVA], s->regs[CS_CC]);
        cs_cap_irq(s, APC_CI);
    } else {
        trace_cs4231_capture_empty();
        cs_cap_irq(s, APC_CMI);
    }
}

/*
 * The codec recorded len bytes: write them to the capture buffers. The
 * write is a DMA outside an MMIO access of the chip; mark the device
 * busy, as the memory core does for one, so a buffer on the chip's own
 * registers cannot reset it in the middle.
 */
static void cs_capture(void *opaque, const uint8_t *data, uint32_t len)
{
    CSState *s = opaque;
    MemReentrancyGuard *g = &DEVICE(s)->mem_reentrancy_guard;
    bool busy = g->engaged_in_io;
    uint32_t n;

    g->engaged_in_io = true;
    while (len && cs_cap_go(s)) {
        if (s->regs[CS_CC] == 0) {
            /* the pipe is empty: the samples are lost */
            break;
        }
        if (s->cap_moved) {
            /* the codec gets to a buffer moved in when it was loaded */
            s->cap_moved = false;
            trace_cs4231_capture_next(s->regs[CS_CVA], s->regs[CS_CC]);
            cs_cap_irq(s, APC_CI);
        }
        n = MIN(len, s->regs[CS_CC]);
        if (dma_memory_write(cs_dma_as(s), s->regs[CS_CVA], data, n,
                             MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            trace_cs4231_capture_dma_error(s->regs[CS_CVA], s->regs[CS_CC]);
            cs_cap_abort(s);
            s->regs[CS_CSR] |= APC_EI;
            cs_update_irq(s);
            break;
        }
        s->regs[CS_CVA] += n;
        s->regs[CS_CC] -= n;
        data += n;
        len -= n;
        if (s->regs[CS_CC] == 0) {
            cs_cap_next(s);
        }
    }
    g->engaged_in_io = busy;
}

/* The codec's register reg was written: what it means for the APC */
static void cs_reg_written(void *opaque, int reg, uint8_t old)
{
    CSState *s = opaque;

    switch (reg) {
    case CS4231_PFMT:
        cs_play_update(s);
        cs_cap_update(s);
        break;
    case CS4231_ICONF:
        if ((old & CS4231_PEN) && !cs4231_codec_pen(&s->codec) &&
            (s->regs[CS_CSR] & APC_PPAUSE) &&
            (s->regs[CS_PC] != 0 || s->play_next)) {
            /* SunOS's abort of a play; see the top */
            cs_play_abort(s);
            cs_play_irqs(s);
        }
        cs_play_update(s);
        if ((old & CS4231_CEN) && !cs4231_codec_cen(&s->codec) &&
            (s->regs[CS_CSR] & APC_CPAUSE) &&
            (s->regs[CS_CC] != 0 || s->cap_next)) {
            /* NetBSD's halt of a capture; see the top */
            cs_cap_abort(s);
        }
        cs_cap_update(s);
        break;
    case CS4231_MODE:
    case CS4231_CFMT:
        cs_cap_update(s);
        break;
    }
}

static const CS4231CodecOps cs_codec_ops = {
    .reg_written = cs_reg_written,
    .play_feed = cs_play_feed,
    .capture = cs_capture,
};

static void cs_reset(DeviceState *d)
{
    CSState *s = CS4231(d);

    memset(s->regs, 0, CS_REGS * 4);
    cs4231_codec_reset(&s->codec);
    s->play_next = false;
    s->buf_taken = 0;
    s->pi_at = -1;
    s->pmi_at = -1;
    s->cap_next = false;
    s->cap_moved = false;
    timer_del(s->irq_timer);
    cs_play_update(s);
}

static uint64_t cs_mem_read(void *opaque, hwaddr addr,
                            unsigned size)
{
    CSState *s = opaque;
    uint32_t saddr, ret;

    saddr = addr >> 2;
    switch (saddr) {
    case CS4231_IAR ... CS4231_PIO:
        return cs4231_codec_read(&s->codec, saddr);
    case CS_CSR:
        ret = cs_read_csr(s);
        break;
    case CS_PVA:
        ret = s->regs[CS_PVA] - cs_play_back(s);
        break;
    case CS_PC:
        ret = s->regs[CS_PC] + cs_play_back(s);
        break;
    default:
        ret = s->regs[saddr];
        break;
    }
    trace_cs4231_mem_readl_reg(saddr, ret);
    return ret;
}

static void cs_mem_write(void *opaque, hwaddr addr,
                         uint64_t val, unsigned size)
{
    CSState *s = opaque;
    uint32_t saddr, csr;
    bool was_go, was_cgo, was_on, feed, late;
    int64_t now, play_end;

    saddr = addr >> 2;
    if (saddr <= CS4231_PIO) {
        cs4231_codec_write(&s->codec, saddr, val);
        return;
    }
    trace_cs4231_mem_writel_reg(saddr, s->regs[saddr], val);
    switch (saddr) {
    case CS_CSR:
        csr = s->regs[CS_CSR];
        was_go = csr & APC_PDMA_GO;
        was_cgo = csr & APC_CDMA_GO;
        if (val & APC_RESET) {
            cs_reset(DEVICE(s));
            csr = 0;
            was_go = false;
            was_cgo = false;
        }
        /* 1s clear the interrupt bits; the read only bits are not kept */
        csr = (csr & APC_INTS & ~val) | (val & APC_RW);
        s->regs[CS_CSR] = csr;
        if (was_go && !(csr & APC_PDMA_GO)) {
            /* playback DMA off: drop what it still had */
            cs_play_abort(s);
        }
        if (was_cgo && !(csr & APC_CDMA_GO)) {
            /* capture DMA off: drop its buffers */
            cs_cap_abort(s);
        }
        cs_play_update(s);
        cs_cap_update(s);
        /* a PMI may have waited for this PI to be cleared */
        cs_play_irqs(s);
        break;
    case CS_CNC:
        /* as the playback's next count, without a clock to wait for */
        s->regs[saddr] = val;
        s->cap_next = val != 0;
        if (val == 0 && s->cap_moved) {
            /* unloaded: also a buffer moved in that got no sample yet */
            s->regs[CS_CC] = 0;
            s->cap_moved = false;
        }
        if (s->cap_next && s->regs[CS_CC] == 0) {
            s->regs[CS_CVA] = s->regs[CS_CNVA];
            s->regs[CS_CC] = s->regs[CS_CNC];
            s->cap_next = false;
            s->cap_moved = true;
        }
        break;
    case CS_PVA:
        s->regs[saddr] = val;
        s->buf_taken = 0;
        break;
    case CS_PC:
        was_on = s->codec.play_running;
        s->regs[saddr] = val;
        s->buf_taken = 0;
        if (val == 0 && s->pi_at == CS_PI_AT_START) {
            /* a moved buffer dropped before the codec got to it */
            s->pi_at = -1;
        }
        cs_play_update(s);
        if (was_on && !s->codec.play_running) {
            /* the count zeroed in the middle of a buffer: a stop */
            cs4231_codec_play_drop(&s->codec,
                                   qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
        break;
    case CS_PNC:
        if (val != 0 && s->pi_at == CS_PI_AT_START && !s->play_next &&
            s->regs[CS_PVA] == s->regs[CS_PNVA] && s->regs[CS_PC] == val) {
            /*
             * The buffer just moved into the current registers, written
             * again before the codec got to it: it stays loaded once.
             * Linux 2.2 loads its next buffer in the PI of the empty pair
             * (cs_play_end_load), and on the PMI that follows writes the
             * same address and count again.
             */
            s->regs[saddr] = val;
            break;
        }
        /*
         * The count loads the next buffer; a count of 0 unloads it, or
         * loads an empty pair at the end of the current one
         */
        s->play_next = val != 0 || cs_play_end_load(s);
        s->regs[saddr] = val;
        now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        if (val == 0 && s->pi_at == CS_PI_AT_START) {
            /* unloaded: also a buffer moved on before the codec got to it */
            s->regs[CS_PC] = 0;
            s->pi_at = -1;
        }
        play_end = s->codec.play_end;
        /*
         * Late only once the driver has cleared the PMI, as OpenBSD's does
         * first. Linux 2.2 loads before that, and the same buffer again on
         * the PMI: taken at once, it would play twice.
         */
        late = s->pmi_at < 0 && !(s->regs[CS_CSR] & APC_PMI);
        feed = s->play_next && s->regs[CS_PC] == 0 &&
               now < play_end + (late ? CS_LATE_NS : 0);
        if (s->play_next && s->regs[CS_PC] == 0 && s->pi_at < 0) {
            /*
             * The current registers are empty and no PI is due: the pair
             * moves into them at once, and the next registers wait for
             * another buffer. Solaris loads two before GO; with one pair
             * of registers the second replaced the first. The DMA engines
             * Sun documents (DMA2, PCIO's ebus DMA) copy a next address
             * into empty current registers this way. Nothing is taken and
             * no PI comes before the codec asks for samples: PD stays clear
             * and a PMI still due waits until it gets to this buffer.
             */
            s->regs[CS_PVA] = s->regs[CS_PNVA];
            s->regs[CS_PC] = s->regs[CS_PNC];
            s->buf_taken = 0;
            s->play_next = false;
            s->pi_at = CS_PI_AT_START;
        }
        cs_play_update(s);
        /*
         * Loaded while the codec still plays the end of the last buffer:
         * take it now, for the codec to go on without a gap. At the next
         * audio callback a buffer shorter than the callback's period
         * would be late every time. The PI comes when the codec gets to
         * it.
         *
         * OpenBSD loads each buffer only on the PMI of the one before,
         * a moment after the pipe ran dry. The codec asks for samples
         * all the time, so on the real chip that is no gap to hear:
         * go on from where the last buffer ended. The PI then waits a
         * little, for the driver to be out of its write; see
         * cs_play_fetch(). Any later, and the codec asks again at the
         * next callback, as after PEN.
         */
        if (feed && s->codec.voice && s->codec.play_running) {
            s->play_late = now >= play_end;
            if (s->play_late) {
                now = play_end;
                s->codec.play_start = now;
                s->codec.play_end = now;
                s->codec.play_units = 0;
            }
            cs_play_feed(s, now);
            s->play_late = false;
        }
        /* a PMI still due waits while a next buffer is loaded */
        cs_play_irqs(s);
        break;
    default:
        s->regs[saddr] = val;
        break;
    }
}

static const MemoryRegionOps cs_mem_ops = {
    .read = cs_mem_read,
    .write = cs_mem_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* without the subsection nothing is due */
static int cs_pre_load(void *opaque)
{
    CSState *s = opaque;

    s->codec.play_end = 0;
    s->codec.fifo_len = 0;
    s->buf_taken = 0;
    s->pi_at = -1;
    s->pmi_at = -1;
    s->cap_next = false;
    s->cap_moved = false;
    return 0;
}

static int cs_post_load(void *opaque, int version_id)
{
    CSState *s = opaque;
    uint32_t fifo_len = s->codec.fifo_len;

    if (fifo_len > CS4231_FIFO || fifo_len % 2) {
        return -EINVAL;
    }
    cs4231_codec_post_load(&s->codec);
    cs_play_update(s);
    cs_cap_update(s);
    /* a PI or PMI still due: set the timer again */
    cs_play_irqs(s);
    return 0;
}

/* A PI or PMI still due must come after a migration, or AUDIO_DRAIN hangs */
static bool cs_irqs_needed(void *opaque)
{
    CSState *s = opaque;

    return s->pi_at >= 0 || s->pmi_at >= 0;
}

static const VMStateDescription vmstate_cs4231_irqs = {
    .name = "cs4231/irqs",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cs_irqs_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64(codec.play_end, CSState),
        VMSTATE_INT64(pi_at, CSState),
        VMSTATE_INT64(pmi_at, CSState),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * Samples the APC took ahead of the codec: without them the codec would
 * start again at once after a migration, so PI and PMI would come early,
 * the address and count would read the APC's position, and up to 50 ms
 * of sound would be lost
 */
static bool cs_fifo_needed(void *opaque)
{
    CSState *s = opaque;

    return s->codec.fifo_len > 0;
}

static const VMStateDescription vmstate_cs4231_fifo = {
    .name = "cs4231/fifo",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cs_fifo_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64(codec.play_end, CSState),
        VMSTATE_UINT32(buf_taken, CSState),
        VMSTATE_UINT32(codec.fifo_len, CSState),
        VMSTATE_INT16_ARRAY(codec.fifo, CSState, CS4231_FIFO / 2),
        VMSTATE_END_OF_LIST()
    }
};

/* A loaded next capture buffer, or a moved one still due its CI */
static bool cs_capture_needed(void *opaque)
{
    CSState *s = opaque;

    return s->cap_next || s->cap_moved;
}

static const VMStateDescription vmstate_cs4231_capture = {
    .name = "cs4231/capture",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cs_capture_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(cap_next, CSState),
        VMSTATE_BOOL(cap_moved, CSState),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * The stream is the one from before the codec was split out: the sixteen
 * registers (the codec's four, then the APC's) and the codec's indirect
 * registers
 */
static const VMStateDescription vmstate_cs4231 = {
    .name ="cs4231",
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_load = cs_pre_load,
    .post_load = cs_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(codec.regs, CSState, CS4231_REGS),
        VMSTATE_UINT32_SUB_ARRAY(regs, CSState, CS4231_REGS,
                                 CS_REGS - CS4231_REGS),
        VMSTATE_UINT8_ARRAY(codec.dregs, CSState, CS4231_DREGS),
        VMSTATE_BOOL_V(play_next, CSState, 2),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cs4231_irqs,
        &vmstate_cs4231_fifo,
        &vmstate_cs4231_capture,
        NULL
    }
};

static void cs4231_init(Object *obj)
{
    CSState *s = CS4231(obj);
    SysBusDevice *dev = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &cs_mem_ops, s, "cs4321",
                          CS_SIZE);
    sysbus_init_mmio(dev, &s->iomem);
    sysbus_init_irq(dev, &s->irq);
    cs4231_codec_init(&s->codec, &cs_codec_ops, s);
    s->irq_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cs_irq_timer, s);
    s->pi_at = -1;
    s->pmi_at = -1;
}

/* Also of an instance that was never realized (device-list-properties) */
static void cs4231_finalize(Object *obj)
{
    CSState *s = CS4231(obj);

    timer_free(s->irq_timer);
    cs4231_codec_finalize(&s->codec);
}

static void cs4231_realize(DeviceState *dev, Error **errp)
{
    CSState *s = CS4231(dev);

    if (s->dma_mr) {
        address_space_init(&s->dma_as, s->dma_mr, "cs4231-dma");
    }
    cs4231_codec_realize(&s->codec);
}

static const Property cs4231_properties[] = {
    DEFINE_AUDIO_PROPERTIES(CSState, codec.audio_be),
    DEFINE_PROP_LINK("iommu", CSState, iommu, TYPE_SUN4M_IOMMU,
                     IOMMUState *),
    DEFINE_PROP_LINK("dma-mr", CSState, dma_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void cs4231_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = cs4231_realize;
    device_class_set_legacy_reset(dc, cs_reset);
    device_class_set_props(dc, cs4231_properties);
    dc->vmsd = &vmstate_cs4231;
}

static const TypeInfo cs4231_info = {
    .name          = TYPE_CS4231,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CSState),
    .instance_init = cs4231_init,
    .instance_finalize = cs4231_finalize,
    .class_init    = cs4231_class_init,
};

static void cs4231_register_types(void)
{
    type_register_static(&cs4231_info);
}

type_init(cs4231_register_types)
