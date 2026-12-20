/*
 * HP 9000/300 human interface: keyboard controller, HP-HIL, clock, HP-IB
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * The human interface of the HP 9000/300 board, at 0x420000 and 0x470000
 * (select code 7), after MAME's human_interface.cpp, hp_hil.cpp,
 * hlekbd.cpp, hlemouse.cpp and msm58321.cpp (BSD-3-Clause, Sven
 * Schnelle, Olivier Galibert and others):
 *
 * - an 8042 (UPI-41) runs HP's firmware 1820-4784 (keyboard-rom). The
 *   host talks to it at 0x420001 (data) and 0x420003 (command/status).
 *   Its port 1 is a data bus to the HIL master link controller (MLC) and
 *   the clock, port 2 selects them; its OBF flag on P24 is interrupt 1,
 *   P26 low is the keyboard NMI (level 7).
 * - the MLC sends HIL frames round the loop: an HP 46021A (ITF) keyboard
 *   and an HP 46060B mouse, both high level, fed by QEMU's input.
 * - an OKI MSM58321 clock behind the 8042, from the host's time.
 * - a TMS9914A HP-IB controller with nothing on the bus: bytes sent go
 *   nowhere and raise the "no listener" error, as on an empty bus.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/loader.h"
#include "hw/m68k/hp300.h"
#include "hw/m68k/upi41.h"
#include "migration/vmstate.h"
#include "ui/input.h"
#include "system/rtc.h"
#include "system/system.h"
#include "qemu/cutils.h"
#include "standard-headers/linux/input-event-codes.h"
#include "system/qtest.h"

OBJECT_DECLARE_SIMPLE_TYPE(HP300HIState, HP300_HI)

#define KBC_HZ          (5000000 / 15)
#define KBC_CYCLE_NS    3000            /* 1 / KBC_HZ */
#define KBC_SLICE_NS    (1 * SCALE_MS)
#define KBC_AHEAD_NS    (100 * SCALE_US)

/* 8042 port 2 */
#define P2_HIL_CS       0x01
#define P2_HIL_WE       0x02
#define P2_HIL_OE       0x04
#define P2_LATCH_EN     0x08
#define P2_OBF          0x10
#define P2_KBD_RESET    0x40
#define P2_SN76494_EN   0x80

/* MLC */
#define MLC_FIFO        16
#define R2_PERR         0x01
#define R2_FERR         0x02
#define R2_FOF          0x04
#define W2_IPF          0x04
#define R3_INT          0x01
#define R3_NMI          0x02
#define R3_LERR         0x04
#define W3_APE          0x02
#define FRAME_CMD       0x0800

/* HIL commands */
#define HIL_IFC         0x00
#define HIL_EPT         0x01
#define HIL_ELB         0x02
#define HIL_IDD         0x03
#define HIL_DSR         0x04
#define HIL_POL         0x10
#define HIL_DHR         0xfe

/* MSM58321 */
#define RTC_S1          0
#define RTC_H1          4
#define RTC_H10         5
#define RTC_W           6
#define RTC_D1          7
#define RTC_MO1         9
#define RTC_Y1          11
#define RTC_RESET       13
#define H10_PM          4
#define H10_24          8

/* TMS9914 */
#define INT0_BI         0x20
#define INT0_BO         0x10
#define INT1_ERR        0x40
#define BC_ATN          0x01
#define BC_CIC          0x02
#define BC_IFC          0x04
#define BC_REN          0x08
#define BC_TON          0x10
#define BC_LON          0x20
#define BC_REM          0x40
#define INT0_RLC        0x02
#define PPOLL_IE        0x80
#define PPOLL_IR        0x40

#define HIL_DEV_FIFO    32

typedef struct HILDev {
    uint8_t id;
    bool passthru;
    bool powerup;
    uint8_t fifo[HIL_DEV_FIFO];
    uint32_t count;
} HILDev;

struct HP300HIState {
    SysBusDevice parent_obj;

    MemoryRegion kbc_mr;
    MemoryRegion gpib_mr;
    qemu_irq irq[HP300_IRQ_LEVELS];
    char *romfile;

    UPI41 kbc;
    int64_t kbc_ns;
    QEMUTimer *kbc_timer;
    uint8_t hil_data;
    uint8_t latch;
    uint8_t p2;
    bool hil_read;
    bool kbd_nmi;
    int64_t kbc_hold;       /* the 8042 waits in reset until then, or 0 */

    /* MLC */
    uint16_t mlc_fifo[MLC_FIFO];
    uint32_t mlc_head;
    uint32_t mlc_count;
    uint8_t r2, r3, w1, w2, w3;
    bool mlc_int;

    HILDev kbd;
    HILDev mouse;
    int32_t mouse_dx;
    int32_t mouse_dy;
    uint32_t mouse_buttons;
    QemuInputHandlerState *input;

    /* MSM58321 */
    uint8_t rtc_reg[16];
    uint8_t rtc_addr;
    QEMUTimer *rtc_timer;

    /* TMS9914 and the HP-IB glue */
    uint8_t int0, int1, mask0, mask1;
    uint8_t gp_addr;
    uint8_t bus_ctrl;
    bool gpib_irq;
    uint8_t ppoll_sc;
    uint8_t ppoll_mask;
    bool gpib_dma_en;
};

/* HIL keycode set 1 of the ITF keyboard, from QEMU's key codes */
static const uint8_t hil_keys[KEY_MAX + 1] = {
    [KEY_KP5] = 0x00 | 0 << 1,
    [KEY_RIGHTALT] = 0x00 | 2 << 1,
    [KEY_LEFTALT] = 0x00 | 3 << 1,
    [KEY_RIGHTSHIFT] = 0x00 | 4 << 1,
    [KEY_LEFTSHIFT] = 0x00 | 5 << 1,
    [KEY_LEFTCTRL] = 0x00 | 6 << 1,
    [KEY_RIGHTCTRL] = 0x00 | 6 << 1,
    [KEY_PAUSE] = 0x00 | 7 << 1,     /* Break/Reset */
    [KEY_KP4] = 0x10 | 0 << 1,
    [KEY_KP8] = 0x10 | 1 << 1,
    [KEY_KP9] = 0x10 | 3 << 1,
    [KEY_KP6] = 0x10 | 4 << 1,
    [KEY_KP7] = 0x10 | 5 << 1,
    [KEY_KPCOMMA] = 0x10 | 6 << 1,
    [KEY_KPDOT] = 0x10 | 6 << 1,
    [KEY_KPENTER] = 0x10 | 7 << 1,
    [KEY_KP1] = 0x20 | 0 << 1,
    [KEY_KPSLASH] = 0x20 | 1 << 1,
    [KEY_KP2] = 0x20 | 2 << 1,
    [KEY_KPPLUS] = 0x20 | 3 << 1,
    [KEY_KP3] = 0x20 | 4 << 1,
    [KEY_KPASTERISK] = 0x20 | 5 << 1,
    [KEY_KP0] = 0x20 | 6 << 1,
    [KEY_KPMINUS] = 0x20 | 7 << 1,
    [KEY_B] = 0x30 | 0 << 1,
    [KEY_V] = 0x30 | 1 << 1,
    [KEY_C] = 0x30 | 2 << 1,
    [KEY_X] = 0x30 | 3 << 1,
    [KEY_Z] = 0x30 | 4 << 1,
    [KEY_ESC] = 0x30 | 7 << 1,
    [KEY_F10] = 0x40 | 1 << 1,
    [KEY_F11] = 0x40 | 3 << 1,
    [KEY_F9] = 0x40 | 5 << 1,
    [KEY_F12] = 0x40 | 7 << 1,
    [KEY_H] = 0x50 | 0 << 1,
    [KEY_G] = 0x50 | 1 << 1,
    [KEY_F] = 0x50 | 2 << 1,
    [KEY_D] = 0x50 | 3 << 1,
    [KEY_S] = 0x50 | 4 << 1,
    [KEY_A] = 0x50 | 5 << 1,
    [KEY_CAPSLOCK] = 0x50 | 7 << 1,
    [KEY_U] = 0x60 | 0 << 1,
    [KEY_Y] = 0x60 | 1 << 1,
    [KEY_T] = 0x60 | 2 << 1,
    [KEY_R] = 0x60 | 3 << 1,
    [KEY_E] = 0x60 | 4 << 1,
    [KEY_W] = 0x60 | 5 << 1,
    [KEY_Q] = 0x60 | 6 << 1,
    [KEY_TAB] = 0x60 | 7 << 1,
    [KEY_7] = 0x70 | 0 << 1,
    [KEY_6] = 0x70 | 1 << 1,
    [KEY_5] = 0x70 | 2 << 1,
    [KEY_4] = 0x70 | 3 << 1,
    [KEY_3] = 0x70 | 4 << 1,
    [KEY_2] = 0x70 | 5 << 1,
    [KEY_1] = 0x70 | 6 << 1,
    [KEY_GRAVE] = 0x70 | 7 << 1,
    [KEY_F4] = 0x90 | 1 << 1,
    [KEY_F3] = 0x90 | 2 << 1,
    [KEY_F2] = 0x90 | 3 << 1,
    [KEY_STOP] = 0x90 | 6 << 1,
    [KEY_SYSRQ] = 0x90 | 7 << 1,     /* Print/Enter */
    [KEY_F5] = 0xa0 | 1 << 1,
    [KEY_F6] = 0xa0 | 2 << 1,
    [KEY_F7] = 0xa0 | 3 << 1,
    [KEY_F8] = 0xa0 | 4 << 1,
    [KEY_8] = 0xb0 | 0 << 1,
    [KEY_9] = 0xb0 | 1 << 1,
    [KEY_0] = 0xb0 | 2 << 1,
    [KEY_MINUS] = 0xb0 | 3 << 1,
    [KEY_EQUAL] = 0xb0 | 4 << 1,
    [KEY_BACKSPACE] = 0xb0 | 5 << 1,
    [KEY_I] = 0xc0 | 0 << 1,
    [KEY_O] = 0xc0 | 1 << 1,
    [KEY_P] = 0xc0 | 2 << 1,
    [KEY_LEFTBRACE] = 0xc0 | 3 << 1,
    [KEY_RIGHTBRACE] = 0xc0 | 4 << 1,
    [KEY_BACKSLASH] = 0xc0 | 5 << 1,
    [KEY_INSERT] = 0xc0 | 6 << 1,
    [KEY_DELETE] = 0xc0 | 7 << 1,
    [KEY_J] = 0xd0 | 0 << 1,
    [KEY_K] = 0xd0 | 1 << 1,
    [KEY_L] = 0xd0 | 2 << 1,
    [KEY_SEMICOLON] = 0xd0 | 3 << 1,
    [KEY_APOSTROPHE] = 0xd0 | 4 << 1,
    [KEY_ENTER] = 0xd0 | 5 << 1,
    [KEY_HOME] = 0xd0 | 6 << 1,
    [KEY_PAGEUP] = 0xd0 | 7 << 1,
    [KEY_M] = 0xe0 | 0 << 1,
    [KEY_COMMA] = 0xe0 | 1 << 1,
    [KEY_DOT] = 0xe0 | 2 << 1,
    [KEY_SLASH] = 0xe0 | 3 << 1,
    [KEY_END] = 0xe0 | 5 << 1,       /* Select */
    [KEY_PAGEDOWN] = 0xe0 | 7 << 1,
    [KEY_N] = 0xf0 | 0 << 1,
    [KEY_SPACE] = 0xf0 | 1 << 1,
    [KEY_LEFT] = 0xf0 | 4 << 1,
    [KEY_DOWN] = 0xf0 | 5 << 1,
    [KEY_UP] = 0xf0 | 6 << 1,
    [KEY_RIGHT] = 0xf0 | 7 << 1,
};

/* F1 is 0x90 | 4 << 1; kept apart as 0 means "no key" in the table */
#define HIL_KEY_F1      (0x90 | 4 << 1)
/* Menu (F13 here) and User/System (F14) */
#define HIL_KEY_MENU    (0x90 | 0 << 1)
#define HIL_KEY_SYSTEM  (0xa0 | 0 << 1)

static void irq_out(HP300HIState *s, int level, bool on)
{
    qemu_set_irq(s->irq[level], on);
}

/* ---- HIL master link controller and the devices on the loop ---- */

static void mlc_set_int(HP300HIState *s, bool on)
{
    s->mlc_int = on;
}

static void mlc_enqueue(HP300HIState *s, uint16_t f)
{
    s->mlc_fifo[(s->mlc_head + s->mlc_count) % MLC_FIFO] = f;
    s->mlc_count++;
}

/* A frame coming back to the MLC from the loop */
static void mlc_hil_write(HP300HIState *s, uint16_t f)
{
    if (s->mlc_count < MLC_FIFO) {
        if (!(f & FRAME_CMD)) {
            mlc_enqueue(s, f);
        } else if (s->mlc_count || !(s->w2 & W2_IPF)) {
            mlc_enqueue(s, f);
            s->r3 |= R3_INT;
            s->w3 &= ~W3_APE;
            mlc_set_int(s, true);
        }
    } else {
        s->r2 |= R2_FOF;
        s->r3 |= R3_INT;
        mlc_set_int(s, true);
    }
}

static void dev_fifo_put(HILDev *d, uint8_t v)
{
    if (d->count < HIL_DEV_FIFO) {
        d->fifo[d->count++] = v;
    }
}

static int kbd_poll(HP300HIState *s)
{
    HILDev *d = &s->kbd;
    uint16_t id = d->id << 8;
    int frames = 0;

    if (!d->count) {
        return 0;
    }
    mlc_hil_write(s, id | 0x40);
    frames++;
    for (uint32_t i = 0; i < d->count; i++) {
        mlc_hil_write(s, id | d->fifo[i]);
        frames++;
    }
    d->count = 0;
    return frames;
}

static int mouse_poll(HP300HIState *s)
{
    HILDev *d = &s->mouse;
    uint16_t id = d->id << 8;
    int frames = 0;
    uint8_t reports = 0;

    if (s->mouse_dx || s->mouse_dy) {
        reports |= 2;
    }
    if (d->count) {
        reports |= 0x40;
    }
    if (!reports) {
        return 0;
    }
    mlc_hil_write(s, id | reports);
    frames++;
    if (s->mouse_dx || s->mouse_dy) {
        int dx = MAX(-128, MIN(127, s->mouse_dx));
        int dy = MAX(-128, MIN(127, s->mouse_dy));

        mlc_hil_write(s, id | (uint8_t)dx);
        mlc_hil_write(s, id | (uint8_t)dy);
        s->mouse_dx -= dx;
        s->mouse_dy -= dy;
        frames += 2;
    }
    for (uint32_t i = 0; i < d->count; i++) {
        mlc_hil_write(s, id | d->fifo[i]);
        frames++;
    }
    d->count = 0;
    return frames;
}

static void dev_idd(HP300HIState *s, HILDev *d)
{
    uint16_t id = d->id << 8;

    if (d == &s->kbd) {
        mlc_hil_write(s, id | 0xdf);    /* ITF keyboard, US */
        mlc_hil_write(s, id | 0x04);
    } else {
        mlc_hil_write(s, id | 0x68);    /* 46060B mouse */
        mlc_hil_write(s, id | 0x12);    /* two axes */
        mlc_hil_write(s, id | 0xc2);    /* resolution */
        mlc_hil_write(s, id | 0x1e);
        mlc_hil_write(s, id | 0x03);    /* three buttons */
    }
}

/* One device on the loop gets a frame; true passes it on */
static bool dev_hil_write(HP300HIState *s, HILDev *d, uint16_t *pf)
{
    uint8_t addr = (*pf >> 8) & 7;
    uint8_t data = *pf & 0xff;

    if (!(*pf & FRAME_CMD) || (addr != 0 && addr != d->id)) {
        goto out;
    }
    switch (data) {
    case HIL_IFC:
        d->powerup = false;
        break;
    case HIL_EPT:
        d->passthru = true;
        break;
    case HIL_ELB:
        d->passthru = false;
        break;
    case 0x09 ... 0x0f:
        d->id = data - 8;
        *pf &= ~7;
        *pf += data - 7;
        break;
    case HIL_POL ... HIL_POL + 15:
        *pf += (d == &s->kbd) ? kbd_poll(s) : mouse_poll(s);
        break;
    case HIL_DSR:
        d->id = 0;
        d->powerup = true;
        break;
    case HIL_IDD:
        dev_idd(s, d);
        break;
    case HIL_DHR:
        d->powerup = true;
        d->passthru = false;
        d->count = 0;
        return true;
    default:
        break;
    }
out:
    if (!d->passthru) {
        mlc_hil_write(s, *pf);
    }
    return d->passthru;
}

static void mlc_write(HP300HIState *s, int reg, uint8_t val)
{
    uint16_t f = val | (s->w1 << 8);

    switch (reg) {
    case 0:
        s->mlc_count = 0;
        if (dev_hil_write(s, &s->kbd, &f)) {
            dev_hil_write(s, &s->mouse, &f);
        }
        break;
    case 1:
        s->w1 = val & 0xf;
        break;
    case 2:
        s->w2 = val;
        break;
    case 3:
        s->w3 = val;
        break;
    }
}

static uint8_t mlc_read(HP300HIState *s, int reg)
{
    uint8_t v = 0;

    switch (reg) {
    case 0:
        if (s->mlc_count) {
            v = s->mlc_fifo[s->mlc_head];
            s->mlc_head = (s->mlc_head + 1) % MLC_FIFO;
            s->mlc_count--;
        }
        break;
    case 1:
        if (s->mlc_count) {
            v = s->mlc_fifo[s->mlc_head] >> 8;
        }
        break;
    case 2:
        v = s->r2;
        s->r2 &= ~(R2_PERR | R2_FERR | R2_FOF);
        break;
    case 3:
        v = s->r3;
        s->r3 &= ~(R3_INT | R3_NMI | R3_LERR);
        mlc_set_int(s, false);
        break;
    }
    return v;
}

/* ---- MSM58321 clock ---- */

static int rtc_counter(HP300HIState *s, int r)
{
    int v = s->rtc_reg[r];

    if (r == RTC_H1) {
        int h10 = s->rtc_reg[RTC_H10];

        if (h10 & H10_24) {
            return v + (h10 & 3) * 10;
        }
        v += (h10 & 1) * 10;
        if (v == 12) {
            v = 0;
        }
        return (h10 & H10_PM) ? v + 12 : v;
    }
    if (r == RTC_D1) {
        return v + (s->rtc_reg[r + 1] & 3) * 10;
    }
    return v + s->rtc_reg[r + 1] * 10;
}

static void rtc_set_counter(HP300HIState *s, int r, int v)
{
    int flag = 0;

    if (r == RTC_H1) {
        flag = s->rtc_reg[RTC_H10] & H10_24;
        if (!flag) {
            if (v >= 12) {
                v -= 12;
                flag = H10_PM;
            }
            if (v == 0) {
                v = 12;
            }
        }
    } else if (r == RTC_D1) {
        flag = s->rtc_reg[RTC_D1 + 1] & ~3;
    }
    s->rtc_reg[r] = v % 10;
    s->rtc_reg[r + 1] = (v / 10) | flag;
}

static void rtc_from_tm(HP300HIState *s, struct tm *tm)
{
    rtc_set_counter(s, RTC_Y1, tm->tm_year % 100);
    rtc_set_counter(s, RTC_MO1, tm->tm_mon + 1);
    rtc_set_counter(s, RTC_D1, tm->tm_mday);
    s->rtc_reg[RTC_W] = tm->tm_wday + 1;
    rtc_set_counter(s, RTC_H1, tm->tm_hour);
    rtc_set_counter(s, 2, tm->tm_min);
    rtc_set_counter(s, RTC_S1, tm->tm_sec);
}

static void rtc_tick(void *opaque)
{
    HP300HIState *s = opaque;
    struct tm tm = { 0 };
    time_t t;

    tm.tm_year = rtc_counter(s, RTC_Y1);
    if (tm.tm_year < 70) {
        tm.tm_year += 100;
    }
    tm.tm_mon = rtc_counter(s, RTC_MO1) - 1;
    tm.tm_mday = rtc_counter(s, RTC_D1);
    tm.tm_hour = rtc_counter(s, RTC_H1);
    tm.tm_min = rtc_counter(s, 2);
    tm.tm_sec = rtc_counter(s, RTC_S1) + 1;
    t = mktimegm(&tm);
    gmtime_r(&t, &tm);
    rtc_from_tm(s, &tm);
    timer_mod(s->rtc_timer,
              qemu_clock_get_ms(rtc_clock) + 1000);
}

static uint8_t rtc_data(HP300HIState *s)
{
    if (!(s->latch & 0x10) || !(s->latch & 0x20)) {
        return 0x0f;
    }
    switch (s->rtc_addr) {
    case RTC_RESET:
        return 0;
    case RTC_W:
        return s->rtc_reg[RTC_W] - 1;
    case 14:
    case 15:
        return 0x0e;
    default:
        return s->rtc_reg[s->rtc_addr];
    }
}

static void rtc_input(HP300HIState *s)
{
    uint8_t d = s->hil_data & 0x0f;

    if (!(s->latch & 0x10)) {           /* CS2 */
        return;
    }
    if (s->p2 & P2_HIL_WE) {            /* address write */
        s->rtc_addr = d;
    }
    if (!(s->p2 & P2_HIL_OE)) {         /* write */
        return;
    }
    switch (s->rtc_addr) {
    case RTC_RESET:
    case 14:
    case 15:
        break;
    case 1: case 3:
        s->rtc_reg[s->rtc_addr] = d & 7;
        break;
    case RTC_W:
        s->rtc_reg[RTC_W] = (d & 7) + 1;
        break;
    case RTC_H10:
        s->rtc_reg[RTC_H10] = (d & H10_24) ? (d & ~H10_PM) : d;
        break;
    case 10:
        s->rtc_reg[10] = d & 1;
        break;
    default:
        s->rtc_reg[s->rtc_addr] = d;
        break;
    }
}

/* ---- the 8042 ---- */

static uint8_t kbc_port_in(void *opaque, int port)
{
    HP300HIState *s = opaque;

    if (port != 1) {
        return 0xdf;
    }
    if (s->hil_read) {
        return mlc_read(s, (s->latch >> 6) & 3);
    }
    if (s->latch & 0x20) {
        return rtc_data(s);
    }
    return 0xff;
}

static void kbc_port_out(void *opaque, int port, uint8_t val)
{
    HP300HIState *s = opaque;
    uint8_t old = s->p2;

    if (port == 1) {
        s->hil_data = val;
        rtc_input(s);
        return;
    }
    s->p2 = val;
    if (!(val & (P2_HIL_CS | P2_HIL_WE))) {
        mlc_write(s, (s->latch >> 6) & 3, s->hil_data);
    }
    s->hil_read = !(val & (P2_HIL_CS | P2_HIL_OE));
    if (!(old & P2_LATCH_EN) && (val & P2_LATCH_EN)) {
        s->latch = s->hil_data;
    }
    rtc_input(s);
    irq_out(s, 1, val & P2_OBF);
    s->kbd_nmi = !(val & P2_KBD_RESET);
    irq_out(s, 7, s->kbd_nmi);
}

static int kbc_test_in(void *opaque, int t)
{
    HP300HIState *s = opaque;

    return t == 0 ? !s->mlc_int : 1;
}

/*
 * Run the 8042 up to now. kbc_ns is the time it has got to. A poll from
 * the host gives it a few cycles more, so that a status it waits for
 * comes soon, but it may not get more than KBC_AHEAD_NS ahead: the 380's
 * boot ROM times the 8042 against the MC6840 and fails HP-HIL when it is
 * too fast.
 */
static void kbc_catch_up(HP300HIState *s, int min_cycles)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t cycles;

    if (s->kbc_hold) {
        if (now < s->kbc_hold) {
            s->kbc_ns = now;
            return;
        }
        s->kbc_hold = 0;
    }
    if (now - s->kbc_ns > NANOSECONDS_PER_SECOND / 10) {
        s->kbc_ns = now - NANOSECONDS_PER_SECOND / 10;
    }
    cycles = (now - s->kbc_ns) / KBC_CYCLE_NS;
    if (cycles < min_cycles && s->kbc_ns - now < KBC_AHEAD_NS) {
        cycles = min_cycles;
    }
    if (cycles > 0) {
        upi41_run(&s->kbc, cycles);
        s->kbc_ns += cycles * KBC_CYCLE_NS;
    }
}

static void kbc_timer_cb(void *opaque)
{
    HP300HIState *s = opaque;

    kbc_catch_up(s, 0);
    timer_mod(s->kbc_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + KBC_SLICE_NS);
}

static uint64_t kbc_read(void *opaque, hwaddr addr, unsigned size)
{
    HP300HIState *s = opaque;

    if (!(addr & 1)) {
        return 0xff;
    }
    /* the host polls: let the 8042 move on a little each time */
    kbc_catch_up(s, 8);
    return upi41_host_read(&s->kbc, (addr >> 1) & 1);
}

static void kbc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HP300HIState *s = opaque;

    if (!(addr & 1)) {
        return;
    }
    kbc_catch_up(s, 0);
    upi41_host_write(&s->kbc, (addr >> 1) & 1, val);
}

static const MemoryRegionOps kbc_ops = {
    .read = kbc_read,
    .write = kbc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/* ---- HP-IB ---- */

static void gpib_update(HP300HIState *s)
{
    bool i0 = s->int0 & s->mask0 & 0x3f;
    bool i1 = s->int1 & s->mask1;

    s->gpib_irq = i0 || i1;
    irq_out(s, 3, s->gpib_irq ||
            (s->ppoll_sc & (PPOLL_IR | PPOLL_IE)) == (PPOLL_IR | PPOLL_IE));
}

static void tms9914_aux(HP300HIState *s, uint8_t cmd)
{
    bool set = cmd & 0x80;
    bool rem;

    switch (cmd & 0x1f) {
    case 0x00: /* swrst */
        if (set) {
            s->int0 = 0;
            s->int1 = 0;
            s->bus_ctrl = 0;
        }
        break;
    case 0x09: /* lon */
        s->bus_ctrl &= ~(BC_LON | BC_TON);
        if (set) {
            s->bus_ctrl |= BC_LON;
        }
        break;
    case 0x0a: /* ton */
        s->bus_ctrl &= ~(BC_LON | BC_TON);
        if (set) {
            s->bus_ctrl |= BC_TON;
            s->int0 |= INT0_BO;
        }
        break;
    case 0x0b: /* gts: standby, ATN false */
        s->bus_ctrl &= ~BC_ATN;
        break;
    case 0x0c: /* tca */
    case 0x0d: /* tcs */
        if (s->bus_ctrl & BC_CIC) {
            s->bus_ctrl |= BC_ATN;
            s->int0 |= INT0_BO;
        }
        break;
    case 0x0f: /* sic: interface clear makes us controller in charge */
        if (set) {
            s->bus_ctrl |= BC_IFC | BC_CIC | BC_ATN;
        } else {
            s->bus_ctrl &= ~BC_IFC;
        }
        break;
    case 0x10: /* sre */
        s->bus_ctrl = set ? (s->bus_ctrl | BC_REN) : (s->bus_ctrl & ~BC_REN);
        break;
    case 0x11: /* rqc */
        break;
    case 0x12: /* rlc */
        s->bus_ctrl &= ~(BC_CIC | BC_ATN);
        break;
    default:
        break;
    }
    /* remote/local: remote once addressed to listen with REN true */
    rem = (s->bus_ctrl & BC_REN) &&
          ((s->bus_ctrl & BC_LON) || (s->bus_ctrl & BC_REM));
    if (rem != !!(s->bus_ctrl & BC_REM)) {
        s->bus_ctrl ^= BC_REM;
        s->int0 |= INT0_RLC;
    }
    gpib_update(s);
}

static uint8_t tms9914_read(HP300HIState *s, int reg)
{
    uint8_t v;

    switch (reg) {
    case 0: /* INT0 status */
        v = (s->int0 & 0x3f) |
            ((s->int0 & s->mask0 & 0x3f) ? 0x80 : 0) |
            ((s->int1 & s->mask1) ? 0x40 : 0);
        s->int0 &= ~0x3f;
        gpib_update(s);
        return v;
    case 1: /* INT1 status */
        v = s->int1;
        s->int1 = 0;
        gpib_update(s);
        return v;
    case 2: /* address status */
        return ((s->bus_ctrl & BC_REM) ? 0x80 : 0) |
               ((s->bus_ctrl & BC_ATN) ? 0x20 : 0) |
               ((s->bus_ctrl & BC_LON) ? 0x04 : 0) |
               ((s->bus_ctrl & BC_TON) ? 0x02 : 0);
    case 3: /* bus status: NRFD and NDAC false, nobody listens */
        return ((s->bus_ctrl & BC_ATN) ? 0x80 : 0) |
               ((s->bus_ctrl & BC_IFC) ? 0x02 : 0) |
               ((s->bus_ctrl & BC_REN) ? 0x01 : 0);
    case 4: /* address switch */
        return 0x15;
    default:
        return 0;
    }
}

static void tms9914_write(HP300HIState *s, int reg, uint8_t val)
{
    switch (reg) {
    case 0:
        s->mask0 = val;
        break;
    case 1:
        s->mask1 = val;
        break;
    case 3:
        tms9914_aux(s, val);
        return;
    case 4:
        s->gp_addr = val;
        break;
    case 7: /* data out: nobody takes it */
        s->int1 |= INT1_ERR;
        s->int0 |= INT0_BO;
        break;
    default:
        break;
    }
    gpib_update(s);
}

static void hi_reset_all(HP300HIState *s);

static uint64_t gpib_read(void *opaque, hwaddr addr, unsigned size)
{
    HP300HIState *s = opaque;
    int reg = (addr & 0x1f) >> 1;

    if (!(addr & 1)) {
        return 0xff;
    }
    if (reg & 8) {
        return tms9914_read(s, reg & 7);
    }
    switch (reg) {
    case 0: /* ID */
        return 0x80;
    case 1:
        return 0x80 | (s->gpib_irq ? 0x40 : 0) | (s->gpib_dma_en ? 1 : 0);
    case 2: /* system controller; 0x40: not controller in charge */
        return 0x81 | ((s->bus_ctrl & BC_CIC) ? 0 : 0x40) |
               (s->kbd_nmi ? 0x04 : 0);
    case 3:
        return s->ppoll_sc;
    case 4:
        return s->ppoll_mask;
    default:
        return 0xff;
    }
}

static void gpib_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    HP300HIState *s = opaque;
    int reg = (addr & 0x1f) >> 1;

    if (!(addr & 1)) {
        return;
    }
    if (reg & 8) {
        tms9914_write(s, reg & 7, val);
        return;
    }
    switch (reg) {
    case 0:
        hi_reset_all(s);
        break;
    case 1:
        s->gpib_dma_en = val & 1;
        break;
    case 3:
        s->ppoll_sc = val & PPOLL_IE;
        gpib_update(s);
        break;
    case 4:
        s->ppoll_mask = val;
        break;
    }
}

static const MemoryRegionOps gpib_ops = {
    .read = gpib_read,
    .write = gpib_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
};

/* ---- input ---- */

static void hi_input_event(DeviceState *dev, QemuConsole *src,
                           QemuInputEvent *evt)
{
    HP300HIState *s = HP300_HI(dev);
    unsigned int k;
    int code, b;

    switch (evt->type) {
    case INPUT_EVENT_KIND_KEY:
        k = evt->key.key;
        if (k == KEY_F1) {
            code = HIL_KEY_F1;
        } else if (k == KEY_F13 || k == KEY_MENU || k == KEY_COMPOSE) {
            code = HIL_KEY_MENU;
        } else if (k == KEY_F14) {
            code = HIL_KEY_SYSTEM;
        } else if (k <= KEY_MAX && (hil_keys[k] || k == KEY_KP5)) {
            code = hil_keys[k];
        } else {
            return;
        }
        dev_fifo_put(&s->kbd, code | (evt->key.down ? 0 : 1));
        break;
    case INPUT_EVENT_KIND_BTN:
        switch (evt->btn.button) {
        case INPUT_BUTTON_LEFT:
            b = 0;
            break;
        case INPUT_BUTTON_RIGHT:
            b = 2;
            break;
        case INPUT_BUTTON_MIDDLE:
            b = 1;
            break;
        default:
            return;
        }
        dev_fifo_put(&s->mouse, 0x80 + b * 2 + (evt->btn.down ? 0 : 1));
        break;
    case INPUT_EVENT_KIND_REL:
        if (evt->rel.axis == INPUT_AXIS_X) {
            s->mouse_dx += evt->rel.value;
        } else if (evt->rel.axis == INPUT_AXIS_Y) {
            s->mouse_dy -= evt->rel.value;
        }
        break;
    default:
        break;
    }
}

/*
 * Mouse counts the guest has not polled yet.  Steps that come between
 * two polls go to the guest as one, and X on HP-UX speeds up a big one:
 * with this, the pointer tools wait for each poll.
 */
static int hi_mouse_backlog(DeviceState *dev)
{
    HP300HIState *s = HP300_HI(dev);

    return abs(s->mouse_dx) + abs(s->mouse_dy);
}

static const QemuInputHandler hi_input_handler = {
    .name  = "HP-HIL",
    .mask  = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN |
             INPUT_EVENT_MASK_REL,
    .event = hi_input_event,
    .backlog = hi_mouse_backlog,
};

/* ---- device ---- */

static void hi_reset_all(HP300HIState *s)
{
    s->hil_read = false;
    s->kbd_nmi = false;
    s->gpib_irq = false;
    s->gpib_dma_en = false;
    s->ppoll_sc = 0;
    s->ppoll_mask = 0;
    s->hil_data = 0;
    s->latch = 0;
    s->p2 = 0xff;
    s->int0 = 0;
    s->int1 = 0;
    s->mask0 = 0;
    s->mask1 = 0;
    s->bus_ctrl = 0;
    s->mlc_count = 0;
    s->mlc_head = 0;
    s->r2 = s->r3 = s->w1 = s->w2 = s->w3 = 0;
    s->mlc_int = false;
    upi41_reset(&s->kbc);
    s->kbc_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    for (int i = 0; i < HP300_IRQ_LEVELS; i++) {
        qemu_set_irq(s->irq[i], 0);
    }
}

/*
 * The CPU's RESET instruction resets the bus, and the 8042 with it. After a
 * reboot its firmware starts warm: it keeps its loop setup and posts 0x8E
 * at once, which the boot ROMs wait for. At power-on the 8042 waits in
 * reset until the ROMs reset the bus, some 10 ms on, or for one second at
 * most. Running from power-on, it would still set up the loop then (it
 * waits 200 ms after the devices' hard reset): the reset would cut the
 * setup short and its warm start would keep it, without the keyboard.
 */
static void hi_bus_reset(void *opaque, int n, int level)
{
    HP300HIState *s = opaque;

    if (level) {
        s->kbc_hold = 0;
        hi_reset_all(s);
        timer_mod(s->kbc_timer, s->kbc_ns + KBC_SLICE_NS);
    }
}

static void hi_reset(DeviceState *dev)
{
    HP300HIState *s = HP300_HI(dev);

    s->kbd.id = s->mouse.id = 0;
    s->kbd.passthru = s->mouse.passthru = false;
    s->kbd.count = s->mouse.count = 0;
    s->mouse_dx = s->mouse_dy = 0;
    hi_reset_all(s);
    s->kbc_hold = s->kbc_ns + NANOSECONDS_PER_SECOND;
    timer_mod(s->kbc_timer, s->kbc_ns + KBC_SLICE_NS);
}

static void hi_realize(DeviceState *dev, Error **errp)
{
    HP300HIState *s = HP300_HI(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    g_autofree char *path = NULL;
    struct tm tm;

    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, s->romfile);
    if ((!path || load_image_size(path, s->kbc.rom, UPI41_ROM_SIZE) !=
         UPI41_ROM_SIZE) && !qtest_enabled()) {
        error_setg(errp, "hp300-hi: cannot load the 8042 ROM %s (2 KB)",
                   s->romfile);
        return;
    }
    s->kbc.opaque = s;
    s->kbc.port_in = kbc_port_in;
    s->kbc.port_out = kbc_port_out;
    s->kbc.test_in = kbc_test_in;

    memory_region_init_io(&s->kbc_mr, OBJECT(dev), &kbc_ops, s,
                          "hp300-kbc", 0x10000);
    memory_region_init_io(&s->gpib_mr, OBJECT(dev), &gpib_ops, s,
                          "hp300-hpib", 0x10000);
    sysbus_init_mmio(sbd, &s->kbc_mr);
    sysbus_init_mmio(sbd, &s->gpib_mr);
    qdev_init_gpio_out_named(dev, s->irq, "irq", HP300_IRQ_LEVELS);
    qdev_init_gpio_in_named(dev, hi_bus_reset, "bus-reset", 1);

    s->kbc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, kbc_timer_cb, s);
    s->rtc_timer = timer_new_ms(rtc_clock, rtc_tick, s);
    /*
     * In 24-hour mode, as HP-UX and NetBSD set the clock: they read the
     * hour as 24-hour, so a clock in 12-hour mode is 12 hours off after
     * noon.
     */
    memset(s->rtc_reg, 0, sizeof(s->rtc_reg));
    s->rtc_reg[RTC_H10] = H10_24;
    qemu_get_timedate(&tm, 0);
    rtc_from_tm(s, &tm);
    timer_mod(s->rtc_timer, qemu_clock_get_ms(rtc_clock) + 1000);

    s->input = qemu_input_handler_register(dev, &hi_input_handler);
}

static const VMStateDescription vmstate_hil_dev = {
    .name = "hp300-hil-dev",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(id, HILDev),
        VMSTATE_BOOL(passthru, HILDev),
        VMSTATE_BOOL(powerup, HILDev),
        VMSTATE_UINT8_ARRAY(fifo, HILDev, HIL_DEV_FIFO),
        VMSTATE_UINT32(count, HILDev),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_hi = {
    .name = "hp300-hi",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UPI41(kbc, HP300HIState),
        VMSTATE_INT64(kbc_ns, HP300HIState),
        VMSTATE_TIMER_PTR(kbc_timer, HP300HIState),
        VMSTATE_UINT8(hil_data, HP300HIState),
        VMSTATE_UINT8(latch, HP300HIState),
        VMSTATE_UINT8(p2, HP300HIState),
        VMSTATE_BOOL(hil_read, HP300HIState),
        VMSTATE_BOOL(kbd_nmi, HP300HIState),
        VMSTATE_INT64(kbc_hold, HP300HIState),
        VMSTATE_UINT16_ARRAY(mlc_fifo, HP300HIState, MLC_FIFO),
        VMSTATE_UINT32(mlc_head, HP300HIState),
        VMSTATE_UINT32(mlc_count, HP300HIState),
        VMSTATE_UINT8(r2, HP300HIState),
        VMSTATE_UINT8(r3, HP300HIState),
        VMSTATE_UINT8(w1, HP300HIState),
        VMSTATE_UINT8(w2, HP300HIState),
        VMSTATE_UINT8(w3, HP300HIState),
        VMSTATE_BOOL(mlc_int, HP300HIState),
        VMSTATE_STRUCT(kbd, HP300HIState, 1, vmstate_hil_dev, HILDev),
        VMSTATE_STRUCT(mouse, HP300HIState, 1, vmstate_hil_dev, HILDev),
        VMSTATE_INT32(mouse_dx, HP300HIState),
        VMSTATE_INT32(mouse_dy, HP300HIState),
        VMSTATE_UINT8_ARRAY(rtc_reg, HP300HIState, 16),
        VMSTATE_UINT8(rtc_addr, HP300HIState),
        VMSTATE_TIMER_PTR(rtc_timer, HP300HIState),
        VMSTATE_UINT8(int0, HP300HIState),
        VMSTATE_UINT8(int1, HP300HIState),
        VMSTATE_UINT8(mask0, HP300HIState),
        VMSTATE_UINT8(mask1, HP300HIState),
        VMSTATE_UINT8(gp_addr, HP300HIState),
        VMSTATE_UINT8(bus_ctrl, HP300HIState),
        VMSTATE_BOOL(gpib_irq, HP300HIState),
        VMSTATE_UINT8(ppoll_sc, HP300HIState),
        VMSTATE_UINT8(ppoll_mask, HP300HIState),
        VMSTATE_BOOL(gpib_dma_en, HP300HIState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property hi_properties[] = {
    DEFINE_PROP_STRING("keyboard-rom", HP300HIState, romfile),
};

static void hi_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = hi_realize;
    device_class_set_legacy_reset(dc, hi_reset);
    dc->vmsd = &vmstate_hi;
    device_class_set_props(dc, hi_properties);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo hi_info = {
    .name = TYPE_HP300_HI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(HP300HIState),
    .class_init = hi_class_init,
};

static void hi_register_types(void)
{
    type_register_static(&hi_info);
}

type_init(hi_register_types)
