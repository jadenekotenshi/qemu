/*
 * Acorn Archimedes keyboard, modelled at the protocol level.
 *
 * The keyboard has its own microcontroller and talks to the IOC over the
 * KART serial link.  After a reset handshake (HRST, RAK1, RAK2) it reports
 * each key as two bytes, row then column, waiting for the host's BACK
 * after the first and for an acknowledge (NACK, SACK, MACK or SMAK, which
 * also enable key scanning and mouse reporting) after the second.  Mouse
 * buttons are keys in row 7; mouse movement is reported as two bytes of
 * 7-bit signed X and Y.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the Acorn A3000 TRM and Arculator (keyboard.c, keytable.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/fifo8.h"
#include "migration/vmstate.h"
#include "hw/arm/acorn.h"
#include "ui/input.h"
#include "trace.h"

#define KBD_HRST   0xff
#define KBD_RAK1   0xfe
#define KBD_RAK2   0xfd
#define KBD_RQPD   0x40    /* 0x40-0x4f: request protocol data */
#define KBD_PDAT   0xe0
#define KBD_RQID   0x20
#define KBD_KBID   0x81    /* ID 1: the standard keyboard */
#define KBD_RQMP   0x22
#define KBD_BACK   0x3f
#define KBD_NACK   0x30    /* 0x30-0x33: NACK, SACK, MACK, SMAK */

enum {
    KBD_RESET,
    KBD_IDLE,
    KBD_DAT1,      /* first byte of a pair sent; waiting for BACK */
    KBD_DAT2,      /* second byte sent; waiting for an acknowledge */
    KBD_SINGLE,    /* one-byte reply sent */
};

struct AcornKbdState {
    AcornIOCState *ioc;
    QEMUTimer *rx_timer;
    QEMUTimer *poll_timer;
    QemuInputHandlerState *hs;

    int state;
    uint8_t data[2];
    bool key_en, mouse_en;
    Fifo8 keys;           /* pairs: (0xc0 | row) or (0xd0 | row), col */
    int dx, dy;
    bool buttons[3];
    int64_t hold_until;       /* earliest time for the next key release */
};

/* The key matrix, by QKeyCode: row << 4 | column, or 0xff */
static const uint8_t acorn_kbd_matrix[Q_KEY_CODE__MAX] = {
    [0 ... Q_KEY_CODE__MAX - 1] = 0xff,
    [Q_KEY_CODE_ESC] = 0x00,
    [Q_KEY_CODE_F1] = 0x01, [Q_KEY_CODE_F2] = 0x02, [Q_KEY_CODE_F3] = 0x03,
    [Q_KEY_CODE_F4] = 0x04, [Q_KEY_CODE_F5] = 0x05, [Q_KEY_CODE_F6] = 0x06,
    [Q_KEY_CODE_F7] = 0x07, [Q_KEY_CODE_F8] = 0x08, [Q_KEY_CODE_F9] = 0x09,
    [Q_KEY_CODE_F10] = 0x0a, [Q_KEY_CODE_F11] = 0x0b,
    [Q_KEY_CODE_F12] = 0x0c, [Q_KEY_CODE_PRINT] = 0x0d,
    [Q_KEY_CODE_SCROLL_LOCK] = 0x0e, [Q_KEY_CODE_PAUSE] = 0x0f,

    [Q_KEY_CODE_GRAVE_ACCENT] = 0x10,
    [Q_KEY_CODE_1] = 0x11, [Q_KEY_CODE_2] = 0x12, [Q_KEY_CODE_3] = 0x13,
    [Q_KEY_CODE_4] = 0x14, [Q_KEY_CODE_5] = 0x15, [Q_KEY_CODE_6] = 0x16,
    [Q_KEY_CODE_7] = 0x17, [Q_KEY_CODE_8] = 0x18, [Q_KEY_CODE_9] = 0x19,
    [Q_KEY_CODE_0] = 0x1a, [Q_KEY_CODE_MINUS] = 0x1b,
    [Q_KEY_CODE_EQUAL] = 0x1c, [Q_KEY_CODE_BACKSPACE] = 0x1e,
    [Q_KEY_CODE_INSERT] = 0x1f,

    [Q_KEY_CODE_HOME] = 0x20, [Q_KEY_CODE_PGUP] = 0x21,
    [Q_KEY_CODE_NUM_LOCK] = 0x22, [Q_KEY_CODE_KP_DIVIDE] = 0x23,
    [Q_KEY_CODE_KP_MULTIPLY] = 0x24, [Q_KEY_CODE_KP_SUBTRACT] = 0x25,
    [Q_KEY_CODE_TAB] = 0x26, [Q_KEY_CODE_Q] = 0x27, [Q_KEY_CODE_W] = 0x28,
    [Q_KEY_CODE_E] = 0x29, [Q_KEY_CODE_R] = 0x2a, [Q_KEY_CODE_T] = 0x2b,
    [Q_KEY_CODE_Y] = 0x2c, [Q_KEY_CODE_U] = 0x2d, [Q_KEY_CODE_I] = 0x2e,
    [Q_KEY_CODE_O] = 0x2f,

    [Q_KEY_CODE_P] = 0x30, [Q_KEY_CODE_BRACKET_LEFT] = 0x31,
    [Q_KEY_CODE_BRACKET_RIGHT] = 0x32, [Q_KEY_CODE_BACKSLASH] = 0x33,
    [Q_KEY_CODE_LESS] = 0x33,
    [Q_KEY_CODE_DELETE] = 0x34, [Q_KEY_CODE_END] = 0x35,   /* Copy */
    [Q_KEY_CODE_PGDN] = 0x36, [Q_KEY_CODE_KP_7] = 0x37,
    [Q_KEY_CODE_KP_8] = 0x38, [Q_KEY_CODE_KP_9] = 0x39,
    [Q_KEY_CODE_CTRL] = 0x3b, [Q_KEY_CODE_A] = 0x3c, [Q_KEY_CODE_S] = 0x3d,
    [Q_KEY_CODE_D] = 0x3e, [Q_KEY_CODE_F] = 0x3f,

    [Q_KEY_CODE_G] = 0x40, [Q_KEY_CODE_H] = 0x41, [Q_KEY_CODE_J] = 0x42,
    [Q_KEY_CODE_K] = 0x43, [Q_KEY_CODE_L] = 0x44,
    [Q_KEY_CODE_SEMICOLON] = 0x45, [Q_KEY_CODE_APOSTROPHE] = 0x46,
    [Q_KEY_CODE_RET] = 0x47, [Q_KEY_CODE_KP_4] = 0x48,
    [Q_KEY_CODE_KP_5] = 0x49, [Q_KEY_CODE_KP_6] = 0x4a,
    [Q_KEY_CODE_KP_ADD] = 0x4b, [Q_KEY_CODE_SHIFT] = 0x4c,
    [Q_KEY_CODE_Z] = 0x4e, [Q_KEY_CODE_X] = 0x4f,

    [Q_KEY_CODE_C] = 0x50, [Q_KEY_CODE_V] = 0x51, [Q_KEY_CODE_B] = 0x52,
    [Q_KEY_CODE_N] = 0x53, [Q_KEY_CODE_M] = 0x54, [Q_KEY_CODE_COMMA] = 0x55,
    [Q_KEY_CODE_DOT] = 0x56, [Q_KEY_CODE_SLASH] = 0x57,
    [Q_KEY_CODE_SHIFT_R] = 0x58, [Q_KEY_CODE_UP] = 0x59,
    [Q_KEY_CODE_KP_1] = 0x5a, [Q_KEY_CODE_KP_2] = 0x5b,
    [Q_KEY_CODE_KP_3] = 0x5c, [Q_KEY_CODE_CAPS_LOCK] = 0x5d,
    [Q_KEY_CODE_ALT] = 0x5e, [Q_KEY_CODE_SPC] = 0x5f,

    [Q_KEY_CODE_ALT_R] = 0x60, [Q_KEY_CODE_CTRL_R] = 0x61,
    [Q_KEY_CODE_LEFT] = 0x62, [Q_KEY_CODE_DOWN] = 0x63,
    [Q_KEY_CODE_RIGHT] = 0x64, [Q_KEY_CODE_KP_0] = 0x65,
    [Q_KEY_CODE_KP_DECIMAL] = 0x66, [Q_KEY_CODE_KP_ENTER] = 0x67,
};

static void acorn_kbd_send(AcornKbdState *k, int state, uint8_t b0, uint8_t b1)
{
    k->data[0] = b0;
    k->data[1] = b1;
    k->state = state;
    /* The keyboard answers about a millisecond later. */
    timer_mod(k->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
}

static void acorn_kbd_rx_cb(void *opaque)
{
    AcornKbdState *k = opaque;
    uint8_t v = k->state == KBD_DAT2 ? k->data[1] : k->data[0];

    trace_acorn_kbd_send(v, k->state);
    acorn_ioc_kart_receive(k->ioc, v);
}

/* In the idle state, report the next key change or mouse movement. */
static void acorn_kbd_poll(AcornKbdState *k)
{
    if (k->state != KBD_IDLE || timer_pending(k->rx_timer)) {
        return;
    }
    if (k->key_en && fifo8_num_used(&k->keys) >= 2) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        uint8_t b0, b1;

        /*
         * RISC OS 2 misses a key that comes up within a few centiseconds
         * of going down: hold a release back until the key has been down
         * for 50 ms.  The poll timer looks again.
         */
        if ((fifo8_peek(&k->keys) & 0xf0) == 0xd0 && now < k->hold_until) {
            return;
        }
        b0 = fifo8_pop(&k->keys);
        b1 = fifo8_pop(&k->keys);
        if ((b0 & 0xf0) == 0xc0) {
            k->hold_until = now + 50 * SCALE_MS;
        }
        acorn_kbd_send(k, KBD_DAT1, b0, b1);
        return;
    }
    if (k->mouse_en && (k->dx || k->dy)) {
        int dx = MAX(-63, MIN(63, k->dx));
        int dy = MAX(-63, MIN(63, k->dy));

        k->dx -= dx;
        k->dy -= dy;
        acorn_kbd_send(k, KBD_DAT1, dx & 0x7f, (-dy) & 0x7f);
    }
}

static void acorn_kbd_poll_cb(void *opaque)
{
    AcornKbdState *k = opaque;

    acorn_kbd_poll(k);
    timer_mod(k->poll_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              10 * SCALE_MS);
}

static void acorn_kbd_queue_key(AcornKbdState *k, uint8_t rc, bool down)
{
    trace_acorn_kbd_queue(rc, down, fifo8_num_used(&k->keys));
    if (fifo8_num_free(&k->keys) < 2) {
        return;
    }
    fifo8_push(&k->keys, (down ? 0xc0 : 0xd0) | (rc >> 4));
    fifo8_push(&k->keys, (down ? 0xc0 : 0xd0) | (rc & 0x0f));
    acorn_kbd_poll(k);
}

static void acorn_kbd_ack(AcornKbdState *k, uint8_t val)
{
    k->key_en = val & 1;
    k->mouse_en = (val & 2) != 0;
    k->state = KBD_IDLE;
    acorn_kbd_poll(k);
}

void acorn_kbd_host_write(AcornKbdState *k, uint8_t val)
{
    trace_acorn_kbd_host(val, k->state);
    if (val <= 7) {
        /*
         * LEDs (caps, num, scroll).  RISC OS sends them at any time, also
         * in the middle of a two-byte report: they change nothing else.
         */
        return;
    }
    if (val == KBD_HRST) {
        fifo8_reset(&k->keys);
        k->key_en = k->mouse_en = false;
        acorn_kbd_send(k, KBD_RESET, KBD_HRST, 0);
        return;
    }

    switch (k->state) {
    case KBD_RESET:
        if (val == KBD_RAK1) {
            acorn_kbd_send(k, KBD_RESET, KBD_RAK1, 0);
        } else if (val == KBD_RAK2) {
            acorn_kbd_send(k, KBD_SINGLE, KBD_RAK2, 0);
        }
        return;
    case KBD_DAT1:
        if (val == KBD_BACK) {
            k->state = KBD_DAT2;
            timer_mod(k->rx_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
        }
        return;
    case KBD_DAT2:
    case KBD_SINGLE:
        if ((val & 0xfc) == KBD_NACK) {
            acorn_kbd_ack(k, val);
            return;
        }
        k->state = KBD_IDLE;
        break;
    }

    /* KBD_IDLE */
    if ((val & 0xfc) == KBD_NACK) {
        acorn_kbd_ack(k, val);
        return;
    }
    switch (val) {
    case KBD_RQID:
        acorn_kbd_send(k, KBD_SINGLE, KBD_KBID, 0);
        break;
    case KBD_RQMP: {
        int dx = MAX(-63, MIN(63, k->dx));
        int dy = MAX(-63, MIN(63, k->dy));

        k->dx -= dx;
        k->dy -= dy;
        acorn_kbd_send(k, KBD_DAT1, dx & 0x7f, (-dy) & 0x7f);
        break;
    }
    default:
        if ((val & 0xf0) == KBD_RQPD) {
            acorn_kbd_send(k, KBD_SINGLE, KBD_PDAT | (val & 0x0f), 0);
        } else {
            qemu_log_mask(LOG_UNIMP, "acorn-kbd: command 0x%02x\n", val);
        }
        break;
    }
}

static void acorn_kbd_event(DeviceState *dev, QemuConsole *src,
                            QemuInputEvent *evt)
{
    AcornKbdState *k = ACORN_IOC(dev)->kbd;
    static const uint8_t btn_rc[3] = { 0x70, 0x71, 0x72 };

    switch (evt->type) {
    case INPUT_EVENT_KIND_KEY: {
        QemuInputKeyEvent *key = &evt->key;
        int qcode = qemu_input_linux_to_qcode(key->key);

        if (qcode == Q_KEY_CODE_MENU || qcode == Q_KEY_CODE_META_L) {
            /* the Menu (middle) mouse button */
            acorn_kbd_queue_key(k, 0x71, key->down);
        } else if (qcode < Q_KEY_CODE__MAX &&
                   acorn_kbd_matrix[qcode] != 0xff) {
            acorn_kbd_queue_key(k, acorn_kbd_matrix[qcode], key->down);
        }
        break;
    }
    case INPUT_EVENT_KIND_BTN: {
        InputBtnEvent *btn = &evt->btn;
        int b = btn->button == INPUT_BUTTON_LEFT ? 0 :
                btn->button == INPUT_BUTTON_MIDDLE ? 1 :
                btn->button == INPUT_BUTTON_RIGHT ? 2 : -1;

        if (b >= 0 && k->buttons[b] != btn->down) {
            k->buttons[b] = btn->down;
            acorn_kbd_queue_key(k, btn_rc[b], btn->down);
        }
        break;
    }
    case INPUT_EVENT_KIND_REL: {
        InputMoveEvent *move = &evt->rel;

        if (move->axis == INPUT_AXIS_X) {
            k->dx += move->value;
        } else if (move->axis == INPUT_AXIS_Y) {
            k->dy += move->value;
        }
        break;
    }
    default:
        break;
    }
}

static void acorn_kbd_sync(DeviceState *dev)
{
    acorn_kbd_poll(ACORN_IOC(dev)->kbd);
}

static const QemuInputHandler acorn_kbd_handler = {
    .name  = "Acorn Archimedes keyboard and mouse",
    .mask  = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN |
             INPUT_EVENT_MASK_REL,
    .event = acorn_kbd_event,
    .sync  = acorn_kbd_sync,
};

void acorn_kbd_reset(AcornKbdState *k)
{
    fifo8_reset(&k->keys);
    k->key_en = k->mouse_en = false;
    k->dx = k->dy = 0;
    memset(k->buttons, 0, sizeof(k->buttons));
    k->state = KBD_RESET;
    timer_del(k->rx_timer);
    timer_mod(k->poll_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              10 * SCALE_MS);
}

static int acorn_kbd_post_load(void *opaque, int version_id)
{
    AcornKbdState *k = opaque;

    if (k->state < KBD_RESET || k->state > KBD_SINGLE) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_acorn_kbd = {
    .name = "acorn-kbd",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = acorn_kbd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(state, AcornKbdState),
        VMSTATE_UINT8_ARRAY(data, AcornKbdState, 2),
        VMSTATE_BOOL(key_en, AcornKbdState),
        VMSTATE_BOOL(mouse_en, AcornKbdState),
        VMSTATE_FIFO8(keys, AcornKbdState),
        VMSTATE_INT32(dx, AcornKbdState),
        VMSTATE_INT32(dy, AcornKbdState),
        VMSTATE_BOOL_ARRAY(buttons, AcornKbdState, 3),
        VMSTATE_INT64(hold_until, AcornKbdState),
        VMSTATE_TIMER_PTR(rx_timer, AcornKbdState),
        VMSTATE_TIMER_PTR(poll_timer, AcornKbdState),
        VMSTATE_END_OF_LIST()
    }
};

AcornKbdState *acorn_kbd_new(AcornIOCState *ioc)
{
    AcornKbdState *k = g_new0(AcornKbdState, 1);

    k->ioc = ioc;
    fifo8_create(&k->keys, 256);
    k->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, acorn_kbd_rx_cb, k);
    k->poll_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, acorn_kbd_poll_cb, k);
    k->hs = qemu_input_handler_register(DEVICE(ioc), &acorn_kbd_handler);
    qemu_input_handler_activate(k->hs);
    /* not a device of its own: the IOC, which owns it, saves it */
    vmstate_register_any(VMSTATE_IF(ioc), &vmstate_acorn_kbd, k);
    return k;
}
