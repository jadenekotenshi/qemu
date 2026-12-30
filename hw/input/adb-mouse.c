/*
 * QEMU ADB mouse support
 *
 * Copyright (c) 2004 Fabrice Bellard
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
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "ui/console.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev-properties.h"
#include "hw/input/adb.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "adb-internal.h"
#include "trace.h"
#include "qom/object.h"

OBJECT_DECLARE_TYPE(MouseState, ADBMouseClass, ADB_MOUSE)

#define ADB_MOUSE_BTN_QUEUE 128

/* A position from the host, for macos-abs */
typedef struct ADBMouseAbsPos {
    int x, y;                   /* in pixels */
    int w, h;                   /* ... of a screen this big */
    uint32_t seq;               /* positions from the host till this one */
} ADBMouseAbsPos;

struct MouseState {
    /*< public >*/
    ADBDevice parent_obj;
    /*< private >*/

    QemuInputHandlerState *hs;
    int buttons_state, last_buttons_state;
    int dx, dy, dz;
    bool extended;              /* the guest may ask for the protocol below */
    uint8_t wheel_down;         /* the wheel's button the guest saw go down */

    /* macos-abs: the absolute pointer for classic Mac OS, see below */
    bool macos_abs;
    QemuInputHandlerState *abs_hs;
    QEMUTimer *abs_timer;
    QemuConsole *abs_con;       /* the screen of the last position */
    int abs_ev[2];              /* ... from the host, 0 to 0x7fff */
    ADBMouseAbsPos abs_pos;     /* ... in pixels */
    bool abs_armed;             /* the guest set the mouse up since a reset */
    bool abs_active;            /* the absolute handler is the one in use */
    bool abs_queued;            /* a write waits for the CPU */
    bool abs_checking;          /* a write waits for the cursor task */
    bool abs_stalled;           /* the guest took no write: write no more */
    int abs_other;              /* looks that found another system */
    uint32_t abs_wr_seq;        /* the position written last */
    uint32_t abs_ok_seq;        /* buttons after this one may go */
    int16_t abs_wr_v, abs_wr_h; /* ... where it went on the desktop */
    int abs_looks, abs_writes, abs_btn_looks;
    bool abs_evt_wait;          /* moves wait for a program to take a click */
    ADBMouseMacMemFn abs_mem;   /* Mac OS's memory, if the board knows it */
    ADBMouseMacLookFn abs_look; /* ... and what runs */
    void *abs_mem_opaque;
    int64_t abs_evt_ms;         /* ... polled at this time */
    struct {
        uint8_t state;
        ADBMouseAbsPos pos;     /* the position when it came */
    } btnq[ADB_MOUSE_BTN_QUEUE];
    int btnq_n;
};


struct ADBMouseClass {
    /*< public >*/
    ADBDeviceClass parent_class;
    /*< private >*/

    DeviceRealize parent_realize;
};

#define ADB_MOUSE_BUTTON_LEFT   0x01
#define ADB_MOUSE_BUTTON_RIGHT  0x02

/*
 * Apple's Extended Mouse Protocol, for a guest that sets handler 4. Register
 * 0 then has more bytes after the first two, each with two more buttons (0
 * when down) and three higher bits of the motion in y and in x:
 *
 *   b1 y6-y0, b2 x6-x0, b3 y9-y7 b4 x9-x7, b5 y12-y10 b6 x12-x10
 *
 * The protocol has no wheel. As in X11, a step up is a click of button 4 and
 * a step down one of button 5, so each step takes two polls.
 */
#define ADB_MOUSE_HANDLER_EXT   4
#define ADB_MOUSE_EXT_BUTTONS   5
#define ADB_MOUSE_EXT_CPI       200
#define ADB_MOUSE_EXT_UP        0x08    /* button 4, in the third byte */
#define ADB_MOUSE_EXT_DOWN      0x80    /* button 5, in the fourth */

/*
 * macos-abs: an absolute pointer for classic Mac OS on 68k and PowerPC Macs.
 *
 * Mac OS keeps the mouse position in low memory. As Basilisk II, Mini vMac
 * and Snow do, the host's position goes into MTemp and RawMouse, and
 * CrsrNew makes the cursor task, which runs at each VBL, move the cursor
 * there. The buttons still go through ADB. The guest needs no driver.
 *
 * A/UX runs the Toolbox as a UNIX process with Mac OS's low memory at its
 * own address 0, and its kernel moves the cursor from MTemp, RawMouse and
 * CrsrNew as the cursor task would; it has no JCrsrTask. A board that
 * knows how to reach that memory says so (adb_mouse_set_macos_mem()).
 *
 * Mac OS 8 and 9 on a PowerPC Mac keep the same globals at logical address
 * 0, and their cursor task (68k code in the ROM) moves the cursor the same
 * way. The ROM is at 0xffc00000 (NewWorld Macs load it into RAM there) and
 * ROMBase is not set, so the board says ADB_MAC_MACOS_PPC and JCrsrTask
 * must point into the ROM.
 *
 * Other systems (NetBSD, Linux) keep other things in that memory, so
 * the property is off by default. When it is on, the memory is written
 * only while it looks like Mac OS's: ROMBase points at the ROM, CrsrPin is
 * a screen and JCrsrTask is set. After a reset or a RESET instruction (the
 * ROM runs one at each start, then tests the RAM) nothing is written until
 * the guest has talked to register 3 of the mouse, as the ADB Manager does
 * when it sets up the bus, after the RAM test. A guest that has done that
 * and keeps memory that does not look like Mac OS's gets the relative
 * mouse. A guest that does not take a write (CrsrNew stays set) gets no
 * more till it does.
 *
 * The cursor task can run over a write, so the device looks again until
 * the guest has taken it. Moves and buttons reach the guest in the order
 * they came: a button waits until the guest has taken the move before it,
 * and the next move waits until the guest has polled the button, so a
 * click lands where the pointer went and a click is not taken for a drag.
 * The memory is read and written as Mac OS sees it. A board can say how
 * (adb_mouse_set_macos_mem()): on the q800 that is the 68040's supervisor
 * view, for MachTen runs its UNIX processes in user mode, with page tables
 * of their own. Without one, the CPU's view at the time is taken.
 *
 * A program sees a click only when it takes the mouseDown from the event
 * queue: TrackControl and the Finder then follow the pointer until the
 * mouseUp, and a click whose pointer has gone away is no click. So the
 * next move also waits until no mouse event is left in the queue, for a
 * second at most, and clicks sent at once land one after the other.
 */
#define MAC_EVENTQUEUE  0x14a   /* QHdr: flags, head, tail */
#define MAC_ROMBASE     0x2ae   /* long: where the ROM is */
#define MAC_MTEMP       0x828   /* Point (v, h): the mouse */
#define MAC_RAWMOUSE    0x82c   /* Point: the mouse, pinned */
#define MAC_CRSRPIN     0x834   /* Rect (top, left, bottom, right) */
#define MAC_CRSRNEW     0x8ce   /* byte: the mouse moved */
#define MAC_CRSRCOUPLE  0x8cf   /* byte: the cursor follows the mouse */
#define MAC_JCRSRTASK   0x8ee   /* long: the cursor task */
#define MAC_LOWMEM_END  0x8f2
#define MAC_DEVICELIST  0x8a8   /* handle: the first GDevice */
#define MAC_MMU32BIT    0xcb2   /* byte: 32-bit addressing */

#define GD_FLAGS        20      /* GDevice: word */
#define GD_NEXTGD       30      /* ... handle: the next one */
#define GD_RECT         34      /* ... Rect: where it is on the desktop */
#define GD_SCREEN       (1 << 13 | 1 << 15)     /* screenDevice, Active */

#define EVQ_TYPE        4       /* EvQEl: word, evType */
#define EVQ_WHAT        6       /* ... word: the event */
#define EV_TYPE         4       /* qType of an event queue element */
#define EV_MOUSEDOWN    1
#define EV_MOUSEUP      2

#define ABS_IDLE_MS     100     /* looks whether Mac OS runs this often */
#define ABS_BUSY_MS     5       /* ... and whether the guest took a move */
#define ABS_LOOKS_MAX   100     /* buttons wait for a move this many looks */
#define ABS_WRITES_MAX  4       /* writes of one position the guest lost */
#define ABS_OTHER_TICKS 10      /* idle looks till not Mac OS: relative */
#define ABS_EVT_MIN_MS  20      /* the guest posts a button's event by then */
#define ABS_EVT_MAX_MS  1000    /* moves wait this long for a busy program */

/* Read or write Mac OS's memory at @addr: true when it worked */
static bool mac_mem(MouseState *s, uint32_t addr, void *buf, int len,
                    bool is_write)
{
    if (s->abs_mem) {
        return s->abs_mem(s->abs_mem_opaque, addr, buf, len, is_write);
    }
    return first_cpu &&
           !cpu_memory_rw_debug(first_cpu, addr, buf, len, is_write);
}

typedef struct MacLowMem {
    int16_t raw[2];             /* v, h */
    int16_t pin[4];             /* top, left, bottom, right */
    uint8_t crsr_new, crsr_couple;
} MacLowMem;

/* Does low memory look like Mac OS's? Logical addresses, as Mac OS's */
static bool adb_mouse_abs_read(MouseState *s, MacLowMem *lm)
{
    uint8_t b[MAC_LOWMEM_END - MAC_MTEMP];
    uint8_t rom[4];
    uint32_t rombase, task;
    ADBMouseMacKind kind;
    int i;

    kind = s->abs_look ? s->abs_look(s->abs_mem_opaque) : ADB_MAC_MACOS;
    if (kind == ADB_MAC_NONE ||
        !mac_mem(s, MAC_MTEMP, b, sizeof(b), false)) {
        return false;
    }
    task = ldl_be_p(b + MAC_JCRSRTASK - MAC_MTEMP);
    if (kind == ADB_MAC_MACOS_PPC) {
        /* the cursor task is in the ROM, at 0xffc00000 */
        if (task < 0xffc00000 || (task & 1)) {
            return false;
        }
    } else {
        /* the ROM at 0x40800000, or 0x800000 in 24-bit mode */
        if (!mac_mem(s, MAC_ROMBASE, rom, sizeof(rom), false)) {
            return false;
        }
        rombase = ldl_be_p(rom);
        if ((rombase & 0x00ffffff) != 0x00800000 ||
            ((rombase >> 24) != 0x00 && (rombase >> 24) != 0x40)) {
            return false;
        }
        if (kind == ADB_MAC_MACOS && (!task || (task & 1))) {
            return false;
        }
    }
    for (i = 0; i < 2; i++) {
        lm->raw[i] = lduw_be_p(b + MAC_RAWMOUSE - MAC_MTEMP + 2 * i);
    }
    for (i = 0; i < 4; i++) {
        lm->pin[i] = lduw_be_p(b + MAC_CRSRPIN - MAC_MTEMP + 2 * i);
    }
    if (lm->pin[2] <= lm->pin[0] || lm->pin[3] <= lm->pin[1] ||
        lm->pin[2] - lm->pin[0] > 8192 || lm->pin[3] - lm->pin[1] > 8192) {
        return false;
    }
    lm->crsr_new = b[MAC_CRSRNEW - MAC_MTEMP];
    lm->crsr_couple = b[MAC_CRSRCOUPLE - MAC_MTEMP];
    return true;
}

/*
 * Where on Mac OS's desktop is the screen of @w x @h pixels? The one with
 * the menu bar is at 0,0; Monitors puts others around it. A screen is
 * known by its size: with none or two of that size, 0,0.
 */
static void adb_mouse_abs_screen(MouseState *s, int w, int h,
                                 int16_t *top, int16_t *left)
{
    uint8_t b[4], gd[GD_RECT + 8], m32;
    uint32_t hdl, p, mask;
    int found = 0, i;

    *top = *left = 0;
    if (!mac_mem(s, MAC_MMU32BIT, &m32, 1, false) ||
        !mac_mem(s, MAC_DEVICELIST, b, 4, false)) {
        return;
    }
    /* in 24-bit mode a master pointer has flags in its top byte */
    mask = m32 ? 0xffffffff : 0x00ffffff;
    hdl = ldl_be_p(b) & mask;
    for (i = 0; hdl && i < 16; i++) {
        if (!mac_mem(s, hdl, b, 4, false)) {
            return;
        }
        p = ldl_be_p(b) & mask;
        if (!p || !mac_mem(s, p, gd, sizeof(gd), false)) {
            return;
        }
        if ((lduw_be_p(gd + GD_FLAGS) & GD_SCREEN) == GD_SCREEN &&
            (int16_t)lduw_be_p(gd + GD_RECT + 4) -
            (int16_t)lduw_be_p(gd + GD_RECT) == h &&
            (int16_t)lduw_be_p(gd + GD_RECT + 6) -
            (int16_t)lduw_be_p(gd + GD_RECT + 2) == w) {
            if (found++) {
                *top = *left = 0;
                return;
            }
            *top = lduw_be_p(gd + GD_RECT);
            *left = lduw_be_p(gd + GD_RECT + 2);
        }
        hdl = ldl_be_p(gd + GD_NEXTGD) & mask;
    }
}

/* Is a mouse event in Mac OS's event queue, that no program took yet? */
static bool adb_mouse_abs_evt_pending(MouseState *s)
{
    uint8_t b[EVQ_WHAT + 2], m32;
    uint32_t p, mask;
    int what, i;

    if (!mac_mem(s, MAC_MMU32BIT, &m32, 1, false) ||
        !mac_mem(s, MAC_EVENTQUEUE + 2, b, 4, false)) {
        return false;
    }
    mask = m32 ? 0xffffffff : 0x00ffffff;
    p = ldl_be_p(b) & mask;
    for (i = 0; p && i < 64; i++) {
        if (!mac_mem(s, p, b, sizeof(b), false) ||
            lduw_be_p(b + EVQ_TYPE) != EV_TYPE) {
            return false;
        }
        what = lduw_be_p(b + EVQ_WHAT);
        if (what == EV_MOUSEDOWN || what == EV_MOUSEUP) {
            return true;
        }
        p = ldl_be_p(b) & mask;
    }
    return false;
}

/*
 * May a move go after the button the guest polled last? Not until a
 * program has taken its event, or a click would follow the pointer away
 */
static bool adb_mouse_abs_evt_done(MouseState *s)
{
    int64_t ms;
    bool pending;

    if (!s->abs_evt_wait) {
        return true;
    }
    ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) - s->abs_evt_ms;
    if (ms < ABS_EVT_MIN_MS) {
        return false;
    }
    pending = adb_mouse_abs_evt_pending(s);
    if (pending && ms < ABS_EVT_MAX_MS) {
        return false;
    }
    s->abs_evt_wait = false;
    trace_adb_device_mouse_abs_evt(ms, !pending);
    return true;
}

/* May the device write the pointer now? */
static bool adb_mouse_abs_ready(MouseState *s, MacLowMem *lm)
{
    if (!s->abs_armed || !adb_mouse_abs_read(s, lm)) {
        return false;
    }
    if (s->abs_stalled && !lm->crsr_new) {
        /* the guest took the write after all */
        s->abs_stalled = false;
    }
    return !s->abs_stalled;
}

/* Is position @a at or before @b? */
static bool abs_seq_le(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) <= 0;
}

/* The guest has the last write, or will not take it: buttons may go */
static void adb_mouse_abs_done(MouseState *s)
{
    s->abs_checking = false;
    if (!abs_seq_le(s->abs_wr_seq, s->abs_ok_seq)) {
        s->abs_ok_seq = s->abs_wr_seq;
    }
}

/* Buttons wait for no move, moves for no program */
static void adb_mouse_abs_release(MouseState *s)
{
    s->abs_checking = false;
    s->abs_ok_seq = s->abs_pos.seq;
    s->abs_evt_wait = false;
}

/* Has the guest moved the pointer from where it took it, as at boot? */
static bool adb_mouse_abs_moved(MouseState *s, MacLowMem *lm)
{
    return !s->abs_checking && !lm->crsr_new && s->abs_pos.seq &&
           s->abs_wr_seq == s->abs_pos.seq &&
           (lm->raw[0] != s->abs_wr_v || lm->raw[1] != s->abs_wr_h) &&
           s->abs_writes < ABS_WRITES_MAX;
}

/* Runs on the CPU between two instructions, so the guest sees all or none */
static void adb_mouse_abs_work(CPUState *cs, run_on_cpu_data data)
{
    MouseState *s = data.host_ptr;
    const ADBMouseAbsPos *want;
    bool rewrite = false, hold = false;
    int16_t top, left;
    MacLowMem lm;
    uint8_t p[4];

    s->abs_queued = false;
    if (!adb_mouse_abs_ready(s, &lm)) {
        adb_mouse_abs_release(s);
        return;
    }
    if (s->abs_checking) {
        if (lm.crsr_new) {
            /* the cursor task has not run yet */
            if (++s->abs_looks >= ABS_LOOKS_MAX) {
                s->abs_stalled = true;
                adb_mouse_abs_release(s);
                trace_adb_device_mouse_abs_stalled();
                return;
            }
        } else if (lm.raw[0] == s->abs_wr_v && lm.raw[1] == s->abs_wr_h) {
            adb_mouse_abs_done(s);
        } else if (s->abs_writes < ABS_WRITES_MAX) {
            /* it ran over the write */
            rewrite = true;
        } else {
            adb_mouse_abs_done(s);
        }
    } else if (adb_mouse_abs_moved(s, &lm)) {
        /* put it back where the host has it, a few times */
        rewrite = true;
    }

    /* the position the guest should have: where the next button came */
    want = &s->abs_pos;
    if (s->btnq_n) {
        if (abs_seq_le(s->btnq[0].pos.seq, s->abs_ok_seq)) {
            /* the guest has not polled that button: no move past it */
            hold = s->abs_btn_looks++ < ABS_LOOKS_MAX;
        } else {
            want = &s->btnq[0].pos;
        }
    }
    if (!hold && want->seq != s->abs_wr_seq && !adb_mouse_abs_evt_done(s)) {
        /* a program has not taken the last click yet */
        hold = true;
    }
    if (hold || want->seq == s->abs_wr_seq) {
        if (!rewrite) {
            return;
        }
    } else {
        /*
         * The cursor task pins the pointer to the screen it is on, or
         * moves it to the screen the position is on
         */
        adb_mouse_abs_screen(s, want->w, want->h, &top, &left);
        s->abs_wr_v = top + want->y;
        s->abs_wr_h = left + want->x;
        s->abs_wr_seq = want->seq;
        s->abs_writes = 0;
    }

    /* MTemp and RawMouse the same: the ROM takes a difference as a move */
    stw_be_p(p, s->abs_wr_v);
    stw_be_p(p + 2, s->abs_wr_h);
    mac_mem(s, MAC_MTEMP, p, 4, true);
    mac_mem(s, MAC_RAWMOUSE, p, 4, true);
    mac_mem(s, MAC_CRSRNEW, &lm.crsr_couple, 1, true);
    trace_adb_device_mouse_abs_write(s->abs_wr_h, s->abs_wr_v,
                                     s->abs_writes);
    s->abs_checking = true;
    s->abs_looks = 0;
    s->abs_writes++;
    if (!lm.crsr_couple) {
        /* a program holds the cursor still: it will not move */
        adb_mouse_abs_done(s);
    }
    timer_mod(s->abs_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ABS_BUSY_MS);
}

static void adb_mouse_abs_kick(MouseState *s)
{
    if (!s->abs_queued && first_cpu) {
        s->abs_queued = true;
        async_run_on_cpu(first_cpu, adb_mouse_abs_work,
                         RUN_ON_CPU_HOST_PTR(s));
    }
}

/* On the main loop: UIs hear of the change */
static void adb_mouse_abs_set_active(MouseState *s, bool on)
{
    if (on == s->abs_active) {
        return;
    }
    s->abs_active = on;
    trace_adb_device_mouse_abs_active(on);
    if (on) {
        qemu_input_handler_activate(s->abs_hs);
    } else {
        qemu_input_handler_deactivate(s->abs_hs);
    }
}

static void adb_mouse_abs_tick(void *opaque)
{
    MouseState *s = opaque;
    bool busy = false;
    MacLowMem lm;

    if (adb_mouse_abs_ready(s, &lm)) {
        s->abs_other = 0;
        adb_mouse_abs_set_active(s, true);
        busy = s->abs_checking || s->abs_wr_seq != s->abs_pos.seq ||
               s->btnq_n || adb_mouse_abs_moved(s, &lm);
        if (busy) {
            adb_mouse_abs_kick(s);
        }
    } else {
        adb_mouse_abs_release(s);
        if (!s->abs_armed || s->abs_stalled) {
            /* the ROM runs, Mac OS comes: absolute */
            s->abs_other = 0;
            adb_mouse_abs_set_active(s, true);
        } else if (s->abs_other < ABS_OTHER_TICKS &&
                   ++s->abs_other == ABS_OTHER_TICKS) {
            /* another system set up the bus */
            adb_mouse_abs_set_active(s, false);
        }
    }
    timer_mod(s->abs_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
              (busy ? ABS_BUSY_MS : ABS_IDLE_MS));
}

static void adb_mouse_abs_event(DeviceState *dev, QemuConsole *src,
                                QemuInputEvent *evt)
{
    MouseState *s = (MouseState *)dev;

    if (evt->type == INPUT_EVENT_KIND_ABS &&
        (evt->abs.axis == INPUT_AXIS_X || evt->abs.axis == INPUT_AXIS_Y)) {
        s->abs_ev[evt->abs.axis] = evt->abs.value;
        s->abs_con = src;
    }
}

static void adb_mouse_abs_sync(DeviceState *dev)
{
    MouseState *s = (MouseState *)dev;
    QemuConsole *con = s->abs_con ?: qemu_console_lookup_default();
    int w = MAX(1, qemu_console_get_width(con, 640));
    int h = MAX(1, qemu_console_get_height(con, 480));
    int range = INPUT_EVENT_ABS_MAX - INPUT_EVENT_ABS_MIN;
    int x, y;

    /* the inverse of the scaling of the UIs and lemu's pointer tools */
    x = ((int64_t)(s->abs_ev[INPUT_AXIS_X] - INPUT_EVENT_ABS_MIN) * (w - 1) +
         range / 2) / range;
    y = ((int64_t)(s->abs_ev[INPUT_AXIS_Y] - INPUT_EVENT_ABS_MIN) * (h - 1) +
         range / 2) / range;
    if (x == s->abs_pos.x && y == s->abs_pos.y && w == s->abs_pos.w &&
        h == s->abs_pos.h && s->abs_pos.seq) {
        return;
    }
    s->abs_pos.x = x;
    s->abs_pos.y = y;
    s->abs_pos.w = w;
    s->abs_pos.h = h;
    s->abs_pos.seq++;
    if (s->abs_armed && !s->abs_stalled) {
        /* buttons after it wait until the guest has taken it */
        adb_mouse_abs_kick(s);
        timer_mod(s->abs_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ABS_BUSY_MS);
    } else {
        /* kept for when Mac OS runs; buttons do not wait for it */
        s->abs_ok_seq = s->abs_pos.seq;
    }
}

static const QemuInputHandler adb_mouse_abs_handler = {
    .name  = "QEMU ADB Mouse (Mac OS absolute)",
    .mask  = INPUT_EVENT_MASK_ABS,
    .event = adb_mouse_abs_event,
    .sync  = adb_mouse_abs_sync,
};

/* After a reset the ROM tests RAM: write nothing till the guest is up */
static void adb_mouse_abs_disarm(MouseState *s, const char *why)
{
    trace_adb_device_mouse_abs_disarm(why);
    s->abs_armed = false;
    s->abs_stalled = false;
    s->abs_other = 0;
    adb_mouse_abs_release(s);
    s->btnq_n = 0;
    if (s->abs_pos.seq) {
        /* once Mac OS runs again, its pointer goes where the host's is */
        s->abs_wr_seq = s->abs_pos.seq - 1;
    }
}

void adb_mouse_set_macos_mem(DeviceState *dev, ADBMouseMacMemFn fn,
                             ADBMouseMacLookFn look, void *opaque)
{
    MouseState *s = ADB_MOUSE(dev);

    s->abs_mem = fn;
    s->abs_look = look;
    s->abs_mem_opaque = opaque;
}

void adb_mouse_guest_reset(DeviceState *dev)
{
    MouseState *s = ADB_MOUSE(dev);

    if (s->macos_abs) {
        adb_mouse_abs_disarm(s, "RESET instruction");
    }
}

/* A button change, to go to the guest after the move before it */
static void adb_mouse_btn_queue(MouseState *s)
{
    int last = s->btnq_n ? s->btnq[s->btnq_n - 1].state
                         : s->last_buttons_state;

    if (s->buttons_state == last) {
        return;
    }
    if (s->btnq_n == ADB_MOUSE_BTN_QUEUE) {
        s->btnq_n--;
    }
    s->btnq[s->btnq_n].state = s->buttons_state;
    s->btnq[s->btnq_n].pos = s->abs_pos;
    s->btnq_n++;
}

/* The buttons the guest gets at this poll */
static int adb_mouse_buttons_next(MouseState *s)
{
    if (!s->macos_abs) {
        return s->buttons_state;
    }
    while (s->btnq_n && s->btnq[0].state == s->last_buttons_state) {
        /* no change, as after the queue was full: it would stay forever */
        s->btnq_n--;
        memmove(&s->btnq[0], &s->btnq[1], s->btnq_n * sizeof(s->btnq[0]));
    }
    if (s->btnq_n && abs_seq_le(s->btnq[0].pos.seq, s->abs_ok_seq)) {
        return s->btnq[0].state;
    }
    return s->last_buttons_state;
}

static void adb_mouse_buttons_taken(MouseState *s, int buttons)
{
    if (s->macos_abs && s->btnq_n && s->btnq[0].state == buttons &&
        abs_seq_le(s->btnq[0].pos.seq, s->abs_ok_seq)) {
        s->btnq_n--;
        memmove(&s->btnq[0], &s->btnq[1], s->btnq_n * sizeof(s->btnq[0]));
        s->abs_btn_looks = 0;
        if (s->abs_armed) {
            /* the move after it may go once a program has taken it */
            s->abs_evt_wait = true;
            s->abs_evt_ms = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
            adb_mouse_abs_kick(s);
        }
    }
    s->last_buttons_state = buttons;
}

static void adb_mouse_handle_event(DeviceState *dev, QemuConsole *src,
                                   QemuInputEvent *evt)
{
    MouseState *s = (MouseState *)dev;
    static const int bmap[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT]   = ADB_MOUSE_BUTTON_LEFT,
        [INPUT_BUTTON_RIGHT]  = ADB_MOUSE_BUTTON_RIGHT,
    };

    switch (evt->type) {
    case INPUT_EVENT_KIND_REL:
        if (evt->rel.axis == INPUT_AXIS_X) {
            s->dx += evt->rel.value;
        } else if (evt->rel.axis == INPUT_AXIS_Y) {
            s->dy += evt->rel.value;
        }
        break;

    case INPUT_EVENT_KIND_BTN:
        if (ADB_DEVICE(s)->handler == ADB_MOUSE_HANDLER_EXT &&
            evt->btn.down) {
            if (evt->btn.button == INPUT_BUTTON_WHEEL_UP) {
                s->dz--;
            } else if (evt->btn.button == INPUT_BUTTON_WHEEL_DOWN) {
                s->dz++;
            }
        }
        if (bmap[evt->btn.button]) {
            if (evt->btn.down) {
                s->buttons_state |= bmap[evt->btn.button];
            } else {
                s->buttons_state &= ~bmap[evt->btn.button];
            }
            if (s->macos_abs) {
                adb_mouse_btn_queue(s);
            }
        }
        break;

    default:
        /* keep gcc happy */
        break;
    }
}

static void adb_mouse_set_handler(MouseState *s, int handler)
{
    ADBDevice *d = ADB_DEVICE(s);

    if (handler == 1 || handler == 2 ||
        (handler == ADB_MOUSE_HANDLER_EXT && s->extended)) {
        d->handler = handler;
    }
    if (d->handler != ADB_MOUSE_HANDLER_EXT) {
        s->dz = 0;
        s->wheel_down = 0;
    }
}

/* The guest reads at most 63 counts an axis a poll: what is left */
static int adb_mouse_backlog(DeviceState *dev)
{
    MouseState *s = (MouseState *)dev;

    return abs(s->dx) + abs(s->dy);
}

static const QemuInputHandler adb_mouse_handler = {
    .name  = "QEMU ADB Mouse",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_REL,
    .event = adb_mouse_handle_event,
    .backlog = adb_mouse_backlog,
    /*
     * We do not need the .sync handler because unlike e.g. PS/2 where async
     * mouse events are sent over the serial port, an ADB mouse is constantly
     * polled by the host via the adb_mouse_poll() callback.
     */
};

static int adb_mouse_poll(ADBDevice *d, uint8_t *obuf)
{
    MouseState *s = ADB_MOUSE(d);
    int buttons = adb_mouse_buttons_next(s);
    int dx, dy;

    if (s->last_buttons_state == buttons &&
        s->dx == 0 && s->dy == 0 && s->dz == 0 && !s->wheel_down) {
        return 0;
    }

    dx = s->dx;
    if (dx < -63) {
        dx = -63;
    } else if (dx > 63) {
        dx = 63;
    }

    dy = s->dy;
    if (dy < -63) {
        dy = -63;
    } else if (dy > 63) {
        dy = 63;
    }

    s->dx -= dx;
    s->dy -= dy;
    adb_mouse_buttons_taken(s, buttons);

    if (d->handler == ADB_MOUSE_HANDLER_EXT) {
        /* the higher bits of the motion are its sign, the buttons are up */
        obuf[2] = obuf[3] = 0x88 | (dy < 0 ? 0x70 : 0) | (dx < 0 ? 0x07 : 0);
        if (s->wheel_down) {
            s->wheel_down = 0;
        } else if (s->dz < 0) {
            s->dz++;
            s->wheel_down = ADB_MOUSE_EXT_UP;
            obuf[2] &= ~ADB_MOUSE_EXT_UP;
        } else if (s->dz > 0) {
            s->dz--;
            s->wheel_down = ADB_MOUSE_EXT_DOWN;
            obuf[3] &= ~ADB_MOUSE_EXT_DOWN;
        }
    }

    dx &= 0x7f;
    dy &= 0x7f;

    if (!(buttons & ADB_MOUSE_BUTTON_LEFT)) {
        dy |= 0x80;
    }
    if (!(buttons & ADB_MOUSE_BUTTON_RIGHT)) {
        dx |= 0x80;
    }

    obuf[0] = dy;
    obuf[1] = dx;
    return d->handler == ADB_MOUSE_HANDLER_EXT ? 4 : 2;
}

static int adb_mouse_request(ADBDevice *d, uint8_t *obuf,
                             const uint8_t *buf, int len)
{
    MouseState *s = ADB_MOUSE(d);
    int cmd, reg, olen;

    if ((buf[0] & 0x0f) == ADB_FLUSH) {
        /* flush mouse fifo */
        s->buttons_state = s->last_buttons_state;
        s->btnq_n = 0;
        s->dx = 0;
        s->dy = 0;
        s->dz = 0;
        s->wheel_down = 0;
        trace_adb_device_mouse_flush();
        return 0;
    }

    cmd = buf[0] & 0xc;
    reg = buf[0] & 0x3;
    olen = 0;
    if (s->macos_abs && reg == 3 && !s->abs_armed) {
        /* the guest sets up the bus: its RAM test is over */
        s->abs_armed = true;
        trace_adb_device_mouse_abs_armed();
    }
    switch (cmd) {
    case ADB_WRITEREG:
        trace_adb_device_mouse_writereg(reg, buf[1]);
        switch (reg) {
        case 2:
            break;
        case 3:
            /*
             * MacOS 9 has a bug in its ADB driver whereby after configuring
             * the ADB bus devices it sends another write of invalid length
             * to reg 3. Make sure we ignore it to prevent an address clash
             * with the previous device.
             */
            if (len != 3) {
                return 0;
            }

            switch (buf[2]) {
            case ADB_CMD_SELF_TEST:
                break;
            case ADB_CMD_CHANGE_ID:
            case ADB_CMD_CHANGE_ID_AND_ACT:
            case ADB_CMD_CHANGE_ID_AND_ENABLE:
                d->devaddr = buf[1] & 0xf;
                trace_adb_device_mouse_request_change_addr(d->devaddr);
                break;
            default:
                d->devaddr = buf[1] & 0xf;
                /*
                 * we support handlers:
                 * 0x01: Classic Apple Mouse Protocol / 100 cpi operations
                 * 0x02: Classic Apple Mouse Protocol / 200 cpi operations
                 * 0x04: Extended Apple Mouse Protocol, if "extended" is on
                 * we don't support handlers (at least):
                 * 0x03: Mouse systems A3 trackball
                 * 0x2f: Microspeed mouse
                 * 0x42: Macally
                 * 0x5f: Microspeed mouse
                 * 0x66: Microspeed mouse
                 */
                adb_mouse_set_handler(s, buf[2]);

                trace_adb_device_mouse_request_change_addr_and_handler(
                    d->devaddr, d->handler);
                break;
            }
        }
        break;
    case ADB_READREG:
        switch (reg) {
        case 0:
            olen = adb_mouse_poll(d, obuf);
            break;
        case 1:
            if (d->handler == ADB_MOUSE_HANDLER_EXT) {
                /* who made it, counts an inch, a mouse, its buttons */
                memcpy(obuf, "lemu", 4);
                stw_be_p(obuf + 4, ADB_MOUSE_EXT_CPI);
                obuf[6] = 1;
                obuf[7] = ADB_MOUSE_EXT_BUTTONS;
                olen = 8;
            }
            break;
        case 3:
            obuf[0] = d->devaddr;
            obuf[1] = d->handler;
            olen = 2;
            break;
        }
        if (olen) {
            /* with no data obuf holds what the last device left */
            trace_adb_device_mouse_readreg(reg, obuf[0], obuf[1]);
        }
        break;
    }
    return olen;
}

static bool adb_mouse_has_data(ADBDevice *d)
{
    MouseState *s = ADB_MOUSE(d);

    return !(s->last_buttons_state == adb_mouse_buttons_next(s) &&
             s->dx == 0 && s->dy == 0 && s->dz == 0 && !s->wheel_down);
}

static void adb_mouse_reset(DeviceState *dev)
{
    ADBDevice *d = ADB_DEVICE(dev);
    MouseState *s = ADB_MOUSE(dev);

    d->handler = 2;
    d->devaddr = ADB_DEVID_MOUSE;
    s->last_buttons_state = s->buttons_state = 0;
    s->dx = s->dy = s->dz = 0;
    s->wheel_down = 0;
    if (s->macos_abs) {
        adb_mouse_abs_disarm(s, "reset");
    }
}

static bool adb_mouse_abs_needed(void *opaque)
{
    return ((MouseState *)opaque)->macos_abs;
}

static const VMStateDescription vmstate_adb_mouse_abs = {
    .name = "adb_mouse/macos_abs",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = adb_mouse_abs_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(abs_armed, MouseState),
        VMSTATE_END_OF_LIST()
    }
};

static bool adb_mouse_wheel_needed(void *opaque)
{
    return ((MouseState *)opaque)->wheel_down;
}

static const VMStateDescription vmstate_adb_mouse_wheel = {
    .name = "adb_mouse/wheel",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = adb_mouse_wheel_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(wheel_down, MouseState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_adb_mouse = {
    .name = "adb_mouse",
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(parent_obj, MouseState, 0, vmstate_adb_device,
                       ADBDevice),
        VMSTATE_INT32(buttons_state, MouseState),
        VMSTATE_INT32(last_buttons_state, MouseState),
        VMSTATE_INT32(dx, MouseState),
        VMSTATE_INT32(dy, MouseState),
        VMSTATE_INT32(dz, MouseState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_adb_mouse_abs,
        &vmstate_adb_mouse_wheel,
        NULL
    }
};

static void adb_mouse_realizefn(DeviceState *dev, Error **errp)
{
    MouseState *s = ADB_MOUSE(dev);
    ADBMouseClass *amc = ADB_MOUSE_GET_CLASS(dev);

    amc->parent_realize(dev, errp);

    s->hs = qemu_input_handler_register(dev, &adb_mouse_handler);
    if (s->macos_abs) {
        /* absolute till another system sets up the bus */
        s->abs_hs = qemu_input_handler_register(dev, &adb_mouse_abs_handler);
        adb_mouse_abs_set_active(s, true);
        s->abs_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, adb_mouse_abs_tick, s);
        timer_mod(s->abs_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + ABS_IDLE_MS);
    }
}

static const Property adb_mouse_properties[] = {
    /* an absolute pointer for classic Mac OS: see adb_mouse_abs_read() */
    DEFINE_PROP_BOOL("macos-abs", MouseState, macos_abs, false),
    /* the Extended Mouse Protocol, with the wheel, if the guest asks for it */
    DEFINE_PROP_BOOL("extended", MouseState, extended, false),
};

static void adb_mouse_initfn(Object *obj)
{
    ADBDevice *d = ADB_DEVICE(obj);

    d->devaddr = ADB_DEVID_MOUSE;
}

static void adb_mouse_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ADBDeviceClass *adc = ADB_DEVICE_CLASS(oc);
    ADBMouseClass *amc = ADB_MOUSE_CLASS(oc);

    device_class_set_parent_realize(dc, adb_mouse_realizefn,
                                    &amc->parent_realize);
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);

    device_class_set_props(dc, adb_mouse_properties);
    adc->devreq = adb_mouse_request;
    adc->devhasdata = adb_mouse_has_data;
    device_class_set_legacy_reset(dc, adb_mouse_reset);
    dc->vmsd = &vmstate_adb_mouse;
}

static const TypeInfo adb_mouse_type_info = {
    .name = TYPE_ADB_MOUSE,
    .parent = TYPE_ADB_DEVICE,
    .instance_size = sizeof(MouseState),
    .instance_init = adb_mouse_initfn,
    .class_init = adb_mouse_class_init,
    .class_size = sizeof(ADBMouseClass),
};

static void adb_mouse_register_types(void)
{
    type_register_static(&adb_mouse_type_info);
}

type_init(adb_mouse_register_types)
