/*
 * OMRON LUNA keyboard, with the mouse that plugs into it
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A serial keyboard, 9600 baud 8N1, for all LUNA workstations.  A key sends
 * one byte when it goes down and the same with bit 7 set when it goes up.
 * The mouse, once the host turned it on, sends three bytes: 0x80 and the
 * buttons (low active), the move to the right, and the move up; bytes with
 * the mouse's first one stand where a key-up of row 0, 0 to 7, would be.
 *
 * Commands from the host, in bits 5 to 7: 0 the LED of Caps (bit 0 clear) or
 * Kana, on with bit 4; 1 mouse off; 2 beep; 3 mouse on.
 *
 * Reference: MAME (omron/luna_kbd.cpp by Patrick Mackinlay), and the lunaws
 * driver of NetBSD and OpenBSD.
 */

#include "qemu/osdep.h"
#include "qemu/fifo8.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "qom/object.h"
#include "standard-headers/linux/input-event-codes.h"
#include "trace.h"
#include "ui/input.h"

#define LUNA_KBD_FIFO       64
#define LUNA_MOUSE_NS       (20 * SCALE_MS)

#define CMD_MOUSE_OFF       0x20
#define CMD_MOUSE_ON        0x60
#define CMD_MASK            0xe0

#define TYPE_CHARDEV_LUNA_KBD "chardev-luna-kbd"
OBJECT_DECLARE_SIMPLE_TYPE(LunaKbdChardev, CHARDEV_LUNA_KBD)

struct LunaKbdChardev {
    Chardev parent;

    QemuInputHandlerState *hs;
    Fifo8 out;
    bool down[128];

    QEMUTimer *timer;
    bool mouse_on;
    int dx, dy;
    uint8_t buttons;            /* low active: 4 left, 2 middle, 1 right */
    uint8_t buttons_sent;
};

/* By position, as on a Japanese keyboard: ^ is on the = key, and so on */
static const uint8_t luna_keys[] = {
    [KEY_TAB] = 0x09, [KEY_LEFTCTRL] = 0x0a, [KEY_RIGHTCTRL] = 0x0a,
    [KEY_KATAKANAHIRAGANA] = 0x0b, [KEY_LEFTSHIFT] = 0x0c,
    [KEY_RIGHTSHIFT] = 0x0d, [KEY_CAPSLOCK] = 0x0e,
    [KEY_ZENKAKUHANKAKU] = 0x0f, [KEY_LEFTALT] = 0x0f,
    [KEY_ESC] = 0x10, [KEY_BACKSPACE] = 0x11, [KEY_ENTER] = 0x12,
    [KEY_SPACE] = 0x14, [KEY_DELETE] = 0x15, [KEY_HENKAN] = 0x16,
    [KEY_RIGHTALT] = 0x16, [KEY_MUHENKAN] = 0x17,
    [KEY_F11] = 0x18, [KEY_F12] = 0x19, [KEY_F13] = 0x1a, [KEY_F14] = 0x1b,
    [KEY_UP] = 0x1c, [KEY_LEFT] = 0x1d, [KEY_RIGHT] = 0x1e,
    [KEY_DOWN] = 0x1f,
    [KEY_1] = 0x22, [KEY_2] = 0x23, [KEY_3] = 0x24, [KEY_4] = 0x25,
    [KEY_5] = 0x26, [KEY_6] = 0x27, [KEY_7] = 0x28, [KEY_8] = 0x29,
    [KEY_9] = 0x2a, [KEY_0] = 0x2b, [KEY_MINUS] = 0x2c, [KEY_EQUAL] = 0x2d,
    [KEY_YEN] = 0x2e, [KEY_GRAVE] = 0x2e,
    [KEY_Q] = 0x32, [KEY_W] = 0x33, [KEY_E] = 0x34, [KEY_R] = 0x35,
    [KEY_T] = 0x36, [KEY_Y] = 0x37, [KEY_U] = 0x38, [KEY_I] = 0x39,
    [KEY_O] = 0x3a, [KEY_P] = 0x3b, [KEY_LEFTBRACE] = 0x3c,
    [KEY_RIGHTBRACE] = 0x3d,
    [KEY_A] = 0x42, [KEY_S] = 0x43, [KEY_D] = 0x44, [KEY_F] = 0x45,
    [KEY_G] = 0x46, [KEY_H] = 0x47, [KEY_J] = 0x48, [KEY_K] = 0x49,
    [KEY_L] = 0x4a, [KEY_SEMICOLON] = 0x4b, [KEY_APOSTROPHE] = 0x4c,
    [KEY_BACKSLASH] = 0x4d,
    [KEY_Z] = 0x52, [KEY_X] = 0x53, [KEY_C] = 0x54, [KEY_V] = 0x55,
    [KEY_B] = 0x56, [KEY_N] = 0x57, [KEY_M] = 0x58, [KEY_COMMA] = 0x59,
    [KEY_DOT] = 0x5a, [KEY_SLASH] = 0x5b, [KEY_RO] = 0x5c,
    [KEY_102ND] = 0x5c,
    [KEY_KPPLUS] = 0x61, [KEY_KPMINUS] = 0x62, [KEY_KP7] = 0x63,
    [KEY_KP8] = 0x64, [KEY_KP9] = 0x65, [KEY_KP4] = 0x66, [KEY_KP5] = 0x67,
    [KEY_KP6] = 0x68, [KEY_KP1] = 0x69, [KEY_KP2] = 0x6a, [KEY_KP3] = 0x6b,
    [KEY_KP0] = 0x6c, [KEY_KPDOT] = 0x6d, [KEY_KPENTER] = 0x6e,
    [KEY_F1] = 0x72, [KEY_F2] = 0x73, [KEY_F3] = 0x74, [KEY_F4] = 0x75,
    [KEY_F5] = 0x76, [KEY_F6] = 0x77, [KEY_F7] = 0x78, [KEY_F8] = 0x79,
    [KEY_F9] = 0x7a, [KEY_F10] = 0x7b, [KEY_KPASTERISK] = 0x7c,
    [KEY_KPSLASH] = 0x7d, [KEY_KPEQUAL] = 0x7e, [KEY_KPJPCOMMA] = 0x7f,
};

static void luna_kbd_accept_input(Chardev *chr)
{
    LunaKbdChardev *s = CHARDEV_LUNA_KBD(chr);

    while (!fifo8_is_empty(&s->out)) {
        int len = qemu_chr_be_can_write(chr);
        const uint8_t *buf;
        uint32_t size;

        if (len <= 0) {
            break;
        }
        buf = fifo8_pop_bufptr(&s->out, MIN(len, fifo8_num_used(&s->out)),
                               &size);
        qemu_chr_be_write(chr, buf, size);
    }
}

static bool luna_kbd_mouse_due(LunaKbdChardev *s)
{
    return s->mouse_on && (s->dx || s->dy || s->buttons != s->buttons_sent);
}

/* 50 times a second at most, and never into the bytes of something else */
static void luna_kbd_mouse_timer(void *opaque)
{
    LunaKbdChardev *s = opaque;

    if (!luna_kbd_mouse_due(s)) {
        return;
    }
    if (fifo8_is_empty(&s->out)) {
        int dx = MAX(MIN(s->dx, 127), -127);
        int dy = MAX(MIN(s->dy, 127), -127);
        uint8_t packet[3] = { 0x80 | s->buttons, dx, -dy };

        s->dx -= dx;
        s->dy -= dy;
        s->buttons_sent = s->buttons;
        fifo8_push_all(&s->out, packet, sizeof(packet));
        luna_kbd_accept_input(CHARDEV(s));
    }
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                        LUNA_MOUSE_NS);
}

static bool luna_kbd_has_key(DeviceState *dev, unsigned int lnx)
{
    return lnx < ARRAY_SIZE(luna_keys) && luna_keys[lnx];
}

static void luna_kbd_key(LunaKbdChardev *s, unsigned int lnx, bool down)
{
    uint8_t code;

    if (!luna_kbd_has_key(NULL, lnx)) {
        return;
    }
    code = luna_keys[lnx];
    /* it does not repeat: the host's repeat ends here */
    if (s->down[code] == down || fifo8_is_full(&s->out)) {
        return;
    }
    s->down[code] = down;
    trace_luna_kbd_key(code, down);
    fifo8_push(&s->out, code | (down ? 0 : 0x80));
    luna_kbd_accept_input(CHARDEV(s));
}

static void luna_kbd_event(DeviceState *dev, QemuConsole *src,
                           QemuInputEvent *evt)
{
    static const uint8_t bits[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT] = 4,
        [INPUT_BUTTON_MIDDLE] = 2,
        [INPUT_BUTTON_RIGHT] = 1,
    };
    LunaKbdChardev *s = CHARDEV_LUNA_KBD(dev);

    switch (evt->type) {
    case INPUT_EVENT_KIND_KEY:
        luna_kbd_key(s, evt->key.key, evt->key.down);
        break;
    case INPUT_EVENT_KIND_REL:
        if (!s->mouse_on) {
            break;
        }
        if (evt->rel.axis == INPUT_AXIS_X) {
            s->dx += evt->rel.value;
        } else {
            s->dy += evt->rel.value;
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        if (evt->btn.down) {
            s->buttons &= ~bits[evt->btn.button];
        } else {
            s->buttons |= bits[evt->btn.button];
        }
        break;
    default:
        break;
    }
}

static void luna_kbd_sync(DeviceState *dev)
{
    LunaKbdChardev *s = CHARDEV_LUNA_KBD(dev);

    if (luna_kbd_mouse_due(s) && !timer_pending(s->timer)) {
        luna_kbd_mouse_timer(s);
    }
}

static int luna_kbd_backlog(DeviceState *dev)
{
    LunaKbdChardev *s = CHARDEV_LUNA_KBD(dev);

    return ABS(s->dx) + ABS(s->dy);
}

static const QemuInputHandler luna_kbd_handler = {
    .name = "OMRON LUNA keyboard and mouse",
    .mask = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN |
            INPUT_EVENT_MASK_REL,
    .event = luna_kbd_event,
    .sync = luna_kbd_sync,
    .backlog = luna_kbd_backlog,
    .has_key = luna_kbd_has_key,
};

static int luna_kbd_write(Chardev *chr, const uint8_t *buf, int len)
{
    LunaKbdChardev *s = CHARDEV_LUNA_KBD(chr);

    for (int i = 0; i < len; i++) {
        trace_luna_kbd_command(buf[i]);
        switch (buf[i] & CMD_MASK) {
        case CMD_MOUSE_OFF:
            s->mouse_on = false;
            s->dx = s->dy = 0;
            break;
        case CMD_MOUSE_ON:
            s->mouse_on = true;
            break;
        }
    }
    return len;
}

static bool luna_kbd_open(Chardev *chr, ChardevBackend *backend,
                          Error **errp)
{
    LunaKbdChardev *s = CHARDEV_LUNA_KBD(chr);

    fifo8_create(&s->out, LUNA_KBD_FIFO);
    s->buttons = s->buttons_sent = 7;
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, luna_kbd_mouse_timer, s);
    s->hs = qemu_input_handler_register((DeviceState *)s, &luna_kbd_handler);
    return true;
}

static void luna_kbd_finalize(Object *obj)
{
    LunaKbdChardev *s = CHARDEV_LUNA_KBD(obj);

    if (s->hs) {
        qemu_input_handler_unregister(s->hs);
        timer_free(s->timer);
        fifo8_destroy(&s->out);
    }
}

static void luna_kbd_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->chr_open = luna_kbd_open;
    cc->chr_write = luna_kbd_write;
    cc->chr_accept_input = luna_kbd_accept_input;
}

static const TypeInfo luna_kbd_info = {
    .name = TYPE_CHARDEV_LUNA_KBD,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(LunaKbdChardev),
    .instance_finalize = luna_kbd_finalize,
    .class_init = luna_kbd_class_init,
};

static void luna_kbd_register_types(void)
{
    type_register_static(&luna_kbd_info);
}

type_init(luna_kbd_register_types)
