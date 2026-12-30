/*
 * Sun type 5 keyboard and Sun mouse on a serial line
 *
 * A Sun keyboard and a Sun mouse talk to the computer over a serial line
 * at 1200 baud. The sun4m has them on its second ESCC, hw/char/escc.c,
 * and an Ultra 5/10 on two 16550 UARTs of its ebus, "su" ports. These
 * chardevs are that keyboard and that mouse for a serial port: the
 * sun4u's sun-keyboard switch puts them on two isa-serial ports. The
 * protocols are the ones of escc.c's keyboard and mouse.
 *
 * Copyright (c) 2003-2005 Fabrice Bellard (the protocols, from escc.c)
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/fifo8.h"
#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "chardev/char-serial.h"
#include "chardev/sunkbd.h"
#include "ui/input.h"
#include "qom/object.h"

#define SUN_SERIAL_BUF_SZ   64

/*
 * Push what waits in @out to the serial port, as far as it takes it.
 * The port asks for more with chr_accept_input once the guest reads.
 */
static void sun_serial_flush(Chardev *chr, Fifo8 *out)
{
    uint32_t len = qemu_chr_be_can_write(chr);

    while (len > 0 && !fifo8_is_empty(out)) {
        const uint8_t *buf;
        uint32_t size;

        buf = fifo8_pop_bufptr(out, MIN(len, fifo8_num_used(out)), &size);
        qemu_chr_be_write(chr, buf, size);
        len = qemu_chr_be_can_write(chr);
    }
}

/*
 * The line at time @t while a Sun mouse sends @buf at 1200 baud, 8N1, and
 * then rests at 1 (mark). Time is in units of 1 / (1200 * @baud) seconds:
 * a bit of the mouse lasts @baud units, a bit of the receiver 1200.
 */
static int sun_serial_level(const uint8_t *buf, int len, int64_t t, int baud)
{
    int64_t bit = t / baud;
    int i = bit % 10;

    if (bit / 10 >= len) {
        return 1;
    }
    if (i == 0) {
        return 0;                       /* the start bit */
    }
    if (i == 9) {
        return 1;                       /* the stop bit */
    }
    return (buf[bit / 10] >> (i - 1)) & 1;
}

/*
 * A UART at another rate than the mouse's still finds start bits and
 * assembles characters, from bits that are not the mouse's: wrong ones,
 * and breaks where it sees nothing but 0 (no stop bit) in a character.
 * Solaris's ms module finds the mouse's rate from those breaks: it opens
 * the port at 9600, steps to 4800 at a break and to 1200 at the next one.
 * This receiver hunts for a start bit at 16 times its rate, checks it in
 * the middle of the bit and samples each bit in its middle. Framing and
 * parity errors are not flagged; a break ends when the line goes back to 1.
 */
int sun_serial_rx(const uint8_t *buf, int len, int baud, int data_bits,
                  int parity, uint16_t *out, int max)
{
    const int64_t bit = SUN_SERIAL_BAUD;   /* a bit of the receiver */
    const int64_t hunt = bit / 16;
    int64_t end = (int64_t)len * 10 * baud;
    int64_t t = 0, at;
    int n = 0, i, c, zero;

    if (baud <= 0) {
        return 0;
    }
    while (t < end && n < max) {
        if (sun_serial_level(buf, len, t, baud)) {
            t += hunt;
            continue;
        }
        at = t + bit / 2;
        if (sun_serial_level(buf, len, at, baud)) {
            t += hunt;                  /* too short for a start bit */
            continue;
        }
        c = 0;
        for (i = 0; i < data_bits; i++) {
            at += bit;
            c |= sun_serial_level(buf, len, at, baud) << i;
        }
        zero = c == 0;
        if (parity != 'N') {
            at += bit;
            zero = zero && !sun_serial_level(buf, len, at, baud);
        }
        at += bit;
        if (zero && !sun_serial_level(buf, len, at, baud)) {
            out[n++] = SUN_SERIAL_RX_BREAK;
            while (at < end && !sun_serial_level(buf, len, at, baud)) {
                at += hunt;
            }
        } else {
            out[n++] = c;
        }
        t = at;
    }
    return n;
}

/* Keyboard */

#define SUNKBD_KEYS         0x300   /* Linux key codes */

#define SUNKBD_CMD_RESET    0x01
#define SUNKBD_CMD_LAYOUT_7 0x07    /* escc.c answers it as a layout query */
#define SUNKBD_CMD_SETLED   0x0e    /* a byte with the LEDs follows */
#define SUNKBD_CMD_LAYOUT   0x0f

#define SUNKBD_RESET        0xff    /* then the type, then idle */
#define SUNKBD_TYPE         0x04    /* type 4 and 5 */
#define SUNKBD_IDLE         0x7f
#define SUNKBD_LAYOUT       0xfe    /* then the layout dip switches */
#define SUNKBD_LAYOUT_US    0x21

/*
 * A real keyboard answers a command some time later: after its self-test
 * for a reset, and at 1200 baud. Sun's OpenBoot sends the reset, then sets
 * up the UART again, which empties its receive FIFO: an answer that came
 * at once would be lost.
 */
#define SUNKBD_ANSWER_NS    (20 * SCALE_MS)

typedef struct SunKbdChardev {
    Chardev parent;

    QemuInputHandlerState *hs;
    Fifo8 out;
    QEMUTimer *answer;          /* runs while an answer is on its way */
    bool led_byte;
    DECLARE_BITMAP(down, SUNKBD_KEYS);
    uint8_t count[128];
} SunKbdChardev;

DECLARE_INSTANCE_CHECKER(SunKbdChardev, SUNKBD_CHARDEV, TYPE_CHARDEV_SUNKBD)

static void sunkbd_put(SunKbdChardev *kbd, uint8_t b)
{
    if (!fifo8_is_full(&kbd->out)) {
        fifo8_push(&kbd->out, b);
    }
}

static void sunkbd_input_event(DeviceState *dev, QemuConsole *src,
                               QemuInputEvent *evt)
{
    SunKbdChardev *kbd = SUNKBD_CHARDEV(dev);
    unsigned int key = evt->key.key;
    int code;

    if (key >= qemu_input_map_linux_to_sun_len || key >= SUNKBD_KEYS) {
        return;
    }
    code = qemu_input_map_linux_to_sun[key];
    if (!code || code >= ARRAY_SIZE(kbd->count)) {
        /* A Sun keyboard has no such key */
        return;
    }

    /*
     * One code when a key goes down and one when it comes up, also for
     * Caps Lock: the guest repeats a held key itself, so the host's key
     * repeat is not passed on. Two host keys may be one Sun key (one
     * Control key): it comes up with the last of them.
     */
    if (evt->key.down) {
        if (test_and_set_bit(key, kbd->down) || kbd->count[code]++) {
            return;
        }
    } else {
        if (!test_and_clear_bit(key, kbd->down) || --kbd->count[code]) {
            return;
        }
        code |= 0x80;
    }
    sunkbd_put(kbd, code);
    if (!timer_pending(kbd->answer)) {
        sun_serial_flush(CHARDEV(kbd), &kbd->out);
    }
}

static const QemuInputHandler sunkbd_handler = {
    .name  = "Sun type 5 keyboard",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = sunkbd_input_event,
};

/* Commands from the guest */
static int sunkbd_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    SunKbdChardev *kbd = SUNKBD_CHARDEV(chr);
    int i;

    for (i = 0; i < len; i++) {
        if (kbd->led_byte) {
            kbd->led_byte = false;
            continue;
        }
        switch (buf[i]) {
        case SUNKBD_CMD_RESET:
            /* The guest uses this keyboard: it gets the host's keys */
            qemu_input_handler_activate(kbd->hs);
            fifo8_reset(&kbd->out);
            sunkbd_put(kbd, SUNKBD_RESET);
            sunkbd_put(kbd, SUNKBD_TYPE);
            sunkbd_put(kbd, SUNKBD_IDLE);
            break;
        case SUNKBD_CMD_SETLED:
            kbd->led_byte = true;
            break;
        case SUNKBD_CMD_LAYOUT_7:
        case SUNKBD_CMD_LAYOUT:
            sunkbd_put(kbd, SUNKBD_LAYOUT);
            sunkbd_put(kbd, SUNKBD_LAYOUT_US);
            break;
        default:
            /* Bell and click: there is no sound */
            break;
        }
    }
    if (!fifo8_is_empty(&kbd->out)) {
        timer_mod(kbd->answer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                               SUNKBD_ANSWER_NS);
    }
    return len;
}

static void sunkbd_answer(void *opaque)
{
    SunKbdChardev *kbd = opaque;

    sun_serial_flush(CHARDEV(kbd), &kbd->out);
}

static void sunkbd_chr_accept_input(Chardev *chr)
{
    SunKbdChardev *kbd = SUNKBD_CHARDEV(chr);

    if (!timer_pending(kbd->answer)) {
        sun_serial_flush(chr, &kbd->out);
    }
}

static bool sunkbd_chr_open(Chardev *chr, ChardevBackend *backend,
                            Error **errp)
{
    SunKbdChardev *kbd = SUNKBD_CHARDEV(chr);

    kbd->hs = qemu_input_handler_register((DeviceState *)kbd,
                                          &sunkbd_handler);
    fifo8_create(&kbd->out, SUN_SERIAL_BUF_SZ);
    kbd->answer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sunkbd_answer, kbd);
    return true;
}

static void sunkbd_finalize(Object *obj)
{
    SunKbdChardev *kbd = SUNKBD_CHARDEV(obj);

    if (kbd->hs) {
        qemu_input_handler_unregister(kbd->hs);
    }
    if (kbd->answer) {
        timer_free(kbd->answer);
    }
    fifo8_destroy(&kbd->out);
}

static void sunkbd_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_open = sunkbd_chr_open;
    cc->chr_write = sunkbd_chr_write;
    cc->chr_accept_input = sunkbd_chr_accept_input;
}

/* Mouse: Mouse Systems protocol, 5 bytes a packet */

/*
 * Linux expects the second pair to go on like the first: if it is empty,
 * the pointer goes half as far again up or down and then back, and where
 * the screen ends only the way back is seen. Two thirds and one third avoid
 * that, and leave little for Linux to correct with the next packet. The sum
 * of both stays within 127: SunOS adds them in one signed byte.
 *
 * NetBSD takes 0x80 to 0x8f and 0xc0 to 0xcf for the first byte of a packet
 * wherever they come, and is then out of step: neither part is one of them.
 */
static int sun_mouse_first(int d)
{
    int first = d - d / 3;

    return first <= -49 && first >= -64 ? -48 : first;
}

#define SUNMOUSE_PACKET     5
#define SUNMOUSE_LINE       64      /* a packet as a UART receives it */

typedef struct SunMouseChardev {
    Chardev parent;

    QemuInputHandlerState *hs;
    int tiocm;
    int dx, dy;
    int buttons;
    bool buttons_changed;

    /* The UART's receiver, as the guest sets it up */
    int baud, data_bits, parity;
    int64_t char_ns;

    /* The packet on the line, as the UART receives it */
    uint16_t line[SUNMOUSE_LINE];
    int line_len, line_pos;
    int since_break;            /* characters since the last break */
    int64_t brk_at;             /* the next break, once it is due */
    int64_t free_at;            /* no character before: a break just ended */
    int unread;                 /* in the UART, not yet read by the guest */
    int64_t last_read;          /* the guest's last read */
    int64_t last_io;            /* the last character in or out */
    QEMUTimer *line_timer;      /* runs until the next break or character */
} SunMouseChardev;

DECLARE_INSTANCE_CHECKER(SunMouseChardev, SUNMOUSE_CHARDEV,
                         TYPE_CHARDEV_SUNMOUSE)

/*
 * Whether the guest has read all the UART holds. A guest that reads nothing
 * for 32 character times has reset its FIFO, as Linux's sunsu does when it
 * turns the FIFO on at its first change of rate: the UART holds nothing.
 */
static bool sunmouse_read_all(SunMouseChardev *ms, int64_t now)
{
    if (ms->unread && now - ms->last_io >= 32 * ms->char_ns) {
        ms->unread = 0;
    }
    return ms->unread == 0;
}

/*
 * Give the UART what it receives of the packet, as far as it takes it.
 *
 * A 16550 shows a break in its LSR at once, not in order with the
 * characters in its FIFO, and a guest takes every character it reads
 * after one look at the LSR as that LSR says: Linux's sunsu reads the LSR
 * once and then the whole FIFO. On a real line a break comes after the
 * characters before it have crossed it at the UART's rate, and the guest
 * has long read them when it does; the next character comes a character
 * time or more after the break. So a break waits for the characters
 * before it to cross the line, for the guest to read them and for a
 * character time after that, and the character after a break for a
 * character time after it and after the guest has read its NUL.
 */
static void sunmouse_feed(SunMouseChardev *ms)
{
    Chardev *chr = CHARDEV(ms);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    while (ms->line_pos < ms->line_len) {
        uint16_t c = ms->line[ms->line_pos];
        bool brk = c == SUN_SERIAL_RX_BREAK;
        uint8_t b = c;
        int64_t at;

        if (brk && !ms->brk_at) {
            ms->brk_at = MAX(now, ms->free_at) +
                         (ms->since_break + 1) * ms->char_ns;
        }
        if (brk || ms->free_at) {
            if (!sunmouse_read_all(ms, now)) {
                /* accept_input() goes on once the guest has read it all */
                timer_mod(ms->line_timer, now + ms->char_ns);
                return;
            }
            at = MAX(brk ? ms->brk_at : ms->free_at,
                     ms->last_read + ms->char_ns);
            if (now < at) {
                timer_mod(ms->line_timer, at);
                return;
            }
        }
        if (qemu_chr_be_can_write(chr) <= 0) {
            return;
        }
        if (brk) {
            qemu_chr_be_event(chr, CHR_EVENT_BREAK);
            ms->since_break = 0;
            ms->brk_at = 0;
            ms->free_at = now + ms->char_ns;
        } else {
            qemu_chr_be_write(chr, &b, 1);
            ms->since_break++;
            ms->free_at = 0;
        }
        ms->line_pos++;
        ms->unread++;
        ms->last_io = now;
    }
}

/*
 * Send the motion and the buttons as one packet, once the last one is
 * off the line: until then motion waits and adds up, so a burst of host
 * events can't leave the pointer behind the mouse. What did not fit in
 * one packet goes in the next.
 */
static void sunmouse_send(SunMouseChardev *ms)
{
    uint8_t pkt[SUNMOUSE_PACKET] = { 0 };
    int dx, dy;

    if (ms->line_pos < ms->line_len) {
        return;
    }
    if (ms->dx == 0 && ms->dy == 0 && !ms->buttons_changed) {
        return;
    }
    if (ms->free_at) {
        /*
         * The last packet ended in a break: the next one starts when the
         * guest has taken it, at the rate the guest then has
         */
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        int64_t at = MAX(ms->free_at, ms->last_read + ms->char_ns);

        if (!sunmouse_read_all(ms, now)) {
            timer_mod(ms->line_timer, now + ms->char_ns);
            return;
        }
        if (now < at) {
            timer_mod(ms->line_timer, at);
            return;
        }
    }
    ms->buttons_changed = false;

    /* Start byte: 0x80, and bits 2-0 clear for left, middle, right down */
    pkt[0] = 0x87 ^ ms->buttons;

    /* SunOS adds both pairs in one signed byte: 127 is the most it takes */
    dx = MAX(-127, MIN(127, ms->dx));
    dy = MAX(-127, MIN(127, ms->dy));
    ms->dx -= dx;
    ms->dy -= dy;

    pkt[1] = sun_mouse_first(dx);
    pkt[2] = sun_mouse_first(dy);
    pkt[3] = dx - sun_mouse_first(dx);
    pkt[4] = dy - sun_mouse_first(dy);

    ms->line_len = sun_serial_rx(pkt, sizeof(pkt), ms->baud, ms->data_bits,
                                 ms->parity, ms->line, SUNMOUSE_LINE);
    ms->line_pos = 0;
    sunmouse_feed(ms);
}

static void sunmouse_line_timer(void *opaque)
{
    SunMouseChardev *ms = opaque;

    sunmouse_feed(ms);
    sunmouse_send(ms);
}

static void sunmouse_input_event(DeviceState *dev, QemuConsole *src,
                                 QemuInputEvent *evt)
{
    SunMouseChardev *ms = SUNMOUSE_CHARDEV(dev);
    static const int bmap[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT]   = 0x4,
        [INPUT_BUTTON_MIDDLE] = 0x2,
        [INPUT_BUTTON_RIGHT]  = 0x1,
    };

    switch (evt->type) {
    case INPUT_EVENT_KIND_REL:
        if (evt->rel.axis == INPUT_AXIS_X) {
            ms->dx += evt->rel.value;
        } else if (evt->rel.axis == INPUT_AXIS_Y) {
            ms->dy -= evt->rel.value;   /* up is positive */
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        if (bmap[evt->btn.button]) {
            if (evt->btn.down) {
                ms->buttons |= bmap[evt->btn.button];
            } else {
                ms->buttons &= ~bmap[evt->btn.button];
            }
            ms->buttons_changed = true;
        }
        break;
    default:
        break;
    }
}

static void sunmouse_input_sync(DeviceState *dev)
{
    sunmouse_send(SUNMOUSE_CHARDEV(dev));
}

static const QemuInputHandler sunmouse_handler = {
    .name  = "Sun mouse",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_REL,
    .event = sunmouse_input_event,
    .sync  = sunmouse_input_sync,
};

static void sunmouse_chr_accept_input(Chardev *chr)
{
    SunMouseChardev *ms = SUNMOUSE_CHARDEV(chr);

    /* The guest read a character */
    if (ms->unread > 0) {
        ms->unread--;
    }
    ms->last_read = ms->last_io = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    sunmouse_feed(ms);
    sunmouse_send(ms);
}

static int sunmouse_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    /* A Sun mouse takes no commands */
    return len;
}

static void sunmouse_set_params(SunMouseChardev *ms, int baud, int data_bits,
                                int parity, int stop_bits)
{
    ms->baud = baud;
    ms->data_bits = data_bits;
    ms->parity = parity;
    ms->char_ns = muldiv64(1 + data_bits + (parity != 'N') + stop_bits,
                           NANOSECONDS_PER_SECOND, MAX(baud, 1));
}

static int sunmouse_chr_ioctl(Chardev *chr, int cmd, void *arg)
{
    SunMouseChardev *ms = SUNMOUSE_CHARDEV(chr);
    QEMUSerialSetParams *ssp = arg;
    int on = CHR_TIOCM_DTR | CHR_TIOCM_RTS;

    switch (cmd) {
    case CHR_IOCTL_SERIAL_SET_PARAMS:
        /* The guest sets up its UART: what it receives follows */
        sunmouse_set_params(ms, ssp->speed, ssp->data_bits, ssp->parity,
                            ssp->stop_bits);
        return 0;
    case CHR_IOCTL_SERIAL_SET_TIOCM:
        /* The guest opened the port: this mouse gets the host's mouse */
        if ((*(int *)arg & on) && !(ms->tiocm & on)) {
            qemu_input_handler_activate(ms->hs);
        }
        ms->tiocm = *(int *)arg;
        return 0;
    case CHR_IOCTL_SERIAL_GET_TIOCM:
        *(int *)arg = ms->tiocm;
        return 0;
    default:
        return -ENOTSUP;
    }
}

static bool sunmouse_chr_open(Chardev *chr, ChardevBackend *backend,
                              Error **errp)
{
    SunMouseChardev *ms = SUNMOUSE_CHARDEV(chr);

    ms->hs = qemu_input_handler_register((DeviceState *)ms,
                                         &sunmouse_handler);
    ms->line_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sunmouse_line_timer, ms);
    /* A 16550's divisor after a reset: 9600 baud, 8N1 */
    sunmouse_set_params(ms, 9600, 8, 'N', 1);
    return true;
}

static void sunmouse_finalize(Object *obj)
{
    SunMouseChardev *ms = SUNMOUSE_CHARDEV(obj);

    if (ms->hs) {
        qemu_input_handler_unregister(ms->hs);
    }
    if (ms->line_timer) {
        timer_free(ms->line_timer);
    }
}

static void sunmouse_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_open = sunmouse_chr_open;
    cc->chr_write = sunmouse_chr_write;
    cc->chr_accept_input = sunmouse_chr_accept_input;
    cc->chr_ioctl = sunmouse_chr_ioctl;
}

static const TypeInfo sunkbd_types[] = {
    {
        .name = TYPE_CHARDEV_SUNKBD,
        .parent = TYPE_CHARDEV,
        .instance_size = sizeof(SunKbdChardev),
        .instance_finalize = sunkbd_finalize,
        .class_init = sunkbd_class_init,
    },
    {
        .name = TYPE_CHARDEV_SUNMOUSE,
        .parent = TYPE_CHARDEV,
        .instance_size = sizeof(SunMouseChardev),
        .instance_finalize = sunmouse_finalize,
        .class_init = sunmouse_class_init,
    },
};

DEFINE_TYPES(sunkbd_types)
