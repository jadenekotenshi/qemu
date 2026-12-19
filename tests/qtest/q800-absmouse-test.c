/*
 * QTest for the absolute Mac OS mouse of the Quadra 800 (-M q800,abs-mouse=on)
 *
 * The machine starts without its ROM. The test puts the low memory globals
 * of a running Mac OS in RAM (ROMBase, CrsrPin, JCrsrTask, the mouse),
 * talks to the ADB mouse as the ADB Manager does, sends absolute positions
 * and checks that they reach MTemp and RawMouse, on the right screen of
 * two, that a button waits until the cursor task has taken the move and a
 * move until the guest has polled the button before it and a program has
 * taken its event from the event queue, that many clicks sent at once all
 * land, each where it was sent, that
 * nothing is written before the guest sets up the bus, after a reset, or
 * without the option, and that a guest whose memory is not Mac OS's gets
 * the relative mouse. A last test runs the CPU in user mode with page
 * tables of its own, as MachTen's UNIX processes do: the device still
 * finds Mac OS's memory, as the supervisor sees it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

#define VIA1            0x50000000u
#define VIA_ORB         (VIA1 + 0x0000)
#define VIA_DDRB        (VIA1 + 0x0400)
#define VIA_SR          (VIA1 + 0x1400)
#define VIA_ACR         (VIA1 + 0x1600)

#define MAC_EVENTQUEUE  0x14a
#define MAC_ROMBASE     0x2ae
#define MAC_MTEMP       0x828
#define MAC_RAWMOUSE    0x82c
#define MAC_CRSRPIN     0x834
#define MAC_CRSRNEW     0x8ce
#define MAC_CRSRCOUPLE  0x8cf
#define MAC_JCRSRTASK   0x8ee
#define MAC_DEVICELIST  0x8a8
#define MAC_MMU32BIT    0xcb2

#define GD_FLAGS        20
#define GD_NEXTGD       30
#define GD_RECT         34

/* The built-in video's screen */
#define SCREEN_W        640
#define SCREEN_H        480

#define MS              (1000 * 1000)

/* An ADB talk, through the VIA1 shift register and state lines */
static uint16_t adb_talk(QTestState *qts, uint8_t cmd)
{
    uint16_t r;

    qtest_writeb(qts, VIA_ORB, 0x30);           /* idle */
    qtest_writeb(qts, VIA_ACR, 0x1c);           /* shift out */
    qtest_writeb(qts, VIA_SR, cmd);
    qtest_writeb(qts, VIA_ORB, 0x00);           /* new: the command */
    qtest_writeb(qts, VIA_ACR, 0x0c);           /* shift in */
    qtest_writeb(qts, VIA_ORB, 0x10);           /* even */
    r = qtest_readb(qts, VIA_SR) << 8;
    qtest_writeb(qts, VIA_ORB, 0x20);           /* odd */
    r |= qtest_readb(qts, VIA_SR);
    qtest_writeb(qts, VIA_ORB, 0x30);
    return r;
}

/*
 * The VIA polls the device of the last talk by itself, as time runs: talk
 * to the keyboard (address 2) last, so that the test polls the mouse
 */
static uint16_t mouse_talk(QTestState *qts, uint8_t cmd)
{
    uint16_t r = adb_talk(qts, cmd);

    adb_talk(qts, 0x2f);
    return r;
}

/* Talk register 0 of the mouse (address 3): is the button down? */
static bool mouse_button_down(QTestState *qts)
{
    return !(mouse_talk(qts, 0x3c) & 0x8000);
}

/* Talk register 3 of the mouse, as the ADB Manager sets up the bus */
static void mouse_setup(QTestState *qts)
{
    mouse_talk(qts, 0x3f);
}

/* Low memory as Mac OS has it once it runs, the mouse at 15,15 */
static void macos_lowmem(QTestState *qts)
{
    qtest_writel(qts, MAC_ROMBASE, 0x40800000);
    qtest_writel(qts, MAC_JCRSRTASK, 0x408b6a88);
    qtest_writel(qts, MAC_MTEMP, 0x000f000f);
    qtest_writel(qts, MAC_RAWMOUSE, 0x000f000f);
    qtest_writew(qts, MAC_CRSRPIN, 0);
    qtest_writew(qts, MAC_CRSRPIN + 2, 0);
    qtest_writew(qts, MAC_CRSRPIN + 4, SCREEN_H);
    qtest_writew(qts, MAC_CRSRPIN + 6, SCREEN_W);
    qtest_writeb(qts, MAC_CRSRNEW, 0);
    qtest_writeb(qts, MAC_CRSRCOUPLE, 0xff);
}

/* The pointer tools' scaling: pixel to 0..0x7fff */
static int abs_value(int px, int size)
{
    return (int64_t)px * 0x7fff / (size - 1);
}

static void send_abs(QTestState *qts, int x, int y)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'input-send-event',"
                           " 'arguments': {'events': ["
                           " {'type': 'abs', 'data': {'axis': 'x', 'value': %d}},"
                           " {'type': 'abs', 'data': {'axis': 'y', 'value': %d}}"
                           "]}}", abs_value(x, SCREEN_W),
                           abs_value(y, SCREEN_H));

    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
}

static void send_btn(QTestState *qts, bool down)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'input-send-event',"
                           " 'arguments': {'events': [{'type': 'btn',"
                           " 'data': {'down': %i, 'button': 'left'}}]}}",
                           down);

    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
}

/* Is the mouse in use an absolute one? */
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

/* MTemp, as v << 16 | h */
static uint32_t mtemp(QTestState *qts)
{
    return qtest_readl(qts, MAC_MTEMP);
}

/*
 * Run the clock until MTemp is @want. The device writes on the CPU
 * thread, so give it real time too.
 */
static bool wait_mtemp(QTestState *qts, uint32_t want)
{
    int i;

    for (i = 0; i < 200; i++) {
        qtest_clock_step(qts, 5 * MS);
        if (mtemp(qts) == want) {
            return true;
        }
        g_usleep(1000);
    }
    return false;
}

static QTestState *start(bool on)
{
    QTestState *qts = qtest_initf("-M q800%s -g %dx%dx8",
                                  on ? ",abs-mouse=on" : "",
                                  SCREEN_W, SCREEN_H);

    qtest_writeb(qts, VIA_DDRB, 0x30);
    macos_lowmem(qts);
    return qts;
}

/* Without the option the mouse is relative and RAM is left alone */
static void test_off(void)
{
    QTestState *qts = start(false);
    QDict *rsp;

    g_assert_false(mouse_absolute(qts));
    mouse_setup(qts);
    rsp = qtest_qmp(qts, "{'execute': 'input-send-event',"
                    " 'arguments': {'events': ["
                    " {'type': 'abs', 'data': {'axis': 'x', 'value': 100}}]}}");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    qtest_clock_step(qts, 500 * MS);
    g_assert_cmphex(mtemp(qts), ==, 0x000f000f);
    qtest_quit(qts);
}

static void test_move_and_click(void)
{
    QTestState *qts = start(true);

    /* absolute from the start: the window does not grab the mouse */
    g_assert_true(mouse_absolute(qts));

    /* before the guest sets up the bus (the ROM tests RAM): kept */
    send_abs(qts, 400, 300);
    qtest_clock_step(qts, 500 * MS);
    g_assert_cmphex(mtemp(qts), ==, 0x000f000f);

    /* the ADB Manager talks to register 3: the position goes in */
    mouse_setup(qts);
    g_assert_true(wait_mtemp(qts, 300 << 16 | 400));
    g_assert_cmphex(qtest_readl(qts, MAC_RAWMOUSE), ==, 300 << 16 | 400);
    g_assert_cmphex(qtest_readb(qts, MAC_CRSRNEW), ==, 0xff);

    /* a move to the far corner, then a click there */
    send_abs(qts, SCREEN_W - 1, SCREEN_H - 1);
    g_assert_true(wait_mtemp(qts, (SCREEN_H - 1) << 16 | (SCREEN_W - 1)));
    send_btn(qts, true);
    /* the cursor task has not taken the move: the button waits */
    qtest_clock_step(qts, 20 * MS);
    g_assert_false(mouse_button_down(qts));
    /* now it has */
    qtest_writeb(qts, MAC_CRSRNEW, 0);
    qtest_clock_step(qts, 20 * MS);
    g_usleep(20 * 1000);
    qtest_clock_step(qts, 20 * MS);
    g_assert_true(mouse_button_down(qts));
    send_btn(qts, false);
    g_assert_false(mouse_button_down(qts));
    qtest_quit(qts);
}

/* Let the device look a few times, as the CPU thread runs */
static void settle(QTestState *qts)
{
    int i;

    for (i = 0; i < 4; i++) {
        qtest_clock_step(qts, 10 * MS);
        g_usleep(5 * 1000);
    }
}

/*
 * A click, then a move at once: the move waits until the guest has polled
 * the button's release, or the click would be a drag
 */
static void test_click_then_move(void)
{
    QTestState *qts = start(true);

    mouse_setup(qts);
    send_abs(qts, 100, 100);
    g_assert_true(wait_mtemp(qts, 100 << 16 | 100));
    qtest_writeb(qts, MAC_CRSRNEW, 0);          /* the cursor task ran */
    send_btn(qts, true);
    settle(qts);
    g_assert_true(mouse_button_down(qts));

    send_btn(qts, false);
    send_abs(qts, 500, 400);
    settle(qts);
    g_assert_cmphex(mtemp(qts), ==, 100 << 16 | 100);
    g_assert_false(mouse_button_down(qts));     /* the release */
    g_assert_true(wait_mtemp(qts, 400 << 16 | 500));
    qtest_quit(qts);
}

/* A mouseUp event at @at, alone in the event queue */
static void post_mouse_up(QTestState *qts, uint32_t at)
{
    qtest_writel(qts, at, 0);                   /* qLink */
    qtest_writew(qts, at + 4, 4);               /* qType: evType */
    qtest_writew(qts, at + 6, 2);               /* evtQWhat: mouseUp */
    qtest_writel(qts, MAC_EVENTQUEUE + 2, at);  /* qHead */
    qtest_writel(qts, MAC_EVENTQUEUE + 6, at);  /* qTail */
}

/* A program takes all events */
static void take_events(QTestState *qts)
{
    qtest_writel(qts, MAC_EVENTQUEUE + 2, 0);
    qtest_writel(qts, MAC_EVENTQUEUE + 6, 0);
}

/*
 * A click, then a move at once, while the program is busy: the move waits
 * until the program has taken the mouseUp from the event queue, or the
 * click would follow the pointer away (TrackControl, the Finder)
 */
static void test_click_waits_for_program(void)
{
    QTestState *qts = start(true);

    mouse_setup(qts);
    send_abs(qts, 100, 100);
    g_assert_true(wait_mtemp(qts, 100 << 16 | 100));
    qtest_writeb(qts, MAC_CRSRNEW, 0);
    send_btn(qts, true);
    send_btn(qts, false);
    send_abs(qts, 500, 400);
    settle(qts);
    g_assert_true(mouse_button_down(qts));
    g_assert_false(mouse_button_down(qts));     /* the release */

    /* the guest posts it; the program does not take it yet */
    post_mouse_up(qts, 0x12000);
    settle(qts);
    settle(qts);
    g_assert_cmphex(mtemp(qts), ==, 100 << 16 | 100);

    /* now it has */
    take_events(qts);
    g_assert_true(wait_mtemp(qts, 400 << 16 | 500));

    /* a program that never takes it holds the next move a second at most */
    qtest_writeb(qts, MAC_CRSRNEW, 0);
    send_btn(qts, true);
    send_btn(qts, false);
    send_abs(qts, 200, 300);
    settle(qts);
    g_assert_true(mouse_button_down(qts));
    g_assert_false(mouse_button_down(qts));
    post_mouse_up(qts, 0x12000);
    settle(qts);
    g_assert_cmphex(mtemp(qts), ==, 400 << 16 | 500);
    qtest_clock_step(qts, 1000 * MS);
    g_assert_true(wait_mtemp(qts, 300 << 16 | 200));
    qtest_quit(qts);
}

/*
 * More clicks at once than the guest polls in the meantime, as a batch of
 * mouse-click steps sends them: each lands, in order, where it was sent
 */
static void test_many_clicks(void)
{
    QTestState *qts = start(true);
    int i;

    mouse_setup(qts);
    send_abs(qts, 20, 20);
    g_assert_true(wait_mtemp(qts, 20 << 16 | 20));
    qtest_writeb(qts, MAC_CRSRNEW, 0);
    for (i = 0; i < 12; i++) {
        send_abs(qts, 40 + 32 * i, 200);
        send_btn(qts, true);
        send_btn(qts, false);
    }
    for (i = 0; i < 12; i++) {
        g_assert_true(wait_mtemp(qts, 200 << 16 | (40 + 32 * i)));
        qtest_writeb(qts, MAC_CRSRNEW, 0);      /* the cursor task ran */
        settle(qts);
        g_assert_cmphex(mtemp(qts), ==, 200 << 16 | (40 + 32 * i));
        g_assert_true(mouse_button_down(qts));
        g_assert_false(mouse_button_down(qts));
    }
    qtest_quit(qts);
}

/* A GDevice in the device list at @at, a screen at top, left */
static void put_gdevice(QTestState *qts, uint32_t at, uint32_t next,
                        int top, int left, int w, int h)
{
    qtest_writel(qts, at, at + 0x10);           /* master pointer */
    qtest_writew(qts, at + 0x10 + GD_FLAGS, 0xa000);
    qtest_writel(qts, at + 0x10 + GD_NEXTGD, next);
    qtest_writew(qts, at + 0x10 + GD_RECT, top);
    qtest_writew(qts, at + 0x10 + GD_RECT + 2, left);
    qtest_writew(qts, at + 0x10 + GD_RECT + 4, top + h);
    qtest_writew(qts, at + 0x10 + GD_RECT + 6, left + w);
}

/* Two screens: the console's goes to its place on the desktop */
static void test_second_screen(void)
{
    QTestState *qts = start(true);

    qtest_writeb(qts, MAC_MMU32BIT, 1);
    qtest_writel(qts, MAC_DEVICELIST, 0x10000);
    put_gdevice(qts, 0x10000, 0x10100, 0, 0, 1152, 870);
    put_gdevice(qts, 0x10100, 0, 100, 1152, SCREEN_W, SCREEN_H);
    mouse_setup(qts);
    send_abs(qts, 100, 50);
    g_assert_true(wait_mtemp(qts, (100 + 50) << 16 | (1152 + 100)));
    qtest_quit(qts);
}

/* A reset: nothing is written till the guest sets up the bus again */
static void test_reset(void)
{
    QTestState *qts = start(true);

    mouse_setup(qts);
    send_abs(qts, 100, 50);
    g_assert_true(wait_mtemp(qts, 50 << 16 | 100));
    qtest_writeb(qts, MAC_CRSRNEW, 0);

    qtest_system_reset(qts);
    qtest_writeb(qts, VIA_DDRB, 0x30);
    send_abs(qts, 200, 150);
    qtest_clock_step(qts, 500 * MS);
    g_assert_cmphex(mtemp(qts), ==, 50 << 16 | 100);
    g_assert_true(mouse_absolute(qts));

    mouse_setup(qts);
    g_assert_true(wait_mtemp(qts, 150 << 16 | 200));
    qtest_quit(qts);
}

/* Another system set up the bus: relative, and its RAM is left alone */
static void test_other_system(void)
{
    QTestState *qts = start(true);

    qtest_writel(qts, MAC_ROMBASE, 0);
    mouse_setup(qts);
    qtest_clock_step(qts, 1500 * MS);
    g_assert_false(mouse_absolute(qts));
    g_assert_cmphex(mtemp(qts), ==, 0x000f000f);

    /* Mac OS again (as after a restart into it) */
    qtest_writel(qts, MAC_ROMBASE, 0x40800000);
    qtest_clock_step(qts, 200 * MS);
    g_assert_true(mouse_absolute(qts));
    send_abs(qts, 320, 240);
    g_assert_true(wait_mtemp(qts, 240 << 16 | 320));
    qtest_quit(qts);
}

/* A ROM file whose reset PC runs @code */
#define MACROM_ADDR     0x40800000u
#define ROM_SP          0xf1acad13u     /* the ROM's checksum */
#define ROM_PC_OFFSET   0x2au

static char *make_rom(const uint16_t *code, int words)
{
    uint8_t rom[1024] = { 0 };
    char *path;
    int i, fd;

    fd = g_file_open_tmp("q800-rom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    stl_be_p(rom, ROM_SP);
    stl_be_p(rom + 4, ROM_PC_OFFSET);
    for (i = 0; i < words; i++) {
        stw_be_p(rom + ROM_PC_OFFSET + 2 * i, code[i]);
    }
    g_assert_cmpint(write(fd, rom, sizeof(rom)), ==, sizeof(rom));
    close(fd);
    return path;
}

/* 68040 tables for 4 KB pages that map logical page 0 to @phys */
static void map_page0(QTestState *qts, uint32_t root, uint32_t phys)
{
    qtest_writel(qts, root, (root + 0x200) | 2);        /* root: resident */
    qtest_writel(qts, root + 0x200, (root + 0x400) | 2); /* pointer */
    qtest_writel(qts, root + 0x400, phys | 1);           /* page */
}

/* Like wait_mtemp(), for a CPU that runs: in real time */
static bool wait_mtemp_tcg(QTestState *qts, uint32_t want)
{
    int i;

    for (i = 0; i < 300 && mtemp(qts) != want; i++) {
        g_usleep(10 * 1000);
    }
    return mtemp(qts) == want;
}

/*
 * MachTen runs its UNIX processes in user mode, with page tables of their
 * own (URP), where address 0 is the process's and not Mac OS's low memory.
 * Mac OS runs in supervisor mode (SRP). The ROM here sets up such tables
 * and stays in user mode: the mouse stays absolute, and the position goes
 * to Mac OS's low memory, not to the process's.
 */
static void test_user_mode(void)
{
    static const uint16_t code[] = {
        0x4ab8, 0x3000,                 /* wait: tst.l 0x3000.w */
        0x67fa,                         /* beq.s wait */
        0x2038, 0x3004,                 /* move.l 0x3004.w,%d0 */
        0x2238, 0x3008,                 /* move.l 0x3008.w,%d1 */
        0x243c, 0x4000, 0xc000,         /* move.l #0x4000c000,%d2 */
        0x4e7b, 0x2004,                 /* movec %d2,%itt0: the ROM, both */
        0x4e7b, 0x0806,                 /* movec %d0,%urp */
        0x4e7b, 0x1807,                 /* movec %d1,%srp */
        0x243c, 0x0000, 0x8000,         /* move.l #0x8000,%d2 */
        0x4e7b, 0x2003,                 /* movec %d2,%tc: the MMU on */
        0x46fc, 0x0700,                 /* move.w #0x700,%sr: user mode */
        0x60fe,                         /* bra.s . */
    };
    g_autofree char *path = make_rom(code, ARRAY_SIZE(code));
    QTestState *qts;
    int i;

    qts = qtest_initf("-M q800,abs-mouse=on -g %dx%dx8 -bios %s -accel tcg",
                      SCREEN_W, SCREEN_H, path);
    qtest_writeb(qts, VIA_DDRB, 0x30);
    macos_lowmem(qts);
    map_page0(qts, 0x4000, 0x20000);    /* user: a process's page */
    map_page0(qts, 0x5000, 0);          /* supervisor: Mac OS's */
    qtest_writel(qts, 0x3004, 0x4000);
    qtest_writel(qts, 0x3008, 0x5000);
    qtest_writel(qts, 0x3000, 1);
    /* the MMU is on and the CPU in user mode */
    for (i = 0; i < 300; i++) {
        g_autofree char *regs = qtest_hmp(qts, "info registers");

        if (strstr(regs, "TCR 00008000") && strstr(regs, "SR = 0700")) {
            break;
        }
        g_usleep(10 * 1000);
    }
    g_assert_cmpint(i, <, 300);

    mouse_setup(qts);
    send_abs(qts, 320, 240);
    g_assert_true(wait_mtemp_tcg(qts, 240 << 16 | 320));
    g_assert_cmphex(qtest_readl(qts, 0x20000 + MAC_MTEMP), ==, 0);

    /* more than the looks that would find another system */
    g_usleep(1500 * 1000);
    g_assert_true(mouse_absolute(qts));
    qtest_writeb(qts, MAC_CRSRNEW, 0);  /* the cursor task ran */
    send_abs(qts, 100, 50);
    g_assert_true(wait_mtemp_tcg(qts, 50 << 16 | 100));
    qtest_quit(qts);
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/q800-absmouse/off", test_off);
    qtest_add_func("/q800-absmouse/move-and-click", test_move_and_click);
    qtest_add_func("/q800-absmouse/click-then-move", test_click_then_move);
    qtest_add_func("/q800-absmouse/click-waits-for-program",
                   test_click_waits_for_program);
    qtest_add_func("/q800-absmouse/many-clicks", test_many_clicks);
    qtest_add_func("/q800-absmouse/second-screen", test_second_screen);
    qtest_add_func("/q800-absmouse/reset", test_reset);
    qtest_add_func("/q800-absmouse/other-system", test_other_system);
    if (qtest_has_accel("tcg")) {
        qtest_add_func("/q800-absmouse/user-mode", test_user_mode);
    }

    return g_test_run();
}
