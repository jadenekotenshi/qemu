/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Intel 82380: DMA controller, interrupt controller and timers for the 386.
 */

#ifndef HW_DMA_I82380_H
#define HW_DMA_I82380_H

#include "hw/core/sysbus.h"
#include "hw/isa/isa.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_I82380 "i82380"
OBJECT_DECLARE_SIMPLE_TYPE(I82380State, I82380)

#define I82380_IRQS     24
#define I82380_CHANNELS 8
#define I82380_TIMERS   4
#define I82380_SEGS     64

typedef struct I82380Bank {
    uint8_t irr, imr, isr;
    uint8_t line;               /* the input pins, to find an edge */
    uint8_t icw4;
    uint8_t init;               /* the next ICW: 2, 3, 4, or 0 */
    uint8_t icw1;
    uint8_t icw2;
    uint8_t vect[8];
    bool read_isr;
} I82380Bank;

typedef struct I82380Timer {
    uint8_t mode, rw, bcd;
    uint8_t lsb;                /* the first byte of a two-byte count */
    bool wr_msb, rd_msb;
    bool loaded;                /* a count was written since the mode */
    bool latched, status_latched;
    uint16_t latch;
    uint8_t status;
    int64_t polled;             /* ns: the last latch command */
    uint32_t count;             /* 1 to 0x10000 */
    int64_t start;              /* ns: when the count was loaded */
    int64_t next;               /* ns: the next interrupt */
    bool gate;
    QEMUTimer *timer;
} I82380Timer;

typedef struct I82380Channel {
    uint32_t base_addr, base_count;
    uint32_t addr, count;       /* count: bytes still to move, less one */
    uint32_t requester;
    uint8_t mode1, mode2;
    bool masked;
    bool chain;                 /* buffer chaining is on */
    bool base_full;             /* the next buffer is in the base registers */
    bool active;                /* the current registers hold a buffer */
    bool tc;
    bool dreq;                  /* ISA devices only */
    bool soft;                  /* a software request */
    /* the buffers of a transfer of an ISA device: see i82380_isa_run() */
    uint32_t seg_addr[I82380_SEGS], seg_len[I82380_SEGS];
    uint32_t segs;
    IsaDmaTransferHandler handler;
    void *handler_opaque;
    void (*kick)(void *opaque);
    void *kick_opaque;
} I82380Channel;

struct I82380State {
    SysBusDevice parent_obj;

    MemoryRegion window;        /* the 256 registers */
    MemoryRegion in_io, in_mem; /* where the processor sees them */
    bool cpu_reset;             /* the reset is one of the processor only */
    qemu_irq cpu_irq;
    I82380Bank bank[3];         /* A: IRQ0-7, B: IRQ8-15, C: IRQ16-23 */
    I82380Timer tmr[I82380_TIMERS];
    I82380Channel ch[I82380_CHANNELS];
    bool flipflop;
    uint8_t regs[256];          /* what only reads back */
    uint32_t poll_ns;           /* property: see timer_polled() */
    uint32_t dma_irq;           /* channels that want their next buffer */
    QEMUBH *bh;
    QEMUTimer *soft_timer;
};

/*
 * A device on the local bus moves up to len bytes on DMA channel n.
 * It gets how many went; 0 when the channel is not ready.  The kick
 * function tells it that the channel is ready again.
 */
int i82380_dma_rw(I82380State *s, int n, uint8_t *buf, int len, bool to_mem);
void i82380_dma_set_kick(I82380State *s, int n, void (*kick)(void *opaque),
                         void *opaque);

/* The interrupt acknowledge cycle: the vector */
int i82380_intack(I82380State *s);

#endif
