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

#define SUNMOUSE_PACKET     5

typedef struct SunMouseChardev {
    Chardev parent;

    QemuInputHandlerState *hs;
    Fifo8 out;
    int tiocm;
    int dx, dy;
    int buttons;
    bool buttons_changed;
} SunMouseChardev;

DECLARE_INSTANCE_CHECKER(SunMouseChardev, SUNMOUSE_CHARDEV,
                         TYPE_CHARDEV_SUNMOUSE)

/*
 * Queue the motion and the buttons as one packet. While the guest has
 * two packets or more to read, motion alone waits and adds up, so a burst
 * of host events can't leave the pointer behind the mouse. What waited,
 * or did not fit in one packet, goes once the queue is empty.
 */
static void sunmouse_queue(SunMouseChardev *ms)
{
    uint8_t pkt[SUNMOUSE_PACKET] = { 0 };
    int d;

    if (ms->dx == 0 && ms->dy == 0 && !ms->buttons_changed) {
        return;
    }
    if (fifo8_num_free(&ms->out) < SUNMOUSE_PACKET) {
        return;
    }
    if (!ms->buttons_changed &&
        fifo8_num_used(&ms->out) >= 2 * SUNMOUSE_PACKET) {
        return;
    }
    ms->buttons_changed = false;

    /* Start byte: 0x80, and bits 2-0 clear for left, middle, right down */
    pkt[0] = 0x87 ^ ms->buttons;

    d = MAX(-127, MIN(127, ms->dx));
    pkt[1] = d;
    ms->dx -= d;

    d = MAX(-127, MIN(127, ms->dy));
    pkt[2] = d;
    ms->dy -= d;

    /*
     * The second pair stays empty: SunOS adds both pairs of a packet in
     * one signed byte and stops at 127, so it would lose what is more.
     */
    fifo8_push_all(&ms->out, pkt, sizeof(pkt));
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
    SunMouseChardev *ms = SUNMOUSE_CHARDEV(dev);

    sunmouse_queue(ms);
    sun_serial_flush(CHARDEV(ms), &ms->out);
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

    sun_serial_flush(chr, &ms->out);
    if (fifo8_is_empty(&ms->out)) {
        sunmouse_queue(ms);
        sun_serial_flush(chr, &ms->out);
    }
}

static int sunmouse_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    /* A Sun mouse takes no commands */
    return len;
}

static int sunmouse_chr_ioctl(Chardev *chr, int cmd, void *arg)
{
    SunMouseChardev *ms = SUNMOUSE_CHARDEV(chr);
    int on = CHR_TIOCM_DTR | CHR_TIOCM_RTS;

    switch (cmd) {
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
    fifo8_create(&ms->out, SUN_SERIAL_BUF_SZ);
    return true;
}

static void sunmouse_finalize(Object *obj)
{
    SunMouseChardev *ms = SUNMOUSE_CHARDEV(obj);

    if (ms->hs) {
        qemu_input_handler_unregister(ms->hs);
    }
    fifo8_destroy(&ms->out);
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
