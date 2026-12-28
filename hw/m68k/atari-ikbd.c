/*
 * Atari keyboard: the two MC6850 ACIAs and the IKBD behind the first one
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * The IKBD (an HD6301 with its own ROM) is done at the level of its
 * protocol, after Atari's "Intelligent Keyboard (ikbd) Protocol" and
 * Hatari's ikbd.c (GPLv2+): key codes, the relative, absolute and key
 * code mouse modes, joystick commands (no joystick moves), the clock
 * and the status inquiries.
 *
 *   0xfffc00  keyboard ACIA: status (read), control (write)
 *   0xfffc02  keyboard ACIA: receive data (read), transmit data (write)
 *   0xfffc04  MIDI ACIA status / control (nothing is connected)
 *   0xfffc06  MIDI ACIA data
 *
 * The ACIAs are on the upper data byte: the registers are at the even
 * addresses, the odd bytes give a bus error.
 *
 * The IKBD sends at 7812.5 baud, a byte each 1.28 ms. It waits until
 * the CPU has read the last byte before it sends the next one, so the
 * ACIA never overruns.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/fifo8.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/m68k/atari.h"
#include "migration/vmstate.h"
#include "system/rtc.h"
#include "ui/input.h"
#include "standard-headers/linux/input.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(AtariIKBDState, ATARI_IKBD)

#define IKBD_BIT_NS     128000      /* 7812.5 baud */
#define IKBD_BYTE_NS    (10 * IKBD_BIT_NS)
#define IKBD_RESET_NS   50000000

#define SR_RDRF         0x01
#define SR_TDRE         0x02
#define SR_OVRN         0x20
#define SR_IRQ          0x80

#define CR_RIE          0x80

#define FIFO_SIZE       256

enum { MOUSE_REL, MOUSE_ABS, MOUSE_KEYS, MOUSE_OFF };

/* a button change, or a move while one waits (seamless mouse) */
typedef struct SeamlessEvent {
    int64_t t;                  /* when it came, virtual clock */
    int ax, ay;                 /* the host pointer, 0 to ABS_MAX */
    uint8_t buttons;
    bool button;
} SeamlessEvent;

#define SL_QLEN         64

typedef struct Seamless {
    bool active;                /* the absolute handler takes the mouse */
    bool lost;                  /* no GEM pointer since lost_ns */
    int64_t lost_ns;
    bool stale;                 /* the pointer did not follow */
    int stale_x, stale_y;
    int64_t stale_ns;
    QemuConsole *con;           /* the console GEM runs on */
    bool have;                  /* where the host pointer is is known */
    int ax, ay;                 /* ... there, 0 to ABS_MAX */
    uint8_t buttons;            /* the host's buttons */
    bool frame;                 /* the last event came since the sync */
    SeamlessEvent q[SL_QLEN];
    int qh, qn;
    int64_t lag;                /* the queue runs this late */
    int64_t lag_end;            /* ... until it ran empty then */
    int gx, gy;                 /* the goal while the queue waits */
    int tx, ty;                 /* the goal, guest pixels */
    bool sent;                  /* a packet of sx, sy went from fx, fy */
    int sx, sy, fx, fy;
    int gain_x, gain_y;         /* pixels for 16 counts */
    int steps, dead;
    bool settled_x, settled_y;
} Seamless;

struct AtariIKBDState {
    SysBusDevice parent_obj;

    MemoryRegion mr;
    qemu_irq irq;
    QEMUTimer *rx_timer;        /* the next IKBD byte to the ACIA */
    QEMUTimer *tx_timer;        /* the frame in the TSR is sent */
    QEMUTimer *cut_timer;       /* the IKBD has sampled a cut frame */
    QemuInputHandlerState *input;

    /* keyboard ACIA */
    uint8_t cr, sr, rdr, tdr;
    int64_t last_rx;
    /* the transmit shift register: the frame now on the line */
    bool tsr_full, tsr_lost;
    uint8_t tsr;
    int64_t tx_start;
    /*
     * A master reset cut the frame on the line. The IKBD samples it to
     * the end anyway, with the next frame if one starts meanwhile.
     */
    bool cut, next_on;
    uint8_t cut_byte, next_byte;
    int64_t cut_start, cut_at, next_start;
    /* MIDI ACIA */
    uint8_t midi_cr;

    /* IKBD */
    Fifo8 out;
    uint8_t cmd[8];
    int cmd_len, cmd_need;
    int mem_load;               /* bytes of a memory load still to come */
    bool paused;
    bool resetting;
    uint8_t mouse_mode;
    uint8_t button_action;
    bool y_bottom;
    uint8_t thr_x, thr_y, scale_x, scale_y;
    uint8_t key_dx, key_dy;
    uint16_t abs_x, abs_y, abs_max_x, abs_max_y;
    uint8_t abs_buttons_seen;
    bool joy_off;
    uint8_t joy_mode;
    int mouse_dx, mouse_dy;     /* moves not sent yet */
    uint8_t buttons;            /* bit 1 left, bit 0 right */
    uint8_t buttons_sent;
    int64_t clock_offset;       /* seconds, guest clock - host clock */
    int64_t read_ns;            /* the CPU read the last byte then */

    /* seamless mouse, atari_ikbd_set_seamless() */
    AtariGemPointerFn gem_pointer;
    void *gem_opaque;
    QemuInputHandlerState *abs_input;
    QEMUTimer *sl_timer;
    Seamless sl;
};

/* Linux key codes to IKBD scan codes */
static const uint8_t ikbd_keys[KEY_MAX + 1] = {
    [KEY_ESC] = 0x01, [KEY_1] = 0x02, [KEY_2] = 0x03, [KEY_3] = 0x04,
    [KEY_4] = 0x05, [KEY_5] = 0x06, [KEY_6] = 0x07, [KEY_7] = 0x08,
    [KEY_8] = 0x09, [KEY_9] = 0x0a, [KEY_0] = 0x0b, [KEY_MINUS] = 0x0c,
    [KEY_EQUAL] = 0x0d, [KEY_BACKSPACE] = 0x0e, [KEY_TAB] = 0x0f,
    [KEY_Q] = 0x10, [KEY_W] = 0x11, [KEY_E] = 0x12, [KEY_R] = 0x13,
    [KEY_T] = 0x14, [KEY_Y] = 0x15, [KEY_U] = 0x16, [KEY_I] = 0x17,
    [KEY_O] = 0x18, [KEY_P] = 0x19, [KEY_LEFTBRACE] = 0x1a,
    [KEY_RIGHTBRACE] = 0x1b, [KEY_ENTER] = 0x1c, [KEY_LEFTCTRL] = 0x1d,
    [KEY_RIGHTCTRL] = 0x1d, [KEY_A] = 0x1e, [KEY_S] = 0x1f, [KEY_D] = 0x20,
    [KEY_F] = 0x21, [KEY_G] = 0x22, [KEY_H] = 0x23, [KEY_J] = 0x24,
    [KEY_K] = 0x25, [KEY_L] = 0x26, [KEY_SEMICOLON] = 0x27,
    [KEY_APOSTROPHE] = 0x28, [KEY_GRAVE] = 0x29, [KEY_LEFTSHIFT] = 0x2a,
    [KEY_BACKSLASH] = 0x2b, [KEY_Z] = 0x2c, [KEY_X] = 0x2d, [KEY_C] = 0x2e,
    [KEY_V] = 0x2f, [KEY_B] = 0x30, [KEY_N] = 0x31, [KEY_M] = 0x32,
    [KEY_COMMA] = 0x33, [KEY_DOT] = 0x34, [KEY_SLASH] = 0x35,
    [KEY_RIGHTSHIFT] = 0x36, [KEY_LEFTALT] = 0x38, [KEY_RIGHTALT] = 0x38,
    [KEY_SPACE] = 0x39, [KEY_CAPSLOCK] = 0x3a,
    [KEY_F1] = 0x3b, [KEY_F2] = 0x3c, [KEY_F3] = 0x3d, [KEY_F4] = 0x3e,
    [KEY_F5] = 0x3f, [KEY_F6] = 0x40, [KEY_F7] = 0x41, [KEY_F8] = 0x42,
    [KEY_F9] = 0x43, [KEY_F10] = 0x44,
    [KEY_HOME] = 0x47, [KEY_UP] = 0x48, [KEY_KPMINUS] = 0x4a,
    [KEY_LEFT] = 0x4b, [KEY_RIGHT] = 0x4d, [KEY_KPPLUS] = 0x4e,
    [KEY_DOWN] = 0x50, [KEY_INSERT] = 0x52, [KEY_DELETE] = 0x53,
    [KEY_102ND] = 0x60, [KEY_UNDO] = 0x61, [KEY_F12] = 0x61,
    [KEY_HELP] = 0x62, [KEY_F11] = 0x62,
    [KEY_PAGEUP] = 0x63, [KEY_PAGEDOWN] = 0x64, [KEY_NUMLOCK] = 0x64,
    [KEY_KPLEFTPAREN] = 0x63, [KEY_KPRIGHTPAREN] = 0x64,
    [KEY_KPSLASH] = 0x65, [KEY_KPASTERISK] = 0x66,
    [KEY_KP7] = 0x67, [KEY_KP8] = 0x68, [KEY_KP9] = 0x69,
    [KEY_KP4] = 0x6a, [KEY_KP5] = 0x6b, [KEY_KP6] = 0x6c,
    [KEY_KP1] = 0x6d, [KEY_KP2] = 0x6e, [KEY_KP3] = 0x6f,
    [KEY_KP0] = 0x70, [KEY_KPDOT] = 0x71, [KEY_KPENTER] = 0x72,
};

/* ---- ACIA ---- */

static void acia_update(AtariIKBDState *s)
{
    bool irq = false;

    if ((s->cr & CR_RIE) && (s->sr & (SR_RDRF | SR_OVRN))) {
        irq = true;
    }
    if ((s->cr & 0x60) == 0x20 && (s->sr & SR_TDRE)) {
        irq = true;
    }
    if (irq) {
        s->sr |= SR_IRQ;
    } else {
        s->sr &= ~SR_IRQ;
    }
    qemu_set_irq(s->irq, irq);
}

static void ikbd_schedule_rx(AtariIKBDState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (fifo8_is_empty(&s->out) || (s->sr & SR_RDRF) ||
        timer_pending(s->rx_timer)) {
        return;
    }
    timer_mod(s->rx_timer, MAX(now, s->last_rx + IKBD_BYTE_NS));
}

static void ikbd_mouse_flush(AtariIKBDState *s);

static void ikbd_rx_cb(void *opaque)
{
    AtariIKBDState *s = opaque;

    if (fifo8_is_empty(&s->out) || (s->sr & SR_RDRF)) {
        return;
    }
    s->rdr = fifo8_pop(&s->out);
    s->sr |= SR_RDRF;
    s->last_rx = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    acia_update(s);
    if (fifo8_is_empty(&s->out)) {
        ikbd_mouse_flush(s);
    }
}

/* ---- IKBD output ---- */

static bool ikbd_put(AtariIKBDState *s, const uint8_t *buf, int len)
{
    if (s->resetting || fifo8_num_free(&s->out) < len) {
        return false;
    }
    fifo8_push_all(&s->out, buf, len);
    ikbd_schedule_rx(s);
    return true;
}

static void ikbd_put1(AtariIKBDState *s, uint8_t b)
{
    ikbd_put(s, &b, 1);
}

static bool ikbd_sending(AtariIKBDState *s)
{
    return !s->paused && !s->resetting;
}

/* send the mouse moves and buttons that are waiting, in the current mode */
static void ikbd_mouse_flush(AtariIKBDState *s)
{
    if (!ikbd_sending(s)) {
        return;
    }
    switch (s->mouse_mode) {
    case MOUSE_REL:
        for (;;) {
            int dx = s->mouse_dx, dy = s->mouse_dy;
            bool moved = abs(dx) >= MAX(s->thr_x, 1) ||
                         abs(dy) >= MAX(s->thr_y, 1);
            uint8_t pkt[3];

            if (!moved && s->buttons == s->buttons_sent) {
                break;
            }
            if (fifo8_num_used(&s->out) > 6) {
                break;      /* the rest goes when the queue empties */
            }
            dx = MIN(MAX(dx, -127), 127);
            dy = MIN(MAX(dy, -127), 127);
            pkt[0] = 0xf8 | s->buttons;
            pkt[1] = dx;
            pkt[2] = s->y_bottom ? -dy : dy;
            if (!ikbd_put(s, pkt, 3)) {
                break;
            }
            s->mouse_dx -= dx;
            s->mouse_dy -= dy;
            s->buttons_sent = s->buttons;
        }
        break;
    case MOUSE_ABS: {
        int x = s->abs_x + s->mouse_dx / MAX(s->scale_x, 1);
        int y = s->abs_y + s->mouse_dy / MAX(s->scale_y, 1);

        s->mouse_dx %= MAX(s->scale_x, 1);
        s->mouse_dy %= MAX(s->scale_y, 1);
        s->abs_x = MIN(MAX(x, 0), s->abs_max_x);
        s->abs_y = MIN(MAX(y, 0), s->abs_max_y);
        /* buttons as keys, with action bit 2 */
        if ((s->button_action & 4) && s->buttons != s->buttons_sent) {
            uint8_t ch = s->buttons ^ s->buttons_sent;

            if (ch & 2) {
                ikbd_put1(s, (s->buttons & 2) ? 0x74 : 0xf4);
            }
            if (ch & 1) {
                ikbd_put1(s, (s->buttons & 1) ? 0x75 : 0xf5);
            }
            s->buttons_sent = s->buttons;
        }
        break;
    }
    case MOUSE_KEYS:
        while (fifo8_num_used(&s->out) < 8) {
            uint8_t k = 0;

            if (s->mouse_dx <= -MAX(s->key_dx, 1)) {
                k = 0x4b;
                s->mouse_dx += MAX(s->key_dx, 1);
            } else if (s->mouse_dx >= MAX(s->key_dx, 1)) {
                k = 0x4d;
                s->mouse_dx -= MAX(s->key_dx, 1);
            } else if (s->mouse_dy <= -MAX(s->key_dy, 1)) {
                k = 0x48;
                s->mouse_dy += MAX(s->key_dy, 1);
            } else if (s->mouse_dy >= MAX(s->key_dy, 1)) {
                k = 0x50;
                s->mouse_dy -= MAX(s->key_dy, 1);
            } else {
                break;
            }
            ikbd_put1(s, k);
            ikbd_put1(s, k | 0x80);
        }
        if (s->buttons != s->buttons_sent) {
            uint8_t ch = s->buttons ^ s->buttons_sent;

            if (ch & 2) {
                ikbd_put1(s, (s->buttons & 2) ? 0x74 : 0xf4);
            }
            if (ch & 1) {
                ikbd_put1(s, (s->buttons & 1) ? 0x75 : 0xf5);
            }
            s->buttons_sent = s->buttons;
        }
        break;
    default:
        s->mouse_dx = s->mouse_dy = 0;
        s->buttons_sent = s->buttons;
        break;
    }
}

/* ---- clock ---- */

static uint8_t to_bcd(int v)
{
    return ((v / 10) << 4) | (v % 10);
}

static int from_bcd(uint8_t v)
{
    return (v >> 4) * 10 + (v & 15);
}

static void ikbd_clock_get(AtariIKBDState *s, uint8_t *out)
{
    struct tm tm;
    time_t t = (time_t)(qemu_clock_get_ns(QEMU_CLOCK_HOST) /
                        NANOSECONDS_PER_SECOND) + s->clock_offset;

    localtime_r(&t, &tm);
    out[0] = to_bcd(tm.tm_year % 100);
    out[1] = to_bcd(tm.tm_mon + 1);
    out[2] = to_bcd(tm.tm_mday);
    out[3] = to_bcd(tm.tm_hour);
    out[4] = to_bcd(tm.tm_min);
    out[5] = to_bcd(tm.tm_sec);
}

static void ikbd_clock_set(AtariIKBDState *s, const uint8_t *in)
{
    struct tm tm = { 0 };
    time_t host = qemu_clock_get_ns(QEMU_CLOCK_HOST) / NANOSECONDS_PER_SECOND;
    int year = from_bcd(in[0]);

    tm.tm_year = year < 70 ? year + 100 : year;
    tm.tm_mon = from_bcd(in[1]) - 1;
    tm.tm_mday = from_bcd(in[2]);
    tm.tm_hour = from_bcd(in[3]);
    tm.tm_min = from_bcd(in[4]);
    tm.tm_sec = from_bcd(in[5]);
    tm.tm_isdst = -1;
    s->clock_offset = (int64_t)mktime(&tm) - host;
}

/* ---- IKBD commands ---- */

static void ikbd_defaults(AtariIKBDState *s)
{
    s->paused = false;
    s->mouse_mode = MOUSE_REL;
    s->button_action = 0;
    s->y_bottom = false;
    s->thr_x = s->thr_y = 1;
    s->scale_x = s->scale_y = 1;
    s->key_dx = s->key_dy = 1;
    s->abs_x = s->abs_y = 0;
    s->abs_max_x = s->abs_max_y = 0;
    s->joy_off = false;
    s->joy_mode = 0x14;
    s->mouse_dx = s->mouse_dy = 0;
    s->buttons_sent = s->buttons;
    s->mem_load = 0;
}

static int ikbd_param_count(uint8_t c)
{
    switch (c) {
    case 0x07: case 0x17: case 0x80:
        return 1;
    case 0x0a: case 0x0b: case 0x0c: case 0x21: case 0x22:
        return 2;
    case 0x20:
        return 3;
    case 0x09:
        return 4;
    case 0x0e:
        return 5;
    case 0x19: case 0x1b:
        return 6;
    }
    return 0;
}

static void ikbd_status(AtariIKBDState *s, uint8_t c)
{
    uint8_t r[8] = { 0xf6 };

    switch (c & 0x7f) {
    case 0x08: case 0x09: case 0x0a:
        switch (s->mouse_mode) {
        case MOUSE_ABS:
            r[1] = 0x09;
            r[2] = s->abs_max_x >> 8;
            r[3] = s->abs_max_x;
            r[4] = s->abs_max_y >> 8;
            r[5] = s->abs_max_y;
            break;
        case MOUSE_KEYS:
            r[1] = 0x0a;
            r[2] = s->key_dx;
            r[3] = s->key_dy;
            break;
        default:
            r[1] = 0x08;
            break;
        }
        break;
    case 0x07:
        r[1] = 0x07;
        r[2] = s->button_action;
        break;
    case 0x0b:
        r[1] = 0x0b;
        r[2] = s->thr_x;
        r[3] = s->thr_y;
        break;
    case 0x0c:
        r[1] = 0x0c;
        r[2] = s->scale_x;
        r[3] = s->scale_y;
        break;
    case 0x0f: case 0x10:
        r[1] = s->y_bottom ? 0x0f : 0x10;
        break;
    case 0x12:
        r[1] = s->mouse_mode == MOUSE_OFF ? 0x12 : 0x00;
        break;
    case 0x14: case 0x15: case 0x19:
        r[1] = s->joy_mode;
        break;
    case 0x1a:
        r[1] = s->joy_off ? 0x1a : 0x00;
        break;
    default:
        return;
    }
    ikbd_put(s, r, 8);
}

static void ikbd_command(AtariIKBDState *s)
{
    uint8_t *c = s->cmd;
    uint8_t r[8];

    switch (c[0]) {
    case 0x80:
        if (c[1] == 0x01) {
            /* reset: the self test takes a while, then 0xf1 */
            fifo8_reset(&s->out);
            ikbd_defaults(s);
            s->resetting = true;
            timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      IKBD_RESET_NS);
        }
        break;
    case 0x07:
        s->button_action = c[1];
        break;
    case 0x08:
        s->mouse_mode = MOUSE_REL;
        s->paused = false;
        break;
    case 0x09:
        s->mouse_mode = MOUSE_ABS;
        s->abs_max_x = (c[1] << 8) | c[2];
        s->abs_max_y = (c[3] << 8) | c[4];
        s->paused = false;
        break;
    case 0x0a:
        s->mouse_mode = MOUSE_KEYS;
        s->key_dx = c[1];
        s->key_dy = c[2];
        s->paused = false;
        break;
    case 0x0b:
        s->thr_x = c[1];
        s->thr_y = c[2];
        break;
    case 0x0c:
        s->scale_x = c[1];
        s->scale_y = c[2];
        break;
    case 0x0d:
        ikbd_mouse_flush(s);
        r[0] = 0xf7;
        r[1] = 0;
        if (s->buttons & 2) {
            r[1] |= 0x04;
        } else if (s->abs_buttons_seen & 2) {
            r[1] |= 0x08;
        }
        if (s->buttons & 1) {
            r[1] |= 0x01;
        } else if (s->abs_buttons_seen & 1) {
            r[1] |= 0x02;
        }
        s->abs_buttons_seen = s->buttons;
        r[2] = s->abs_x >> 8;
        r[3] = s->abs_x;
        r[4] = s->abs_y >> 8;
        r[5] = s->abs_y;
        ikbd_put(s, r, 6);
        break;
    case 0x0e:
        s->abs_x = (c[2] << 8) | c[3];
        s->abs_y = (c[4] << 8) | c[5];
        break;
    case 0x0f:
        s->y_bottom = true;
        break;
    case 0x10:
        s->y_bottom = false;
        break;
    case 0x11:
        s->paused = false;
        ikbd_mouse_flush(s);
        break;
    case 0x12:
        s->mouse_mode = MOUSE_OFF;
        break;
    case 0x13:
        s->paused = true;
        break;
    case 0x14:
    case 0x15:
        s->joy_mode = c[0];
        s->joy_off = false;
        s->paused = false;
        break;
    case 0x16:
        r[0] = 0xfd;
        r[1] = 0;
        r[2] = 0;
        ikbd_put(s, r, 3);
        break;
    case 0x17:
    case 0x18:
    case 0x19:
        s->joy_mode = c[0];
        s->joy_off = false;
        break;
    case 0x1a:
        s->joy_off = true;
        break;
    case 0x1b:
        ikbd_clock_set(s, &c[1]);
        break;
    case 0x1c:
        r[0] = 0xfc;
        ikbd_clock_get(s, &r[1]);
        ikbd_put(s, r, 7);
        break;
    case 0x20:
        s->mem_load = c[3];
        break;
    case 0x21:
        r[0] = 0xf6;
        r[1] = 0x20;
        memset(&r[2], 0, 6);
        ikbd_put(s, r, 8);
        break;
    case 0x22:
        qemu_log_mask(LOG_UNIMP, "atari-ikbd: execute at 0x%02x%02x\n",
                      c[1], c[2]);
        break;
    default:
        if (c[0] >= 0x87 && c[0] <= 0x9a) {
            ikbd_status(s, c[0]);
        } else {
            qemu_log_mask(LOG_UNIMP, "atari-ikbd: command 0x%02x\n", c[0]);
        }
        break;
    }
}

static void ikbd_receive(AtariIKBDState *s, uint8_t b)
{
    if (s->mem_load) {
        s->mem_load--;
        return;
    }
    if (s->cmd_len == 0) {
        s->cmd_need = 1 + ikbd_param_count(b);
    }
    s->cmd[s->cmd_len++] = b;
    if (s->cmd_len >= s->cmd_need) {
        ikbd_command(s);
        s->cmd_len = 0;
    }
}

/* move the TDR to the TSR: its frame starts on the line */
static void acia_tx_load(AtariIKBDState *s, int64_t now)
{
    s->tsr = s->tdr;
    s->tsr_full = true;
    s->tsr_lost = false;
    s->tx_start = now;
    s->sr |= SR_TDRE;
    if (s->cut && now < s->cut_start + IKBD_BIT_NS * 19 / 2) {
        /* the IKBD still samples the cut frame: this one runs into it */
        s->next_on = true;
        s->next_byte = s->tsr;
        s->next_start = now;
        s->tsr_lost = true;
    }
    timer_mod(s->tx_timer, now + IKBD_BYTE_NS);
}

static void ikbd_tx_cb(void *opaque)
{
    AtariIKBDState *s = opaque;

    s->tsr_full = false;
    if (!s->tsr_lost) {
        ikbd_receive(s, s->tsr);
    }
    if (!(s->sr & SR_TDRE)) {
        acia_tx_load(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
    acia_update(s);
}

/* bit k of a frame: 0 the start bit, 1 to 8 the data, then stop and idle */
static int frame_bit(uint8_t b, int64_t k)
{
    return k == 0 ? 0 : k <= 8 ? (b >> (k - 1)) & 1 : 1;
}

static int ikbd_line_at(AtariIKBDState *s, int64_t t)
{
    if (t < s->cut_at) {
        return frame_bit(s->cut_byte, (t - s->cut_start) / IKBD_BIT_NS);
    }
    if (s->next_on && t >= s->next_start) {
        return frame_bit(s->next_byte, (t - s->next_start) / IKBD_BIT_NS);
    }
    return 1;
}

/*
 * The IKBD has sampled the frame that a master reset cut: the data bits in
 * the middle of each bit time, whatever the line carried then. The ASV boot
 * loader resets the ACIA while its IKBD reset command is on the line, so the
 * IKBD gets a broken command and sends no 0xf1, as on Hatari. A frame with
 * no stop bit is a framing error, and the IKBD drops it.
 */
static void ikbd_cut_cb(void *opaque)
{
    AtariIKBDState *s = opaque;
    uint8_t v = 0;

    for (int i = 0; i < 8; i++) {
        v |= ikbd_line_at(s, s->cut_start + (2 * i + 3) * IKBD_BIT_NS / 2) << i;
    }
    s->cut = false;
    if (ikbd_line_at(s, s->cut_start + 19 * IKBD_BIT_NS / 2)) {
        ikbd_receive(s, v);
    }
}

/* the self test of a reset is over, or the next byte may go */
static void ikbd_rx_timer(void *opaque)
{
    AtariIKBDState *s = opaque;

    if (s->resetting) {
        s->resetting = false;
        s->last_rx = 0;
        ikbd_put1(s, 0xf1);
        return;
    }
    ikbd_rx_cb(s);
}

/* ---- host input ---- */

static void ikbd_input_event(DeviceState *dev, QemuConsole *src,
                             QemuInputEvent *evt)
{
    AtariIKBDState *s = ATARI_IKBD(dev);
    unsigned int k;
    uint8_t b;

    switch (evt->type) {
    case INPUT_EVENT_KIND_KEY:
        k = evt->key.key;
        if (k > KEY_MAX || !ikbd_keys[k] || !ikbd_sending(s)) {
            return;
        }
        ikbd_put1(s, ikbd_keys[k] | (evt->key.down ? 0 : 0x80));
        break;
    case INPUT_EVENT_KIND_BTN:
        switch (evt->btn.button) {
        case INPUT_BUTTON_LEFT:
            b = 2;
            break;
        case INPUT_BUTTON_RIGHT:
            b = 1;
            break;
        default:
            return;
        }
        if (evt->btn.down) {
            s->buttons |= b;
            s->abs_buttons_seen |= b;
        } else {
            s->buttons &= ~b;
        }
        break;
    case INPUT_EVENT_KIND_REL:
        if (evt->rel.axis == INPUT_AXIS_X) {
            s->mouse_dx += evt->rel.value;
        } else if (evt->rel.axis == INPUT_AXIS_Y) {
            s->mouse_dy += evt->rel.value;
        }
        break;
    default:
        break;
    }
}

static void ikbd_input_sync(DeviceState *dev)
{
    ikbd_mouse_flush(ATARI_IKBD(dev));
}

/* the Atari keyboard has no End or Print Screen key, for example */
static bool ikbd_has_key(DeviceState *dev, unsigned int lnx)
{
    return lnx <= KEY_MAX && ikbd_keys[lnx];
}

static const QemuInputHandler ikbd_input_handler = {
    .name  = "Atari IKBD",
    .mask  = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN |
             INPUT_EVENT_MASK_REL,
    .event = ikbd_input_event,
    .sync  = ikbd_input_sync,
    .has_key = ikbd_has_key,
};

/*
 * ---- seamless mouse ----
 *
 * The machine's seamless=on: while TOS runs GEM, the host pointer is an
 * absolute position, so the UI does not grab the mouse and the pointer
 * moves in and out of the window. GEM takes only relative packets, so
 * these go until TOS's pointer (Line-A GCURX/GCURY, from the machine) is
 * where the host pointer is. The packets learn how far a count moves the
 * pointer, so a mouse accelerator does not throw them off. A button
 * change waits until the pointer is there, and the changes after it keep
 * their spacing, so GEM sees a click where it was made, and double
 * clicks and drags as they were made.
 *
 * Without a GEM pointer (before the desktop, games, MiNT without TOS's
 * VDI, Unix), or when the pointer does not follow the packets (a program
 * with a mouse handler of its own), the absolute handler steps back and
 * the mouse is relative again.
 */

#define SL_TICK_NS      (10 * SCALE_MS)
#define SL_IDLE_NS      (100 * SCALE_MS)
#define SL_SETTLE_NS    (3 * SCALE_MS)      /* TOS takes a packet in this */
#define SL_LOST_NS      (2 * NANOSECONDS_PER_SECOND)
#define SL_STALE_NS     NANOSECONDS_PER_SECOND
#define SL_WAIT_NS      (500 * SCALE_MS)    /* a button waits at most */
#define SL_GAP_NS       (20 * SCALE_MS)     /* moves closer in time are one */
#define SL_KEEP_NS      (300 * SCALE_MS)    /* the lag holds for a next click */
#define SL_STEPS        64
#define SL_DEAD         4

static void ikbd_rel_packet(AtariIKBDState *s, int dx, int dy)
{
    uint8_t pkt[3] = { 0xf8 | s->buttons, dx, s->y_bottom ? -dy : dy };

    if (ikbd_put(s, pkt, 3)) {
        s->buttons_sent = s->buttons;
    }
}

static void sl_goal_reset(Seamless *sl)
{
    sl->sent = false;
    sl->steps = 0;
    sl->settled_x = sl->settled_y = false;
}

static void sl_reset(Seamless *sl)
{
    sl->qn = 0;
    sl->lag = 0;
    sl->frame = false;
    sl->have = false;
    sl->tx = sl->ty = -1;
    sl->gain_x = sl->gain_y = 16;
    sl->dead = 0;
    sl_goal_reset(sl);
}

static void sl_set_active(AtariIKBDState *s, bool on, const char *why)
{
    Seamless *sl = &s->sl;

    if (sl->active == on) {
        return;
    }
    trace_atari_ikbd_seamless(on, why);
    if (!on && sl->qn) {
        /* buttons still waiting go as they are now */
        s->buttons = sl->buttons;
        ikbd_mouse_flush(s);
    }
    sl->active = on;
    sl_reset(sl);
    if (on) {
        qemu_input_handler_activate(s->abs_input);
    } else {
        qemu_input_handler_deactivate(s->abs_input);
    }
}

/* an absolute axis value to a pixel of a screen @size pixels wide */
static int sl_px(int v, int size)
{
    int64_t px = ((int64_t)v * (size - 1) + INPUT_EVENT_ABS_MAX / 2) /
                 INPUT_EVENT_ABS_MAX;

    return MIN(MAX(px, 0), size - 1);
}

/* counts for @err pixels at @gain pixels a 16 counts, at least one */
static int sl_counts(int err, int gain)
{
    int c;

    if (!err) {
        return 0;
    }
    c = (abs(err) * 16 + gain / 2) / gain;
    c = MIN(MAX(c, 1), 127);
    return err < 0 ? -c : c;
}

/* what a packet of @sent counts did: @moved pixels */
static void sl_learn(int *gain, int sent, int moved)
{
    if (!sent) {
        return;
    }
    if (!moved) {
        *gain = MAX(*gain / 2, 4);      /* send more next time */
    } else if ((moved < 0) == (sent < 0)) {
        *gain = MIN(MAX(moved * 16 / sent, 4), 256);
    }
}

/* the button change at the head of the queue goes to TOS now */
static void sl_button(AtariIKBDState *s, int64_t now)
{
    Seamless *sl = &s->sl;
    SeamlessEvent *e = &sl->q[sl->qh];

    s->buttons = e->buttons;
    ikbd_rel_packet(s, 0, 0);
    sl->lag = now - e->t;
    trace_atari_ikbd_seamless_button(e->buttons, sl->tx, sl->ty,
                                     sl->lag / SCALE_MS);
    sl->gx = e->ax;
    sl->gy = e->ay;
    sl->qh = (sl->qh + 1) % SL_QLEN;
    if (!--sl->qn) {
        sl->lag_end = now;
    }
}

static void sl_tick(AtariIKBDState *s)
{
    Seamless *sl = &s->sl;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    QemuConsole *con = NULL;
    QemuCursorState cs;
    SeamlessEvent *e = NULL;
    bool answered = false;
    int cx, cy, tx, ty, ex, ey, w, h;

    if (s->mouse_mode != MOUSE_REL) {
        sl->stale = false;
        sl_set_active(s, false, "the mouse is not in relative mode");
        return;
    }
    if (!s->gem_pointer(s->gem_opaque, &con, &cs) || !cs.exact ||
        cs.w <= 0 || cs.h <= 0 || !con) {
        if (!sl->lost) {
            sl->lost = true;
            sl->lost_ns = now;
        }
        sl->stale = false;
        if (now - sl->lost_ns >= SL_LOST_NS) {
            sl_set_active(s, false, "no GEM pointer");
        }
        return;
    }
    sl->lost = false;
    cx = cs.x / cs.w;
    cy = cs.y / cs.h;
    if (sl->stale) {
        /* relative again until something moves the pointer */
        if ((cx == sl->stale_x && cy == sl->stale_y) ||
            now - sl->stale_ns < SL_STALE_NS) {
            return;
        }
        sl->stale = false;
    }
    if (!sl->active) {
        sl_set_active(s, true, "GEM pointer");
    }
    sl->con = con;
    /* wait until TOS has taken the last packet */
    if (!ikbd_sending(s) || !fifo8_is_empty(&s->out) || (s->sr & SR_RDRF) ||
        now - s->read_ns < SL_SETTLE_NS) {
        return;
    }

    if (sl->sent) {
        int mx = cx - sl->fx, my = cy - sl->fy;

        sl->sent = false;
        answered = true;
        sl_learn(&sl->gain_x, sl->sx, mx);
        sl_learn(&sl->gain_y, sl->sy, my);
        sl->dead = mx || my ? 0 : sl->dead + 1;
        if (sl->dead >= SL_DEAD) {
            /* the pointer does not follow: a mouse handler of its own */
            sl_set_active(s, false, "the pointer does not follow");
            sl->stale = true;
            sl->stale_x = cx;
            sl->stale_y = cy;
            sl->stale_ns = now;
            return;
        }
    }

    /* the goal: the host pointer, or where the next button change was */
    while (sl->qn) {
        e = &sl->q[sl->qh];
        if (now < e->t + sl->lag) {
            e = NULL;           /* not yet: stay where the last one was */
            break;
        }
        if (e->button) {
            break;
        }
        sl->gx = e->ax;
        sl->gy = e->ay;
        sl->qh = (sl->qh + 1) % SL_QLEN;
        if (!--sl->qn) {
            sl->lag_end = now;
        }
        e = NULL;
    }
    if (!sl->have) {
        return;
    }
    if (!sl->qn) {
        sl->gx = sl->ax;
        sl->gy = sl->ay;
    }
    w = qemu_console_get_width(con, 0);
    h = qemu_console_get_height(con, 0);
    if (w <= 0 || h <= 0) {
        return;
    }
    tx = sl_px(e ? e->ax : sl->gx, w) / cs.w;
    ty = sl_px(e ? e->ay : sl->gy, h) / cs.h;
    if (tx != sl->tx || ty != sl->ty) {
        sl->tx = tx;
        sl->ty = ty;
        sl_goal_reset(sl);
    }
    ex = tx - cx;
    ey = ty - cy;
    if (answered && sl->steps) {
        /* a count past the goal: as close as this mouse gets */
        sl->settled_x |= abs(sl->sx) == 1 && ex && (ex < 0) != (sl->sx < 0);
        sl->settled_y |= abs(sl->sy) == 1 && ey && (ey < 0) != (sl->sy < 0);
    }
    if (sl->settled_x || sl->steps >= SL_STEPS) {
        ex = 0;
    }
    if (sl->settled_y || sl->steps >= SL_STEPS) {
        ey = 0;
    }
    if (e && ((!ex && !ey) || now - (e->t + sl->lag) >= SL_WAIT_NS)) {
        sl_button(s, now);
        return;
    }
    if (!ex && !ey) {
        return;
    }
    sl->sx = sl_counts(ex, sl->gain_x);
    sl->sy = sl_counts(ey, sl->gain_y);
    sl->fx = cx;
    sl->fy = cy;
    sl->sent = true;
    sl->steps++;
    trace_atari_ikbd_seamless_packet(sl->sx, sl->sy, cx, cy, tx, ty);
    ikbd_rel_packet(s, sl->sx, sl->sy);
}

static void sl_timer_cb(void *opaque)
{
    AtariIKBDState *s = opaque;

    sl_tick(s);
    timer_mod(s->sl_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (s->sl.active || s->sl.stale ? SL_TICK_NS : SL_IDLE_NS));
}

static void sl_push(AtariIKBDState *s, bool button)
{
    Seamless *sl = &s->sl;
    SeamlessEvent *e;

    if (sl->qn == SL_QLEN) {
        /* too far behind: catch up */
        s->buttons = sl->buttons;
        ikbd_mouse_flush(s);
        sl->qn = 0;
        sl->lag = 0;
        return;
    }
    e = &sl->q[(sl->qh + sl->qn++) % SL_QLEN];
    e->t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (sl->qn == 1 && e->t - sl->lag_end >= SL_KEEP_NS) {
        sl->lag = 0;        /* a new start; else keep the spacing */
    }
    e->ax = sl->ax;
    e->ay = sl->ay;
    e->buttons = sl->buttons;
    e->button = button;
    sl->frame = true;
}

static void ikbd_abs_event(DeviceState *dev, QemuConsole *src,
                           QemuInputEvent *evt)
{
    AtariIKBDState *s = ATARI_IKBD(dev);
    Seamless *sl = &s->sl;
    SeamlessEvent *tail;
    uint8_t b;

    switch (evt->type) {
    case INPUT_EVENT_KIND_BTN:
        switch (evt->btn.button) {
        case INPUT_BUTTON_LEFT:
            b = 2;
            break;
        case INPUT_BUTTON_RIGHT:
            b = 1;
            break;
        default:
            return;
        }
        b = evt->btn.down ? sl->buttons | b : sl->buttons & ~b;
        if (b == sl->buttons) {
            break;
        }
        sl->buttons = b;
        if (sl->have) {
            sl_push(s, true);
        } else {
            /* no position yet: a click where the pointer is */
            s->buttons = b;
            ikbd_mouse_flush(s);
        }
        break;
    case INPUT_EVENT_KIND_ABS:
        if (src && sl->con && src != sl->con) {
            return;             /* the other screen */
        }
        if (evt->abs.axis == INPUT_AXIS_X) {
            sl->ax = evt->abs.value;
        } else if (evt->abs.axis == INPUT_AXIS_Y) {
            sl->ay = evt->abs.value;
        } else {
            return;
        }
        sl->have = true;
        if (!sl->qn) {
            break;              /* no button waits: the goal is the pointer */
        }
        tail = &sl->q[(sl->qh + sl->qn - 1) % SL_QLEN];
        if (sl->frame || (!tail->button &&
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - tail->t < SL_GAP_NS)) {
            tail->ax = sl->ax;
            tail->ay = sl->ay;
        } else {
            sl_push(s, false);
        }
        break;
    default:
        break;
    }
}

static void ikbd_abs_sync(DeviceState *dev)
{
    AtariIKBDState *s = ATARI_IKBD(dev);

    s->sl.frame = false;
    if (s->sl.active) {
        sl_tick(s);
    }
}

static const QemuInputHandler ikbd_abs_handler = {
    .name  = "Atari IKBD (seamless)",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = ikbd_abs_event,
    .sync  = ikbd_abs_sync,
};

void atari_ikbd_set_seamless(DeviceState *dev, AtariGemPointerFn fn,
                             void *opaque)
{
    AtariIKBDState *s = ATARI_IKBD(dev);

    s->gem_pointer = fn;
    s->gem_opaque = opaque;
    sl_reset(&s->sl);
    /* last in the list, so not active: the relative handler goes first */
    s->abs_input = qemu_input_handler_register(dev, &ikbd_abs_handler);
    s->sl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sl_timer_cb, s);
    timer_mod(s->sl_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              SL_IDLE_NS);
}

/* ---- registers ---- */

static uint8_t ikbd_reg_read(AtariIKBDState *s, hwaddr addr)
{
    uint8_t v;

    switch (addr) {
    case 0:
        return s->sr;
    case 2:
        v = s->rdr;
        s->read_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->sr &= ~(SR_RDRF | SR_OVRN);
        acia_update(s);
        ikbd_schedule_rx(s);
        return v;
    case 4:
        return SR_TDRE;
    case 6:
        return 0;
    }
    return 0xff;
}

static void ikbd_reg_write(AtariIKBDState *s, hwaddr addr, uint8_t val)
{
    switch (addr) {
    case 0:
        if ((val & 3) == 3) {
            /* master reset: it cuts the frame on the line */
            if (s->tsr_full && !s->tsr_lost && !s->cut) {
                s->cut = true;
                s->next_on = false;
                s->cut_byte = s->tsr;
                s->cut_start = s->tx_start;
                s->cut_at = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                timer_mod(s->cut_timer, s->cut_start + 19 * IKBD_BIT_NS / 2);
            }
            s->tsr_full = false;
            s->sr = SR_TDRE;
            timer_del(s->tx_timer);
        }
        s->cr = val;
        acia_update(s);
        ikbd_schedule_rx(s);
        break;
    case 2:
        s->tdr = val;
        s->sr &= ~SR_TDRE;
        if (!s->tsr_full) {
            acia_tx_load(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
        acia_update(s);
        break;
    case 4:
        s->midi_cr = val;
        break;
    }
}

static MemTxResult ikbd_read(void *opaque, hwaddr addr, uint64_t *data,
                             unsigned size, MemTxAttrs attrs)
{
    AtariIKBDState *s = opaque;
    uint64_t v = 0;

    if (size == 1 && (addr & 1)) {
        return MEMTX_DECODE_ERROR;
    }
    for (unsigned i = 0; i < size; i++) {
        hwaddr a = addr + i;

        v = (v << 8) | ((a & 1) ? 0xff : ikbd_reg_read(s, a));
    }
    *data = v;
    return MEMTX_OK;
}

static MemTxResult ikbd_write(void *opaque, hwaddr addr, uint64_t data,
                              unsigned size, MemTxAttrs attrs)
{
    AtariIKBDState *s = opaque;

    if (size == 1 && (addr & 1)) {
        return MEMTX_DECODE_ERROR;
    }
    for (unsigned i = 0; i < size; i++) {
        hwaddr a = addr + i;

        if (!(a & 1)) {
            ikbd_reg_write(s, a, data >> (8 * (size - 1 - i)));
        }
    }
    return MEMTX_OK;
}

static const MemoryRegionOps ikbd_ops = {
    .read_with_attrs = ikbd_read,
    .write_with_attrs = ikbd_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- device ---- */

static void ikbd_reset(DeviceState *dev)
{
    AtariIKBDState *s = ATARI_IKBD(dev);

    s->cr = 0;
    s->sr = SR_TDRE;
    s->rdr = 0;
    s->midi_cr = 0;
    s->last_rx = 0;
    s->cmd_len = 0;
    s->resetting = false;
    s->tsr_full = s->tsr_lost = false;
    s->cut = s->next_on = false;
    fifo8_reset(&s->out);
    timer_del(s->rx_timer);
    timer_del(s->tx_timer);
    timer_del(s->cut_timer);
    ikbd_defaults(s);
    acia_update(s);
    s->sl.qn = 0;
    s->sl.lag = 0;
    sl_goal_reset(&s->sl);
}

static void ikbd_realize(DeviceState *dev, Error **errp)
{
    AtariIKBDState *s = ATARI_IKBD(dev);

    fifo8_create(&s->out, FIFO_SIZE);
    s->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ikbd_rx_timer, s);
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ikbd_tx_cb, s);
    s->cut_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ikbd_cut_cb, s);
    s->input = qemu_input_handler_register(dev, &ikbd_input_handler);
}

static void ikbd_init(Object *obj)
{
    AtariIKBDState *s = ATARI_IKBD(obj);

    memory_region_init_io(&s->mr, obj, &ikbd_ops, s, "atari-ikbd", 8);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    qdev_init_gpio_out_named(DEVICE(obj), &s->irq, "irq", 1);
}

/* the seamless mouse starts again, on the loaded clock */
static int ikbd_post_load(void *opaque, int version_id)
{
    AtariIKBDState *s = opaque;

    if (s->sl_timer) {
        s->sl.qn = 0;
        s->sl.lag = 0;
        sl_goal_reset(&s->sl);
        timer_mod(s->sl_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  SL_TICK_NS);
    }
    return 0;
}

static const VMStateDescription vmstate_ikbd = {
    .name = "atari-ikbd",
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = ikbd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(cr, AtariIKBDState),
        VMSTATE_UINT8(sr, AtariIKBDState),
        VMSTATE_UINT8(rdr, AtariIKBDState),
        VMSTATE_UINT8(tdr, AtariIKBDState),
        VMSTATE_INT64(last_rx, AtariIKBDState),
        VMSTATE_UINT8(midi_cr, AtariIKBDState),
        VMSTATE_FIFO8(out, AtariIKBDState),
        VMSTATE_UINT8_ARRAY(cmd, AtariIKBDState, 8),
        VMSTATE_INT32(cmd_len, AtariIKBDState),
        VMSTATE_INT32(cmd_need, AtariIKBDState),
        VMSTATE_INT32(mem_load, AtariIKBDState),
        VMSTATE_BOOL(paused, AtariIKBDState),
        VMSTATE_BOOL(resetting, AtariIKBDState),
        VMSTATE_UINT8(mouse_mode, AtariIKBDState),
        VMSTATE_UINT8(button_action, AtariIKBDState),
        VMSTATE_BOOL(y_bottom, AtariIKBDState),
        VMSTATE_UINT8(thr_x, AtariIKBDState),
        VMSTATE_UINT8(thr_y, AtariIKBDState),
        VMSTATE_UINT8(scale_x, AtariIKBDState),
        VMSTATE_UINT8(scale_y, AtariIKBDState),
        VMSTATE_UINT8(key_dx, AtariIKBDState),
        VMSTATE_UINT8(key_dy, AtariIKBDState),
        VMSTATE_UINT16(abs_x, AtariIKBDState),
        VMSTATE_UINT16(abs_y, AtariIKBDState),
        VMSTATE_UINT16(abs_max_x, AtariIKBDState),
        VMSTATE_UINT16(abs_max_y, AtariIKBDState),
        VMSTATE_BOOL(joy_off, AtariIKBDState),
        VMSTATE_UINT8(joy_mode, AtariIKBDState),
        VMSTATE_UINT8(buttons, AtariIKBDState),
        VMSTATE_UINT8(buttons_sent, AtariIKBDState),
        VMSTATE_INT64(clock_offset, AtariIKBDState),
        VMSTATE_TIMER_PTR(rx_timer, AtariIKBDState),
        VMSTATE_TIMER_PTR(tx_timer, AtariIKBDState),
        VMSTATE_BOOL(tsr_full, AtariIKBDState),
        VMSTATE_BOOL(tsr_lost, AtariIKBDState),
        VMSTATE_UINT8(tsr, AtariIKBDState),
        VMSTATE_INT64(tx_start, AtariIKBDState),
        VMSTATE_BOOL(cut, AtariIKBDState),
        VMSTATE_BOOL(next_on, AtariIKBDState),
        VMSTATE_UINT8(cut_byte, AtariIKBDState),
        VMSTATE_UINT8(next_byte, AtariIKBDState),
        VMSTATE_INT64(cut_start, AtariIKBDState),
        VMSTATE_INT64(cut_at, AtariIKBDState),
        VMSTATE_INT64(next_start, AtariIKBDState),
        VMSTATE_TIMER_PTR(cut_timer, AtariIKBDState),
        VMSTATE_END_OF_LIST()
    }
};

static void ikbd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = ikbd_realize;
    device_class_set_legacy_reset(dc, ikbd_reset);
    dc->vmsd = &vmstate_ikbd;
    dc->desc = "Atari ACIAs and IKBD";
}

static const TypeInfo ikbd_info = {
    .name = TYPE_ATARI_IKBD,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AtariIKBDState),
    .instance_init = ikbd_init,
    .class_init = ikbd_class_init,
};

static void ikbd_register_types(void)
{
    type_register_static(&ikbd_info);
}

type_init(ikbd_register_types)
