/*
 * QEMU ESCC (Z8030/Z8530/Z85C30/SCC/ESCC) serial port emulation
 *
 * Copyright (c) 2003-2005 Fabrice Bellard
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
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

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "hw/char/escc.h"
#include "chardev/sunkbd.h"
#include "standard-headers/linux/input-event-codes.h"
#include "ui/console.h"

#include "qemu/cutils.h"
#include "trace.h"

/*
 * Chipset docs:
 * "Z80C30/Z85C30/Z80230/Z85230/Z85233 SCC/ESCC User Manual",
 * http://www.zilog.com/docs/serial/scc_escc_um.pdf
 *
 * On Sparc32 this is the serial port, mouse and keyboard part of chip STP2001
 * (Slave I/O), also produced as NCR89C105. See
 * http://www.ibiblio.org/pub/historic-linux/early-ports/Sparc/NCR/NCR89C105.txt
 *
 * The serial ports implement full AMD AM8530 or Zilog Z8530 chips,
 * mouse and keyboard ports don't implement all functions and they are
 * only asynchronous. There is no DMA.
 *
 * Z85C30 is also used on PowerMacs and m68k Macs.
 *
 * There are some small differences between Sparc version (sunzilog)
 * and PowerMac (pmac):
 *  Offset between control and data registers
 *  There is some kind of lockup bug, but we can ignore it
 *  CTS is inverted
 *  DMA on pmac using DBDMA chip
 *  pmac can do IRDA and faster rates, sunzilog can only do 38400
 *  pmac baud rate generator clock is 3.6864 MHz, sunzilog 4.9152 MHz
 *
 * Linux driver for m68k Macs is the same as for PowerMac (pmac_zilog),
 * but registers are grouped by type and not by channel:
 * channel is selected by bit 0 of the address (instead of bit 1)
 * and register is selected by bit 1 of the address (instead of bit 0).
 */

/*
 * Modifications:
 *  2006-Aug-10  Igor Kovalenko :   Renamed KBDQueue to SERIOQueue, implemented
 *                                  serial mouse queue.
 *                                  Implemented serial mouse protocol.
 *
 *  2010-May-23  Artyom Tarasenko:  Reworked IUS logic
 */

#define CHN_C(s) ((s)->chn == escc_chn_b ? 'b' : 'a')

#define SERIAL_CTRL 0
#define SERIAL_DATA 1

#define W_CMD     0
#define CMD_PTR_MASK   0x07
#define CMD_CMD_MASK   0x38
#define CMD_HI         0x08
#define CMD_RES_EXT_INT 0x10
#define CMD_CLR_TXINT  0x28
#define CMD_CLR_IUS    0x38
#define W_INTR    1
#define INTR_INTALL    0x01
#define INTR_TXINT     0x02
#define INTR_PAR_SPEC  0x04
#define INTR_RXMODEMSK 0x18
#define INTR_RXINT1ST  0x08
#define INTR_RXINTALL  0x10
#define INTR_WTRQ_TXRX 0x20
#define INTR_WTRQ_REQ  0x40
#define INTR_WTRQ_EN   0x80
#define W_IVEC    2
#define W_RXCTRL  3
#define RXCTRL_RXEN    0x01
#define RXCTRL_HUNT    0x10
#define W_TXCTRL1 4
#define TXCTRL1_PAREN  0x01
#define TXCTRL1_PAREV  0x02
#define TXCTRL1_1STOP  0x04
#define TXCTRL1_1HSTOP 0x08
#define TXCTRL1_2STOP  0x0c
#define TXCTRL1_STPMSK 0x0c
#define TXCTRL1_CLK1X  0x00
#define TXCTRL1_CLK16X 0x40
#define TXCTRL1_CLK32X 0x80
#define TXCTRL1_CLK64X 0xc0
#define TXCTRL1_CLKMSK 0xc0
#define W_TXCTRL2 5
#define TXCTRL2_TXCRC  0x01
#define TXCTRL2_TXEN   0x08
#define TXCTRL2_BITMSK 0x60
#define TXCTRL2_5BITS  0x00
#define TXCTRL2_7BITS  0x20
#define TXCTRL2_6BITS  0x40
#define TXCTRL2_8BITS  0x60
#define W_SYNC1   6
#define W_SYNC2   7
#define W_TXBUF   8
#define W_MINTR   9
#define MINTR_VIS      0x01
#define MINTR_NV       0x02
#define MINTR_MIE      0x08
#define MINTR_STATUSHI 0x10
#define MINTR_SOFTIACK 0x20
#define MINTR_RST_MASK 0xc0
#define MINTR_RST_B    0x40
#define MINTR_RST_A    0x80
#define MINTR_RST_ALL  0xc0
#define W_MISC1  10
#define MISC1_ENC_MASK 0x60
#define W_CLOCK  11
#define CLOCK_TRXC     0x08
#define W_BRGLO  12
#define W_BRGHI  13
#define W_MISC2  14
#define MISC2_BRG_EN   0x01
#define MISC2_BRG_SRC  0x02
#define MISC2_DTR_REQ  0x04
#define MISC2_LCL_LOOP 0x10
#define MISC2_PLLCMD0  0x20
#define MISC2_PLLCMD1  0x40
#define MISC2_PLLCMD2  0x80
#define W_EXTINT 15
#define EXTINT_ZC      0x02
#define EXTINT_DCD     0x08
#define EXTINT_SYNCINT 0x10
#define EXTINT_CTSINT  0x20
#define EXTINT_TXUNDRN 0x40
#define EXTINT_BRKINT  0x80

#define R_STATUS  0
#define STATUS_RXAV    0x01
#define STATUS_ZERO    0x02
#define STATUS_TXEMPTY 0x04
#define STATUS_DCD     0x08
#define STATUS_SYNC    0x10
#define STATUS_CTS     0x20
#define STATUS_TXUNDRN 0x40
#define STATUS_BRK     0x80
#define R_SPEC    1
#define SPEC_ALLSENT   0x01
#define SPEC_BITS8     0x06
#define R_IVEC    2
#define IVEC_TXINTB    0x00
#define IVEC_LONOINT   0x06
#define IVEC_LORXINTA  0x0c
#define IVEC_LORXINTB  0x04
#define IVEC_LOTXINTA  0x08
#define IVEC_HINOINT   0x60
#define IVEC_HIRXINTA  0x30
#define IVEC_HIRXINTB  0x20
#define IVEC_HITXINTA  0x10
#define IVEC_LOEXTINTA 0x0a
#define IVEC_HIEXTINTA 0x50
#define IVEC_LOEXTINTB 0x02
#define IVEC_HIEXTINTB 0x40
#define R_INTR    3
#define INTR_EXTINTB   0x01
#define INTR_TXINTB    0x02
#define INTR_RXINTB    0x04
#define INTR_EXTINTA   0x08
#define INTR_TXINTA    0x10
#define INTR_RXINTA    0x20
#define R_IPEN    4
#define R_TXCTRL1 5
#define R_TXCTRL2 6
#define R_BC      7
#define R_RXBUF   8
#define R_RXCTRL  9
#define R_MISC   10
#define MISC_2CLKMISS  0x40
#define R_MISC1  11
#define R_BRGLO  12
#define R_BRGHI  13
#define R_MISC1I 14
#define R_EXTINT 15

static uint8_t sunkbd_layout_dip_switch(const char *sunkbd_layout);
static void handle_kbd_command(ESCCChannelState *s, int val);
static void sunmouse_send(ESCCChannelState *s);
static void sunmouse_feed(ESCCChannelState *s);
static int serial_can_receive(void *opaque);
static void serial_receive_byte(ESCCChannelState *s, int ch);

static int reg_shift(ESCCState *s)
{
    return s->bit_swap ? s->it_shift + 1 : s->it_shift;
}

static int chn_shift(ESCCState *s)
{
    return s->bit_swap ? s->it_shift : s->it_shift + 1;
}

static void clear_queue(void *opaque)
{
    ESCCChannelState *s = opaque;
    ESCCSERIOQueue *q = &s->queue;
    q->rptr = q->wptr = q->count = 0;
}

static void put_queue(void *opaque, int b)
{
    ESCCChannelState *s = opaque;
    ESCCSERIOQueue *q = &s->queue;

    trace_escc_put_queue(CHN_C(s), b);
    if (q->count >= ESCC_SERIO_QUEUE_SIZE) {
        return;
    }
    q->data[q->wptr] = b;
    if (++q->wptr == ESCC_SERIO_QUEUE_SIZE) {
        q->wptr = 0;
    }
    q->count++;
    serial_receive_byte(s, 0);
}

static uint32_t get_queue(void *opaque)
{
    ESCCChannelState *s = opaque;
    ESCCSERIOQueue *q = &s->queue;
    int val;

    if (q->count == 0) {
        return 0;
    } else {
        val = q->data[q->rptr];
        if (++q->rptr == ESCC_SERIO_QUEUE_SIZE) {
            q->rptr = 0;
        }
        q->count--;
    }
    trace_escc_get_queue(CHN_C(s), val);
    if (q->count > 0) {
        serial_receive_byte(s, 0);
    } else if (s->type == escc_mouse) {
        /*
         * The guest has caught up: the rest of the packet on the line, or
         * the motion that was held back
         */
        sunmouse_feed(s);
        sunmouse_send(s);
    }
    return val;
}

/* rx ints enabled, pending */
static bool escc_rx_ip(ESCCChannelState *s)
{
    uint8_t mode = s->wregs[W_INTR] & INTR_RXMODEMSK;

    return s->rxint == 1 &&
           (mode == INTR_RXINT1ST || mode == INTR_RXINTALL);
}

/* tx ints enabled, pending */
static bool escc_tx_ip(ESCCChannelState *s)
{
    return s->txint == 1 && (s->wregs[W_INTR] & INTR_TXINT);
}

static int escc_update_irq_chn(ESCCChannelState *s)
{
    return escc_tx_ip(s) || escc_rx_ip(s) || s->ext_ip;
}

enum {
    ESCC_IP_NONE,
    ESCC_IP_TX,
    ESCC_IP_RX,
    ESCC_IP_EXT,
};

/*
 * The interrupt that a channel wants serviced first. Receive goes before
 * transmit, and transmit before external/status. But once the guest has
 * reset the IUS of a receive interrupt and left the character unread,
 * transmit goes first.
 */
static int escc_chn_ip(ESCCChannelState *s)
{
    if (escc_rx_ip(s) && s->rxint_under_svc) {
        return ESCC_IP_RX;
    }
    if (escc_tx_ip(s)) {
        return ESCC_IP_TX;
    }
    if (escc_rx_ip(s)) {
        return ESCC_IP_RX;
    }
    return s->ext_ip ? ESCC_IP_EXT : ESCC_IP_NONE;
}

/*
 * RR3 of channel A and RR2 of channel B describe both channels. RR3 has
 * the pending interrupts. RR2 names the one to service first: channel A
 * goes before channel B.
 *
 * Each channel must not write its own interrupt to RR2. When a keyboard
 * byte and a mouse byte waited together, the channel that was serviced
 * first then left "no interrupt" in RR2 with the interrupt line still
 * raised. SunOS takes that for a special receive condition on channel B
 * and reads a byte to throw it away: a lost mouse byte made the pointer
 * jump, and with no mouse byte left SunOS hung until the next key.
 */
static void escc_update_intr_regs(ESCCChannelState *s)
{
    ESCCChannelState *a = s->chn == escc_chn_a ? s : s->otherchn;
    ESCCChannelState *b = a->otherchn;
    bool hi = (a->wregs[W_MINTR] | b->wregs[W_MINTR]) & MINTR_STATUSHI;
    uint8_t intr = 0, ivec;

    if (escc_rx_ip(a)) {
        intr |= INTR_RXINTA;
    }
    if (escc_tx_ip(a)) {
        intr |= INTR_TXINTA;
    }
    if (a->ext_ip) {
        intr |= INTR_EXTINTA;
    }
    if (escc_rx_ip(b)) {
        intr |= INTR_RXINTB;
    }
    if (escc_tx_ip(b)) {
        intr |= INTR_TXINTB;
    }
    if (b->ext_ip) {
        intr |= INTR_EXTINTB;
    }
    a->rregs[R_INTR] = intr;

    switch (escc_chn_ip(a)) {
    case ESCC_IP_RX:
        ivec = hi ? IVEC_HIRXINTA : IVEC_LORXINTA;
        break;
    case ESCC_IP_TX:
        ivec = hi ? IVEC_HITXINTA : IVEC_LOTXINTA;
        break;
    case ESCC_IP_EXT:
        ivec = hi ? IVEC_HIEXTINTA : IVEC_LOEXTINTA;
        break;
    default:
        switch (escc_chn_ip(b)) {
        case ESCC_IP_RX:
            ivec = hi ? IVEC_HIRXINTB : IVEC_LORXINTB;
            break;
        case ESCC_IP_TX:
            ivec = IVEC_TXINTB;
            break;
        case ESCC_IP_EXT:
            ivec = hi ? IVEC_HIEXTINTB : IVEC_LOEXTINTB;
            break;
        default:
            ivec = hi ? IVEC_HINOINT : IVEC_LONOINT;
            break;
        }
        break;
    }
    if (!a->vector_readback) {
        b->rregs[R_IVEC] = ivec;
        return;
    }
    /*
     * WR2, the vector, is one register for both channels: channel A reads
     * it back as written, channel B with the status in bits 3-1, or 6-4.
     */
    a->rregs[R_IVEC] = a->wregs[W_IVEC];
    b->rregs[R_IVEC] = (a->wregs[W_IVEC] & ~(hi ? 0x70 : 0x0e)) | ivec;
}

uint8_t escc_iack(ESCCState *s)
{
    int i;

    if (s->iack_wr2) {
        for (i = 0; i < 2; i++) {
            if (escc_update_irq_chn(&s->chn[i])) {
                return s->chn[i].wregs[W_IVEC];
            }
        }
        return 0;
    }

    escc_update_intr_regs(&s->chn[0]);
    return s->chn[0].rregs[R_IVEC];
}

/*
 * Each channel has an interrupt line of its own, and the boards with one
 * line for the chip OR the two. So a channel's line shows only what that
 * channel has pending. It used to show what both had: when the other
 * channel was serviced last, this line stayed raised with nothing left to
 * service, and the guest took interrupts for ever.
 */
static void escc_update_irq(ESCCChannelState *s)
{
    /* channel B is the first of the two */
    ESCCState *serial = s->chn == escc_chn_a ?
                        container_of(s, ESCCState, chn[1]) :
                        container_of(s, ESCCState, chn[0]);
    int irq;

    escc_update_intr_regs(s);

    irq = escc_update_irq_chn(s) && (serial->mie || !serial->master_ie);
    /*
     * The pending bits in RR3 do not need MIE, the INT line does. FreeMiNT's
     * scc.xdd polls RR3 for the BRG zero count with MIE off, before it has
     * vectors: an interrupt then goes to TOS, which loops on it.
     */
    if (s->honor_mie && !(s->wregs[W_MINTR] & MINTR_MIE)) {
        irq = 0;
    }

    trace_escc_update_irq(irq);
    qemu_set_irq(s->irq, irq);
}

/* The DMA requests of a channel */
static void escc_update_dreq(ESCCChannelState *s)
{
    const uint8_t rx_req = INTR_WTRQ_EN | INTR_WTRQ_REQ | INTR_WTRQ_TXRX;

    qemu_set_irq(s->rx_dreq, (s->wregs[W_INTR] & rx_req) == rx_req &&
                             (s->rregs[R_STATUS] & STATUS_RXAV));
    qemu_set_irq(s->tx_dreq, (s->wregs[W_MISC2] & MISC2_DTR_REQ) &&
                             (s->rregs[R_STATUS] & STATUS_TXEMPTY));
}

/*
 * The external/status interrupt, for RR0's Break/Abort bit, the only
 * external/status source here. RR0 follows the line until a change
 * latches it with the interrupt enabled (WR1 bit 0 and WR15 bit 7): then
 * RR0 keeps what the guest is to see and the interrupt stays pending until
 * the guest resets the external/status interrupts. A change while latched
 * shows at that reset, as a new interrupt.
 */
static void escc_update_ext(ESCCChannelState *s)
{
    uint8_t brk = s->brk ? STATUS_BRK : 0;

    if (!s->ext_ip && (s->rregs[R_STATUS] & STATUS_BRK) != brk) {
        s->rregs[R_STATUS] = (s->rregs[R_STATUS] & ~STATUS_BRK) | brk;
        if ((s->wregs[W_INTR] & INTR_INTALL) &&
            (s->wregs[W_EXTINT] & EXTINT_BRKINT)) {
            s->ext_ip = true;
        }
    }
    if (s->brk_wait && (s->rregs[R_STATUS] & STATUS_BRK) && !s->ext_ip) {
        /* RR0 shows the break, and no interrupt is there to reset */
        s->brk_wait = false;
    }
    escc_update_irq(s);
}

/*
 * A break ends one character time after it began (the chardev gives no
 * length), or the time the property break-ms says for a guest that polls
 * for it now and then, but not before RR0 has shown its start and the
 * guest has reset the interrupt that showed it, if one did: the guest must
 * see the bit go to 1 and back to 0. A start that shows only when the guest
 * resets an earlier change, with the interrupt off by then (Linux's zs
 * driver reloading the registers for another rate), has no interrupt to
 * wait for. The line back at mark leaves a NUL character in the receiver,
 * as on a real SCC; the drivers take it as part of the break.
 */
static void escc_break_end(ESCCChannelState *s)
{
    if (!s->brk || s->brk_wait || timer_pending(s->brk_timer)) {
        return;
    }
    trace_escc_serial_break(CHN_C(s), 0);
    s->brk = false;
    if (s->type == escc_mouse) {
        /* The mouse's characters come from the queue: the NUL too */
        if (s->wregs[W_RXCTRL] & RXCTRL_RXEN) {
            put_queue(s, 0);
        }
        escc_update_ext(s);
        sunmouse_feed(s);
        return;
    }
    if ((s->wregs[W_RXCTRL] & RXCTRL_RXEN) &&
        !(s->rregs[R_STATUS] & STATUS_RXAV)) {
        serial_receive_byte(s, 0);
    }
    escc_update_ext(s);
    qemu_chr_fe_accept_input(&s->chr);
}

static void escc_break_timer(void *opaque)
{
    escc_break_end(opaque);
}

static void escc_reset_ext(ESCCChannelState *s)
{
    if (s->ext_ip && (s->rregs[R_STATUS] & STATUS_BRK)) {
        /* The guest has seen the break start */
        s->brk_wait = false;
    }
    s->ext_ip = false;
    s->rregs[R_STATUS] &= ~STATUS_ZERO;
    escc_break_end(s);
    escc_update_ext(s);
    /* A break that showed only now, with the interrupt off, may be over */
    escc_break_end(s);
    escc_update_dreq(s);
}

/*
 * The baud rate generator counts down from the time constant (WR12/WR13)
 * at its clock, PCLK or RTxC (both taken as PCLK here), and reaches 0 every
 * TC + 2 clocks. With the zero count interrupt on (WR15 bit 1, WR1 bit 0)
 * that is an external/status interrupt with RR0 bit 1. FreeMiNT's scc.xdd
 * counts 40 of them against the 200 Hz timer to find PCLK, and waits for
 * them for ever without it. Only with the property brg-zero-count.
 */
static bool escc_brg_on(ESCCChannelState *s)
{
    return s->brg_hz && (s->wregs[W_MISC2] & MISC2_BRG_EN) &&
           (s->wregs[W_EXTINT] & EXTINT_ZC) &&
           (s->wregs[W_INTR] & INTR_INTALL);
}

static int64_t escc_brg_period_ns(ESCCChannelState *s)
{
    uint32_t tc = s->wregs[W_BRGLO] | (s->wregs[W_BRGHI] << 8);

    /* at most 100000 a second: a small constant left on can't swamp us */
    return MAX(muldiv64(tc + 2, NANOSECONDS_PER_SECOND, s->brg_hz),
               10 * SCALE_US);
}

static void escc_update_brg(ESCCChannelState *s)
{
    if (!s->brg_timer) {
        return;
    }
    if (!escc_brg_on(s)) {
        timer_del(s->brg_timer);
    } else if (!timer_pending(s->brg_timer)) {
        timer_mod(s->brg_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  escc_brg_period_ns(s));
    }
}

static void escc_brg_timer(void *opaque)
{
    ESCCChannelState *s = opaque;

    if (!escc_brg_on(s)) {
        return;
    }
    if (!s->ext_ip) {
        s->rregs[R_STATUS] |= STATUS_ZERO;
        s->ext_ip = true;
        escc_update_irq(s);
    }
    timer_mod(s->brg_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              escc_brg_period_ns(s));
}

static void escc_reset_chn(ESCCChannelState *s)
{
    if (s->kbd_timer) {
        timer_del(s->kbd_timer);
    }
    if (s->tx_timer && timer_pending(s->tx_timer)) {
        /* the character in the Tx buffer is dropped: the buffer is empty */
        timer_del(s->tx_timer);
        s->rregs[R_STATUS] |= STATUS_TXEMPTY;
        s->rregs[R_SPEC] |= SPEC_ALLSENT;
    }
    s->kbd_resp_len = 0;
    s->reg = 0;
    s->rx = s->tx = 0;
    s->rxint = s->txint = 0;
    s->rxint_under_svc = s->txint_under_svc = 0;
    s->txint_seen = s->txint_unseen = false;
    s->e0_mode = s->led_mode = 0;
    bitmap_zero(s->sunkbd_down, ESCC_SUNKBD_KEYS);
    memset(s->sunkbd_count, 0, sizeof(s->sunkbd_count));
    s->sunmouse_dx = s->sunmouse_dy = s->sunmouse_buttons = 0;
    s->sunmouse_dz = 0;
    s->sunmouse_line_len = s->sunmouse_line_pos = 0;
    clear_queue(s);
}

static void escc_soft_reset_chn(ESCCChannelState *s)
{
    escc_reset_chn(s);

    s->wregs[W_CMD] = 0;
    s->wregs[W_INTR] &= INTR_PAR_SPEC | INTR_WTRQ_TXRX;
    s->wregs[W_RXCTRL] &= ~RXCTRL_RXEN;
    /* 1 stop bit */
    s->wregs[W_TXCTRL1] |= TXCTRL1_1STOP;
    s->wregs[W_TXCTRL2] &= TXCTRL2_TXCRC | TXCTRL2_8BITS;
    s->wregs[W_MINTR] &= ~MINTR_SOFTIACK;
    s->wregs[W_MISC1] &= MISC1_ENC_MASK;
    /* PLL disabled */
    s->wregs[W_MISC2] &= MISC2_BRG_EN | MISC2_BRG_SRC |
                         MISC2_PLLCMD1 | MISC2_PLLCMD2;
    s->wregs[W_MISC2] |= MISC2_PLLCMD0;
    /* Enable most interrupts */
    s->wregs[W_EXTINT] = EXTINT_DCD | EXTINT_SYNCINT | EXTINT_CTSINT |
                         EXTINT_TXUNDRN | EXTINT_BRKINT;

    s->rregs[R_STATUS] &= STATUS_DCD | STATUS_SYNC | STATUS_CTS | STATUS_BRK;
    s->rregs[R_STATUS] |= STATUS_TXEMPTY | STATUS_TXUNDRN;
    if (s->disabled || s->lines_on) {
        s->rregs[R_STATUS] |= STATUS_DCD | STATUS_SYNC | STATUS_CTS;
    }
    s->rregs[R_SPEC] &= SPEC_ALLSENT;
    s->rregs[R_SPEC] |= SPEC_BITS8;
    s->rregs[R_INTR] = 0;
    s->rregs[R_MISC] &= MISC_2CLKMISS;

    /* What was pending is gone with the reset; RR0 follows the line */
    s->ext_ip = false;
    s->brk_wait = false;
    escc_break_end(s);
    escc_update_ext(s);
}

static void escc_hard_reset_chn(ESCCChannelState *s)
{
    escc_soft_reset_chn(s);

    /*
     * Hard reset is almost identical to soft reset above, except that the
     * values of WR9 (W_MINTR), WR10 (W_MISC1), WR11 (W_CLOCK) and WR14
     * (W_MISC2) have extra bits forced to 0/1
     */
    s->wregs[W_MINTR] &= MINTR_VIS | MINTR_NV;
    s->wregs[W_MINTR] |= MINTR_RST_B | MINTR_RST_A;
    s->wregs[W_MISC1] = 0;
    s->wregs[W_CLOCK] = CLOCK_TRXC;
    s->wregs[W_MISC2] &= MISC2_PLLCMD1 | MISC2_PLLCMD2;
    s->wregs[W_MISC2] |= MISC2_LCL_LOOP | MISC2_PLLCMD0;
    escc_update_dreq(s);
}

static void escc_reset(DeviceState *d)
{
    ESCCState *s = ESCC(d);
    int i, j;

    s->mie = false;

    for (i = 0; i < 2; i++) {
        ESCCChannelState *cs = &s->chn[i];

        /*
         * According to the ESCC datasheet "Miscellaneous Questions" section
         * on page 384, the values of the ESCC registers are not guaranteed on
         * power-on until an explicit hardware or software reset has been
         * issued. For now we zero the registers so that a device reset always
         * returns the emulated device to a fixed state.
         */
        for (j = 0; j < ESCC_SERIAL_REGS; j++) {
            cs->rregs[j] = 0;
            cs->wregs[j] = 0;
        }

        /*
         * ...but there is an exception. The "Transmit Interrupts and Transmit
         * Buffer Empty Bit" section on page 50 of the ESCC datasheet says of
         * the STATUS_TXEMPTY bit in R_STATUS: "After a hardware reset
         * (including a hardware reset by software), or a channel reset, this
         * bit is set to 1". The Sun PROM checks this bit early on startup and
         * gets stuck in an infinite loop if it is not set.
         */
        cs->rregs[R_STATUS] |= STATUS_TXEMPTY;
        if (cs->lines_on) {
            /*
             * The terminal is there from the start, and not only after the
             * guest resets the chip: NCR UNIX resets one of its two.
             */
            cs->rregs[R_STATUS] |= STATUS_DCD | STATUS_SYNC | STATUS_CTS;
        }

        /*
         * RR1 is 0x07 after a reset: nothing is left to send. The OpenBoot of
         * the Ultra 2 waits for "all sent" when a guest restarts the machine,
         * before it sets the port up.
         */
        cs->rregs[R_SPEC] |= SPEC_ALLSENT | SPEC_BITS8;

        cs->brk = cs->brk_wait = cs->ext_ip = false;
        timer_del(cs->brk_timer);
        if (cs->brg_timer) {
            timer_del(cs->brg_timer);
        }

        escc_reset_chn(cs);
        escc_update_dreq(cs);
    }
}

static inline void set_rxint(ESCCChannelState *s)
{
    s->rxint = 1;
    s->rxint_under_svc = 1;
    escc_update_irq(s);
}

static inline void set_txint(ESCCChannelState *s)
{
    s->txint = 1;
    if (!s->rxint_under_svc) {
        s->txint_under_svc = 1;
        escc_update_irq(s);
    }
}

static inline void clr_rxint(ESCCChannelState *s)
{
    s->rxint = 0;
    s->rxint_under_svc = 0;
    if (s->txint) {
        set_txint(s);
    }
    escc_update_irq(s);
}

static inline void clr_txint(ESCCChannelState *s)
{
    s->txint = 0;
    s->txint_under_svc = 0;
    if (s->rxint) {
        set_rxint(s);
    }
    escc_update_irq(s);
}

static void escc_get_parameters(ESCCChannelState *s,
                                QEMUSerialSetParams *ssp)
{
    int speed, parity, data_bits, stop_bits;

    if (s->wregs[W_TXCTRL1] & TXCTRL1_PAREN) {
        if (s->wregs[W_TXCTRL1] & TXCTRL1_PAREV) {
            parity = 'E';
        } else {
            parity = 'O';
        }
    } else {
        parity = 'N';
    }
    if ((s->wregs[W_TXCTRL1] & TXCTRL1_STPMSK) == TXCTRL1_2STOP) {
        stop_bits = 2;
    } else {
        stop_bits = 1;
    }
    switch (s->wregs[W_TXCTRL2] & TXCTRL2_BITMSK) {
    case TXCTRL2_5BITS:
        data_bits = 5;
        break;
    case TXCTRL2_7BITS:
        data_bits = 7;
        break;
    case TXCTRL2_6BITS:
        data_bits = 6;
        break;
    default:
    case TXCTRL2_8BITS:
        data_bits = 8;
        break;
    }
    speed = s->clock / ((s->wregs[W_BRGLO] | (s->wregs[W_BRGHI] << 8)) + 2);
    switch (s->wregs[W_TXCTRL1] & TXCTRL1_CLKMSK) {
    case TXCTRL1_CLK1X:
        break;
    case TXCTRL1_CLK16X:
        speed /= 16;
        break;
    case TXCTRL1_CLK32X:
        speed /= 32;
        break;
    default:
    case TXCTRL1_CLK64X:
        speed /= 64;
        break;
    }
    ssp->speed = speed;
    ssp->parity = parity;
    ssp->data_bits = data_bits;
    ssp->stop_bits = stop_bits;
}

static void escc_update_parameters(ESCCChannelState *s)
{
    QEMUSerialSetParams ssp;

    if (!qemu_chr_fe_backend_connected(&s->chr) || s->type != escc_serial) {
        return;
    }

    escc_get_parameters(s, &ssp);
    trace_escc_update_parameters(CHN_C(s), ssp.speed, ssp.parity,
                                 ssp.data_bits, ssp.stop_bits);
    qemu_chr_fe_ioctl(&s->chr, CHR_IOCTL_SERIAL_SET_PARAMS, &ssp);
}

/* How long one character takes on the line at the programmed rate */
static int64_t escc_char_time_ns(ESCCChannelState *s)
{
    QEMUSerialSetParams ssp;

    escc_get_parameters(s, &ssp);
    if (ssp.speed <= 0) {
        ssp.speed = 9600;
    }
    return muldiv64(1 + ssp.data_bits + (ssp.parity != 'N') + ssp.stop_bits,
                    NANOSECONDS_PER_SECOND, ssp.speed);
}

/* The character has left the Tx buffer: it is empty, and asks for the next */
/* The guest reads which interrupts are pending */
static void escc_txint_read(ESCCChannelState *s)
{
    if (escc_tx_ip(s)) {
        s->txint_seen = true;
        s->txint_unseen = false;
    }
}

/*
 * Reset Tx Int Pending is for the interrupt the guest has read. With two
 * CPUs one can write a character between the other's read and its reset. On
 * the wire that takes a millisecond; here it is gone at once, and the reset
 * would drop its interrupt, which FreeBSD then waits for forever.
 */
static void escc_reset_txint(ESCCChannelState *s)
{
    bool keep = s->txint_seen && s->txint_unseen;

    s->txint_seen = s->txint_unseen = false;
    if (!keep) {
        clr_txint(s);
    }
}

static void escc_tx_done(ESCCChannelState *s)
{
    s->rregs[R_STATUS] |= STATUS_TXEMPTY;
    s->rregs[R_SPEC] |= SPEC_ALLSENT;
    set_txint(s);
    escc_update_dreq(s);
}

static void escc_tx_timer(void *opaque)
{
    escc_tx_done(opaque);
}

static void escc_mem_write(void *opaque, hwaddr addr,
                           uint64_t val, unsigned size)
{
    ESCCState *serial = opaque;
    ESCCChannelState *s;
    uint32_t saddr;
    int newreg, channel;

    val &= 0xff;
    saddr = (addr >> reg_shift(serial)) & 1;
    channel = (addr >> chn_shift(serial)) & 1;
    s = &serial->chn[channel];
    switch (saddr) {
    case SERIAL_CTRL:
        trace_escc_mem_writeb_ctrl(CHN_C(s), s->reg, val & 0xff);
        newreg = 0;
        if (s->reg == W_TXBUF) {
            /* WR8 is the Tx buffer: the same as a write to the data port */
            s->reg = 0;
            escc_mem_write(opaque, addr | (1 << reg_shift(serial)), val, size);
            return;
        }
        switch (s->reg) {
        case W_CMD:
            newreg = val & CMD_PTR_MASK;
            val &= CMD_CMD_MASK;
            switch (val) {
            case CMD_HI:
                newreg |= CMD_HI;
                break;
            case CMD_RES_EXT_INT:
                escc_reset_ext(s);
                break;
            case CMD_CLR_TXINT:
                escc_reset_txint(s);
                break;
            case CMD_CLR_IUS:
                if (s->rxint_under_svc) {
                    s->rxint_under_svc = 0;
                    if (s->txint) {
                        set_txint(s);
                    }
                } else if (s->txint_under_svc) {
                    s->txint_under_svc = 0;
                }
                escc_update_irq(s);
                break;
            default:
                break;
            }
            break;
        case W_RXCTRL:
            s->wregs[s->reg] = val;
            if (val & RXCTRL_HUNT) {
                s->rregs[R_STATUS] |= STATUS_SYNC;
            }
            break;
        case W_IVEC:
            if (s->vector_readback) {
                s->wregs[W_IVEC] = val;
                s->otherchn->wregs[W_IVEC] = val;
                escc_update_intr_regs(s);
            } else {
                s->wregs[s->reg] = val;
            }
            break;
        case W_INTR:
            s->wregs[s->reg] = val;
            /*
             * Disabling the transmit interrupt drops a pending one; OpenBSD's
             * zs driver relies on that instead of resetting it explicitly.
             * Off unless the machine asks (txint-follows-ie).
             */
            if (serial->txint_follows_ie && !(val & INTR_TXINT) && s->txint) {
                clr_txint(s);
            }
            /*
             * An interrupt the guest enables with its condition there, a
             * character it has not read, is pending at once: Linux's zs
             * driver turns the interrupts off to set a new rate, and a
             * character of the mouse can come meanwhile.
             */
            escc_update_irq(s);
            escc_update_brg(s);
            escc_update_dreq(s);
            break;
        case W_SYNC1 ... W_SYNC2:
        case W_MISC1 ... W_CLOCK:
            s->wregs[s->reg] = val;
            break;
        case W_MISC2 ... W_EXTINT:
            s->wregs[s->reg] = val;
            escc_update_brg(s);
            escc_update_dreq(s);
            break;
        case W_TXCTRL1:
            s->wregs[s->reg] = val;
            /*
             * The ESCC datasheet states that SPEC_ALLSENT is always set in
             * sync mode, and set in async mode when all characters have
             * cleared the transmitter. Since writes to SERIAL_DATA use the
             * blocking qemu_chr_fe_write_all() function to write each
             * character, the guest can never see the state when async data
             * is in the process of being transmitted so we can set this bit
             * unconditionally regardless of the state of the W_TXCTRL1 mode
             * bits.
             */
            s->rregs[R_SPEC] |= SPEC_ALLSENT;
            escc_update_parameters(s);
            break;
        case W_TXCTRL2:
            s->wregs[s->reg] = val;
            escc_update_parameters(s);
            break;
        case W_BRGLO:
        case W_BRGHI:
            s->wregs[s->reg] = val;
            s->rregs[s->reg] = val;
            escc_update_parameters(s);
            escc_update_brg(s);
            break;
        case W_MINTR:
            serial->mie = (val & MINTR_MIE) &&
                          (val & MINTR_RST_MASK) != MINTR_RST_ALL;
            if (serial->master_ie) {
                escc_update_irq(&serial->chn[0]);
                escc_update_irq(&serial->chn[1]);
            }
            switch (val & MINTR_RST_MASK) {
            case 0:
            default:
                if (s->honor_mie) {
                    /* WR9 is one register for both channels */
                    serial->chn[0].wregs[W_MINTR] = val;
                    serial->chn[1].wregs[W_MINTR] = val;
                    escc_update_irq(&serial->chn[0]);
                    escc_update_irq(&serial->chn[1]);
                }
                break;
            case MINTR_RST_B:
                trace_escc_soft_reset_chn(CHN_C(&serial->chn[0]));
                escc_soft_reset_chn(&serial->chn[0]);
                return;
            case MINTR_RST_A:
                trace_escc_soft_reset_chn(CHN_C(&serial->chn[1]));
                escc_soft_reset_chn(&serial->chn[1]);
                return;
            case MINTR_RST_ALL:
                trace_escc_hard_reset();
                escc_hard_reset_chn(&serial->chn[0]);
                escc_hard_reset_chn(&serial->chn[1]);
                return;
            }
            break;
        default:
            break;
        }
        if (s->reg == 0) {
            s->reg = newreg;
        } else {
            s->reg = 0;
        }
        break;
    case SERIAL_DATA:
        trace_escc_mem_writeb_data(CHN_C(s), val);
        /*
         * Lower the irq when data is written to the Tx buffer and no other
         * interrupts are currently pending. The irq will be raised again once
         * the Tx buffer becomes empty below.
         */
        s->txint = 0;
        s->txint_unseen = s->txint_seen;
        escc_update_irq(s);
        s->tx = val;
        if (s->wregs[W_TXCTRL2] & TXCTRL2_TXEN) { /* tx enabled */
            if (s->wregs[W_MISC2] & MISC2_LCL_LOOP) {
                if (s->type == escc_kbd || s->type == escc_mouse) {
                    put_queue(s, s->tx);    /* where its reads look */
                } else {
                    serial_receive_byte(s, s->tx);
                }
            } else if (qemu_chr_fe_backend_connected(&s->chr)) {
                /*
                 * XXX this blocks entire thread. Rewrite to use
                 * qemu_chr_fe_write and background I/O callbacks
                 */
                qemu_chr_fe_write_all(&s->chr, &s->tx, 1);
            } else if (s->type == escc_kbd && !s->disabled) {
                handle_kbd_command(s, val);
            }
        }
        if (serial->tx_pace_ns && s->type == escc_serial) {
            /*
             * The character takes a while to leave: the Tx buffer empties,
             * and the Tx interrupt comes, after tx-pace-ns. Linux 2.0's zs
             * driver sends one character per interrupt and returns from it
             * with traps on before its rett: a Tx interrupt that is back at
             * once nests there for every character, until the kernel stack
             * runs out (Red Hat 5.1 and 5.2 at the installer's first screen).
             * The byte itself has gone to the backend above, also when the
             * guest writes while the buffer is still full. Off by default:
             * it caps interrupt-driven output at one character per
             * tx-pace-ns, and a guest that powers off right after writing
             * loses what its tty layer still holds.
             */
            s->rregs[R_STATUS] &= ~STATUS_TXEMPTY;
            s->rregs[R_SPEC] &= ~SPEC_ALLSENT;
            escc_update_dreq(s);
            timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                   serial->tx_pace_ns);
            break;
        }
        escc_tx_done(s);
        break;
    default:
        break;
    }
}

static uint64_t escc_mem_read(void *opaque, hwaddr addr,
                              unsigned size)
{
    ESCCState *serial = opaque;
    ESCCChannelState *s;
    uint32_t saddr;
    uint32_t ret;
    int channel;

    saddr = (addr >> reg_shift(serial)) & 1;
    channel = (addr >> chn_shift(serial)) & 1;
    s = &serial->chn[channel];
    switch (saddr) {
    case SERIAL_CTRL:
        if (s->reg == R_RXBUF) {
            /* RR8 is the Rx buffer: the same as a read of the data port */
            s->reg = 0;
            return escc_mem_read(opaque, addr | (1 << reg_shift(serial)), size);
        }
        if (s->reg == R_IVEC || s->reg == R_INTR) {
            /* The guest may have changed which interrupts are enabled */
            escc_update_intr_regs(s);
            escc_txint_read(s);
            escc_txint_read(s->otherchn);
        } else if (s->reg == R_STATUS &&
                   (s->rregs[R_STATUS] & STATUS_TXEMPTY)) {
            /* it has seen that the last character is out */
            s->txint_unseen = false;
        }
        trace_escc_mem_readb_ctrl(CHN_C(s), s->reg, s->rregs[s->reg]);
        ret = s->rregs[s->reg];
        s->reg = 0;
        return ret;
    case SERIAL_DATA:
        s->rregs[R_STATUS] &= ~STATUS_RXAV;
        clr_rxint(s);
        escc_update_dreq(s);
        if (s->type == escc_kbd || s->type == escc_mouse) {
            ret = get_queue(s);
        } else {
            ret = s->rx;
        }
        trace_escc_mem_readb_data(CHN_C(s), ret);
        qemu_chr_fe_accept_input(&s->chr);
        return ret;
    default:
        break;
    }
    return 0;
}

static hwaddr escc_data_addr(ESCCState *s, ESCCChnID chn)
{
    return (1 << reg_shift(s)) | ((chn == escc_chn_a) << chn_shift(s));
}

uint8_t escc_dma_read(ESCCState *s, ESCCChnID chn)
{
    return escc_mem_read(s, escc_data_addr(s, chn), 1);
}

void escc_dma_write(ESCCState *s, ESCCChnID chn, uint8_t val)
{
    escc_mem_write(s, escc_data_addr(s, chn), val, 1);
}

static const MemoryRegionOps escc_mem_ops = {
    .read = escc_mem_read,
    .write = escc_mem_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static int serial_can_receive(void *opaque)
{
    ESCCChannelState *s = opaque;
    int ret;

    if (((s->wregs[W_RXCTRL] & RXCTRL_RXEN) == 0) /* Rx not enabled */
        || ((s->rregs[R_STATUS] & STATUS_RXAV) == STATUS_RXAV)
        || s->brk) {
        /* char already available, or a break on the line */
        ret = 0;
    } else {
        ret = 1;
    }
    return ret;
}

static void serial_receive_byte(ESCCChannelState *s, int ch)
{
    trace_escc_serial_receive_byte(CHN_C(s), ch);
    s->rregs[R_STATUS] |= STATUS_RXAV;
    s->rx = ch;
    set_rxint(s);
    escc_update_dreq(s);
}

/*
 * A break begins: RR0's Break/Abort bit goes to 1 and, when enabled,
 * latches an external/status interrupt. The bit used to stay 1 for ever,
 * and the interrupt with it.
 */
static void serial_receive_break(ESCCChannelState *s)
{
    trace_escc_serial_break(CHN_C(s), 1);
    if (!s->brk) {
        s->brk = true;
        s->brk_wait = true;
        escc_update_ext(s);
    }
    timer_mod(s->brk_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                            (s->brk_ms ? s->brk_ms * (int64_t)SCALE_MS :
                                         escc_char_time_ns(s)));
}

static void serial_receive1(void *opaque, const uint8_t *buf, int size)
{
    ESCCChannelState *s = opaque;
    serial_receive_byte(s, buf[0]);
}

static void serial_event(void *opaque, QEMUChrEvent event)
{
    ESCCChannelState *s = opaque;
    if (event == CHR_EVENT_BREAK) {
        serial_receive_break(s);
    }
}

static bool escc_chn_break_needed(void *opaque)
{
    ESCCChannelState *s = opaque;

    return s->brk || s->ext_ip;
}

static const VMStateDescription vmstate_escc_chn_break = {
    .name = "escc_chn/break",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = escc_chn_break_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(brk, ESCCChannelState),
        VMSTATE_BOOL(brk_wait, ESCCChannelState),
        VMSTATE_BOOL(ext_ip, ESCCChannelState),
        VMSTATE_TIMER_PTR(brk_timer, ESCCChannelState),
        VMSTATE_END_OF_LIST()
    }
};

static bool escc_chn_tx_needed(void *opaque)
{
    ESCCChannelState *s = opaque;

    return s->tx_timer && timer_pending(s->tx_timer);
}

static const VMStateDescription vmstate_escc_chn_tx = {
    .name = "escc_chn/tx",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = escc_chn_tx_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(tx_timer, ESCCChannelState),
        VMSTATE_END_OF_LIST()
    }
};

static bool escc_chn_brg_needed(void *opaque)
{
    ESCCChannelState *s = opaque;

    return s->brg_timer && timer_pending(s->brg_timer);
}

static const VMStateDescription vmstate_escc_chn_brg = {
    .name = "escc_chn/brg",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = escc_chn_brg_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(brg_timer, ESCCChannelState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_escc_chn = {
    .name = "escc_chn",
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(vmstate_dummy, ESCCChannelState),
        VMSTATE_UINT32(reg, ESCCChannelState),
        VMSTATE_UINT32(rxint, ESCCChannelState),
        VMSTATE_UINT32(txint, ESCCChannelState),
        VMSTATE_UINT32(rxint_under_svc, ESCCChannelState),
        VMSTATE_UINT32(txint_under_svc, ESCCChannelState),
        VMSTATE_UINT8(rx, ESCCChannelState),
        VMSTATE_UINT8(tx, ESCCChannelState),
        VMSTATE_BUFFER(wregs, ESCCChannelState),
        VMSTATE_BUFFER(rregs, ESCCChannelState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_escc_chn_break,
        &vmstate_escc_chn_tx,
        &vmstate_escc_chn_brg,
        NULL
    }
};

static bool escc_mie_needed(void *opaque)
{
    ESCCState *s = opaque;

    return s->master_ie;
}

static const VMStateDescription vmstate_escc_mie = {
    .name = "escc/mie",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = escc_mie_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(mie, ESCCState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_escc = {
    .name = "escc",
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(chn, ESCCState, 2, 2, vmstate_escc_chn,
                             ESCCChannelState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_escc_mie,
        NULL
    }
};

static void sunkbd_handle_event(DeviceState *dev, QemuConsole *src,
                                QemuInputEvent *evt)
{
    ESCCChannelState *s = (ESCCChannelState *)dev;
    int qcode, keycode;

    assert(evt->type == INPUT_EVENT_KIND_KEY);
    qcode = qemu_input_linux_to_qcode(evt->key.key);
    trace_escc_sunkbd_event_in(qcode, QKeyCode_str(qcode),
                               evt->key.down);

    if (evt->key.key >= qemu_input_map_linux_to_sun_len ||
        evt->key.key >= ESCC_SUNKBD_KEYS) {
        return;
    }

    keycode = qemu_input_map_linux_to_sun[evt->key.key];
    if (!keycode || keycode >= ARRAY_SIZE(s->sunkbd_count)) {
        /* A Sun keyboard has no such key */
        return;
    }

    /*
     * A Sun keyboard sends one code when a key goes down and one when it
     * comes up, also for Caps Lock and Num Lock: the guest turns them on
     * and off itself, and repeats a held key itself. So the host's key
     * repeat is not passed on. Two host keys may be one Sun key (the Sun
     * keyboard has one Control key): it comes up with the last of them.
     */
    if (evt->key.down) {
        if (test_and_set_bit(evt->key.key, s->sunkbd_down) ||
            s->sunkbd_count[keycode]++) {
            return;
        }
    } else {
        if (!test_and_clear_bit(evt->key.key, s->sunkbd_down) ||
            --s->sunkbd_count[keycode]) {
            return;
        }
        keycode |= 0x80;
    }
    trace_escc_sunkbd_event_out(keycode);
    put_queue(s, keycode);
}

static const QemuInputHandler sunkbd_handler = {
    .name  = "sun keyboard",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = sunkbd_handle_event,
};

static uint8_t sunkbd_layout_dip_switch(const char *kbd_layout)
{
    /* Return the value of the dip-switches in a SUN Type 5 keyboard */
    static uint8_t ret = 0xff;

    if ((ret == 0xff) && kbd_layout) {
        int i;
        struct layout_values {
            const char *lang;
            uint8_t dip;
        } languages[] =
            /*
             * Dip values from table 3-16 Layouts for Type 4, 5 and 5c Keyboards
             */
            {
                {"en-us", 0x21}, /* U.S.A. (US5.kt) */
                                 /* 0x22 is some other US (US_UNIX5.kt) */
                {"fr",    0x23}, /* France (France5.kt) */
                {"da",    0x24}, /* Denmark (Denmark5.kt) */
                {"de",    0x25}, /* Germany (Germany5.kt) */
                {"it",    0x26}, /* Italy (Italy5.kt) */
                {"nl",    0x27}, /* The Netherlands (Netherland5.kt) */
                {"no",    0x28}, /* Norway (Norway.kt) */
                {"pt",    0x29}, /* Portugal (Portugal5.kt) */
                {"es",    0x2a}, /* Spain (Spain5.kt) */
                {"sv",    0x2b}, /* Sweden (Sweden5.kt) */
                {"fr-ch", 0x2c}, /* Switzerland/French (Switzer_Fr5.kt) */
                {"de-ch", 0x2d}, /* Switzerland/German (Switzer_Ge5.kt) */
                {"en-gb", 0x2e}, /* Great Britain (UK5.kt) */
                {"ko",    0x2f}, /* Korea (Korea5.kt) */
                {"tw",    0x30}, /* Taiwan (Taiwan5.kt) */
                {"ja",    0x31}, /* Japan (Japan5.kt) */
                {"fr-ca", 0x32}, /* Canada/French (Canada_Fr5.kt) */
                {"hu",    0x33}, /* Hungary (Hungary5.kt) */
                {"pl",    0x34}, /* Poland (Poland5.kt) */
                {"cz",    0x35}, /* Czech (Czech5.kt) */
                {"ru",    0x36}, /* Russia (Russia5.kt) */
                {"lv",    0x37}, /* Latvia (Latvia5.kt) */
                {"tr",    0x38}, /* Turkey-Q5 (TurkeyQ5.kt) */
                {"gr",    0x39}, /* Greece (Greece5.kt) */
                {"ar",    0x3a}, /* Arabic (Arabic5.kt) */
                {"lt",    0x3b}, /* Lithuania (Lithuania5.kt) */
                {"nl-be", 0x3c}, /* Belgium (Belgian5.kt) */
                {"be",    0x3c}, /* Belgium (Belgian5.kt) */
            };

        for (i = 0;
             i < sizeof(languages) / sizeof(struct layout_values);
             i++) {
            if (!strcmp(kbd_layout, languages[i].lang)) {
                ret = languages[i].dip;
                return ret;
            }
        }

        /* Found no known language code */
        if ((kbd_layout[0] >= '0') && (kbd_layout[0] <= '9')) {
            unsigned int tmp;

            /* As a fallback we also accept numeric dip switch value */
            if (!qemu_strtoui(kbd_layout, NULL, 0, &tmp)) {
                ret = tmp;
            }
        }
    }

    if (ret == 0xff) {
        /* Final fallback if keyboard_layout was not set or recognized */
        ret = 0x21; /* en-us layout */
    }
    return ret;
}

/*
 * A real keyboard answers some milliseconds after the command.  Guests such
 * as NetBSD only start waiting for the reply once the command has gone out,
 * so an instant answer is missed and the reset is reported as failed.
 * The delay is a property, zero (immediate) by default.
 */
static void kbd_reply_cb(void *opaque)
{
    ESCCChannelState *s = opaque;
    int i;

    for (i = 0; i < s->kbd_resp_len; i++) {
        put_queue(s, s->kbd_resp[i]);
    }
    s->kbd_resp_len = 0;
}

static void kbd_reply(ESCCChannelState *s, const uint8_t *data, int len)
{
    int i;

    clear_queue(s);
    if (!s->kbd_reply_delay_ns) {
        for (i = 0; i < len; i++) {
            put_queue(s, data[i]);
        }
        return;
    }
    memcpy(s->kbd_resp, data, len);
    s->kbd_resp_len = len;
    timer_mod(s->kbd_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                            s->kbd_reply_delay_ns);
}

static void handle_kbd_command(ESCCChannelState *s, int val)
{
    trace_escc_kbd_command(val);
    if (s->led_mode) { /* Ignore led byte */
        s->led_mode = 0;
        return;
    }
    switch (val) {
    case 1: /* Reset, return type code */
        kbd_reply(s, (const uint8_t[]){ 0xff, 4 /* Type 4 */, 0x7f }, 3);
        break;
    case 0xe: /* Set leds */
        s->led_mode = 1;
        break;
    case 7: /* Query layout */
    case 0xf:
        kbd_reply(s, (const uint8_t[]){
                      0xfe, sunkbd_layout_dip_switch(s->sunkbd_layout) }, 2);
        break;
    default:
        break;
    }
}

static void sunmouse_handle_event(DeviceState *dev, QemuConsole *src,
                                  QemuInputEvent *evt)
{
    ESCCChannelState *s = (ESCCChannelState *)dev;
    static const int bmap[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT]   = 0x4,
        [INPUT_BUTTON_MIDDLE] = 0x2,
        [INPUT_BUTTON_RIGHT]  = 0x1,
    };

    switch (evt->type) {
    case INPUT_EVENT_KIND_REL:
        if (evt->rel.axis == INPUT_AXIS_X) {
            s->sunmouse_dx += evt->rel.value;
        } else if (evt->rel.axis == INPUT_AXIS_Y) {
            s->sunmouse_dy -= evt->rel.value;
        }
        break;

    case INPUT_EVENT_KIND_BTN:
        if (bmap[evt->btn.button]) {
            if (evt->btn.down) {
                s->sunmouse_buttons |= bmap[evt->btn.button];
            } else {
                s->sunmouse_buttons &= ~bmap[evt->btn.button];
            }
            /* Indicate we have a supported button event */
            s->sunmouse_buttons |= 0x80;
        } else if (s->sunmouse_wheel && evt->btn.down) {
            if (evt->btn.button == INPUT_BUTTON_WHEEL_UP) {
                s->sunmouse_dz--;
            } else if (evt->btn.button == INPUT_BUTTON_WHEEL_DOWN) {
                s->sunmouse_dz++;
            }
        }
        break;

    default:
        /* keep gcc happy */
        break;
    }
}

/* MSC protocol: a start byte with the buttons, then two pairs of motion */
#define SUNMOUSE_PACKET 5

/*
 * No Sun mouse has a wheel, and the protocol has no place for one. With the
 * property sunmouse-wheel, a byte of its own between two packets carries it:
 * 0x90 plus the steps as a signed number of four bits, 1 to 7 down and -1 to
 * -7 up. A driver that does not know it skips it, because it waits for a
 * start byte there: SunOS, Solaris and NeXTSTEP take 0x80 to 0x8f, Linux 0x80
 * to 0x87, NetBSD 0x80 to 0x8f and 0xc0 to 0xcf.
 */
#define SUNMOUSE_WHEEL 0x90

/*
 * Give the guest what its receiver takes of the packet on the line. A
 * break waits until the guest has read the characters before it, and the
 * rest of the packet until the break is over (escc_break_end()).
 */
static void sunmouse_feed(ESCCChannelState *s)
{
    while (s->sunmouse_line_pos < s->sunmouse_line_len) {
        uint16_t c = s->sunmouse_line[s->sunmouse_line_pos];

        if (c == SUN_SERIAL_RX_BREAK) {
            if (s->queue.count || s->brk) {
                return;
            }
            s->sunmouse_line_pos++;
            serial_receive_break(s);
            return;
        }
        if (s->queue.count >= ESCC_SERIO_QUEUE_SIZE) {
            return;
        }
        put_queue(s, c);
        s->sunmouse_line_pos++;
    }
}

/*
 * Send the motion and the buttons as one packet. While the guest has two
 * packets or more to read, or the last packet is not all through, motion
 * alone waits and adds up, so a burst of host events can't fill the queue
 * and leave the pointer behind the mouse. get_queue() sends what waited,
 * and what did not fit in one packet, once the guest has read everything.
 * A packet that ends in a break is through when the break is over: no
 * character crosses the line while it is at space, and the next packet
 * comes at the rate the guest set at the break.
 *
 * The mouse sends at 1200 baud, 8N1, whatever the channel is set up for:
 * at another rate the receiver gets what a real one would, other
 * characters and breaks (sun_serial_rx()).
 */
/*
 * Split a movement of -127 to 127 over the two pairs of a packet. Linux
 * expects the second pair to go on like the first: if it is empty, the
 * pointer goes half as far again and then back, and where the screen ends
 * only the way back is seen. Two thirds and one third avoid that, and leave
 * little for Linux to correct with the next packet.
 *
 * NetBSD takes 0x80 to 0x8f and 0xc0 to 0xcf for the first byte of a packet
 * wherever they come, and is then out of step: neither part is one of them.
 */
static int sunmouse_first(int d)
{
    int first = d - d / 3;

    return first <= -49 && first >= -64 ? -48 : first;
}

static void sunmouse_send(ESCCChannelState *s)
{
    static const int rx_bits[4] = { 5, 7, 6, 8 };    /* WR3 bits 7-6 */
    QEMUSerialSetParams ssp;
    uint8_t pkt[1 + SUNMOUSE_PACKET];
    int n = 0, dx, dy, dz;

    if (s->sunmouse_line_pos < s->sunmouse_line_len || s->brk) {
        /* The last packet, or the break that ends it, is still on its way */
        return;
    }
    if (s->sunmouse_dx == 0 && s->sunmouse_dy == 0 && s->sunmouse_dz == 0 &&
        (s->sunmouse_buttons & 0x80) == 0) {
        /* Nothing to do after button event filter */
        return;
    }
    if (s->queue.count > ESCC_SERIO_QUEUE_SIZE - SUNMOUSE_PACKET - 1) {
        /* Half a packet would put the guest out of step with the stream */
        return;
    }
    if ((s->sunmouse_buttons & 0x80) == 0 &&
        s->queue.count >= 2 * SUNMOUSE_PACKET) {
        return;
    }

    if (s->sunmouse_dz) {
        dz = MAX(-7, MIN(7, s->sunmouse_dz));
        s->sunmouse_dz -= dz;
        trace_escc_sunmouse_wheel(dz);
        pkt[n++] = SUNMOUSE_WHEEL | (dz & 0xf);
    }
    if (s->sunmouse_dx || s->sunmouse_dy || (s->sunmouse_buttons & 0x80)) {
        /* Clear our button event flag */
        s->sunmouse_buttons &= ~0x80;
        trace_escc_sunmouse_event(s->sunmouse_dx, s->sunmouse_dy,
                                  s->sunmouse_buttons);
        /* protocol start byte, no buttons pressed */
        pkt[n++] = (0x80 | 0x7) ^ s->sunmouse_buttons;

        /* SunOS adds both pairs in one signed byte: 127 is the most */
        dx = MAX(-127, MIN(127, s->sunmouse_dx));
        dy = MAX(-127, MIN(127, s->sunmouse_dy));
        s->sunmouse_dx -= dx;
        s->sunmouse_dy -= dy;

        pkt[n++] = sunmouse_first(dx);
        pkt[n++] = sunmouse_first(dy);
        pkt[n++] = dx - sunmouse_first(dx);
        pkt[n++] = dy - sunmouse_first(dy);
    }

    escc_get_parameters(s, &ssp);
    s->sunmouse_line_len = sun_serial_rx(pkt, n, ssp.speed,
                                         rx_bits[s->wregs[W_RXCTRL] >> 6],
                                         ssp.parity, s->sunmouse_line,
                                         ESCC_SUNMOUSE_LINE);
    s->sunmouse_line_pos = 0;
    trace_escc_sunmouse_line(ssp.speed, s->sunmouse_line_len);
    sunmouse_feed(s);
}

static void sunmouse_sync(DeviceState *dev)
{
    sunmouse_send((ESCCChannelState *)dev);
}

static const QemuInputHandler sunmouse_handler = {
    .name  = "QEMU Sun Mouse",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_REL,
    .event = sunmouse_handle_event,
    .sync  = sunmouse_sync,
};

static void escc_init1(Object *obj)
{
    ESCCState *s = ESCC(obj);
    SysBusDevice *dev = SYS_BUS_DEVICE(obj);
    unsigned int i;

    for (i = 0; i < 2; i++) {
        sysbus_init_irq(dev, &s->chn[i].irq);
        s->chn[i].chn = 1 - i;
    }
    s->chn[0].otherchn = &s->chn[1];
    s->chn[1].otherchn = &s->chn[0];
    for (i = 0; i < 2; i++) {
        ESCCChannelState *cs = &s->chn[i == escc_chn_a];

        qdev_init_gpio_out_named(DEVICE(obj), &cs->rx_dreq, ESCC_RX_DREQ, 1);
        qdev_init_gpio_out_named(DEVICE(obj), &cs->tx_dreq, ESCC_TX_DREQ, 1);
    }

    sysbus_init_mmio(dev, &s->mmio);
}

static void escc_realize(DeviceState *dev, Error **errp)
{
    ESCCState *s = ESCC(dev);
    unsigned int i;

    s->chn[0].disabled = s->disabled;
    s->chn[1].disabled = s->disabled;
    s->chn[0].brk_ms = s->break_ms;
    s->chn[1].brk_ms = s->break_ms;
    s->chn[0].vector_readback = s->vector_readback;
    s->chn[1].vector_readback = s->vector_readback;
    s->chn[0].honor_mie = s->honor_mie;
    s->chn[1].honor_mie = s->honor_mie;

    memory_region_init_io(&s->mmio, OBJECT(dev), &escc_mem_ops, s, "escc",
                          ESCC_SIZE << s->it_shift);

    for (i = 0; i < 2; i++) {
        s->chn[i].brk_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                           escc_break_timer, &s->chn[i]);
        s->chn[i].tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                          escc_tx_timer, &s->chn[i]);
        if (s->chn[i].type == escc_mouse) {
            s->chn[i].clock = s->frequency / 2;
        }
        if (s->brg_zero_count && s->frequency) {
            s->chn[i].brg_hz = s->frequency;
            s->chn[i].brg_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                               escc_brg_timer, &s->chn[i]);
        }
        if (qemu_chr_fe_backend_connected(&s->chn[i].chr)) {
            s->chn[i].lines_on = s->modem_lines;
            s->chn[i].clock = s->frequency / 2;
            qemu_chr_fe_set_handlers(&s->chn[i].chr, serial_can_receive,
                                     serial_receive1, serial_event, NULL,
                                     &s->chn[i], NULL, true);
        }
    }

    if (s->chn[0].type == escc_mouse) {
        s->chn[0].hs = qemu_input_handler_register((DeviceState *)(&s->chn[0]),
                                                   &sunmouse_handler);
    }
    if (s->chn[1].type == escc_kbd) {
        s->chn[1].hs = qemu_input_handler_register((DeviceState *)(&s->chn[1]),
                                                   &sunkbd_handler);
        s->chn[1].kbd_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, kbd_reply_cb,
                                           &s->chn[1]);
    }
}

static const Property escc_properties[] = {
    DEFINE_PROP_UINT32("frequency", ESCCState, frequency,   0),
    DEFINE_PROP_UINT32("it_shift",  ESCCState, it_shift,    0),
    DEFINE_PROP_BOOL("bit_swap",    ESCCState, bit_swap,    false),
    /*
     * RR2 as the datasheet has it: channel A reads WR2 back, channel B
     * carries WR2's other bits.  The Lisa's software needs it.
     */
    DEFINE_PROP_BOOL("vector-readback", ESCCState, vector_readback, false),
    DEFINE_PROP_UINT32("disabled",  ESCCState, disabled,    0),
    /* a port with a character device has a terminal: DCD, SYNC and CTS on */
    DEFINE_PROP_BOOL("modem-lines", ESCCState, modem_lines, false),
    DEFINE_PROP_BOOL("txint-follows-ie", ESCCState, txint_follows_ie, false),
    DEFINE_PROP_BOOL("master-ie", ESCCState, master_ie, false),
    DEFINE_PROP_UINT64("tx-pace-ns", ESCCState, tx_pace_ns, 0),
    DEFINE_PROP_UINT32("break-ms",  ESCCState, break_ms, 0),
    DEFINE_PROP_BOOL("brg-zero-count", ESCCState, brg_zero_count, false),
    DEFINE_PROP_BOOL("honor-mie", ESCCState, honor_mie, false),
    DEFINE_PROP_BOOL("sunmouse-wheel", ESCCState, chn[0].sunmouse_wheel,
                     false),
    /*
     * A pseudo IACK port that puts WR2 on the bus unmodified (MVME1600's
     * SCC IRQ test sweeps every value of WR2 and compares it verbatim).
     */
    DEFINE_PROP_BOOL("iack-wr2", ESCCState, iack_wr2, false),
    DEFINE_PROP_UINT32("chnBtype",  ESCCState, chn[0].type, 0),
    DEFINE_PROP_UINT32("chnAtype",  ESCCState, chn[1].type, 0),
    DEFINE_PROP_CHR("chrB", ESCCState, chn[0].chr),
    DEFINE_PROP_CHR("chrA", ESCCState, chn[1].chr),
    DEFINE_PROP_STRING("chnA-sunkbd-layout", ESCCState, chn[1].sunkbd_layout),
    DEFINE_PROP_UINT64("chnA-sunkbd-reply-delay-ns", ESCCState,
                       chn[1].kbd_reply_delay_ns, 0),
};

static void escc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, escc_reset);
    dc->realize = escc_realize;
    dc->vmsd = &vmstate_escc;
    device_class_set_props(dc, escc_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo escc_info = {
    .name          = TYPE_ESCC,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ESCCState),
    .instance_init = escc_init1,
    .class_init    = escc_class_init,
};

static void escc_register_types(void)
{
    type_register_static(&escc_info);
}

type_init(escc_register_types)
