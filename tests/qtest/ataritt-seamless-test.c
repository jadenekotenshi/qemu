/*
 * QTest for the seamless mouse of the Atari TT (-M ataritt,seamless=on)
 *
 * The machine starts without its ROM. The test plays TOS: it puts the
 * Line-A variables of a running GEM in ST-RAM, reads the IKBD's mouse
 * packets from the keyboard ACIA and moves GCURX/GCURY as TOS's mouse
 * handler does, with or without a mouse accelerator. It sends absolute
 * positions and clicks and checks that the pointer goes there, that a
 * click lands where it was sent and keeps its length, that TT low's
 * double-wide pixels scale, that a guest which does not follow the
 * packets or has no GEM gets the relative mouse back, and that
 * seamless=off leaves the mouse relative.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

#define ACIA_SR         0xfffc00
#define ACIA_DR         0xfffc02
#define TT_MODE         0xff8262

/* where the variables are in TOS 3.06; the IKBD looks for them */
#define LA_BASE         0x3a1a
#define LA_GCURX        (LA_BASE - 0x25a)
#define LA_GCURY        (LA_BASE - 0x258)
#define LA_V_REZ_HZ     (LA_BASE - 0x00c)
#define LA_V_REZ_VT     (LA_BASE - 0x004)
#define LA_BYTES_LIN    (LA_BASE - 0x002)
#define LA_PLANES       LA_BASE
#define LA_WIDTH        (LA_BASE + 0x002)

#define MS              (1000 * 1000)

typedef struct Press {
    uint8_t buttons;
    int x, y;
    int ms;
} Press;

typedef struct FakeTos {
    QTestState *qts;
    int w, h, planes;           /* GEM's screen */
    int cw, ch;                 /* the console: TT low is double wide */
    int x, y;                   /* GCURX, GCURY */
    bool accel;                 /* as an accelerator CPX */
    bool deaf;                  /* a mouse handler of its own */
    uint8_t pkt[3];
    int n;
    uint8_t buttons;
    Press press[16];
    int npress;
    int ms;                     /* the virtual clock, from the start */
} FakeTos;

static void tos_put_pointer(FakeTos *t)
{
    qtest_writew(t->qts, LA_GCURX, t->x);
    qtest_writew(t->qts, LA_GCURY, t->y);
}

/* the Line-A variables of GEM on a @w x @h screen, the pointer in the middle */
static void tos_linea(FakeTos *t, int w, int h, int planes)
{
    t->w = w;
    t->h = h;
    t->planes = planes;
    t->x = w / 2;
    t->y = h / 2;
    qtest_writew(t->qts, LA_V_REZ_HZ, w);
    qtest_writew(t->qts, LA_V_REZ_VT, h);
    qtest_writew(t->qts, LA_BYTES_LIN, w * planes / 8);
    qtest_writew(t->qts, LA_PLANES, planes);
    qtest_writew(t->qts, LA_WIDTH, w * planes / 8);
    tos_put_pointer(t);
}

static void tos_no_gem(FakeTos *t)
{
    qtest_writew(t->qts, LA_V_REZ_HZ, 0);
    qtest_writew(t->qts, LA_PLANES, 0);
}

/* a speed-up as accelerators do it: bigger counts go further */
static int tos_accel(int d)
{
    int a = abs(d);

    a = a > 16 ? a * 3 : a > 4 ? a * 2 : a;
    return d < 0 ? -a : a;
}

static void tos_packet(FakeTos *t)
{
    int dx = (int8_t)t->pkt[1], dy = (int8_t)t->pkt[2];
    uint8_t b = t->pkt[0] & 3;

    if (t->deaf) {
        return;
    }
    if (t->accel) {
        dx = tos_accel(dx);
        dy = tos_accel(dy);
    }
    t->x = MIN(MAX(t->x + dx, 0), t->w - 1);
    t->y = MIN(MAX(t->y + dy, 0), t->h - 1);
    tos_put_pointer(t);
    if (b != t->buttons && t->npress < ARRAY_SIZE(t->press)) {
        t->press[t->npress++] = (Press){ b, t->x, t->y, t->ms };
    }
    t->buttons = b;
}

/* the IKBD interrupt: take what the ACIA has */
static void tos_poll(FakeTos *t)
{
    while (qtest_readb(t->qts, ACIA_SR) & 1) {
        uint8_t b = qtest_readb(t->qts, ACIA_DR);

        if (!t->n && (b & 0xfc) != 0xf8) {
            continue;           /* not a mouse packet */
        }
        t->pkt[t->n++] = b;
        if (t->n == 3) {
            t->n = 0;
            tos_packet(t);
        }
    }
}

static void tos_run(FakeTos *t, int ms)
{
    for (int i = 0; i < ms; i++) {
        qtest_clock_step(t->qts, MS);
        t->ms++;
        tos_poll(t);
    }
}

/* run until the pointer is at @x, @y (in GEM's pixels); false if never */
static bool tos_run_to(FakeTos *t, int x, int y, int ms)
{
    for (int i = 0; i < ms; i++) {
        if (t->x == x && t->y == y) {
            return true;
        }
        tos_run(t, 1);
    }
    return t->x == x && t->y == y;
}

/* the pointer tools' scaling: pixel to 0..0x7fff */
static int abs_value(int px, int size)
{
    return (int64_t)px * 0x7fff / (size - 1);
}

/* the host pointer at @x, @y of the console */
static void send_abs(FakeTos *t, int x, int y)
{
    QDict *rsp = qtest_qmp(t->qts, "{'execute': 'input-send-event',"
                           " 'arguments': {'events': ["
                           " {'type': 'abs', 'data': {'axis': 'x', 'value': %d}},"
                           " {'type': 'abs', 'data': {'axis': 'y', 'value': %d}}"
                           "]}}", abs_value(x, t->cw), abs_value(y, t->ch));

    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
}

static void send_btn(FakeTos *t, bool down)
{
    QDict *rsp = qtest_qmp(t->qts, "{'execute': 'input-send-event',"
                           " 'arguments': {'events': [{'type': 'btn',"
                           " 'data': {'down': %i, 'button': 'left'}}]}}",
                           down);

    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
}

/* a move and a click in one go, as a UI sends a click somewhere new */
static void send_abs_click(FakeTos *t, int x, int y)
{
    QDict *rsp = qtest_qmp(t->qts, "{'execute': 'input-send-event',"
                           " 'arguments': {'events': ["
                           " {'type': 'abs', 'data': {'axis': 'x', 'value': %d}},"
                           " {'type': 'abs', 'data': {'axis': 'y', 'value': %d}},"
                           " {'type': 'btn', 'data': {'down': true,"
                           " 'button': 'left'}},"
                           " {'type': 'btn', 'data': {'down': false,"
                           " 'button': 'left'}}"
                           "]}}", abs_value(x, t->cw), abs_value(y, t->ch));

    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
}

/* is the mouse in use an absolute one? */
static bool mouse_absolute(QTestState *qts)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'query-mice'}");
    QListEntry *e;
    bool abs = false;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(rsp, "return"), e) {
        QDict *m = qobject_to(QDict, qlist_entry_obj(e));

        if (qdict_get_bool(m, "current")) {
            abs = qdict_get_bool(m, "absolute");
        }
    }
    qobject_unref(rsp);
    return abs;
}

/* draw the screen once, so that the console has the mode's size */
static void update_console(QTestState *qts)
{
    g_autofree char *dir = g_dir_make_tmp("ataritt-seamless-XXXXXX", NULL);
    g_autofree char *ppm = g_build_filename(dir, "s.ppm", NULL);
    QDict *rsp;

    g_assert(dir);
    rsp = qtest_qmp(qts, "{'execute': 'screendump',"
                    " 'arguments': {'filename': %s}}", ppm);
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    unlink(ppm);
    rmdir(dir);
}

/* the TT in ST high (640x400 mono, its mode after reset) with GEM */
static void start(FakeTos *t, const char *opts)
{
    memset(t, 0, sizeof(*t));
    t->qts = qtest_initf("-M ataritt%s -display none", opts);
    t->cw = 640;
    t->ch = 400;
    update_console(t->qts);
    tos_linea(t, 640, 400, 1);
}

static void test_off(void)
{
    FakeTos t;

    start(&t, ",seamless=off");
    tos_run(&t, 300);
    g_assert_false(mouse_absolute(t.qts));
    qtest_quit(t.qts);
}

static void test_follow(void)
{
    static const int to[][2] = {
        { 100, 50 }, { 639, 399 }, { 0, 0 }, { 321, 201 }, { 322, 201 },
    };
    FakeTos t;

    start(&t, "");
    tos_run(&t, 200);
    g_assert_true(mouse_absolute(t.qts));
    for (int i = 0; i < ARRAY_SIZE(to); i++) {
        send_abs(&t, to[i][0], to[i][1]);
        g_assert_true(tos_run_to(&t, to[i][0], to[i][1], 200));
    }
    g_assert_cmpint(t.npress, ==, 0);
    g_assert_true(mouse_absolute(t.qts));
    qtest_quit(t.qts);
}

/* an accelerator throws the counts off; the packets still land */
static void test_accel(void)
{
    static const int to[][2] = {
        { 10, 10 }, { 600, 380 }, { 601, 380 }, { 300, 20 }, { 7, 399 },
    };
    FakeTos t;

    start(&t, "");
    t.accel = true;
    tos_run(&t, 200);
    for (int i = 0; i < ARRAY_SIZE(to); i++) {
        send_abs(&t, to[i][0], to[i][1]);
        g_assert_true(tos_run_to(&t, to[i][0], to[i][1], 300));
        /* and stays there */
        tos_run(&t, 50);
        g_assert_cmpint(t.x, ==, to[i][0]);
        g_assert_cmpint(t.y, ==, to[i][1]);
    }
    qtest_quit(t.qts);
}

/* a click sent with a move lands where the move ends, and keeps its length */
static void test_click(void)
{
    FakeTos t;

    start(&t, "");
    t.accel = true;
    tos_run(&t, 200);

    send_abs(&t, 500, 300);
    send_btn(&t, true);
    tos_run(&t, 80);
    send_btn(&t, false);
    tos_run(&t, 300);
    g_assert_cmpint(t.npress, ==, 2);
    g_assert_cmpint(t.press[0].buttons, ==, 2);
    g_assert_cmpint(t.press[0].x, ==, 500);
    g_assert_cmpint(t.press[0].y, ==, 300);
    g_assert_cmpint(t.press[1].buttons, ==, 0);
    g_assert_cmpint(t.press[1].x, ==, 500);
    g_assert_cmpint(t.press[1].y, ==, 300);
    g_assert_cmpint(t.press[1].ms - t.press[0].ms, >=, 70);

    /* all at once, far away */
    t.npress = 0;
    send_abs_click(&t, 20, 30);
    tos_run(&t, 300);
    g_assert_cmpint(t.npress, ==, 2);
    g_assert_cmpint(t.press[0].x, ==, 20);
    g_assert_cmpint(t.press[0].y, ==, 30);
    g_assert_cmpint(t.press[1].buttons, ==, 0);

    /* a drag: press, wait, move, release */
    t.npress = 0;
    send_abs(&t, 100, 100);
    tos_run_to(&t, 100, 100, 200);
    send_btn(&t, true);
    tos_run(&t, 300);
    send_abs(&t, 400, 250);
    tos_run(&t, 100);
    send_btn(&t, false);
    tos_run(&t, 300);
    g_assert_cmpint(t.npress, ==, 2);
    g_assert_cmpint(t.press[0].x, ==, 100);
    g_assert_cmpint(t.press[0].y, ==, 100);
    g_assert_cmpint(t.press[1].x, ==, 400);
    g_assert_cmpint(t.press[1].y, ==, 250);
    qtest_quit(t.qts);
}

/* TT low: 320x480, each pixel two wide on the 640x480 console */
static void test_tt_low(void)
{
    FakeTos t;

    start(&t, "");
    qtest_writeb(t.qts, TT_MODE, 7);
    update_console(t.qts);
    t.cw = 640;
    t.ch = 480;
    tos_linea(&t, 320, 480, 8);
    tos_run(&t, 200);
    g_assert_true(mouse_absolute(t.qts));
    send_abs(&t, 601, 33);
    g_assert_true(tos_run_to(&t, 300, 33, 200));
    send_abs(&t, 0, 479);
    g_assert_true(tos_run_to(&t, 0, 479, 200));
    qtest_quit(t.qts);
}

/* a program with a mouse handler of its own: back to relative */
static void test_deaf(void)
{
    FakeTos t;

    start(&t, "");
    tos_run(&t, 200);
    g_assert_true(mouse_absolute(t.qts));
    t.deaf = true;
    send_abs(&t, 10, 10);
    tos_run(&t, 200);
    g_assert_false(mouse_absolute(t.qts));
    /* the pointer moves again (GEM is back): absolute again */
    t.deaf = false;
    t.x = 50;
    tos_put_pointer(&t);
    tos_run(&t, 1200);
    g_assert_true(mouse_absolute(t.qts));
    qtest_quit(t.qts);
}

/* no GEM, or GEM gone: relative */
static void test_no_gem(void)
{
    FakeTos t;

    memset(&t, 0, sizeof(t));
    t.qts = qtest_initf("-M ataritt -display none");
    tos_run(&t, 300);
    g_assert_false(mouse_absolute(t.qts));
    qtest_quit(t.qts);

    start(&t, "");
    tos_run(&t, 200);
    g_assert_true(mouse_absolute(t.qts));
    tos_no_gem(&t);
    tos_run(&t, 2500);
    g_assert_false(mouse_absolute(t.qts));
    qtest_quit(t.qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/ataritt-seamless/off", test_off);
    qtest_add_func("/ataritt-seamless/follow", test_follow);
    qtest_add_func("/ataritt-seamless/accel", test_accel);
    qtest_add_func("/ataritt-seamless/click", test_click);
    qtest_add_func("/ataritt-seamless/tt-low", test_tt_low);
    qtest_add_func("/ataritt-seamless/deaf", test_deaf);
    qtest_add_func("/ataritt-seamless/no-gem", test_no_gem);
    return g_test_run();
}
