/*
 * Siemens SAB 82532 ESCC2, asynchronous mode
 *
 * The "se" serial ports of the Ultra 5/10: ttya is channel A, ttyb is
 * channel B, 0x40 bytes each. Sun's OpenBoot drives them by polling
 * (STAR, the transmit FIFO and the XF command), Solaris and Linux with
 * interrupts (ISR0, ISR1, the receive FIFO and the RMC command).
 *
 * The FIFOs are true FIFOs: a write anywhere in 0x00-0x1f adds a byte to
 * the transmit FIFO, a read takes the next received byte (Solaris uses
 * offset 0 only, Linux and OpenBoot count up).
 *
 * The model sends a frame as soon as XF is given. Received bytes go to
 * the receive FIFO: at the threshold of RFC it gives RPF (OpenBoot uses
 * a threshold of 1), with fewer bytes a timeout (TIME) at once; RFRD then
 * gives TCD with the count in RBCL. RMC frees the bytes. Flow control and
 * the modem lines do not matter to a chardev; CTS reads as asserted.
 *
 * The receiver takes one character per character time at the programmed
 * rate, however many the chardev has waiting. NetBSD's polled console
 * (sabtty_cngetc(), in ddb) takes one character and frees all that the
 * FIFO holds: with a whole pasted line there at once it lost all but the
 * first character. The transmitter is not paced.
 *
 * A byte that comes at the wrong moment gives TIME next to the TCD or RPF of
 * a block. Solaris takes the block, and loses input if TIME is not there.
 * Linux leaves the block alone and answers TIME with RFRD: a RFRD for a block
 * not yet freed gives its interrupt again.
 *
 * A masked interrupt is held, not lost: unless VIS is set in IPC, ISR0
 * and ISR1 show only the unmasked bits and a read clears only those, and
 * a held bit interrupts when its mask bit is cleared. NetBSD's and
 * OpenBSD's sab driver start output by clearing the mask of XPR, which
 * the end of the previous frame left held. A BREAK on the chardev gives
 * BRK and BRKT (break detected, break terminated).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/char/sab82532.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "trace.h"

/* register offsets in a channel (read / write) */
#define R_FIFO   0x00   /* RFIFO / XFIFO, 0x20 bytes */
#define R_STAR   0x20   /* status / CMDR command */
#define R_MODE   0x22
#define R_DAFO   0x27   /* data format */
#define R_RFC    0x28   /* receive frame configuration */
#define R_RBCL   0x2a   /* receive byte count / XBCL */
#define R_RBCH   0x2b
#define R_CCR0   0x2c   /* channel configuration */
#define R_CCR1   0x2d
#define R_CCR2   0x2e
#define R_VSTR   0x34   /* version / BGR baud rate */
#define W_TIC    0x35   /* transmit immediate character */
#define R_GIS    0x38   /* global interrupt status / IVA */
#define R_IPC    0x39
#define R_ISR0   0x3a   /* interrupt status / IMR0 mask */
#define R_ISR1   0x3b   /* interrupt status / IMR1 mask */
#define R_PVR    0x3c
#define R_PIS    0x3d   /* port interrupt status / PIM mask */
#define R_PCR    0x3e
#define R_CCR4   0x3f

/* STAR */
#define STAR_XFW   0x40 /* XFIFO write enable */
#define STAR_RFNE  0x20 /* RFIFO not empty */
#define STAR_CEC   0x04 /* command executing */
#define STAR_CTS   0x02

/* CMDR */
#define CMDR_RMC   0x80 /* receive message complete */
#define CMDR_RRES  0x40 /* receiver reset */
#define CMDR_RFRD  0x20 /* RFIFO read enable */
#define CMDR_XF    0x08 /* transmit frame */
#define CMDR_XRES  0x01 /* transmitter reset */

/* ISR0 */
#define ISR0_TCD   0x80 /* termination character / timeout: RBCL is valid */
#define ISR0_TIME  0x40
#define ISR0_RPF   0x01 /* receive pool full */

/* DAFO */
#define DAFO_STOP  0x20 /* two stop bits */
#define DAFO_PARE  0x04 /* parity bit */
#define DAFO_CHL   0x03 /* 8 data bits less this */

/* CCR0, CCR1, CCR2, CCR4: the clock */
#define CCR0_PU    0x80 /* power up */
#define CCR1_BCR   0x08 /* 16 clocks a bit */
#define CCR1_CM    0x07 /* clock mode; 7: the baud rate generator */
#define CCR2_BR    0xc0 /* BR9 and BR8, over BGR */
#define CCR2_BDF   0x20 /* the generator divides by BGR, not by 1 */
#define CCR4_EBRG  0x40 /* BR is a mantissa (6 bits) and an exponent (4) */

/* RFC */
#define RFC_RFDF   0x10 /* a status byte after each character */
#define RFC_RFTH   0x0c /* threshold: 1, 4, 16 or 32 bytes */

/* ISR1 */
#define ISR1_BRK   0x80 /* break detected */
#define ISR1_BRKT  0x40 /* break terminated */
#define ISR1_ALLS  0x20 /* all sent */
#define ISR1_XPR   0x01 /* transmit pool ready */

/* IPC */
#define IPC_VIS    0x80 /* masked interrupt bits visible in ISR0/ISR1 */

/* GIS */
#define GIS_ISA1   0x08
#define GIS_ISA0   0x04
#define GIS_ISB1   0x02
#define GIS_ISB0   0x01

#define SAB82532_VERSION 0x02   /* V3.2 */

#define SAB82532_XTAL    29491200       /* Hz, on Sun's boards */

static void sab82532_update_irq(SAB82532State *s)
{
    int level = 0;

    for (int i = 0; i < 2; i++) {
        SAB82532Channel *c = &s->chn[i];

        if ((c->isr0 & ~c->imr0) || (c->isr1 & ~c->imr1)) {
            level = 1;
        }
    }
    qemu_set_irq(s->irq, level);
}

/* What a read of ISR0/ISR1 shows: held masked bits only with VIS */
static uint8_t sab82532_isr_visible(SAB82532State *s, uint8_t isr,
                                    uint8_t imr)
{
    return s->ipc & IPC_VIS ? isr : isr & ~imr;
}

static uint8_t sab82532_gis(SAB82532State *s)
{
    SAB82532Channel *a = &s->chn[0], *b = &s->chn[1];
    uint8_t gis = 0;

    if (sab82532_isr_visible(s, a->isr0, a->imr0)) {
        gis |= GIS_ISA0;
    }
    if (sab82532_isr_visible(s, a->isr1, a->imr1)) {
        gis |= GIS_ISA1;
    }
    if (sab82532_isr_visible(s, b->isr0, b->imr0)) {
        gis |= GIS_ISB0;
    }
    if (sab82532_isr_visible(s, b->isr1, b->imr1)) {
        gis |= GIS_ISB1;
    }
    return gis;
}

/* How long a character takes on the line at the programmed rate */
static int64_t sab82532_char_time_ns(SAB82532State *s, SAB82532Channel *c)
{
    uint8_t dafo = c->reg[R_DAFO], ccr1 = c->reg[R_CCR1];
    unsigned int bits = 1 + 8 - (dafo & DAFO_CHL) + !!(dafo & DAFO_PARE) +
                        (dafo & DAFO_STOP ? 2 : 1);
    unsigned int br = c->reg[R_VSTR] | (c->reg[R_CCR2] & CCR2_BR) << 2;
    uint64_t clocks = 1;        /* of the crystal, for a bit */

    if (!(c->reg[R_CCR0] & CCR0_PU) || (ccr1 & CCR1_CM) != CCR1_CM) {
        /* no rate that we know */
        return muldiv64(bits, NANOSECONDS_PER_SECOND, 9600);
    }
    if (c->reg[R_CCR4] & CCR4_EBRG) {
        clocks = ((br & 0x3f) + 1ULL) << (br >> 6);
    } else if (c->reg[R_CCR2] & CCR2_BDF) {
        clocks = (br + 1) * 2;
    }
    if (ccr1 & CCR1_BCR) {
        clocks *= 16;
    }
    return muldiv64(bits * clocks, NANOSECONDS_PER_SECOND, SAB82532_XTAL);
}

/* The next character may arrive */
static void sab82532_rx_timer(void *opaque)
{
    SAB82532Channel *c = opaque;

    qemu_chr_fe_accept_input(&c->chr);
}

static void sab82532_rx_reset(SAB82532Channel *c)
{
    c->rcount = 0;
    c->rbcl = 0;
    c->rblock = 0;
    c->rread = 0;
    c->rtime = false;
    c->isr0 &= ~(ISR0_TCD | ISR0_RPF | ISR0_TIME);
}

static void sab82532_tx_reset(SAB82532Channel *c)
{
    c->xcount = 0;
    c->isr1 |= ISR1_XPR | ISR1_ALLS;
}

static int sab82532_rx_threshold(SAB82532Channel *c)
{
    static const uint8_t thr[4] = { 1, 4, 16, 32 };

    return thr[(c->reg[R_RFC] & RFC_RFTH) >> 2];
}

/* Hand the CPU the next block: RPF at the threshold, else a timeout */
static void sab82532_rx_update(SAB82532Channel *c)
{
    int thr = sab82532_rx_threshold(c);

    if (c->rblock) {
        return;
    }
    if (c->rcount >= thr) {
        c->rblock = thr;
        /* FreeBSD reads the count for a RPF too */
        c->rbcl = thr;
        c->isr0 |= ISR0_RPF;
    } else if (c->rcount && !c->rtime) {
        c->rtime = true;
        c->isr0 |= ISR0_TIME;
    }
}

static void sab82532_command(SAB82532State *s, int n, uint8_t cmd)
{
    SAB82532Channel *c = &s->chn[n];

    trace_sab82532_command(n ? 'B' : 'A', cmd);
    if (cmd & CMDR_RRES) {
        sab82532_rx_reset(c);
    }
    if (cmd & CMDR_RMC) {
        /* the CPU has read the block: free it */
        int done = MIN(c->rblock, c->rcount);

        memmove(c->rfifo, c->rfifo + done, c->rcount - done);
        c->rcount -= done;
        c->isr0 &= ~(ISR0_TCD | ISR0_RPF);
        c->rblock = 0;
        c->rread = 0;
        c->rtime = false;
        sab82532_rx_update(c);
        qemu_chr_fe_accept_input(&c->chr);
    }
    if ((cmd & CMDR_RFRD) && !c->rblock && c->rcount) {
        /* hand over what the pool holds */
        c->rblock = c->rcount;
        c->rbcl = c->rcount;
        c->isr0 |= ISR0_TCD;
    } else if ((cmd & CMDR_RFRD) && c->rblock) {
        /* only a block of RPF is as long as the threshold */
        c->isr0 |= c->rblock == sab82532_rx_threshold(c) ? ISR0_RPF : ISR0_TCD;
    }
    if (cmd & CMDR_XRES) {
        sab82532_tx_reset(c);
    }
    if (cmd & CMDR_XF) {
        if (c->xcount) {
            qemu_chr_fe_write_all(&c->chr, c->xfifo, c->xcount);
        }
        c->xcount = 0;
        c->isr1 |= ISR1_XPR | ISR1_ALLS;
    }
    sab82532_update_irq(s);
}

static uint64_t sab82532_read(void *opaque, hwaddr addr, unsigned size)
{
    SAB82532State *s = opaque;
    int n = (addr >> 6) & 1;
    SAB82532Channel *c = &s->chn[n];
    int reg = addr & 0x3f;
    uint8_t val;

    switch (reg) {
    case R_FIFO ... R_FIFO + SAB82532_FIFO_SIZE - 1:
        val = c->rread < c->rcount ? c->rfifo[c->rread++] : 0;
        break;
    case R_STAR:
        val = STAR_XFW | STAR_CTS | (c->rcount ? STAR_RFNE : 0);
        break;
    case R_RBCL:
        val = c->rbcl;
        break;
    case R_RBCH:
        val = 0;
        break;
    case R_VSTR:
        val = SAB82532_VERSION;
        break;
    case R_GIS:
        val = sab82532_gis(s);
        break;
    case R_IPC:
        val = s->ipc;
        break;
    case R_ISR0:
        val = sab82532_isr_visible(s, c->isr0, c->imr0);
        c->isr0 &= ~val;
        sab82532_update_irq(s);
        break;
    case R_ISR1:
        val = sab82532_isr_visible(s, c->isr1, c->imr1);
        c->isr1 &= ~val;
        sab82532_update_irq(s);
        break;
    case R_PVR:
        val = s->pvr;
        break;
    case R_PIS:
        val = s->pis;
        s->pis = 0;
        break;
    case R_PCR:
        val = s->pcr;
        break;
    default:
        /* mode, timer, xon/xoff, dafo, rfc, ccr0-4 read back as written */
        val = c->reg[reg];
        break;
    }
    trace_sab82532_read(n ? 'B' : 'A', reg, val);
    return val;
}

static void sab82532_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    SAB82532State *s = opaque;
    int n = (addr >> 6) & 1;
    SAB82532Channel *c = &s->chn[n];
    int reg = addr & 0x3f;

    trace_sab82532_write(n ? 'B' : 'A', reg, val);
    switch (reg) {
    case R_FIFO ... R_FIFO + SAB82532_FIFO_SIZE - 1:
        if (c->xcount < SAB82532_FIFO_SIZE) {
            c->xfifo[c->xcount++] = val;
        }
        c->isr1 &= ~ISR1_ALLS;
        return;
    case R_STAR:
        sab82532_command(s, n, val);
        return;
    case W_TIC: {
        uint8_t ch = val;

        qemu_chr_fe_write_all(&c->chr, &ch, 1);
        return;
    }
    case R_IPC:
        s->ipc = val;
        return;
    case R_ISR0:
        c->imr0 = val;
        sab82532_update_irq(s);
        return;
    case R_ISR1:
        c->imr1 = val;
        sab82532_update_irq(s);
        return;
    case R_PVR:
        s->pvr = val;
        return;
    case R_PIS:
        s->pim = val;
        return;
    case R_PCR:
        s->pcr = val;
        return;
    default:
        c->reg[reg] = val;
        return;
    }
}

static const MemoryRegionOps sab82532_ops = {
    .read = sab82532_read,
    .write = sab82532_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static int sab82532_can_receive(SAB82532Channel *c)
{
    int room = SAB82532_FIFO_SIZE - c->rcount;

    if (timer_pending(c->rx_timer)) {
        return 0;               /* a character is on the line */
    }
    return room >= (c->reg[R_RFC] & RFC_RFDF ? 2 : 1);
}

static void sab82532_receive(SAB82532State *s, SAB82532Channel *c,
                             const uint8_t *buf, int size)
{
    bool status = c->reg[R_RFC] & RFC_RFDF;

    for (int i = 0; i < size; i++) {
        if (c->rcount + 1 + status > SAB82532_FIFO_SIZE) {
            break;
        }
        c->rfifo[c->rcount++] = buf[i];
        if (status) {
            c->rfifo[c->rcount++] = 0;  /* no parity or framing error */
        }
    }
    timer_mod(c->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                           sab82532_char_time_ns(s, c));
    c->rtime = false;
    sab82532_rx_update(c);
    sab82532_update_irq(s);
}

static void sab82532_receive_a(void *opaque, const uint8_t *buf, int size)
{
    SAB82532State *s = opaque;

    sab82532_receive(s, &s->chn[0], buf, size);
}

static void sab82532_receive_b(void *opaque, const uint8_t *buf, int size)
{
    SAB82532State *s = opaque;

    sab82532_receive(s, &s->chn[1], buf, size);
}

static void sab82532_break(SAB82532State *s, int n, QEMUChrEvent event)
{
    if (event == CHR_EVENT_BREAK) {
        trace_sab82532_break(n ? 'B' : 'A');
        s->chn[n].isr1 |= ISR1_BRK | ISR1_BRKT;
        sab82532_update_irq(s);
    }
}

static void sab82532_event_a(void *opaque, QEMUChrEvent event)
{
    sab82532_break(opaque, 0, event);
}

static void sab82532_event_b(void *opaque, QEMUChrEvent event)
{
    sab82532_break(opaque, 1, event);
}

static int sab82532_can_receive_a(void *opaque)
{
    SAB82532State *s = opaque;

    return sab82532_can_receive(&s->chn[0]);
}

static int sab82532_can_receive_b(void *opaque)
{
    SAB82532State *s = opaque;

    return sab82532_can_receive(&s->chn[1]);
}

static void sab82532_reset(DeviceState *dev)
{
    SAB82532State *s = SAB82532(dev);

    for (int i = 0; i < 2; i++) {
        SAB82532Channel *c = &s->chn[i];

        timer_del(c->rx_timer);
        memset(c->reg, 0, sizeof(c->reg));
        c->imr0 = c->imr1 = 0xff;
        c->isr0 = c->isr1 = 0;
        sab82532_rx_reset(c);
        sab82532_tx_reset(c);
    }
    s->pvr = s->pis = s->pcr = s->ipc = 0;
    s->pim = 0xff;
    sab82532_update_irq(s);
}

static void sab82532_realize(DeviceState *dev, Error **errp)
{
    SAB82532State *s = SAB82532(dev);

    for (int i = 0; i < 2; i++) {
        s->chn[i].rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                          sab82532_rx_timer, &s->chn[i]);
    }
    qemu_chr_fe_set_handlers(&s->chn[0].chr, sab82532_can_receive_a,
                             sab82532_receive_a, sab82532_event_a, NULL, s,
                             NULL, true);
    qemu_chr_fe_set_handlers(&s->chn[1].chr, sab82532_can_receive_b,
                             sab82532_receive_b, sab82532_event_b, NULL, s,
                             NULL, true);
}

static void sab82532_init(Object *obj)
{
    SAB82532State *s = SAB82532(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &sab82532_ops, s, "sab82532", 0x80);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static bool sab82532_rx_timer_needed(void *opaque)
{
    SAB82532Channel *c = opaque;

    return timer_pending(c->rx_timer);
}

static const VMStateDescription vmstate_sab82532_rx_timer = {
    .name = "sab82532_chn/rx_timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sab82532_rx_timer_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(rx_timer, SAB82532Channel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_sab82532_chn = {
    .name = "sab82532_chn",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(xfifo, SAB82532Channel, SAB82532_FIFO_SIZE),
        VMSTATE_UINT8(xcount, SAB82532Channel),
        VMSTATE_UINT8_ARRAY(rfifo, SAB82532Channel, SAB82532_FIFO_SIZE),
        VMSTATE_UINT8(rcount, SAB82532Channel),
        VMSTATE_UINT8(rbcl, SAB82532Channel),
        VMSTATE_UINT8(rblock, SAB82532Channel),
        VMSTATE_UINT8(rread, SAB82532Channel),
        VMSTATE_BOOL(rtime, SAB82532Channel),
        VMSTATE_UINT8(isr0, SAB82532Channel),
        VMSTATE_UINT8(isr1, SAB82532Channel),
        VMSTATE_UINT8(imr0, SAB82532Channel),
        VMSTATE_UINT8(imr1, SAB82532Channel),
        VMSTATE_UINT8_ARRAY(reg, SAB82532Channel, 0x40),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_sab82532_rx_timer,
        NULL
    }
};

static const VMStateDescription vmstate_sab82532 = {
    .name = "sab82532",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(chn, SAB82532State, 2, 1, vmstate_sab82532_chn,
                             SAB82532Channel),
        VMSTATE_UINT8(pvr, SAB82532State),
        VMSTATE_UINT8(pis, SAB82532State),
        VMSTATE_UINT8(pim, SAB82532State),
        VMSTATE_UINT8(pcr, SAB82532State),
        VMSTATE_UINT8(ipc, SAB82532State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property sab82532_properties[] = {
    DEFINE_PROP_CHR("chrA", SAB82532State, chn[0].chr),
    DEFINE_PROP_CHR("chrB", SAB82532State, chn[1].chr),
};

static void sab82532_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sab82532_realize;
    device_class_set_legacy_reset(dc, sab82532_reset);
    dc->vmsd = &vmstate_sab82532;
    device_class_set_props(dc, sab82532_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo sab82532_info = {
    .name          = TYPE_SAB82532,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SAB82532State),
    .instance_init = sab82532_init,
    .class_init    = sab82532_class_init,
};

static void sab82532_register_types(void)
{
    type_register_static(&sab82532_info);
}

type_init(sab82532_register_types)
