/*
 * MC68901 MFP (multi-function peripheral) of the Atari ST and TT
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * After the MC68901 data sheet, with Hatari's mfp.c (GPLv2+) as the
 * reference for what the Atari machines need. 8 GPIP lines with edge
 * interrupts, 16 interrupt channels with vectors, 4 timers on a
 * 2.4576 MHz clock and a USART on a chardev. The USART's line passes
 * RTS and DTR (the modem-out GPIOs) to the chardev, and its CTS, DCD and
 * RI to GPIP pins, for RTS/CTS flow control and modems.
 *
 * The registers are at the odd bytes: register n at 2n + 1. The even
 * bytes give a bus error. With the property "every-byte" register n is at
 * byte n, as on the graphics board of the OMRON LUNA-68K.
 *
 * Timers run on the virtual clock. A timer only has a QEMU timer while
 * its interrupt is enabled; otherwise its counter is worked out when it
 * is read.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/m68k/atari.h"
#include "chardev/char-fe.h"
#include "chardev/char-serial.h"
#include "migration/vmstate.h"

OBJECT_DECLARE_SIMPLE_TYPE(AtariMFPState, ATARI_MFP)

enum {
    R_GPIP, R_AER, R_DDR, R_IERA, R_IERB, R_IPRA, R_IPRB, R_ISRA, R_ISRB,
    R_IMRA, R_IMRB, R_VR, R_TACR, R_TBCR, R_TCDCR, R_TADR, R_TBDR, R_TCDR,
    R_TDDR, R_SCR, R_UCR, R_RSR, R_TSR, R_UDR, R_MAX
};

/* interrupt channels */
enum {
    CH_GPIP0, CH_GPIP1, CH_GPIP2, CH_GPIP3, CH_TIMER_D, CH_TIMER_C,
    CH_GPIP4, CH_GPIP5, CH_TIMER_B, CH_TX_ERR, CH_TX_EMPTY, CH_RX_ERR,
    CH_RX_FULL, CH_TIMER_A, CH_GPIP6, CH_GPIP7
};

static const uint8_t gpip_channel[8] = {
    CH_GPIP0, CH_GPIP1, CH_GPIP2, CH_GPIP3,
    CH_GPIP4, CH_GPIP5, CH_GPIP6, CH_GPIP7
};

static const uint8_t timer_channel[4] = {
    CH_TIMER_A, CH_TIMER_B, CH_TIMER_C, CH_TIMER_D
};

static const uint16_t prescale[8] = { 0, 4, 10, 16, 50, 64, 100, 200 };

#define VR_S            0x08

#define RSR_BF          0x80
#define RSR_OE          0x40
#define RSR_RE          0x01
#define TSR_BE          0x80
#define TSR_TE          0x01

typedef struct MFPTimer {
    uint8_t mode;       /* 0 stop, 1-7 delay, 8 event count, 9-15 pulse */
    uint8_t data;       /* the data register: the reload value */
    uint8_t counter;    /* the main counter, as of ref */
    int64_t ref;        /* xtal cycles: when counter was exact */
    QEMUTimer *timer;
} MFPTimer;

struct AtariMFPState {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    uint32_t xtal;          /* the timers' clock (property) */
    bool every_byte;        /* register n is at n, not at 2n + 1 (property) */
    qemu_irq irq;
    CharFrontend chr;
    QEMUTimer *tx_timer;
    char *name;

    uint8_t gpip_in;        /* the input lines */
    uint8_t gpip_init;      /* their level at power on (property) */
    uint8_t gpip_out;       /* the output latch */
    uint8_t aer, ddr, vr;
    uint16_t ier, ipr, isr, imr;
    MFPTimer t[4];
    uint8_t scr, ucr, rsr, tsr, udr_rx, udr_tx;
    bool tx_busy;
    int64_t tx_line;        /* virtual ns: the line has sent all by then */
    uint8_t rx_shift;       /* a byte in the receive shift register */
    bool rx_shift_full;

    /*
     * Modem lines of the USART's port: RTS and DTR come in on the
     * modem-out GPIOs (the ST wires them to the sound chip); CTS, DCD
     * and RI go to GPIP pins, active low (properties, -1 for none).
     */
    int32_t cts_pin, dcd_pin, ri_pin;
    int modem_out;          /* CHR_TIOCM_RTS | CHR_TIOCM_DTR */
    int modem_in;           /* the last CHR_TIOCM_* read, or -1 */
    QEMUTimer *modem_timer;
    QEMUSerialSetParams line_params;    /* the last sent to the chardev */
};

/* ---- interrupts ---- */

/* the channel the MFP requests, or -1 */
static int mfp_request(AtariMFPState *s)
{
    uint16_t req = s->ipr & s->imr;
    int ch;

    if (!req) {
        return -1;
    }
    ch = 31 - clz32(req);
    /* a channel in service blocks itself and the ones below it */
    if (s->isr >> ch) {
        return -1;
    }
    return ch;
}

static void mfp_update(AtariMFPState *s)
{
    qemu_set_irq(s->irq, mfp_request(s) >= 0);
}

static void mfp_raise(AtariMFPState *s, int ch)
{
    if (s->ier & (1 << ch)) {
        s->ipr |= 1 << ch;
        mfp_update(s);
    }
}

bool atari_mfp_irq_pending(DeviceState *dev)
{
    return mfp_request(ATARI_MFP(dev)) >= 0;
}

static void timers_sync(AtariMFPState *s);
static void timers_schedule(AtariMFPState *s);

int atari_mfp_iack(DeviceState *dev)
{
    AtariMFPState *s = ATARI_MFP(dev);
    int ch = mfp_request(s);

    if (ch < 0) {
        return -1;
    }
    timers_sync(s);
    s->ipr &= ~(1 << ch);
    if (s->vr & VR_S) {
        s->isr |= 1 << ch;
    }
    timers_schedule(s);
    mfp_update(s);
    return (s->vr & 0xf0) | ch;
}

/* ---- GPIP ---- */

/* the lines that are active: high with AER 1, low with AER 0 */
static uint8_t gpip_active(AtariMFPState *s)
{
    return ~(s->gpip_in ^ s->aer);
}

static void gpip_edges(AtariMFPState *s, uint8_t before)
{
    uint8_t rise = ~before & gpip_active(s) & ~s->ddr;

    for (int i = 0; i < 8; i++) {
        if (rise & (1 << i)) {
            mfp_raise(s, gpip_channel[i]);
        }
    }
}

static void mfp_gpio_in(void *opaque, int n, int level)
{
    AtariMFPState *s = opaque;
    uint8_t before = gpip_active(s);

    if (level) {
        s->gpip_in |= 1 << n;
    } else {
        s->gpip_in &= ~(1 << n);
    }
    gpip_edges(s, before);
}

/* ---- timers ---- */

static int64_t xtal_now(AtariMFPState *s)
{
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), s->xtal,
                    NANOSECONDS_PER_SECOND);
}

static unsigned timer_reload(MFPTimer *t)
{
    return t->data ? t->data : 256;
}

static bool timer_delay_mode(MFPTimer *t)
{
    /* the pulse width modes count like the delay mode while TxI is on */
    return t->mode && t->mode != 8;
}

static unsigned timer_prescale(MFPTimer *t)
{
    return prescale[t->mode & 7];
}

/* bring the counter of timer n up to now; true if it ran out */
static bool timer_sync(AtariMFPState *s, int n, int64_t now)
{
    MFPTimer *t = &s->t[n];
    unsigned c = t->counter ? t->counter : 256;
    unsigned ps;
    int64_t ticks;
    bool out = false;

    if (!timer_delay_mode(t)) {
        t->ref = now;
        return false;
    }
    ps = timer_prescale(t);
    ticks = (now - t->ref) / ps;
    if (ticks <= 0) {
        return false;
    }
    t->ref += ticks * ps;
    if (ticks < c) {
        c -= ticks;
    } else {
        unsigned r = timer_reload(t);

        ticks -= c;
        c = r - ticks % r;
        out = true;
    }
    t->counter = c & 0xff;
    if (out) {
        mfp_raise(s, timer_channel[n]);
    }
    return out;
}

static void timer_schedule(AtariMFPState *s, int n)
{
    MFPTimer *t = &s->t[n];
    uint16_t bit = 1 << timer_channel[n];
    unsigned c;
    int64_t when;

    /*
     * No event while the channel is off, or while its pending bit is
     * still set: an underflow then changes nothing the guest sees, and
     * timer_sync works out the counter when it is read. Timer D, the
     * USART's baud clock, runs out 300000 times a second at 19200 baud,
     * pending and masked in Atari System V: with -icount each event
     * took the vCPU out of its translated code.
     */
    if (!timer_delay_mode(t) || !(s->ier & bit) || (s->ipr & bit)) {
        timer_del(t->timer);
        return;
    }
    c = t->counter ? t->counter : 256;
    when = t->ref + (int64_t)c * timer_prescale(t);
    timer_mod(t->timer, muldiv64(when, NANOSECONDS_PER_SECOND, s->xtal) + 1);
}

static void timer_expire(AtariMFPState *s, int n)
{
    timer_sync(s, n, xtal_now(s));
    timer_schedule(s, n);
}

static void timer_a_cb(void *opaque) { timer_expire(opaque, 0); }
static void timer_b_cb(void *opaque) { timer_expire(opaque, 1); }
static void timer_c_cb(void *opaque) { timer_expire(opaque, 2); }
static void timer_d_cb(void *opaque) { timer_expire(opaque, 3); }

/*
 * Around a change that clears pending bits: bring the timers up to now
 * first, so that an underflow from before the change sets the old bit,
 * then give each timer whose bit went its next event.
 */
static void timers_sync(AtariMFPState *s)
{
    int64_t now = xtal_now(s);

    for (int n = 0; n < 4; n++) {
        timer_sync(s, n, now);
    }
}

static void timers_schedule(AtariMFPState *s)
{
    for (int n = 0; n < 4; n++) {
        timer_schedule(s, n);
    }
}

static void timer_set_mode(AtariMFPState *s, int n, uint8_t mode)
{
    MFPTimer *t = &s->t[n];
    int64_t now = xtal_now(s);

    timer_sync(s, n, now);
    if (mode != t->mode) {
        t->mode = mode;
        t->ref = now;
    }
    timer_schedule(s, n);
}

static uint8_t timer_read(AtariMFPState *s, int n)
{
    timer_sync(s, n, xtal_now(s));
    return s->t[n].counter;
}

static void timer_write(AtariMFPState *s, int n, uint8_t val)
{
    MFPTimer *t = &s->t[n];
    int64_t now = xtal_now(s);

    timer_sync(s, n, now);
    t->data = val;
    if (!t->mode) {
        t->counter = val;
        t->ref = now;
    }
    timer_schedule(s, n);
}

/* an event on TAI or TBI: counts in the event count mode */
static void mfp_timer_input(void *opaque, int n, int level)
{
    AtariMFPState *s = opaque;
    MFPTimer *t = &s->t[n];

    if (t->mode != 8 || !level) {
        return;
    }
    if (t->counter == 1) {
        t->counter = t->data;
        mfp_raise(s, timer_channel[n]);
    } else {
        t->counter--;
    }
}

/* ---- USART ---- */

/* the time of one character at the rate Timer D gives, within limits */
static int64_t usart_char_ns(AtariMFPState *s)
{
    MFPTimer *t = &s->t[3];
    int64_t ns = 100000;

    if (timer_delay_mode(t)) {
        /* TDO toggles at each time-out: a clock of xtal / ps / data / 2 */
        uint64_t div = (uint64_t)timer_prescale(t) * timer_reload(t) * 2 *
                       ((s->ucr & 0x80) ? 16 : 1);

        ns = muldiv64(10 * div, NANOSECONDS_PER_SECOND, s->xtal);
    }
    /* at most 40 us (25 KB/s): a real 19200 line would make transfers slow */
    return MIN(MAX(ns, 20000), 40000);
}

/*
 * Tell the chardev the line speed and format that Timer D and the UCR
 * give, as a UART does (serial.c), when they change. A stopped Timer D
 * (such as while Rsconf sets it) gives no speed: nothing is sent.
 */
static void usart_update_params(AtariMFPState *s)
{
    MFPTimer *t = &s->t[3];
    QEMUSerialSetParams p;
    uint64_t div;

    if (!timer_delay_mode(t) || !(s->ucr & 0x18)) {
        return;
    }
    div = (uint64_t)timer_prescale(t) * timer_reload(t) * 2 *
          ((s->ucr & 0x80) ? 16 : 1);
    p.speed = s->xtal / div;
    p.parity = !(s->ucr & 0x04) ? 'N' : (s->ucr & 0x02) ? 'E' : 'O';
    p.data_bits = 8 - ((s->ucr >> 5) & 3);
    p.stop_bits = (s->ucr & 0x18) == 0x08 ? 1 : 2;
    if (!memcmp(&p, &s->line_params, sizeof(p))) {
        return;
    }
    s->line_params = p;
    qemu_chr_fe_ioctl(&s->chr, CHR_IOCTL_SERIAL_SET_PARAMS, &p);
}

static int usart_can_receive(void *opaque)
{
    AtariMFPState *s = opaque;

    if (!(s->rsr & RSR_RE)) {
        return 0;
    }
    /* the receive buffer, and behind it the shift register */
    return !(s->rsr & RSR_BF) + !s->rx_shift_full;
}

static void usart_receive(void *opaque, const uint8_t *buf, int size)
{
    AtariMFPState *s = opaque;

    for (int i = 0; i < size; i++) {
        if (!(s->rsr & RSR_BF)) {
            s->udr_rx = buf[i];
            s->rsr |= RSR_BF;
            mfp_raise(s, CH_RX_FULL);
        } else if (!s->rx_shift_full) {
            s->rx_shift = buf[i];
            s->rx_shift_full = true;
        } else {
            s->rsr |= RSR_OE;
            mfp_raise(s, CH_RX_ERR);
        }
    }
}

/* ---- modem lines ---- */

#define MFP_MODEM_POLL_NS   (NANOSECONDS_PER_SECOND / 100)

/* RTS (0) and DTR (1) from the machine, 1 = on */
static void mfp_modem_out(void *opaque, int n, int level)
{
    AtariMFPState *s = opaque;
    int bit = n ? CHR_TIOCM_DTR : CHR_TIOCM_RTS;
    int v = level ? s->modem_out | bit : s->modem_out & ~bit;

    if (v != s->modem_out) {
        s->modem_out = v;
        qemu_chr_fe_ioctl(&s->chr, CHR_IOCTL_SERIAL_SET_TIOCM, &v);
    }
}

static void mfp_modem_pin(AtariMFPState *s, int pin, bool on)
{
    if (pin >= 0 && pin < 8) {
        mfp_gpio_in(s, pin, !on);
    }
}

/* CTS, DCD and RI from the line, while it has them */
static void mfp_modem_poll(void *opaque)
{
    AtariMFPState *s = opaque;
    int v;

    if (qemu_chr_fe_ioctl(&s->chr, CHR_IOCTL_SERIAL_GET_TIOCM, &v) < 0) {
        return;     /* no modem lines: the pins keep gpip-init */
    }
    v &= CHR_TIOCM_CTS | CHR_TIOCM_CAR | CHR_TIOCM_RI;
    if (v != s->modem_in) {
        s->modem_in = v;
        mfp_modem_pin(s, s->cts_pin, v & CHR_TIOCM_CTS);
        mfp_modem_pin(s, s->dcd_pin, v & CHR_TIOCM_CAR);
        mfp_modem_pin(s, s->ri_pin, v & CHR_TIOCM_RI);
    }
    timer_mod(s->modem_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              MFP_MODEM_POLL_NS);
}

static void mfp_modem_start(AtariMFPState *s)
{
    s->modem_in = -1;
    if (qemu_chr_fe_backend_connected(&s->chr) &&
        (s->cts_pin >= 0 || s->dcd_pin >= 0 || s->ri_pin >= 0)) {
        timer_mod(s->modem_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
}

static void usart_tx_done(void *opaque)
{
    AtariMFPState *s = opaque;

    s->tx_busy = false;
    s->tsr |= TSR_BE;
    if (s->tsr & TSR_TE) {
        mfp_raise(s, CH_TX_EMPTY);
    }
}

#define USART_TX_AHEAD_NS   (2 * SCALE_MS)

static void usart_send(AtariMFPState *s, uint8_t val)
{
    int64_t now;

    s->udr_tx = val;
    if (!(s->tsr & TSR_TE)) {
        return;
    }
    qemu_chr_fe_write_all(&s->chr, &val, 1);
    s->tsr &= ~TSR_BE;
    s->tx_busy = true;
    /*
     * The line sends a character time per byte. Some hosts fire timers
     * no sooner than about 1 ms, so one timer per byte would send far
     * fewer: let the line run up to USART_TX_AHEAD_NS behind the guest,
     * and give the buffer back at once while it does.
     */
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->tx_line = MAX(s->tx_line, now) + usart_char_ns(s);
    if (s->tx_line - now <= USART_TX_AHEAD_NS) {
        timer_del(s->tx_timer);
        usart_tx_done(s);
    } else {
        timer_mod(s->tx_timer, s->tx_line - USART_TX_AHEAD_NS);
    }
}

/* ---- registers ---- */

static uint8_t mfp_reg_read(AtariMFPState *s, int r)
{
    uint8_t v;

    switch (r) {
    case R_GPIP:
        return (s->gpip_in & ~s->ddr) | (s->gpip_out & s->ddr);
    case R_AER:
        return s->aer;
    case R_DDR:
        return s->ddr;
    case R_IERA:
        return s->ier >> 8;
    case R_IERB:
        return s->ier;
    case R_IPRA:
        return s->ipr >> 8;
    case R_IPRB:
        return s->ipr;
    case R_ISRA:
        return s->isr >> 8;
    case R_ISRB:
        return s->isr;
    case R_IMRA:
        return s->imr >> 8;
    case R_IMRB:
        return s->imr;
    case R_VR:
        return s->vr;
    case R_TACR:
        return s->t[0].mode;
    case R_TBCR:
        return s->t[1].mode;
    case R_TCDCR:
        return (s->t[2].mode << 4) | s->t[3].mode;
    case R_TADR:
    case R_TBDR:
    case R_TCDR:
    case R_TDDR:
        return timer_read(s, r - R_TADR);
    case R_SCR:
        return s->scr;
    case R_UCR:
        return s->ucr;
    case R_RSR:
        v = s->rsr;
        s->rsr &= ~RSR_OE;
        return v;
    case R_TSR:
        return s->tsr;
    case R_UDR:
        v = s->udr_rx;
        if (s->rsr & RSR_BF) {
            s->rsr &= ~RSR_BF;
            if (s->rx_shift_full) {
                /* the next byte is already in: a new interrupt for it */
                s->udr_rx = s->rx_shift;
                s->rx_shift_full = false;
                s->rsr |= RSR_BF;
                mfp_raise(s, CH_RX_FULL);
            }
            /* the chardev refills later, from its own bottom half */
            qemu_chr_fe_accept_input(&s->chr);
        }
        return v;
    }
    return 0xff;
}

static void mfp_reg_write(AtariMFPState *s, int r, uint8_t val)
{
    uint8_t before;

    switch (r) {
    case R_GPIP:
        s->gpip_out = val;
        break;
    case R_AER:
        before = gpip_active(s);
        s->aer = val;
        gpip_edges(s, before);
        break;
    case R_DDR:
        s->ddr = val;
        break;
    case R_IERA:
    case R_IERB:
        timers_sync(s);
        if (r == R_IERA) {
            s->ier = (s->ier & 0x00ff) | (val << 8);
        } else {
            s->ier = (s->ier & 0xff00) | val;
        }
        /* disabling a channel clears its pending bit */
        s->ipr &= s->ier;
        timers_schedule(s);
        mfp_update(s);
        break;
    case R_IPRA:
        timers_sync(s);
        s->ipr &= (val << 8) | 0x00ff;
        timers_schedule(s);
        mfp_update(s);
        break;
    case R_IPRB:
        timers_sync(s);
        s->ipr &= val | 0xff00;
        timers_schedule(s);
        mfp_update(s);
        break;
    case R_ISRA:
        s->isr &= (val << 8) | 0x00ff;
        mfp_update(s);
        break;
    case R_ISRB:
        s->isr &= val | 0xff00;
        mfp_update(s);
        break;
    case R_IMRA:
        s->imr = (s->imr & 0x00ff) | (val << 8);
        mfp_update(s);
        break;
    case R_IMRB:
        s->imr = (s->imr & 0xff00) | val;
        mfp_update(s);
        break;
    case R_VR:
        s->vr = val;
        if (!(val & VR_S)) {
            s->isr = 0;
        }
        mfp_update(s);
        break;
    case R_TACR:
    case R_TBCR:
        timer_set_mode(s, r - R_TACR, val & 0x0f);
        break;
    case R_TCDCR:
        timer_set_mode(s, 2, (val >> 4) & 7);
        timer_set_mode(s, 3, val & 7);
        usart_update_params(s);
        break;
    case R_TADR:
    case R_TBDR:
    case R_TCDR:
    case R_TDDR:
        timer_write(s, r - R_TADR, val);
        if (r == R_TDDR) {
            usart_update_params(s);
        }
        break;
    case R_SCR:
        s->scr = val;
        break;
    case R_UCR:
        s->ucr = val;
        usart_update_params(s);
        break;
    case R_RSR:
        s->rsr = (s->rsr & (RSR_BF | RSR_OE)) | (val & 0x3f);
        if (!(val & RSR_RE)) {
            s->rsr &= ~(RSR_BF | RSR_OE);
            s->rx_shift_full = false;
        }
        qemu_chr_fe_accept_input(&s->chr);
        break;
    case R_TSR:
        s->tsr = (s->tsr & TSR_BE) | (val & 0x2f);
        break;
    case R_UDR:
        usart_send(s, val);
        break;
    }
}

/* The register at an address, or -1 */
static int mfp_reg(AtariMFPState *s, hwaddr addr)
{
    hwaddr r = s->every_byte ? addr : addr >> 1;

    return (s->every_byte || (addr & 1)) && r < R_MAX ? r : -1;
}

static MemTxResult mfp_read(void *opaque, hwaddr addr, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    AtariMFPState *s = opaque;
    uint64_t v = 0;

    if (size == 1 && !s->every_byte && !(addr & 1)) {
        return MEMTX_DECODE_ERROR;
    }
    for (unsigned i = 0; i < size; i++) {
        int r = mfp_reg(s, addr + i);
        uint8_t b = r < 0 ? 0xff : mfp_reg_read(s, r);

        v = (v << 8) | b;
    }
    *data = v;
    return MEMTX_OK;
}

static MemTxResult mfp_write(void *opaque, hwaddr addr, uint64_t data,
                             unsigned size, MemTxAttrs attrs)
{
    AtariMFPState *s = opaque;

    if (size == 1 && !s->every_byte && !(addr & 1)) {
        return MEMTX_DECODE_ERROR;
    }
    for (unsigned i = 0; i < size; i++) {
        int r = mfp_reg(s, addr + i);

        if (r >= 0) {
            mfp_reg_write(s, r, data >> (8 * (size - 1 - i)));
        }
    }
    return MEMTX_OK;
}

static const MemoryRegionOps mfp_ops = {
    .read_with_attrs = mfp_read,
    .write_with_attrs = mfp_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- device ---- */

static void mfp_reset(DeviceState *dev)
{
    AtariMFPState *s = ATARI_MFP(dev);

    s->aer = s->ddr = s->vr = 0;
    s->gpip_out = 0;
    s->ier = s->ipr = s->isr = s->imr = 0;
    for (int n = 0; n < 4; n++) {
        s->t[n].mode = 0;
        s->t[n].data = 0;
        s->t[n].counter = 0;
        s->t[n].ref = xtal_now(s);
        timer_del(s->t[n].timer);
    }
    s->scr = s->ucr = 0;
    s->rsr = 0;
    s->tsr = TSR_BE;
    s->tx_busy = false;
    s->tx_line = 0;
    s->rx_shift_full = false;
    timer_del(s->tx_timer);
    memset(&s->line_params, 0, sizeof(s->line_params));
    mfp_modem_start(s);
    mfp_update(s);
}

static void mfp_realize(DeviceState *dev, Error **errp)
{
    AtariMFPState *s = ATARI_MFP(dev);
    static QEMUTimerCB *const cbs[4] = {
        timer_a_cb, timer_b_cb, timer_c_cb, timer_d_cb
    };

    for (int n = 0; n < 4; n++) {
        s->t[n].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cbs[n], s);
    }
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, usart_tx_done, s);
    s->modem_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mfp_modem_poll, s);
    s->gpip_in = s->gpip_init;
    qemu_chr_fe_set_handlers(&s->chr, usart_can_receive, usart_receive,
                             NULL, NULL, s, NULL, true);
}

static void mfp_init(Object *obj)
{
    AtariMFPState *s = ATARI_MFP(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->mr, obj, &mfp_ops, s, "atari-mfp", 0x40);
    sysbus_init_mmio(sbd, &s->mr);
    qdev_init_gpio_in(DEVICE(obj), mfp_gpio_in, 8);
    qdev_init_gpio_in_named(DEVICE(obj), mfp_timer_input, "timer-in", 2);
    qdev_init_gpio_in_named(DEVICE(obj), mfp_modem_out, "modem-out", 2);
    qdev_init_gpio_out_named(DEVICE(obj), &s->irq, "irq", 1);
}

static int mfp_post_load(void *opaque, int version_id)
{
    AtariMFPState *s = opaque;

    for (int n = 0; n < 4; n++) {
        timer_schedule(s, n);
    }
    memset(&s->line_params, 0, sizeof(s->line_params));
    usart_update_params(s);
    mfp_modem_start(s);
    return 0;
}

static const VMStateDescription vmstate_mfp_timer = {
    .name = "atari-mfp/timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(mode, MFPTimer),
        VMSTATE_UINT8(data, MFPTimer),
        VMSTATE_UINT8(counter, MFPTimer),
        VMSTATE_INT64(ref, MFPTimer),
        VMSTATE_END_OF_LIST()
    }
};

static bool mfp_rx_shift_needed(void *opaque)
{
    return ((AtariMFPState *)opaque)->rx_shift_full;
}

static const VMStateDescription vmstate_mfp_rx_shift = {
    .name = "atari-mfp/rx-shift",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = mfp_rx_shift_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(rx_shift, AtariMFPState),
        VMSTATE_BOOL(rx_shift_full, AtariMFPState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_mfp = {
    .name = "atari-mfp",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mfp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(gpip_in, AtariMFPState),
        VMSTATE_UINT8(gpip_out, AtariMFPState),
        VMSTATE_UINT8(aer, AtariMFPState),
        VMSTATE_UINT8(ddr, AtariMFPState),
        VMSTATE_UINT8(vr, AtariMFPState),
        VMSTATE_UINT16(ier, AtariMFPState),
        VMSTATE_UINT16(ipr, AtariMFPState),
        VMSTATE_UINT16(isr, AtariMFPState),
        VMSTATE_UINT16(imr, AtariMFPState),
        VMSTATE_STRUCT_ARRAY(t, AtariMFPState, 4, 1, vmstate_mfp_timer,
                             MFPTimer),
        VMSTATE_UINT8(scr, AtariMFPState),
        VMSTATE_UINT8(ucr, AtariMFPState),
        VMSTATE_UINT8(rsr, AtariMFPState),
        VMSTATE_UINT8(tsr, AtariMFPState),
        VMSTATE_UINT8(udr_rx, AtariMFPState),
        VMSTATE_UINT8(udr_tx, AtariMFPState),
        VMSTATE_BOOL(tx_busy, AtariMFPState),
        VMSTATE_TIMER_PTR(tx_timer, AtariMFPState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_mfp_rx_shift,
        NULL
    }
};

static const Property mfp_properties[] = {
    DEFINE_PROP_CHR("chardev", AtariMFPState, chr),
    DEFINE_PROP_UINT32("xtal", AtariMFPState, xtal, 2457600),
    DEFINE_PROP_BOOL("every-byte", AtariMFPState, every_byte, false),
    DEFINE_PROP_UINT8("gpip-init", AtariMFPState, gpip_init, 0xff),
    DEFINE_PROP_INT32("cts-pin", AtariMFPState, cts_pin, -1),
    DEFINE_PROP_INT32("dcd-pin", AtariMFPState, dcd_pin, -1),
    DEFINE_PROP_INT32("ri-pin", AtariMFPState, ri_pin, -1),
};

static void mfp_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = mfp_realize;
    device_class_set_legacy_reset(dc, mfp_reset);
    dc->vmsd = &vmstate_mfp;
    device_class_set_props(dc, mfp_properties);
    dc->desc = "MC68901 MFP";
}

static const TypeInfo mfp_info = {
    .name = TYPE_ATARI_MFP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AtariMFPState),
    .instance_init = mfp_init,
    .class_init = mfp_class_init,
};

static void mfp_register_types(void)
{
    type_register_static(&mfp_info);
}

type_init(mfp_register_types)
