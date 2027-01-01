/*
 * Sony NEWS keyboard and mouse interface
 *
 * In the R3000 machines:
 *
 *   0 r keyboard data      4 r mouse data
 *   1 r keyboard status    5 r mouse status    01 FIFO full, 02 data ready
 *   2 w keyboard reset     6 w mouse reset
 *   3 w keyboard int. on   7 w mouse int. on
 *
 * In the 68030 laptops ("m68k" on) the keyboard and the mouse have eight
 * registers each:
 *
 *   0 r data               2 w interrupt on
 *   1 r status             3 w reset; that of the keyboard resets both
 *
 * and the status of the keyboard tells about both, see below.
 *
 * On the APbus ("apbus" on) the registers are words, five for each device,
 * the keyboard at 00 and the mouse at 14:
 *
 *   00 r data              08 w interrupt on
 *   04 r status, as above  0c w reset
 *                          10 w speed
 *   28 w pitch of the buzzer, 2c w how long it sounds
 *   30 w a byte for the keyboard: LEMU's does not listen, as old ones do not
 *   34 r 01 it can go, 38 w interrupt on, 3c w reset, 40 w speed
 * The NWS-4000 has these last ones at 28 to 38, and the buzzer at 40 and 44.
 *
 * The keyboard sends the number of a key when it goes down, with 0x80
 * when it comes up. The mouse sends three bytes: 0x80, the signs of Y
 * (0x10) and X (0x08) and the buttons (0x01 left, 0x02 right, 0x04
 * middle); then the low 7 bits of X, and of Y (down is positive).
 *
 * The registers and the keys are from MAME's news_hid.cpp, which is
 * Copyright (c) Patrick Mackinlay, BSD-3-Clause.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/fifo8.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/input/news_hid.h"
#include "hw/misc/news_apbus.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/input.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(NewsHIDState, NEWS_HID)

#define HID_FIFO        8

/* the keyboard sends ten bits for a key, at 1200 baud */
#define KBD_LINE        32
#define KBD_KEY_NS      (NANOSECONDS_PER_SECOND * 10 / 1200)

/* the mouse sends its three bytes at the same speed */
#define MOUSE_PACKET    3
#define MOUSE_BYTE_NS   (NANOSECONDS_PER_SECOND * 10 / 1200)

#define ST_FULL         0x01
#define ST_READY        0x02

/* keyboard status in the 68k machines; the mouse has the bit after each */
#define ST68K_READY     0x80
#define ST68K_FULL      0x20
#define ST68K_NOIRQ     0x08
#define ST68K_IEN       0x02

enum { HID_KBD, HID_MOUSE, HID_DEVS };

struct NewsHIDState {
    SysBusDevice parent_obj;

    bool m68k, apbus;
    MemoryRegion mr[HID_DEVS];
    qemu_irq irq[HID_DEVS];
    QemuInputHandlerState *input[HID_DEVS];
    Fifo8 fifo[HID_DEVS];
    bool ien[HID_DEVS];

    Fifo8 kbd_line;             /* 68k: keys the keyboard has yet to send */
    QEMUTimer *kbd_timer;
    Fifo8 mouse_line;           /* what the mouse has yet to send of a packet */
    QEMUTimer *mouse_timer;

    unsigned long down[BITS_TO_LONGS(Q_KEY_CODE__MAX)];

    int32_t dx, dy;
    uint8_t buttons;
    uint8_t btnq[16];           /* button states to send, oldest first */
    uint32_t btnq_len;
    uint8_t sent_buttons;
};

/* the key's number, plus one */
#define K(n) ((n) + 1)

static const uint8_t news_keys[Q_KEY_CODE__MAX] = {
    [Q_KEY_CODE_F1] = K(0x01), [Q_KEY_CODE_F2] = K(0x02),
    [Q_KEY_CODE_F3] = K(0x03), [Q_KEY_CODE_F4] = K(0x04),
    [Q_KEY_CODE_F5] = K(0x05), [Q_KEY_CODE_F6] = K(0x06),
    [Q_KEY_CODE_F7] = K(0x07), [Q_KEY_CODE_F8] = K(0x08),
    [Q_KEY_CODE_F9] = K(0x09), [Q_KEY_CODE_F10] = K(0x0a),
    [Q_KEY_CODE_ESC] = K(0x0b),
    [Q_KEY_CODE_1] = K(0x0c), [Q_KEY_CODE_2] = K(0x0d),
    [Q_KEY_CODE_3] = K(0x0e), [Q_KEY_CODE_4] = K(0x0f),
    [Q_KEY_CODE_5] = K(0x10), [Q_KEY_CODE_6] = K(0x11),
    [Q_KEY_CODE_7] = K(0x12), [Q_KEY_CODE_8] = K(0x13),
    [Q_KEY_CODE_9] = K(0x14), [Q_KEY_CODE_0] = K(0x15),
    [Q_KEY_CODE_MINUS] = K(0x16), [Q_KEY_CODE_EQUAL] = K(0x17),
    [Q_KEY_CODE_BACKSLASH] = K(0x18), [Q_KEY_CODE_BACKSPACE] = K(0x19),
    [Q_KEY_CODE_TAB] = K(0x1a),
    [Q_KEY_CODE_Q] = K(0x1b), [Q_KEY_CODE_W] = K(0x1c),
    [Q_KEY_CODE_E] = K(0x1d), [Q_KEY_CODE_R] = K(0x1e),
    [Q_KEY_CODE_T] = K(0x1f), [Q_KEY_CODE_Y] = K(0x20),
    [Q_KEY_CODE_U] = K(0x21), [Q_KEY_CODE_I] = K(0x22),
    [Q_KEY_CODE_O] = K(0x23), [Q_KEY_CODE_P] = K(0x24),
    [Q_KEY_CODE_BRACKET_LEFT] = K(0x25),
    [Q_KEY_CODE_BRACKET_RIGHT] = K(0x26),
    [Q_KEY_CODE_DELETE] = K(0x27),
    [Q_KEY_CODE_CTRL] = K(0x28), [Q_KEY_CODE_CTRL_R] = K(0x28),
    [Q_KEY_CODE_A] = K(0x29), [Q_KEY_CODE_S] = K(0x2a),
    [Q_KEY_CODE_D] = K(0x2b), [Q_KEY_CODE_F] = K(0x2c),
    [Q_KEY_CODE_G] = K(0x2d), [Q_KEY_CODE_H] = K(0x2e),
    [Q_KEY_CODE_J] = K(0x2f), [Q_KEY_CODE_K] = K(0x30),
    [Q_KEY_CODE_L] = K(0x31),
    [Q_KEY_CODE_SEMICOLON] = K(0x32), [Q_KEY_CODE_APOSTROPHE] = K(0x33),
    [Q_KEY_CODE_GRAVE_ACCENT] = K(0x34), [Q_KEY_CODE_RET] = K(0x35),
    [Q_KEY_CODE_SHIFT] = K(0x36),
    [Q_KEY_CODE_Z] = K(0x37), [Q_KEY_CODE_X] = K(0x38),
    [Q_KEY_CODE_C] = K(0x39), [Q_KEY_CODE_V] = K(0x3a),
    [Q_KEY_CODE_B] = K(0x3b), [Q_KEY_CODE_N] = K(0x3c),
    [Q_KEY_CODE_M] = K(0x3d),
    [Q_KEY_CODE_COMMA] = K(0x3e), [Q_KEY_CODE_DOT] = K(0x3f),
    [Q_KEY_CODE_SLASH] = K(0x40), [Q_KEY_CODE_RO] = K(0x41),
    [Q_KEY_CODE_SHIFT_R] = K(0x42),
    [Q_KEY_CODE_ALT] = K(0x43), [Q_KEY_CODE_ALT_R] = K(0x43),
    [Q_KEY_CODE_CAPS_LOCK] = K(0x44),
    [Q_KEY_CODE_MUHENKAN] = K(0x45), [Q_KEY_CODE_META_L] = K(0x45),
    [Q_KEY_CODE_SPC] = K(0x46),
    [Q_KEY_CODE_HENKAN] = K(0x47), [Q_KEY_CODE_META_R] = K(0x47),
    [Q_KEY_CODE_KATAKANAHIRAGANA] = K(0x49),
    [Q_KEY_CODE_KP_7] = K(0x4b), [Q_KEY_CODE_KP_8] = K(0x4c),
    [Q_KEY_CODE_KP_9] = K(0x4d), [Q_KEY_CODE_KP_SUBTRACT] = K(0x4e),
    [Q_KEY_CODE_KP_4] = K(0x4f), [Q_KEY_CODE_KP_5] = K(0x50),
    [Q_KEY_CODE_KP_6] = K(0x51), [Q_KEY_CODE_KP_ADD] = K(0x52),
    [Q_KEY_CODE_KP_1] = K(0x53), [Q_KEY_CODE_KP_2] = K(0x54),
    [Q_KEY_CODE_KP_3] = K(0x55), [Q_KEY_CODE_KP_COMMA] = K(0x56),
    [Q_KEY_CODE_KP_0] = K(0x57), [Q_KEY_CODE_UP] = K(0x58),
    [Q_KEY_CODE_KP_DECIMAL] = K(0x59), [Q_KEY_CODE_KP_ENTER] = K(0x5a),
    [Q_KEY_CODE_LEFT] = K(0x5b), [Q_KEY_CODE_DOWN] = K(0x5c),
    [Q_KEY_CODE_RIGHT] = K(0x5d),
    [Q_KEY_CODE_KP_MULTIPLY] = K(0x5e), [Q_KEY_CODE_KP_DIVIDE] = K(0x5f),
    [Q_KEY_CODE_F11] = K(0x61), [Q_KEY_CODE_F12] = K(0x62),
    [Q_KEY_CODE_HELP] = K(0x63), [Q_KEY_CODE_INSERT] = K(0x64),
    [Q_KEY_CODE_HOME] = K(0x65),        /* Clear */
    [Q_KEY_CODE_PGUP] = K(0x66), [Q_KEY_CODE_PGDN] = K(0x67),
};

static void hid_update(NewsHIDState *s, int n)
{
    qemu_set_irq(s->irq[n], s->ien[n] && !fifo8_is_empty(&s->fifo[n]));
}

/* ---- keyboard ---------------------------------------------------------- */

/*
 * The 68k monitor ROM resets the interface after each key it reads. The keys
 * must come no faster than from the real keyboard, or it loses some.
 */
static void kbd_line_send(void *opaque)
{
    NewsHIDState *s = opaque;

    if (fifo8_is_empty(&s->kbd_line)) {
        return;
    }
    if (!fifo8_is_full(&s->fifo[HID_KBD])) {
        fifo8_push(&s->fifo[HID_KBD], fifo8_pop(&s->kbd_line));
        hid_update(s, HID_KBD);
    }
    timer_mod(s->kbd_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + KBD_KEY_NS);
}

static void kbd_event(DeviceState *dev, QemuConsole *src, QemuInputEvent *evt)
{
    NewsHIDState *s = NEWS_HID(dev);
    int qcode = qemu_input_linux_to_qcode(evt->key.key);
    uint8_t key;

    if (qcode <= 0 || qcode >= Q_KEY_CODE__MAX || !news_keys[qcode]) {
        return;
    }
    /* the guest repeats held keys itself */
    if (evt->key.down ? test_and_set_bit(qcode, s->down)
                      : !test_and_clear_bit(qcode, s->down)) {
        return;
    }
    key = (news_keys[qcode] - 1) | (evt->key.down ? 0 : 0x80);
    trace_news_hid_key(key);
    if (s->m68k) {
        if (!fifo8_is_full(&s->kbd_line)) {
            fifo8_push(&s->kbd_line, key);
        }
        if (!timer_pending(s->kbd_timer)) {
            kbd_line_send(s);
        }
        return;
    }
    if (!fifo8_is_full(&s->fifo[HID_KBD])) {
        fifo8_push(&s->fifo[HID_KBD], key);
    }
    hid_update(s, HID_KBD);
}

static int kbd_backlog(DeviceState *dev)
{
    NewsHIDState *s = NEWS_HID(dev);

    return fifo8_num_used(&s->fifo[HID_KBD]) + fifo8_num_used(&s->kbd_line);
}

static const QemuInputHandler kbd_handler = {
    .name = "Sony NEWS keyboard",
    .mask = INPUT_EVENT_MASK_KEY,
    .event = kbd_event,
    .backlog = kbd_backlog,
};

/* ---- mouse ------------------------------------------------------------- */

/* Put what the mouse has to tell into its next packet. */
static void mouse_packet(NewsHIDState *s)
{
    int dx = MAX(-127, MIN(127, s->dx));
    int dy = MAX(-127, MIN(127, s->dy));

    if (!s->dx && !s->dy && !s->btnq_len) {
        return;
    }
    s->dx -= dx;
    s->dy -= dy;
    /* a click is where the pointer was: motion goes first */
    if (s->btnq_len && !s->dx && !s->dy) {
        s->sent_buttons = s->btnq[0];
        memmove(s->btnq, s->btnq + 1, --s->btnq_len);
    }
    fifo8_push(&s->mouse_line, 0x80 | (dy < 0 ? 0x10 : 0) |
                               (dx < 0 ? 0x08 : 0) | s->sent_buttons);
    fifo8_push(&s->mouse_line, dx & 0x7f);
    fifo8_push(&s->mouse_line, dy & 0x7f);
    trace_news_hid_mouse(dx, dy, s->sent_buttons);
}

/*
 * NEWS-OS 5.0 hands each byte to a soft interrupt, and drops a byte that is
 * the same as one that still waits there. So the bytes must come no faster
 * than from the real mouse, or a click without motion (0x81 0 0) is lost.
 */
static void mouse_line_send(void *opaque)
{
    NewsHIDState *s = opaque;

    if (fifo8_is_empty(&s->mouse_line)) {
        mouse_packet(s);
    }
    if (fifo8_is_empty(&s->mouse_line)) {
        return;
    }
    if (!fifo8_is_full(&s->fifo[HID_MOUSE])) {
        fifo8_push(&s->fifo[HID_MOUSE], fifo8_pop(&s->mouse_line));
        hid_update(s, HID_MOUSE);
    }
    timer_mod(s->mouse_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MOUSE_BYTE_NS);
}

static void news_mouse_event(DeviceState *dev, QemuConsole *src,
                             QemuInputEvent *evt)
{
    static const uint8_t bits[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT] = 0x01,
        [INPUT_BUTTON_RIGHT] = 0x02,
        [INPUT_BUTTON_MIDDLE] = 0x04,
    };
    NewsHIDState *s = NEWS_HID(dev);

    switch (evt->type) {
    case INPUT_EVENT_KIND_REL:
        if (evt->rel.axis == INPUT_AXIS_X) {
            s->dx += evt->rel.value;
        } else if (evt->rel.axis == INPUT_AXIS_Y) {
            s->dy += evt->rel.value;
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        if (!bits[evt->btn.button]) {
            break;
        }
        if (evt->btn.down) {
            s->buttons |= bits[evt->btn.button];
        } else {
            s->buttons &= ~bits[evt->btn.button];
        }
        if (s->btnq_len < ARRAY_SIZE(s->btnq)) {
            s->btnq[s->btnq_len++] = s->buttons;
        }
        break;
    default:
        break;
    }
}

static void mouse_sync(DeviceState *dev)
{
    NewsHIDState *s = NEWS_HID(dev);

    if (!s->ien[HID_MOUSE]) {
        /* nobody listens: do not keep a jump for later */
        s->dx = s->dy = 0;
        s->btnq_len = 0;
        return;
    }
    if (!timer_pending(s->mouse_timer)) {
        mouse_line_send(s);
    }
}

static int mouse_backlog(DeviceState *dev)
{
    NewsHIDState *s = NEWS_HID(dev);

    return abs(s->dx) + abs(s->dy) + s->btnq_len +
           fifo8_num_used(&s->mouse_line) +
           fifo8_num_used(&s->fifo[HID_MOUSE]);
}

static const QemuInputHandler mouse_handler = {
    .name = "Sony NEWS mouse",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_REL,
    .event = news_mouse_event,
    .sync = mouse_sync,
    .backlog = mouse_backlog,
};

/* ---- registers --------------------------------------------------------- */

static uint8_t hid_data(NewsHIDState *s, int n)
{
    uint8_t val = fifo8_is_empty(&s->fifo[n]) ? 0 : fifo8_pop(&s->fifo[n]);

    hid_update(s, n);
    return val;
}

static uint8_t hid_status(NewsHIDState *s, int n)
{
    return (fifo8_is_empty(&s->fifo[n]) ? 0 : ST_READY) |
           (fifo8_is_full(&s->fifo[n]) ? ST_FULL : 0);
}

static void hid_clear(NewsHIDState *s, int n)
{
    fifo8_reset(&s->fifo[n]);
    hid_update(s, n);
}

static void hid_enable(NewsHIDState *s, int n, bool on)
{
    s->ien[n] = on;
    hid_update(s, n);
}

static uint64_t hid_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsHIDState *s = opaque;
    int n = addr >> 2;
    uint8_t val;

    switch (addr & 3) {
    case 0:
        val = hid_data(s, n);
        break;
    case 1:
        val = hid_status(s, n);
        break;
    default:
        val = 0xff;
        break;
    }
    trace_news_hid_read(addr, val);
    return val;
}

static void hid_write(void *opaque, hwaddr addr, uint64_t data, unsigned size)
{
    NewsHIDState *s = opaque;
    int n = addr >> 2;

    trace_news_hid_write(addr, data);
    switch (addr & 3) {
    case 2:
        hid_clear(s, n);
        break;
    case 3:
        hid_enable(s, n, data != 0);
        break;
    }
}

static uint8_t hid68k_kbd_status(NewsHIDState *s)
{
    uint8_t val = 0;
    int n;

    for (n = 0; n < HID_DEVS; n++) {
        bool ready = !fifo8_is_empty(&s->fifo[n]);

        val |= (ready ? ST68K_READY : 0) >> n;
        val |= (fifo8_is_full(&s->fifo[n]) ? ST68K_FULL : 0) >> n;
        val |= (ready ? 0 : ST68K_NOIRQ) >> n;
        val |= (s->ien[n] ? ST68K_IEN : 0) >> n;
    }
    return val;
}

static uint64_t hid68k_read(NewsHIDState *s, int n, hwaddr addr)
{
    uint8_t val = 0;            /* speed, clock and buzzer */

    if (addr == 0) {
        val = hid_data(s, n);
    } else if (addr == 1) {
        val = n == HID_KBD ? hid68k_kbd_status(s) : hid_status(s, n);
    }
    trace_news_hid_read(n * 8 + addr, val);
    return val;
}

static void hid68k_write(NewsHIDState *s, int n, hwaddr addr, uint64_t data)
{
    trace_news_hid_write(n * 8 + addr, data);
    if (addr == 2) {
        hid_enable(s, n, data != 0);
    } else if (addr == 3) {
        hid_clear(s, n);
        if (n == HID_KBD) {
            hid_clear(s, HID_MOUSE);
        }
    }
}

static uint64_t hid68k_kbd_read(void *opaque, hwaddr addr, unsigned size)
{
    return hid68k_read(opaque, HID_KBD, addr);
}

static void hid68k_kbd_write(void *opaque, hwaddr addr, uint64_t data,
                             unsigned size)
{
    hid68k_write(opaque, HID_KBD, addr, data);
}

static uint64_t hid68k_mouse_read(void *opaque, hwaddr addr, unsigned size)
{
    return hid68k_read(opaque, HID_MOUSE, addr);
}

static void hid68k_mouse_write(void *opaque, hwaddr addr, uint64_t data,
                               unsigned size)
{
    hid68k_write(opaque, HID_MOUSE, addr, data);
}

#define APBUS_REGS          0x48
#define APBUS_MOUSE         0x14
#define APBUS_TX_STATUS     0x34
#define NWS4000_TX_STATUS   0x2c

static uint64_t hid_apbus_read(void *opaque, hwaddr addr, unsigned size)
{
    NewsHIDState *s = opaque;
    int n = addr >= APBUS_MOUSE;
    hwaddr reg = (addr & ~3) - n * APBUS_MOUSE;
    uint32_t val = 0;

    if (reg == 0x0) {
        val = hid_data(s, n);
    } else if (reg == 0x4) {
        val = hid_status(s, n);
    } else if ((addr & ~3) == APBUS_TX_STATUS ||
               (addr & ~3) == NWS4000_TX_STATUS) {
        val = 1;
    }
    trace_news_hid_read(addr, val);
    return news_apbus_lane(val, addr, size);
}

static void hid_apbus_write(void *opaque, hwaddr addr, uint64_t data,
                            unsigned size)
{
    NewsHIDState *s = opaque;
    int n = addr >= APBUS_MOUSE;
    hwaddr reg = (addr & ~3) - n * APBUS_MOUSE;

    trace_news_hid_write(addr, data);
    if (reg == 0x8) {
        hid_enable(s, n, data & 1);
    } else if (reg == 0xc) {
        hid_clear(s, n);
    }
}

static const MemoryRegionOps hid_apbus_ops = {
    .read = hid_apbus_read,
    .write = hid_apbus_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static const MemoryRegionOps hid_ops = {
    .read = hid_read,
    .write = hid_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static const MemoryRegionOps hid68k_kbd_ops = {
    .read = hid68k_kbd_read,
    .write = hid68k_kbd_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static const MemoryRegionOps hid68k_mouse_ops = {
    .read = hid68k_mouse_read,
    .write = hid68k_mouse_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

static void hid_reset(DeviceState *dev)
{
    NewsHIDState *s = NEWS_HID(dev);
    int i;

    for (i = 0; i < HID_DEVS; i++) {
        fifo8_reset(&s->fifo[i]);
        s->ien[i] = false;
        hid_update(s, i);
    }
    fifo8_reset(&s->kbd_line);
    timer_del(s->kbd_timer);
    fifo8_reset(&s->mouse_line);
    timer_del(s->mouse_timer);
    s->dx = s->dy = 0;
    s->btnq_len = 0;
    s->buttons = s->sent_buttons = 0;
    bitmap_zero(s->down, Q_KEY_CODE__MAX);
}

static void hid_realize(DeviceState *dev, Error **errp)
{
    NewsHIDState *s = NEWS_HID(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    int i;

    memory_region_init_io(&s->mr[HID_KBD], OBJECT(dev),
                          s->apbus ? &hid_apbus_ops :
                          s->m68k ? &hid68k_kbd_ops : &hid_ops, s,
                          "news-hid", s->apbus ? APBUS_REGS : 8);
    sysbus_init_mmio(sbd, &s->mr[HID_KBD]);
    if (s->m68k) {
        memory_region_init_io(&s->mr[HID_MOUSE], OBJECT(dev),
                              &hid68k_mouse_ops, s, "news-hid.mouse", 8);
        sysbus_init_mmio(sbd, &s->mr[HID_MOUSE]);
    }
    for (i = 0; i < HID_DEVS; i++) {
        sysbus_init_irq(sbd, &s->irq[i]);
        fifo8_create(&s->fifo[i], HID_FIFO);
    }
    fifo8_create(&s->kbd_line, KBD_LINE);
    s->kbd_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, kbd_line_send, s);
    fifo8_create(&s->mouse_line, MOUSE_PACKET);
    s->mouse_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mouse_line_send, s);
    s->input[HID_KBD] = qemu_input_handler_register(dev, &kbd_handler);
    s->input[HID_MOUSE] = qemu_input_handler_register(dev, &mouse_handler);
}

static bool vmstate_hid_line_needed(void *opaque)
{
    return NEWS_HID(opaque)->m68k;
}

static const VMStateDescription vmstate_hid_line = {
    .name = TYPE_NEWS_HID "/kbd-line",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vmstate_hid_line_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO8(kbd_line, NewsHIDState),
        VMSTATE_TIMER_PTR(kbd_timer, NewsHIDState),
        VMSTATE_END_OF_LIST()
    }
};

static bool vmstate_hid_mouse_line_needed(void *opaque)
{
    NewsHIDState *s = opaque;

    return timer_pending(s->mouse_timer) || !fifo8_is_empty(&s->mouse_line);
}

static const VMStateDescription vmstate_hid_mouse_line = {
    .name = TYPE_NEWS_HID "/mouse-line",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vmstate_hid_mouse_line_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO8(mouse_line, NewsHIDState),
        VMSTATE_TIMER_PTR(mouse_timer, NewsHIDState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_hid = {
    .name = TYPE_NEWS_HID,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_FIFO8(fifo[0], NewsHIDState),
        VMSTATE_FIFO8(fifo[1], NewsHIDState),
        VMSTATE_BOOL_ARRAY(ien, NewsHIDState, HID_DEVS),
        VMSTATE_UINT8(buttons, NewsHIDState),
        VMSTATE_UINT8(sent_buttons, NewsHIDState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_hid_line,
        &vmstate_hid_mouse_line,
        NULL
    }
};

static const Property hid_properties[] = {
    DEFINE_PROP_BOOL("m68k", NewsHIDState, m68k, false),
    DEFINE_PROP_BOOL("apbus", NewsHIDState, apbus, false),
};

static void hid_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_props(dc, hid_properties);
    dc->realize = hid_realize;
    dc->vmsd = &vmstate_hid;
    dc->user_creatable = false;
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
    device_class_set_legacy_reset(dc, hid_reset);
}

static const TypeInfo hid_info = {
    .name = TYPE_NEWS_HID,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NewsHIDState),
    .class_init = hid_class_init,
};

static void hid_register_types(void)
{
    type_register_static(&hid_info);
}

type_init(hid_register_types)
