/*
 * QTest: the Sun keyboard and mouse on the two channels of one ESCC
 *
 * On a sun4m machine the keyboard is channel A and the mouse channel B of
 * one chip, with one interrupt for both. SunOS 4 reads RR2 of channel B to
 * learn which one to service. When a keyboard byte and a mouse byte wait
 * together, RR2 must name the keyboard first and the mouse after it, RR3
 * must show both, and the interrupt must stay up until both are read and
 * go down then. Each key must give one code when it goes down and one when
 * it comes up, also Caps Lock and a key that the host repeats, and the
 * mouse must send whole packets of five bytes. A channel reset must take
 * the interrupt down. The wheel must send nothing unless sunmouse-wheel is
 * on, and then one byte between two packets.
 *
 * The mouse sends at 1200 baud. With its channel at another rate the
 * guest receives what a real receiver would: other characters and breaks,
 * from which Solaris's ms module finds the mouse's rate.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

/* SPARCstation 5: the chip, with a register every 2 bytes */
#define ESCC            0x71000000ULL
#define MS_CTRL         (ESCC + 0)
#define MS_DATA         (ESCC + 2)
#define KBD_CTRL        (ESCC + 4)
#define KBD_DATA        (ESCC + 6)

/* The pending interrupts of the machine, and the one of this chip */
#define INTCTL_PENDING  0x71e10000ULL
#define KBD_MS_IRQ      (1 << 14)

#define WR0_RES_EXT_INT 0x10
#define WR1_RXINTALL    0x10
#define WR1_EXTINT      0x01
#define WR3_RX8_EN      0xc1    /* 8 bits a character, receiver on */
#define WR4_X16_1STOP   0x44    /* x16 clock, 1 stop bit, no parity */
#define WR9_RESET_A     0x80
#define WR14_BRG_EN     0x01
#define WR15_BRKIE      0x80

#define RR0_RXAV        0x01
#define RR0_BRK         0x80

#define RR3_RXINTA      0x20
#define RR3_RXINTB      0x04

/* RR2 of channel B with the status in bits 1 to 3 */
#define RR2_RXINTA      0x0c
#define RR2_RXINTB      0x04
#define RR2_NOINT       0x06

#define SUN_KEY_SHIFT   0x63
#define SUN_KEY_CAPS    0x77
#define SUN_KEY_X       0x65
#define SUN_KEY_CTRL    0x4c
#define SUN_KEY_UP      0x80

#define MS_START        0x87    /* start of a packet, no button down */

/* The channels' clock, 4.9152 MHz / 2; the rate is clock / 16 / (BRG + 2) */
#define ESCC_PCLK       2457600
#define BRG(baud)       (ESCC_PCLK / 16 / (baud) - 2)

static uint8_t rreg(QTestState *qts, uint64_t ctrl, uint8_t reg)
{
    qtest_writeb(qts, ctrl, reg);
    return qtest_readb(qts, ctrl);
}

static void wreg(QTestState *qts, uint64_t ctrl, uint8_t reg, uint8_t val)
{
    qtest_writeb(qts, ctrl, reg);
    qtest_writeb(qts, ctrl, val);
}

static bool irq(QTestState *qts)
{
    return qtest_readl(qts, INTCTL_PENDING) & KBD_MS_IRQ;
}

/* The mouse's channel at @baud, 8N1, as the guest's zs driver sets it */
static void ms_baud(QTestState *qts, int baud)
{
    wreg(qts, MS_CTRL, 4, WR4_X16_1STOP);
    wreg(qts, MS_CTRL, 3, WR3_RX8_EN);
    wreg(qts, MS_CTRL, 12, BRG(baud) & 0xff);
    wreg(qts, MS_CTRL, 13, BRG(baud) >> 8);
    wreg(qts, MS_CTRL, 14, WR14_BRG_EN);
}

static QTestState *start_with(const char *args)
{
    QTestState *qts = qtest_initf("-machine SS-5 -display none %s", args);

    wreg(qts, KBD_CTRL, 1, WR1_RXINTALL);
    wreg(qts, MS_CTRL, 1, WR1_RXINTALL);
    ms_baud(qts, 1200);
    return qts;
}

static QTestState *start(void)
{
    return start_with("");
}

static void key(QTestState *qts, const char *qcode, bool down)
{
    qtest_qmp_assert_success(qts,
        "{ 'execute': 'input-send-event', 'arguments': { 'events': ["
        "  { 'type': 'key', 'data': { 'down': %i,"
        "    'key': { 'type': 'qcode', 'data': %s } } } ] } }", down, qcode);
}

static void move(QTestState *qts, int dx)
{
    qtest_qmp_assert_success(qts,
        "{ 'execute': 'input-send-event', 'arguments': { 'events': ["
        "  { 'type': 'rel', 'data': { 'axis': 'x', 'value': %d } } ] } }",
        dx);
}

/* Turn the wheel, down if steps is positive */
static void wheel(QTestState *qts, int steps)
{
    const char *button = steps > 0 ? "wheel-down" : "wheel-up";
    int i;

    for (i = 0; i < abs(steps); i++) {
        qtest_qmp_assert_success(qts,
            "{ 'execute': 'input-send-event', 'arguments': { 'events': ["
            "  { 'type': 'btn', 'data': { 'down': true, 'button': %s } },"
            "  { 'type': 'btn', 'data': { 'down': false, 'button': %s } }"
            "] } }", button, button);
    }
}

/* Read all that the keyboard has sent, up to len codes */
static int kbd_read(QTestState *qts, uint8_t *buf, int len)
{
    int n = 0;

    while (n < len && (rreg(qts, KBD_CTRL, 0) & 1)) {
        buf[n++] = qtest_readb(qts, KBD_DATA);
    }
    return n;
}

/* RR1 after a reset: nothing is left to send, on both channels */
static void test_all_sent(void)
{
    QTestState *qts = qtest_init("-machine SS-5 -display none");

    g_assert_cmphex(rreg(qts, KBD_CTRL, 1), ==, 0x07);
    g_assert_cmphex(rreg(qts, MS_CTRL, 1), ==, 0x07);
    qtest_system_reset(qts);
    g_assert_cmphex(rreg(qts, KBD_CTRL, 1), ==, 0x07);
    g_assert_cmphex(rreg(qts, MS_CTRL, 1), ==, 0x07);
    qtest_quit(qts);
}

/* Read a packet of the mouse, with motion in x only, and return the motion */
static int packet(QTestState *qts, int *first, int *second)
{
    int x1, x2;

    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, MS_START);
    x1 = (int8_t)qtest_readb(qts, MS_DATA);
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);
    x2 = (int8_t)qtest_readb(qts, MS_DATA);
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);
    if (first) {
        *first = x1;
        *second = x2;
    }
    return x1 + x2;
}

static void test_kbd_and_mouse(void)
{
    QTestState *qts = start();
    int i;

    g_assert_false(irq(qts));
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_NOINT);
    g_assert_cmphex(rreg(qts, KBD_CTRL, 3), ==, 0);

    /* A key goes down, then the mouse moves, before the guest reads */
    key(qts, "shift", true);
    move(qts, 2);

    g_assert_true(irq(qts));
    g_assert_cmphex(rreg(qts, KBD_CTRL, 3), ==, RR3_RXINTA | RR3_RXINTB);
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_RXINTA);

    /* The keyboard is read: now the mouse is the one to service */
    g_assert_cmphex(qtest_readb(qts, KBD_DATA), ==, SUN_KEY_SHIFT);
    g_assert_true(irq(qts));
    g_assert_cmphex(rreg(qts, KBD_CTRL, 3), ==, RR3_RXINTB);
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_RXINTB);

    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, MS_START);
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_RXINTB);
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 2);

    /* The key comes up in the middle of the mouse packet: it goes first */
    key(qts, "shift", false);
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_RXINTA);
    g_assert_cmphex(qtest_readb(qts, KBD_DATA), ==,
                    SUN_KEY_SHIFT | SUN_KEY_UP);
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_RXINTB);

    for (i = 0; i < 3; i++) {
        g_assert_true(irq(qts));
        g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);
    }

    /* All read: nothing pending, and the interrupt is down */
    g_assert_false(irq(qts));
    g_assert_cmphex(rreg(qts, KBD_CTRL, 3), ==, 0);
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_NOINT);

    /* The mouse first, the keyboard after it */
    move(qts, -3);
    key(qts, "ctrl", true);
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_RXINTA);
    for (i = 0; i < 5; i++) {
        qtest_readb(qts, MS_DATA);
    }
    /* Only the keyboard is left: its interrupt must not be lost */
    g_assert_true(irq(qts));
    g_assert_cmphex(rreg(qts, KBD_CTRL, 3), ==, RR3_RXINTA);
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_RXINTA);
    g_assert_cmphex(qtest_readb(qts, KBD_DATA), ==, SUN_KEY_CTRL);
    g_assert_false(irq(qts));

    qtest_quit(qts);
}

static void test_keys(void)
{
    QTestState *qts = start();
    uint8_t buf[16];
    int n;

    /* Caps Lock twice: each press and each release is sent */
    key(qts, "caps_lock", true);
    key(qts, "caps_lock", false);
    key(qts, "caps_lock", true);
    key(qts, "caps_lock", false);
    n = kbd_read(qts, buf, sizeof(buf));
    g_assert_cmpint(n, ==, 4);
    g_assert_cmphex(buf[0], ==, SUN_KEY_CAPS);
    g_assert_cmphex(buf[1], ==, SUN_KEY_CAPS | SUN_KEY_UP);
    g_assert_cmphex(buf[2], ==, SUN_KEY_CAPS);
    g_assert_cmphex(buf[3], ==, SUN_KEY_CAPS | SUN_KEY_UP);

    /* The host repeats a held key: the Sun keyboard does not */
    key(qts, "x", true);
    key(qts, "x", true);
    key(qts, "x", true);
    key(qts, "x", false);
    n = kbd_read(qts, buf, sizeof(buf));
    g_assert_cmpint(n, ==, 2);
    g_assert_cmphex(buf[0], ==, SUN_KEY_X);
    g_assert_cmphex(buf[1], ==, SUN_KEY_X | SUN_KEY_UP);

    /* Left and right Control are one key: up with the last of them */
    key(qts, "ctrl", true);
    key(qts, "ctrl_r", true);
    key(qts, "ctrl", false);
    key(qts, "ctrl_r", false);
    n = kbd_read(qts, buf, sizeof(buf));
    g_assert_cmpint(n, ==, 2);
    g_assert_cmphex(buf[0], ==, SUN_KEY_CTRL);
    g_assert_cmphex(buf[1], ==, SUN_KEY_CTRL | SUN_KEY_UP);

    /* A key that the Sun keyboard does not have sends nothing */
    key(qts, "volumeup", true);
    key(qts, "volumeup", false);
    g_assert_cmpint(kbd_read(qts, buf, sizeof(buf)), ==, 0);

    qtest_quit(qts);
}

static void test_mouse_packets(void)
{
    QTestState *qts = start();
    int i, n, sum = 0;

    /*
     * The guest reads nothing while the mouse moves 100 times, and once
     * by more than fits in one packet. All of the motion must arrive, in
     * whole packets.
     */
    for (i = 0; i < 100; i++) {
        move(qts, 1);
    }
    move(qts, 300);

    for (n = 0; n < 100 && (rreg(qts, MS_CTRL, 0) & 1); n++) {
        sum += packet(qts, NULL, NULL);
    }
    g_assert_cmpint(sum, ==, 400);
    /* 2 packets waited, then the rest came 127 at a time */
    g_assert_cmpint(n, ==, 6);
    g_assert_false(irq(qts));

    qtest_quit(qts);
}

/*
 * NetBSD takes 0x80 to 0x8f and 0xc0 to 0xcf for the start of a packet also
 * where a movement is due. None of that size may be sent, and none of the
 * motion may be lost.
 *
 * Linux moves the pointer by half of the first pair too far and back again
 * when nothing follows in the second: that must be half as much or more,
 * but for the rounding, and go the same way.
 */
static void test_mouse_pairs(void)
{
    QTestState *qts = start();
    int dx, sum, x1, x2;

    for (dx = -130; dx <= 130; dx++) {
        move(qts, dx);
        for (sum = 0; rreg(qts, MS_CTRL, 0) & 1;) {
            sum += packet(qts, &x1, &x2);
            g_assert_cmphex(x1 & 0xb0, !=, 0x80);
            g_assert_cmphex(x2 & 0xb0, !=, 0x80);
            g_assert_cmpint(x1 * x2, >=, 0);
            g_assert_cmpint(abs(x2), >=, abs(x1) / 2 - 1);
            g_assert_cmpint(abs(x2), <=, abs(x1));
        }
        g_assert_cmpint(sum, ==, dx);
    }

    qtest_quit(qts);
}

/* No Sun mouse has a wheel: without the property the guest sees nothing */
static void test_wheel_off(void)
{
    QTestState *qts = start();

    wheel(qts, 3);
    wheel(qts, -3);
    g_assert_false(irq(qts));
    g_assert_cmphex(rreg(qts, MS_CTRL, 0) & 1, ==, 0);

    move(qts, 2);
    g_assert_cmpint(packet(qts, NULL, NULL), ==, 2);
    g_assert_false(irq(qts));

    qtest_quit(qts);
}

/*
 * The steps are one byte, 0x91 to 0x97 or 0x99 to 0x9f, between two whole
 * packets. Steps that the guest is slow to read add up, and none is lost.
 */
static void test_wheel(void)
{
    QTestState *qts = start_with("-global escc.sunmouse-wheel=on");
    int i, sum, n, moved = 0;
    uint8_t c;

    wheel(qts, 1);
    g_assert_true(irq(qts));
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0x91);
    g_assert_false(irq(qts));
    wheel(qts, -1);
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0x9f);
    g_assert_false(irq(qts));

    for (i = 1; i >= -1; i -= 2) {
        wheel(qts, 100 * i);
        for (sum = n = 0; n < 101 && (rreg(qts, MS_CTRL, 0) & 1); n++) {
            c = qtest_readb(qts, MS_DATA);
            g_assert_cmphex(c & 0xf0, ==, 0x90);
            g_assert_cmphex(c & 0x07, !=, 0);
            sum += (c & 8) ? (c & 0xf) - 16 : (c & 0xf);
        }
        g_assert_cmpint(sum, ==, 100 * i);
        g_assert_false(irq(qts));
    }

    /* Together with motion, with a guest that falls behind */
    for (i = 0; i < 50; i++) {
        move(qts, 1);
        wheel(qts, 1);
    }
    for (sum = n = 0; n < 200 && (rreg(qts, MS_CTRL, 0) & 1); n++) {
        c = qtest_readb(qts, MS_DATA);
        if ((c & 0xf0) == 0x90) {
            sum += c & 0xf;
            continue;
        }
        g_assert_cmphex(c, ==, MS_START);
        moved += (int8_t)qtest_readb(qts, MS_DATA);
        g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);
        moved += (int8_t)qtest_readb(qts, MS_DATA);
        g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);
    }
    g_assert_cmpint(sum, ==, 50);
    g_assert_cmpint(moved, ==, 50);
    g_assert_false(irq(qts));

    qtest_quit(qts);
}

/*
 * What the mouse channel receives of one packet, read the way the zs
 * driver does: a character, or a break (RR0's Break/Abort bit, then the
 * NUL that its end leaves). Returns the characters, -1 for a break.
 */
static int ms_receive(QTestState *qts, int *got, int max)
{
    int n = 0, i;

    for (i = 0; i < 100 && n < max; i++) {
        uint8_t rr0 = rreg(qts, MS_CTRL, 0);

        if (rr0 & RR0_BRK) {
            got[n++] = -1;
            /* the break ends a character time later: the NUL comes */
            wreg(qts, MS_CTRL, 0, WR0_RES_EXT_INT);
            qtest_clock_step(qts, 10 * 1000 * 1000);
            g_assert_cmphex(rreg(qts, MS_CTRL, 0) & RR0_BRK, ==, 0);
            g_assert_cmphex(rreg(qts, MS_CTRL, 0) & RR0_RXAV, ==, RR0_RXAV);
            g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);
        } else if (rr0 & RR0_RXAV) {
            got[n++] = qtest_readb(qts, MS_DATA);
        } else {
            qtest_clock_step(qts, 10 * 1000 * 1000);
            if (!(rreg(qts, MS_CTRL, 0) & (RR0_RXAV | RR0_BRK))) {
                break;
            }
        }
    }
    return n;
}

static void test_mouse_baud(void)
{
    QTestState *qts = start();
    /* 0x87 0x01 0x00 0x00 0x00 sampled at 9600 and 4800 baud */
    static const int at_9600[] = { 0x80, -1, 0x80, -1, -1, -1, -1 };
    static const int at_4800[] = { 0xf8, -1, 0x78, -1, -1, -1, -1 };
    static const int at_1200[] = { MS_START, 1, 0, 0, 0 };
    int got[32], n, i;

    /* 1200 baud: the packet as it was sent */
    move(qts, 1);
    n = ms_receive(qts, got, ARRAY_SIZE(got));
    g_assert_cmpint(n, ==, ARRAY_SIZE(at_1200));
    for (i = 0; i < n; i++) {
        g_assert_cmphex(got[i], ==, at_1200[i]);
    }

    /* 9600 baud: each 1200 baud bit is 8 of the receiver's */
    ms_baud(qts, 9600);
    move(qts, 1);
    n = ms_receive(qts, got, ARRAY_SIZE(got));
    g_assert_cmpint(n, ==, ARRAY_SIZE(at_9600));
    for (i = 0; i < n; i++) {
        g_assert_cmpint(got[i], ==, at_9600[i]);
    }

    /* 4800 baud */
    ms_baud(qts, 4800);
    move(qts, 1);
    n = ms_receive(qts, got, ARRAY_SIZE(got));
    g_assert_cmpint(n, ==, ARRAY_SIZE(at_4800));
    for (i = 0; i < n; i++) {
        g_assert_cmpint(got[i], ==, at_4800[i]);
    }

    /* Back at 1200 baud nothing is left over, and the motion arrives */
    ms_baud(qts, 1200);
    move(qts, -5);
    n = ms_receive(qts, got, ARRAY_SIZE(got));
    g_assert_cmpint(n, ==, 5);
    g_assert_cmphex(got[0], ==, MS_START);
    g_assert_cmpint((int8_t)got[1], ==, -4);
    g_assert_cmpint((int8_t)got[3], ==, -1);
    g_assert_false(irq(qts));

    qtest_quit(qts);
}

static void test_channel_reset(void)
{
    QTestState *qts = start();

    key(qts, "x", true);
    g_assert_true(irq(qts));
    g_assert_cmphex(rreg(qts, KBD_CTRL, 3), ==, RR3_RXINTA);

    /* The guest resets channel A: the key code and its interrupt are gone */
    wreg(qts, KBD_CTRL, 9, WR9_RESET_A);
    g_assert_false(irq(qts));
    g_assert_cmphex(rreg(qts, KBD_CTRL, 3), ==, 0);
    g_assert_cmphex(rreg(qts, MS_CTRL, 2), ==, RR2_NOINT);

    qtest_quit(qts);
}

/*
 * ms_receive() with the external/status interrupt on, as Linux's zs driver
 * has it: the end of a break latches RR0 too, and the driver takes it
 * (resets the external/status interrupts) after the NUL. Stops at the
 * start of the @last-th break, left on.
 */
static int ms_receive_ext(QTestState *qts, int *got, int max, int last)
{
    int n = 0, breaks = 0, i;

    for (i = 0; i < 100 && n < max; i++) {
        uint8_t rr0 = rreg(qts, MS_CTRL, 0);

        if (rr0 & RR0_BRK) {
            got[n++] = -1;
            if (++breaks == last) {
                break;
            }
            /* A read of the empty receiver brings nothing while it is on */
            qtest_readb(qts, MS_DATA);
            g_assert_cmphex(rreg(qts, MS_CTRL, 0) & RR0_RXAV, ==, 0);
            wreg(qts, MS_CTRL, 0, WR0_RES_EXT_INT);
            qtest_clock_step(qts, 10 * 1000 * 1000);
            g_assert_cmphex(rreg(qts, MS_CTRL, 0) & RR0_BRK, ==, 0);
            g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);
            wreg(qts, MS_CTRL, 0, WR0_RES_EXT_INT);
        } else if (rr0 & RR0_RXAV) {
            got[n++] = qtest_readb(qts, MS_DATA);
        } else {
            qtest_clock_step(qts, 10 * 1000 * 1000);
            if (!(rreg(qts, MS_CTRL, 0) & (RR0_RXAV | RR0_BRK))) {
                break;
            }
        }
    }
    return n;
}

/*
 * Nothing crosses the line while a break is on it: a packet that ends in
 * a break holds the next one back until the break is over, and the next
 * one comes at the rate the guest has then. Linux's zs driver steps the
 * mouse's rate at a break: with the next packet's characters in the
 * receiver before the break was over it took them at the old rate, and
 * the break, which showed in RR0 after them, made it leave 1200 baud once
 * it had found it.
 */
static void test_mouse_break_then_packet(void)
{
    QTestState *qts = start();
    /* 0x87 0x01 0x00 0x00 0x00 sampled at 9600 baud: ends in a break */
    static const int at_9600[] = { 0x80, -1, 0x80, -1, -1, -1, -1 };
    int got[32], n, i;

    wreg(qts, MS_CTRL, 1, WR1_RXINTALL | WR1_EXTINT);
    wreg(qts, MS_CTRL, 15, WR15_BRKIE);
    ms_baud(qts, 9600);
    move(qts, 1);
    n = ms_receive_ext(qts, got, ARRAY_SIZE(got), 5);
    g_assert_cmpint(n, ==, ARRAY_SIZE(at_9600));
    for (i = 0; i < n; i++) {
        g_assert_cmpint(got[i], ==, at_9600[i]);
    }

    /* The last break is on: the mouse moves meanwhile, nothing comes */
    move(qts, 5);
    qtest_clock_step(qts, 10 * 1000 * 1000);
    g_assert_cmphex(rreg(qts, MS_CTRL, 0) & (RR0_BRK | RR0_RXAV), ==,
                    RR0_BRK);

    /* The guest takes the break and sets 1200 baud: its NUL, the packet */
    ms_baud(qts, 1200);
    wreg(qts, MS_CTRL, 0, WR0_RES_EXT_INT);
    qtest_clock_step(qts, 10 * 1000 * 1000);
    g_assert_cmphex(rreg(qts, MS_CTRL, 0) & RR0_BRK, ==, 0);
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);
    wreg(qts, MS_CTRL, 0, WR0_RES_EXT_INT);
    n = ms_receive_ext(qts, got, ARRAY_SIZE(got), 0);
    g_assert_cmpint(n, ==, 5);
    g_assert_cmphex(got[0], ==, MS_START);
    g_assert_cmpint(got[1], ==, 4);
    g_assert_cmpint(got[2], ==, 0);
    g_assert_cmpint(got[3], ==, 1);

    qtest_quit(qts);
}

/*
 * A break whose start shows in RR0 only when the guest resets the
 * external/status interrupt of the break before, with the interrupt off
 * by then, still ends: Linux's zs driver reloads the registers for
 * another rate that way, at a break, and the next break stayed on for
 * good, and with it the mouse.
 */
static void test_mouse_break_ints_off(void)
{
    QTestState *qts = start();
    int i;

    wreg(qts, MS_CTRL, 1, WR1_RXINTALL | WR1_EXTINT);
    wreg(qts, MS_CTRL, 15, WR15_BRKIE);
    ms_baud(qts, 9600);
    /* 0x87 0x01 0x00 0x00 0x00 at 9600 baud: 0x80, a break, 0x80, ... */
    move(qts, 1);
    g_assert_cmphex(rreg(qts, MS_CTRL, 0) & RR0_RXAV, ==, RR0_RXAV);
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0x80);
    qtest_clock_step(qts, 10 * 1000 * 1000);
    g_assert_cmphex(rreg(qts, MS_CTRL, 0) & RR0_BRK, ==, RR0_BRK);

    /* The guest takes the break; its end latches RR0 and interrupts */
    wreg(qts, MS_CTRL, 0, WR0_RES_EXT_INT);
    qtest_clock_step(qts, 10 * 1000 * 1000);
    g_assert_cmphex(rreg(qts, MS_CTRL, 0) & (RR0_BRK | RR0_RXAV), ==,
                    RR0_RXAV);
    /* The NUL and 0x80: the next break comes, behind the latched end */
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0x80);
    qtest_clock_step(qts, 10 * 1000 * 1000);
    g_assert_cmphex(rreg(qts, MS_CTRL, 0) & (RR0_BRK | RR0_RXAV), ==, 0);

    /*
     * As Linux's __load_zsregs(): interrupts off, the new rate, a reset of
     * the external/status interrupts (Linux does two), interrupts on
     */
    wreg(qts, MS_CTRL, 1, 0);
    ms_baud(qts, 1200);
    wreg(qts, MS_CTRL, 0, WR0_RES_EXT_INT);
    wreg(qts, MS_CTRL, 1, WR1_RXINTALL | WR1_EXTINT);

    /* The break ends, and the rest of the packet comes */
    for (i = 0; i < 10 && (rreg(qts, MS_CTRL, 0) & RR0_BRK); i++) {
        qtest_clock_step(qts, 10 * 1000 * 1000);
    }
    g_assert_cmphex(rreg(qts, MS_CTRL, 0) & (RR0_BRK | RR0_RXAV), ==,
                    RR0_RXAV);
    g_assert_cmphex(qtest_readb(qts, MS_DATA), ==, 0);

    qtest_quit(qts);
}

/*
 * A character that came with the receive interrupt off interrupts once the
 * guest turns it on, as Linux's zs driver does after setting a new rate
 */
static void test_rx_int_enable(void)
{
    QTestState *qts = start();

    wreg(qts, KBD_CTRL, 1, 0);
    key(qts, "x", true);
    g_assert_cmphex(rreg(qts, KBD_CTRL, 0) & RR0_RXAV, ==, RR0_RXAV);
    g_assert_false(irq(qts));
    wreg(qts, KBD_CTRL, 1, WR1_RXINTALL);
    g_assert_true(irq(qts));
    g_assert_cmphex(qtest_readb(qts, KBD_DATA), ==, SUN_KEY_X);
    g_assert_false(irq(qts));

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/sun4m/escc/kbd-and-mouse", test_kbd_and_mouse);
    qtest_add_func("/sun4m/escc/keys", test_keys);
    qtest_add_func("/sun4m/escc/mouse-packets", test_mouse_packets);
    qtest_add_func("/sun4m/escc/all-sent", test_all_sent);
    qtest_add_func("/sun4m/escc/mouse-pairs", test_mouse_pairs);
    qtest_add_func("/sun4m/escc/wheel-off", test_wheel_off);
    qtest_add_func("/sun4m/escc/wheel", test_wheel);
    qtest_add_func("/sun4m/escc/channel-reset", test_channel_reset);
    qtest_add_func("/sun4m/escc/mouse-baud", test_mouse_baud);
    qtest_add_func("/sun4m/escc/mouse-break-then-packet",
                   test_mouse_break_then_packet);
    qtest_add_func("/sun4m/escc/mouse-break-ints-off",
                   test_mouse_break_ints_off);
    qtest_add_func("/sun4m/escc/rx-int-enable", test_rx_int_enable);

    return g_test_run();
}
