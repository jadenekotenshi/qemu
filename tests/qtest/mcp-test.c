/*
 * qtest for the MCP screen, input and serial commands
 *
 * The input test sends 5,000 keys with the "key" command and reads them
 * back from the i8042 while stepping the clock: none may be lost, the
 * order must hold, and nothing may arrive while the VM is paused.
 *
 * The screen tests draw into the VGA linear framebuffer and check that
 * "wait-screen" sees the change, and that a blinking box does not stop
 * the screen from counting as stable.
 *
 * The pointer tests play a guest that draws its own pointer and moves
 * it 0.35 or 2 pixels per mouse count, or faster for bigger moves:
 * "mouse-move" must measure that and land on the pixel.
 *
 * The serial tests play the guest on COM1: a terminal that echoes what
 * "serial-run" types, and a shell that answers it.
 *
 * The telnet test plays a telnet server: "serial-connect" must answer
 * its options and take the telnet commands out of what it sends, and
 * what is typed must have IAC doubled and a lone CR followed by NUL,
 * or alone once binary is on, as QEMU's -serial telnet server asks.
 * The bridge's "vm-wait" until port must answer the options of a
 * telnetd that shows its login banner only then, and match expect on
 * the text, also when the telnetd sends a greeting before its options.
 * "serial-connect" to an open session must probe it: a server that
 * answers keeps it, one that resets it, as a host that restarted does,
 * gets a new one.  With new, it opens a second session.
 *
 * The steps test runs several tools in one call over MCP: it must stop
 * at the first wait that is not met or the first error, and run nothing
 * when a tool name is wrong.
 *
 * The text test waits for SeaBIOS's words on its text screen, also for
 * a line highlighted the way menus show the chosen one.
 *
 * The debug tests run a BIOS of two instructions under TCG, step it,
 * stop it at an address and patch it while it runs.
 *
 * The media tests make a disc and a floppy from host files, read the
 * disc the way guests do, with and without Rock Ridge, and copy the
 * floppy's files out again, also a long name the "guest" wrote.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "libqtest.h"
#include "libqos/pci-pc.h"
#include "qapi/error.h"
#include "qobject/qdict.h"
#include "qobject/qjson.h"
#include "qobject/qlist.h"
#include "qobject/qnum.h"
#include "qobject/qstring.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "qemu/units.h"

#define NKEYS       5000

#define I8042_DATA      0x60
#define I8042_STATUS    0x64
#define I8042_CMD       0x64
#define I8042_OBF       0x01

/* Set 1 make codes for a..z */
static const uint8_t set1[26] = {
    0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25,
    0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f,
    0x11, 0x2d, 0x15, 0x2c,
};

static int drain_kbd(QTestState *qts, uint8_t *buf, int n, int max)
{
    while (qtest_inb(qts, I8042_STATUS) & I8042_OBF) {
        g_assert_cmpint(n, <, max);
        buf[n++] = qtest_inb(qts, I8042_DATA);
    }
    return n;
}

/* A line-based MCP client on @path */
static int mcp_connect(const char *path)
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    int i;

    g_assert(fd >= 0);
    g_strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
    for (i = 0; i < 100; i++) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            return fd;
        }
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

static void mcp_send(int fd, const char *line)
{
    size_t len = strlen(line);

    g_assert_cmpint(write(fd, line, len), ==, len);
    g_assert_cmpint(write(fd, "\n", 1), ==, 1);
}

static char *mcp_recv(int fd)
{
    GString *s = g_string_new(NULL);
    char c;

    while (read(fd, &c, 1) == 1 && c != '\n') {
        g_string_append_c(s, c);
    }
    return g_string_free(s, false);
}

/* Keys to a text window, such as a serial console, type characters */
static void test_keys_text_console(void)
{
    static const char want[] = "aA1!_\\|~ \r\b\177\033\004\034\033[A";
    QTestState *qts = qtest_init("-machine pc -vga none -display none"
                                 " -chardev vc,id=c,ctrl-h=on"
                                 " -serial chardev:c");
    char got[sizeof(want) + 8] = "";
    int n = 0;

    qtest_qmp_send(qts, "{'execute': 'key', 'arguments': {"
                   "'hold-ms': 1, 'delay-ms': 1, 'keys': ['a', 'shift-a', "
                   "'1', 'shift-1', 'shift-minus', 'backslash', "
                   "'shift-backslash', 'shift-grave_accent', 'spc', 'ret', "
                   "'backspace', 'delete', 'esc', 'ctrl-d', "
                   "'ctrl-backslash', 'up']}}");
    for (int i = 0; i < 1000 && n < sizeof(got) - 1; i++) {
        qtest_clock_step(qts, SCALE_MS);
        while (n < sizeof(got) - 1 && (qtest_inb(qts, 0x3f8 + 5) & 1)) {
            got[n++] = qtest_inb(qts, 0x3f8);
        }
    }
    qobject_unref(qtest_qmp_receive(qts));
    /* a text window sends CR or LF for Enter */
    g_strdelimit(got, "\n", '\r');
    g_assert_cmpstr(got, ==, want);
    qtest_quit(qts);
}

static void test_keys(void)
{
    g_autofree char *dir = g_dir_make_tmp("mcp-test-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "mcp.sock", NULL);
    g_autoptr(GString) cmd = g_string_new(NULL);
    int max = NKEYS * 2 + 16;
    g_autofree uint8_t *got = g_new0(uint8_t, max);
    g_autofree char *line = NULL;
    QTestState *qts;
    int fd, i, n = 0, before, steps;

    /*
     * The keys go over MCP, so that QMP stays free for stop and cont
     * while the "key" command runs.
     */
    qts = qtest_initf("-machine pc -display none "
                      "-mcp unix:%s,server=on,wait=off", path);
    fd = mcp_connect(path);
    mcp_send(fd, "{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\": "
             "\"initialize\", \"params\": {\"protocolVersion\": "
             "\"2025-11-25\", \"capabilities\": {}, \"clientInfo\": "
             "{\"name\": \"mcp-test\", \"version\": \"1\"}}}");
    g_free(mcp_recv(fd));

    /* scancode translation on, so we read set 1 */
    qtest_outb(qts, I8042_CMD, 0x60);
    qtest_outb(qts, I8042_DATA, 0x45);

    g_string_append(cmd, "{\"jsonrpc\": \"2.0\", \"id\": 2, \"method\": "
                    "\"tools/call\", \"params\": {\"name\": \"key\", "
                    "\"arguments\": {\"hold-ms\": 1, \"delay-ms\": 1, "
                    "\"keys\": [");
    for (i = 0; i < NKEYS; i++) {
        g_string_append_printf(cmd, "%s\"%c\"", i ? ", " : "", 'a' + i % 26);
    }
    g_string_append(cmd, "]}}}");
    mcp_send(fd, cmd->str);

    /* step part of the way, then pause: nothing may arrive while paused */
    for (steps = 0; steps < NKEYS; steps++) {
        qtest_clock_step(qts, SCALE_MS);
        n = drain_kbd(qts, got, n, max);
    }
    g_assert_cmpint(n, >, 0);
    g_assert_cmpint(n, <, NKEYS * 2);

    qtest_qmp_assert_success(qts, "{'execute': 'stop'}");
    before = n = drain_kbd(qts, got, n, max);
    for (i = 0; i < 200; i++) {
        qtest_clock_step(qts, SCALE_MS);
        n = drain_kbd(qts, got, n, max);
    }
    g_assert_cmpint(n, ==, before);
    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");

    for (steps = 0; steps < NKEYS * 4 && n < NKEYS * 2; steps++) {
        qtest_clock_step(qts, SCALE_MS);
        n = drain_kbd(qts, got, n, max);
    }

    /* the call answers after the pause that follows the last key */
    for (i = 0; i < 10; i++) {
        qtest_clock_step(qts, SCALE_MS);
    }
    line = mcp_recv(fd);
    g_assert(strstr(line, "\"id\": 2"));
    g_assert(strstr(line, "\"isError\": false"));

    g_assert_cmpint(n, ==, NKEYS * 2);
    for (i = 0; i < NKEYS; i++) {
        g_assert_cmphex(got[2 * i], ==, set1[i % 26]);
        g_assert_cmphex(got[2 * i + 1], ==, set1[i % 26] | 0x80);
    }
    close(fd);
    qtest_quit(qts);
    unlink(path);
    rmdir(dir);
}

/* Screen */

#define VBE_INDEX   0x1ce
#define VBE_DATA    0x1cf
#define SCR_W       640
#define SCR_H       480

typedef struct Screen {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar lfb;
} Screen;

static void vbe_write(QTestState *qts, uint16_t index, uint16_t val)
{
    qtest_outw(qts, VBE_INDEX, index);
    qtest_outw(qts, VBE_DATA, val);
}

/* Set up the screen of @s->qts, a PC with -vga std */
static void screen_setup(Screen *s)
{
    s->bus = qpci_new_pc(s->qts, NULL);
    s->dev = qpci_device_find(s->bus, QPCI_DEVFN(2, 0));
    g_assert(s->dev);
    qpci_device_enable(s->dev);
    s->lfb = qpci_iomap(s->dev, 0, NULL);

    vbe_write(s->qts, 1, SCR_W);        /* xres */
    vbe_write(s->qts, 2, SCR_H);        /* yres */
    vbe_write(s->qts, 3, 32);           /* bpp */
    vbe_write(s->qts, 4, 0x41);         /* enabled, linear framebuffer */
    /* attribute controller: palette address source, so not blanked */
    qtest_inb(s->qts, 0x3da);
    qtest_outb(s->qts, 0x3c0, 0x20);
}

static void screen_init_machine(Screen *s, const char *machine)
{
    s->qts = qtest_initf("-machine %s -display none -vga std", machine);
    screen_setup(s);
}

static void screen_init(Screen *s)
{
    screen_init_machine(s, "pc");
}

static void screen_free(Screen *s)
{
    g_free(s->dev);
    qpci_free_pc(s->bus);
    qtest_quit(s->qts);
}

/*
 * Draw a box on the black screen in one write of whole rows, so that it
 * appears at once.  Drawn row by row, a screen check that runs between
 * two rows sees only part of the box, which made the tests flaky on a
 * busy host.  The rest of the rows stays black.
 */
static void screen_fill(Screen *s, int x, int y, int w, int h, uint32_t rgb)
{
    g_autofree uint32_t *rows = g_new0(uint32_t, SCR_W * h);
    int i, j;

    for (i = 0; i < h; i++) {
        for (j = 0; j < w; j++) {
            rows[i * SCR_W + x + j] = cpu_to_le32(rgb);
        }
    }
    qpci_memwrite(s->dev, s->lfb, y * SCR_W * 4, rows, SCR_W * h * 4);
}

/* The reply to a command sent with qtest_qmp_send(), skipping events */
static QDict *wait_reply(QTestState *qts)
{
    QDict *rsp;

    for (;;) {
        rsp = qtest_qmp_receive(qts);
        if (!qdict_haskey(rsp, "event")) {
            return rsp;
        }
        qobject_unref(rsp);
    }
}

static QDict *screen_wait_reply(Screen *s)
{
    return wait_reply(s->qts);
}

static void test_screen_change(void)
{
    Screen s;
    QDict *rsp, *ret, *wait, *box;

    screen_init(&s);
    /* let the screen settle in the new mode */
    qtest_qmp_assert_success(s.qts, "{'execute': 'wait-screen', 'arguments':"
                             " {'until': 'stable', 'stable-ms': 300,"
                             " 'timeout-ms': 5000, 'screenshot': false}}");

    qtest_qmp_send(s.qts, "{'execute': 'wait-screen', 'arguments':"
                   " {'until': 'change', 'timeout-ms': 5000,"
                   " 'screenshot': false}}");
    g_usleep(300 * 1000);
    screen_fill(&s, 100, 50, 40, 20, 0xffffff);

    rsp = screen_wait_reply(&s);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    wait = qdict_get_qdict(ret, "wait");
    g_assert(qdict_get_bool(wait, "matched"));
    g_assert_cmpint(qdict_get_int(wait, "changed-pixels"), ==, 40 * 20);
    box = qdict_get_qdict(wait, "box");
    g_assert_cmpint(qdict_get_int(box, "x"), ==, 100);
    g_assert_cmpint(qdict_get_int(box, "y"), ==, 50);
    g_assert_cmpint(qdict_get_int(box, "w"), ==, 40);
    g_assert_cmpint(qdict_get_int(box, "h"), ==, 20);
    qobject_unref(rsp);

    /* a change outside the region does not count */
    qtest_qmp_send(s.qts, "{'execute': 'wait-screen', 'arguments':"
                   " {'until': 'change', 'timeout-ms': 1000,"
                   " 'region': {'x': 0, 'y': 300, 'w': 640, 'h': 100},"
                   " 'screenshot': false}}");
    g_usleep(300 * 1000);
    screen_fill(&s, 100, 50, 40, 20, 0x000000);
    rsp = screen_wait_reply(&s);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(!qdict_get_bool(qdict_get_qdict(ret, "wait"), "matched"));
    qobject_unref(rsp);

    screen_free(&s);
}

/*
 * A wait for a change that came just before it: it times out, as it
 * should, but says when the screen last changed, so the agent can look
 * instead of waiting again
 */
static void test_screen_change_before(void)
{
    Screen s;
    QDict *rsp, *ret, *wait;

    screen_init(&s);
    qtest_qmp_assert_success(s.qts, "{'execute': 'wait-screen', 'arguments':"
                             " {'until': 'stable', 'stable-ms': 300,"
                             " 'timeout-ms': 5000, 'screenshot': false}}");
    screen_fill(&s, 100, 50, 40, 20, 0xffffff);
    /* the box is seen, then a while later the agent waits */
    qtest_qmp_assert_success(s.qts, "{'execute': 'wait-screen', 'arguments':"
                             " {'until': 'stable', 'stable-ms': 300,"
                             " 'timeout-ms': 5000, 'screenshot': false}}");
    g_usleep(400 * 1000);

    rsp = qtest_qmp(s.qts, "{'execute': 'wait-screen', 'arguments':"
                    " {'until': 'change-then-stable', 'timeout-ms': 300,"
                    " 'screenshot': false}}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    wait = qdict_get_qdict(ret, "wait");
    g_assert(!qdict_get_bool(wait, "matched"));
    g_assert_cmpint(qdict_get_int(wait, "changed-before-ms"), >=, 400);
    g_assert_cmpint(qdict_get_int(wait, "changed-before-ms"), <, 60000);
    g_assert(strstr(qdict_get_str(ret, "summary"), "; the screen last changed"
                    " "));
    g_assert(strstr(qdict_get_str(ret, "summary"), " ms before the wait"
                    " began"));
    qobject_unref(rsp);

    /* a wait that saw a change does not say it */
    qtest_qmp_send(s.qts, "{'execute': 'wait-screen', 'arguments':"
                   " {'until': 'change', 'timeout-ms': 5000,"
                   " 'screenshot': false}}");
    g_usleep(300 * 1000);
    screen_fill(&s, 100, 50, 40, 20, 0x000000);
    rsp = screen_wait_reply(&s);
    wait = qdict_get_qdict(qdict_get_qdict(rsp, "return"), "wait");
    g_assert(qdict_get_bool(wait, "matched"));
    g_assert(!qdict_haskey(wait, "changed-before-ms"));
    qobject_unref(rsp);

    screen_free(&s);
}

/* Toggle a text-cursor-sized box every 150 ms during a "stable" wait */
static bool blink_wait(Screen *s, bool ignore_blink)
{
    QDict *rsp, *ret, *wait;
    bool matched;
    int i;

    qtest_qmp_send(s->qts, "{'execute': 'wait-screen', 'arguments':"
                   " {'until': 'stable', 'stable-ms': 1000,"
                   " 'timeout-ms': 3000, 'ignore-blink': %i,"
                   " 'screenshot': false}}", ignore_blink);
    for (i = 0; i < 22; i++) {
        screen_fill(s, 200, 200, 8, 16, i & 1 ? 0xc0c0c0 : 0x000000);
        g_usleep(150 * 1000);
    }
    rsp = screen_wait_reply(s);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    wait = qdict_get_qdict(ret, "wait");
    matched = qdict_get_bool(wait, "matched");
    if (!matched) {
        /* it says what kept changing */
        QDict *last = qdict_get_qdict(wait, "last-box");

        g_assert_cmpint(qdict_get_int(wait, "changes"), >=, 3);
        g_assert_cmpint(qdict_get_int(last, "x"), ==, 200);
        g_assert_cmpint(qdict_get_int(last, "y"), ==, 200);
        g_assert_cmpint(qdict_get_int(last, "w"), ==, 8);
        g_assert_cmpint(qdict_get_int(last, "h"), ==, 16);
        g_assert(strstr(qdict_get_str(ret, "summary"),
                        "ms ago at 200,200 8x16 (to skip that area"));
    }
    qobject_unref(rsp);
    return matched;
}

/*
 * screen-layout on a desktop of @bg_a and @bg_b in a 2x2 pattern (the
 * same colour twice: plain): two windows apart, two that overlap, two
 * 8 pixels apart, a small square, an icon with its label, and a window
 * cut off at the right edge
 */
static void layout_check(uint32_t bg_a, uint32_t bg_b)
{
    static const struct {
        int x, y, w, h;
        uint32_t rgb;
    } box[] = {
        { 40, 40, 200, 150, 0xffffff },
        { 300, 100, 250, 200, 0xc0c0c0 },
        { 60, 300, 150, 100, 0xffffff },
        { 84, 324, 150, 100, 0x0000ff },
        { 320, 330, 100, 60, 0xffffff },
        { 428, 330, 100, 60, 0xffffff },
        { 600, 20, 20, 20, 0xffff00 },
        { 400, 20, 32, 32, 0xffff00 },          /* an icon */
        { 392, 56, 48, 8, 0xffffff },           /* and its label */
        { 560, 380, 80, 60, 0xff0000 },
    };
    g_autofree uint32_t *fb = g_new(uint32_t, SCR_W * SCR_H);
    QDict *rsp, *ret, *it;
    QList *items, *free_list;
    const char *summary;
    Screen s;
    int x, y, i;

    for (y = 0; y < SCR_H; y++) {
        for (x = 0; x < SCR_W; x++) {
            fb[y * SCR_W + x] = cpu_to_le32((x + y) & 1 ? bg_b : bg_a);
        }
    }
    for (i = 0; i < ARRAY_SIZE(box); i++) {
        for (y = box[i].y; y < box[i].y + box[i].h; y++) {
            for (x = box[i].x; x < box[i].x + box[i].w; x++) {
                fb[y * SCR_W + x] = cpu_to_le32(box[i].rgb);
            }
        }
    }
    screen_init(&s);
    qpci_memwrite(s.dev, s.lfb, 0, fb, SCR_W * SCR_H * 4);
    qtest_qmp_assert_success(s.qts, "{'execute': 'wait-screen', 'arguments':"
                             " {'until': 'stable', 'stable-ms': 300,"
                             " 'timeout-ms': 5000, 'screenshot': false}}");
    rsp = qtest_qmp(s.qts, "{'execute': 'screen-layout'}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    summary = qdict_get_str(ret, "summary");
    g_test_message("%s", summary);
    g_assert(qdict_get_bool(ret, "desktop"));
    g_assert(strstr(summary, bg_a == bg_b ? "desktop colour" :
                    "desktop pattern"));
    items = qdict_get_qlist(ret, "items");
    g_assert_cmpint(qlist_size(items), ==, 8);

    /* the two that overlap, as one, not a rectangle */
    it = NULL;
    for (i = 0; i < qlist_size(items); i++) {
        QDict *d = qobject_to(QDict, qlist_peek(items));

        qlist_append(items, qobject_ref(d));
        qobject_unref(qlist_pop(items));
        if (qdict_get_int(d, "x") == 60) {
            it = d;
        }
    }
    g_assert(it);
    g_assert_cmpstr(qdict_get_str(it, "kind"), ==, "window");
    g_assert_cmpint(qdict_get_int(it, "y"), ==, 300);
    g_assert_cmpint(qdict_get_int(it, "w"), ==, 174);
    g_assert_cmpint(qdict_get_int(it, "h"), ==, 124);
    g_assert(!qdict_get_bool(it, "rectangular"));
    g_assert(strstr(summary, "desktop at its top right, bottom left"
                    " corners"));
    /* two windows 8 pixels apart, two items */
    g_assert(strstr(summary, "window 320,330 100x60\n"));
    g_assert(strstr(summary, "window 428,330 100x60\n"));
    g_assert(strstr(summary, "window 300,100 250x200\n"));
    g_assert(strstr(summary, "window 40,40 200x150\n"));
    g_assert(strstr(summary, "window 560,380 80x60 (at the screen edge"));
    g_assert(strstr(summary, "small 600,20 20x20"));
    g_assert(strstr(summary, "small 392,20 48x44"));
    free_list = qdict_get_qlist(ret, "free");
    g_assert(free_list && qlist_size(free_list) >= 1);
    qobject_unref(rsp);
    screen_free(&s);
}

/* until none only takes the screenshot, at once */
static void test_screen_none(void)
{
    Screen s;
    QDict *rsp, *ret;

    screen_init(&s);
    rsp = qtest_qmp(s.qts, "{'execute': 'wait-screen', 'arguments':"
                    " {'until': 'none'}}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    g_assert_cmpstr(qdict_get_str(ret, "summary"), ==, "no wait");
    g_assert(qdict_get_bool(qdict_get_qdict(ret, "wait"), "matched"));
    g_assert_cmpint(qdict_get_int(qdict_get_qdict(ret, "wait"),
                                  "elapsed-ms"), <, 1000);
    g_assert(qlist_size(qdict_get_qlist(ret, "images")) == 1);
    qobject_unref(rsp);
    screen_free(&s);
}

static void test_screen_layout(void)
{
    layout_check(0x008080, 0x008080);
    layout_check(0x404040, 0x808080);
}

static void test_screen_blink(void)
{
    Screen s;

    screen_init(&s);
    qtest_qmp_assert_success(s.qts, "{'execute': 'wait-screen', 'arguments':"
                             " {'until': 'stable', 'stable-ms': 300,"
                             " 'timeout-ms': 5000, 'screenshot': false}}");
    g_assert(!blink_wait(&s, false));
    g_assert(blink_wait(&s, true));
    screen_free(&s);
}

/*
 * Quit while a command waits for its input to go out.  Ending the wait
 * lets the command finish at once; nothing may touch what it left on
 * its stack after that (QEMU used to abort here).
 */
static void test_input_quit(gconstpointer cmd)
{
    QTestState *qts = qtest_init("-machine pc,vmport=off -display none"
                                 " -vga std");

    qtest_qmp_send_raw(qts, "%s", (const char *)cmd);
    /* the clock does not move, so the input stays queued */
    g_usleep(300 * 1000);
    qtest_quit(qts);
}

/*
 * Pointer: the test plays a guest with a PS/2 mouse that has no hardware
 * cursor.  It reads the mouse packets from the i8042, moves its pointer
 * @gain pixels per count (twice as far for a packet of @accel counts or
 * more, as X does), and draws the pointer, a square with the hotspot in
 * the middle.  mouse-move must find out how the guest moves the pointer
 * and land on the pixel.
 */

#define I8042_AUX_OBF   0x20
#define PTR_SIZE        9
#define PTR_HOT         4
#define CARET_X         600     /* a text cursor, far from the pointer */
#define CARET_Y         40
#define CARET_H         16

typedef struct FakeGuest {
    Screen s;
    double gain;
    int accel;
    int pkt_max;                /* counts of a packet past this are lost */
    bool caret;                 /* it blinks with every mouse packet */
    bool caret_on;
    bool hw;                    /* an ATI card's hardware cursor instead */
    bool clamp;                 /* hw: keep the image on the screen's bottom */
    bool one_image;             /* hw: the arrow everywhere */
    QPCIBar mmio;
    uint32_t img;               /* hw: the cursor image shown */
    int64_t show_at;            /* hw: us when a hidden cursor shows again */
    double fx, fy;              /* the hotspot */
    int x, y;                   /* the hotspot as drawn */
    uint8_t pkt[3];
    int npkt;
    QDict *reply;
    bool track;                 /* how far the pointer strays from a line */
    double lx0, ly0, lx1, ly1;
    double off_max, past_max;   /* across it, and past its end */
    double loss;                /* the right half loses this much motion */
    bool curve;                 /* bigger packets go further, as on Mac */
    bool hidden;                /* no pointer drawn, as one a look cannot
                                   follow */
    bool mark;                  /* a ruler mark follows the pointer's x */
    bool title;                 /* a GEM menu title near the top-left */
    int title_hits;             /* ... packets that left the pointer on it */
    bool arrow;                 /* an arrow on a dithered desktop */
    bool rarrow;                /* ... X's arrow, that points up right */
    bool corner;                /* a resize pointer right of CORNER_X */
    bool xcur;                  /* a big X */
    bool side;                  /* an arrow that points up */
    bool ibeam;                 /* an I-beam */
    bool frame;                 /* X's pointers: the root window's X
                                   left of FRAME_X, a frame's resize
                                   pointer, then a window's arrow */
    bool menu;                  /* a menu whose row under the pointer is
                                   shown inverted, with the arrow */
    int menu_row;               /* ... that row, or -1 */
    int menu_flips;             /* ... how often it changed */
    bool eyes;                  /* xeyes: pupils that look at the pointer */
    int ex, ey;                 /* ... where they look */
    bool resize;                /* mwm's resize: an outline to the
                                   pointer, and a label with its size */
    int rx, ry;                 /* ... the outline's corner */
    bool anim;                  /* a box that changes by itself, as ico */
    int anim_frame;
    int64_t anim_next;          /* us: when it changes next */
    GString *log;               /* keys and left button changes, in order */
    bool left;                  /* ... the left button is down */
    /*
     * GEM: a press counts where the pointer is once the double-click
     * time after it has passed
     */
    int64_t dclick_us;
    bool gem_left;
    int64_t press_us;           /* ... the host's clock at the press, as
                                   lemu waits on that after it */
    bool press_taken;
    int press_x, press_y;       /* ... where it counts */
} FakeGuest;

#define ANIM_X          20      /* ... at the bottom left, away from moves */
#define ANIM_Y          420
#define ANIM_W          80
#define ANIM_H          50
#define ANIM_US         40000   /* 25 frames a second */

/*
 * An arrow as X draws it, with its hotspot at the tip, 0,0: a white
 * outline, black inside, the rest left as the desktop
 */
static const char *const arrow_img[] = {
    "W.........",
    "WW........",
    "WBW.......",
    "WBBW......",
    "WBBBW.....",
    "WBBBBW....",
    "WBBBBBW...",
    "WBBBBBBW..",
    "WBBBBBBBW.",
    "WBBBBBWWWW",
    "WBBWBBW...",
    "WBW.WBBW..",
    "WW..WBBW..",
    "W....WBBW.",
    ".....WBBW.",
    "......WW..",
};
#define ARROW_W 10
#define ARROW_H 16

/*
 * The arrow of X's cursor font, as in X's menus: it points up and to
 * the right, its hotspot at the tip, 14,1
 */
static const char *const rarrow_img[] = {
    "...........WW...",
    "..........WBBW..",
    "........WWBBBBW.",
    "......WWBBBBBW..",
    "....WWBBBBBBBW..",
    "...WBBBBBBBBW...",
    "..WBBBBBBBBBBW..",
    "...WWWWBBBBBW...",
    ".....WBBBBBBW...",
    "....WBBBWBBW....",
    "...WBBBWWBBW....",
    "..WBBBW.WBW.....",
    ".WBBBW...W......",
    ".BBBW...........",
    ".WBW............",
    "..W.............",
};
#define RARROW_SIZE 16
#define RARROW_HX 14
#define RARROW_HY 1

/*
 * The resize pointer of a window frame's top-right corner as X draws it:
 * an arrow that points at the corner of a bar along the top and one
 * down the right, its hotspot there, at 14,1
 */
static const char *const corner_img[] = {
    "WWWWWWWWWWWWWWWW",
    "WBBBBBBBBBBBBBBW",
    "WBBBBBBBBBBBBBBW",
    "WWWWWWWWWWWWWBBW",
    ".....WWWWWW.WBBW",
    ".....WBBBBW.WBBW",
    "......WBBBW.WBBW",
    ".....WBBBBW.WBBW",
    "....WBBBWBW.WBBW",
    "...WBBBW.WW.WBBW",
    "..WBBBW.....WBBW",
    "..WBBW......WBBW",
    "...WW.......WBBW",
    "............WBBW",
    "............WBBW",
    "............WWWW",
};
#define CORNER_W 16
#define CORNER_H 16
#define CORNER_HX 14
#define CORNER_HY 1
#define CORNER_X 400            /* right of where calibration goes */

/* The root window's X pointer as X draws it: its hotspot in the middle */
static const char *const xcur_img[] = {
    "WWB.............BWW",
    "WWWB...........BWWW",
    "BWWWB.........BWWWB",
    ".BWWWB.......BWWWB.",
    "..BWWWB.....BWWWB..",
    "...BWWWB...BWWWB...",
    "....BWWWB.BWWWB....",
    ".....BWWWBWWWB.....",
    "......BWWWWWB......",
    ".......BWWWB.......",
    "......BWWWWWB......",
    ".....BWWWBWWWB.....",
    "....BWWWB.BWWWB....",
    "...BWWWB...BWWWB...",
    "..BWWWB.....BWWWB..",
    ".BWWWB.......BWWWB.",
    "BWWWB.........BWWWB",
    "WWWB...........BWWW",
    "WWB.............BWW",
};
#define XCUR_SIZE 19
#define FRAME_X 400             /* a window's frame, FRAME_W px wide */
#define FRAME_W 6

/*
 * The resize pointer of a frame's top side as X draws it, but without
 * the bar it points at, which has the colour of the frame: an arrow
 * that points up, its hotspot at its tip
 */
static const char *const side_img[] = {
    "........W........",
    ".......WBW.......",
    "......WBBBW......",
    ".....WBBBBBW.....",
    "....WBBBBBBBW....",
    "...WBBBWBWBBBW...",
    "..WBBW.WBW.WBBW..",
    ".WBBW..WBW..WBBW.",
    "WBBW...WBW...WBBW",
    "WWW....WBW....WWW",
    ".......WBW.......",
    ".......WBW.......",
    ".......WBW.......",
    ".......WBW.......",
    ".......WBW.......",
    ".......WWW.......",
};
#define SIDE_W 17
#define SIDE_H 16

/* xterm's I-beam, its hotspot in the middle */
static const char *const ibeam_img[] = {
    "WWWWWWWWW",
    "WWWWWWWWW",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "...WWW...",
    "WWWWWWWWW",
    "WWWWWWWWW",
};
#define IBEAM_W 9
#define IBEAM_H 17

/* The pointer image the guest draws at @x,@y, and its hotspot */
static const char *const *fake_image(const FakeGuest *g, int x, int y,
                                     int *w, int *h, int *hx, int *hy)
{
    if (g->resize) {
        *w = CORNER_W;
        *h = CORNER_H;
        *hx = CORNER_HX;
        *hy = CORNER_HY;
        return corner_img;
    }
    if (g->frame) {
        if (x < FRAME_X) {
            *w = *h = XCUR_SIZE;
            *hx = *hy = XCUR_SIZE / 2;
            return xcur_img;
        }
        if (x < FRAME_X + FRAME_W) {
            *w = CORNER_W;
            *h = CORNER_H;
            *hx = CORNER_HX;
            *hy = CORNER_HY;
            return corner_img;
        }
        *w = ARROW_W;
        *h = ARROW_H;
        *hx = *hy = 0;
        return arrow_img;
    }
    if (g->side) {
        *w = SIDE_W;
        *h = SIDE_H;
        *hx = SIDE_W / 2;
        *hy = 0;
        return side_img;
    }
    if (g->ibeam) {
        *w = IBEAM_W;
        *h = IBEAM_H;
        *hx = IBEAM_W / 2;
        *hy = IBEAM_H / 2;
        return ibeam_img;
    }
    if (g->xcur) {
        *w = *h = XCUR_SIZE;
        *hx = *hy = XCUR_SIZE / 2;
        return xcur_img;
    }
    if (g->corner && x >= CORNER_X) {
        *w = CORNER_W;
        *h = CORNER_H;
        *hx = CORNER_HX;
        *hy = CORNER_HY;
        return corner_img;
    }
    if (g->rarrow) {
        *w = *h = RARROW_SIZE;
        *hx = RARROW_HX;
        *hy = RARROW_HY;
        return rarrow_img;
    }
    if (g->arrow || g->menu) {
        *w = ARROW_W;
        *h = ARROW_H;
        *hx = *hy = 0;
        return arrow_img;
    }
    *w = *h = PTR_SIZE;
    *hx = *hy = PTR_HOT;
    return NULL;
}

/* the dithered desktop: every other pixel white */
#define EYES_X  400             /* xeyes: two eyes, their middle here */
#define EYES_Y  240
#define EYE_GAP 15              /* each eye's middle this far aside */
#define EYE_R   13
#define PUPIL_R 5

/*
 * mwm resizing a window: the outline from RESIZE_X0,RESIZE_Y0 to the
 * pointer, and in the middle of the screen a label with the outline's
 * size ("160x110"), in a 5x7 font drawn twice as big, that changes in
 * place as the pointer moves
 */
#define RESIZE_X0 40
#define RESIZE_Y0 40
#define LABEL_X 290             /* the label's box */
#define LABEL_Y 300
#define LABEL_K 2               /* each dot of the font this many px */
#define LABEL_W (8 + 42 * LABEL_K)
#define LABEL_H (8 + 7 * LABEL_K)

/* 0 to 9, then x */
static const char *const digits_5x7[11][7] = {
    { ".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###." },
    { "..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###." },
    { ".###.", "#...#", "....#", "...#.", "..#..", ".#...", "#####" },
    { "#####", "...#.", "..#..", "...#.", "....#", "#...#", ".###." },
    { "...#.", "..##.", ".#.#.", "#..#.", "#####", "...#.", "...#." },
    { "#####", "#....", "####.", "....#", "....#", "#...#", ".###." },
    { "..##.", ".#...", "#....", "####.", "#...#", "#...#", ".###." },
    { "#####", "....#", "...#.", "..#..", ".#...", ".#...", ".#..." },
    { ".###.", "#...#", "#...#", ".###.", "#...#", "#...#", ".###." },
    { ".###.", "#...#", "#...#", ".####", "....#", "...#.", ".##.." },
    { ".....", ".....", "#...#", ".#.#.", "..#..", ".#.#.", "#...#" },
};

static bool fake_resize_ink(const FakeGuest *g, int x, int y)
{
    char text[16];
    int i, c, tx, ty;

    if ((x == RESIZE_X0 || x == g->rx) &&
        y >= RESIZE_Y0 && y <= g->ry) {
        return true;
    }
    if ((y == RESIZE_Y0 || y == g->ry) &&
        x >= RESIZE_X0 && x <= g->rx) {
        return true;
    }
    if (x < LABEL_X || x >= LABEL_X + LABEL_W || y < LABEL_Y ||
        y >= LABEL_Y + LABEL_H) {
        return false;
    }
    if (x == LABEL_X || x == LABEL_X + LABEL_W - 1 || y == LABEL_Y ||
        y == LABEL_Y + LABEL_H - 1) {
        return true;
    }
    snprintf(text, sizeof(text), "%dx%d", g->rx - RESIZE_X0,
             g->ry - RESIZE_Y0);
    tx = (x - LABEL_X - 4) / LABEL_K;
    ty = (y - LABEL_Y - 4) / LABEL_K;
    i = tx / 6;
    if (x < LABEL_X + 4 || i >= strlen(text) || tx % 6 == 5 ||
        y < LABEL_Y + 4 || ty >= 7) {
        return false;
    }
    c = text[i] == 'x' ? 10 : text[i] - '0';
    return digits_5x7[c][ty][tx % 6] == '#';
}

#define MENU_X0 420             /* a menu: rows of MENU_ROW px */
#define MENU_X1 580
#define MENU_Y0 40
#define MENU_ROW 18
#define MENU_ROWS 24

static int fake_menu_row(int x, int y)
{
    if (x < MENU_X0 || x >= MENU_X1 || y < MENU_Y0 ||
        y >= MENU_Y0 + MENU_ROW * MENU_ROWS) {
        return -1;
    }
    return (y - MENU_Y0) / MENU_ROW;
}

static uint32_t fake_desktop(const FakeGuest *g, int x, int y)
{
    int i;

    if (g->menu && fake_menu_row(x, y) >= 0) {
        int row = fake_menu_row(x, y), ry = (y - MENU_Y0) % MENU_ROW;
        int tx = x - MENU_X0 - 8;
        /* black text on white, a word as long as the row's number */
        bool ink = ry >= 5 && ry < 12 && tx >= 0 &&
                   tx < 40 + (row * 7) % 60 && (tx % 6 < 4) &&
                   ((tx + ry) % 3 != 0);

        return ink == (row == g->menu_row) ? cpu_to_le32(0xffffff) : 0;
    }

    if (g->resize) {
        return fake_resize_ink(g, x, y) ? cpu_to_le32(0xffffff) : 0;
    }
    for (i = -1; g->eyes && i <= 1; i += 2) {
        double cx = EYES_X + i * EYE_GAP, cy = EYES_Y;
        double ux = g->ex - cx, uy = g->ey - cy, d = hypot(ux, uy);
        double k = d > 0 ? MIN(d, EYE_R - PUPIL_R - 1) / d : 0;

        if (hypot(x - cx, y - cy) <= EYE_R) {
            return hypot(x - cx - ux * k, y - cy - uy * k) <= PUPIL_R ?
                   0 : cpu_to_le32(0xffffff);
        }
    }
    return g->arrow && (x + y) % 2 ? cpu_to_le32(0xffffff) : 0;
}

#define MARK_Y  432             /* the ruler mark: 12x40 at the bottom */
#define MARK_W  12
#define TITLE_X0 8              /* the first menu title of a GEM menu bar */
#define TITLE_X1 60
#define TITLE_H  20
#define MARK_H  40

/*
 * A guest with a hardware cursor on an ATI card, for the closed loop.
 * Like X, it loads another cursor image for each window and puts the
 * image at the pointer less that image's hotspot: left of the middle
 * an arrow with its hotspot at 2,1, right of it a text cursor with its
 * hotspot at 17,16, and between them a window border 8 px wide with a
 * resize cursor, hotspot 10,6.  A scrollbar 8 px wide runs down the
 * right edge of the top half, with a cursor whose hotspot is at 17,20.
 * The card reports only where the image is.
 */
#define ATI_CRTC_GEN_CNTL       0x0050
#define ATI_CUR_OFFSET          0x0260
#define ATI_CUR_HORZ_VERT_POSN  0x0264
#define ATI_CUR_HORZ_VERT_OFF   0x0268
#define ATI_CRTC_ON             0x03010600  /* 32 bpp, CRTC and cursor on */
#define ATI_CRTC_CUR_EN         0x00010000
#define ATI_IMG_ARROW           0x200000    /* the images in VRAM */
#define ATI_IMG_TEXT            0x200400
#define ATI_IMG_RESIZE          0x200800
#define ATI_IMG_SCROLL          0x200c00
#define ATI_IMG_SIZE            1024        /* 64x64, 2 bits a pixel */
#define BORDER_X                (SCR_W / 2 - 4)
#define BORDER_W                8
#define SCROLL_W                8

static void fake_hw_cursor(FakeGuest *g)
{
    int px = lround(g->fx), py = lround(g->fy);
    uint32_t img = ATI_IMG_ARROW;
    int x = px - 2, y = py - 1;
    int xoff, yoff;

    if (g->one_image) {
        /* the arrow */
    } else if (px >= BORDER_X && px < BORDER_X + BORDER_W) {
        img = ATI_IMG_RESIZE;
        x = px - 10;
        y = py - 6;
    } else if (px >= SCR_W - SCROLL_W && py < SCR_H / 2) {
        img = ATI_IMG_SCROLL;
        x = px - 17;
        y = py - 20;
    } else if (px >= SCR_W / 2) {
        img = ATI_IMG_TEXT;
        x = px - 17;
        y = py - 16;
    }
    if (g->clamp) {
        y = MIN(y, SCR_H - 64);
    }
    xoff = MAX(0, -x);
    yoff = MAX(0, -y);

    if (img != g->img) {
        qpci_io_writel(g->s.dev, g->mmio, ATI_CUR_OFFSET, img);
        g->img = img;
    }
    qpci_io_writel(g->s.dev, g->mmio, ATI_CUR_HORZ_VERT_OFF,
                   xoff << 16 | yoff);
    qpci_io_writel(g->s.dev, g->mmio, ATI_CUR_HORZ_VERT_POSN,
                   (x + xoff) << 16 | (y + yoff));
    g->x = px;
    g->y = py;
}

static void fake_blink(FakeGuest *g)
{
    uint32_t c = cpu_to_le32(g->caret_on ? 0 : 0xffffff);
    uint32_t px[2] = { c, c };
    int i;

    g->caret_on = !g->caret_on;
    for (i = 0; i < CARET_H; i++) {
        qpci_memwrite(g->s.dev, g->s.lfb, ((CARET_Y + i) * SCR_W + CARET_X) * 4,
                      px, sizeof(px));
    }
}

/* Move the pointer to @nx, @ny in one write, as screen_fill() does */
static void fake_draw(FakeGuest *g, int nx, int ny)
{
    int ow, oh, ohx, ohy, pw, ph, hx, hy;
    const char *const *img;
    int top, bottom, i, j;
    g_autofree uint32_t *rows = NULL;

    fake_image(g, g->x, g->y, &ow, &oh, &ohx, &ohy);
    img = fake_image(g, nx, ny, &pw, &ph, &hx, &hy);
    top = MAX(0, MIN(g->y - ohy, ny - hy));
    bottom = MIN(SCR_H, MAX(g->y - ohy + oh, ny - hy + ph));
    if (g->eyes) {
        g->ex = nx;
        g->ey = ny;
        top = MIN(top, EYES_Y - EYE_R);
        bottom = MAX(bottom, EYES_Y + EYE_R + 1);
    }
    if (g->resize) {
        g->rx = nx;
        g->ry = ny;
        top = 0;
        bottom = SCR_H;
    }
    if (g->menu && fake_menu_row(nx, ny) != g->menu_row) {
        /* the row it leaves, and the one it comes to, are drawn again */
        for (i = 0; i < 2; i++) {
            int row = i ? fake_menu_row(nx, ny) : g->menu_row;

            if (row >= 0) {
                top = MIN(top, MENU_Y0 + row * MENU_ROW);
                bottom = MAX(bottom, MENU_Y0 + (row + 1) * MENU_ROW);
            }
        }
        g->menu_row = fake_menu_row(nx, ny);
        g->menu_flips++;
    }
    rows = g_new0(uint32_t, SCR_W * (bottom - top));

    for (i = top; i < bottom; i++) {
        for (j = 0; j < SCR_W; j++) {
            rows[(i - top) * SCR_W + j] = fake_desktop(g, j, i);
        }
    }
    for (i = 0; i < ph; i++) {
        int y = ny - hy + i;

        for (j = 0; j < pw; j++) {
            int x = nx - hx + j;
            char c = img ? img[i][j] : 'W';

            if (c != '.' && !g->hidden && x >= 0 && x < SCR_W && y >= top &&
                y < bottom) {
                rows[(y - top) * SCR_W + x] =
                    c == 'W' ? cpu_to_le32(0xffffff) : 0;
            }
        }
    }
    qpci_memwrite(g->s.dev, g->s.lfb, top * SCR_W * 4, rows,
                  SCR_W * (bottom - top) * 4);
    if (g->mark) {
        g_autofree uint32_t *band = g_new0(uint32_t, SCR_W * MARK_H);

        for (i = 0; i < MARK_H; i++) {
            for (j = 0; j < MARK_W; j++) {
                int x = nx - MARK_W / 2 + j;

                if (x >= 0 && x < SCR_W) {
                    band[i * SCR_W + x] = cpu_to_le32(0xffffff);
                }
            }
        }
        qpci_memwrite(g->s.dev, g->s.lfb, MARK_Y * SCR_W * 4, band,
                      SCR_W * MARK_H * 4);
    }
    g->x = nx;
    g->y = ny;
}

static void fake_packet(FakeGuest *g, const uint8_t *p)
{
    int dx = p[1] - (p[0] & 0x10 ? 256 : 0);
    int dy = p[2] - (p[0] & 0x20 ? 256 : 0);
    double k = g->gain * (g->accel && abs(dx) + abs(dy) >= g->accel ? 2 : 1);

    if (g->curve && (dx || dy)) {
        k *= MIN(3.0, 1 + (abs(dx) + abs(dy) - 1) / 6.0);
    }

    if (g->fx >= SCR_W / 2) {
        k *= 1 - g->loss;       /* busy there, as X over a window */
    }
    if (g->pkt_max) {           /* busy, it loses most of a big step */
        dx = MAX(-g->pkt_max, MIN(g->pkt_max, dx));
        dy = MAX(-g->pkt_max, MIN(g->pkt_max, dy));
    }

    g->fx = MAX(0, MIN(SCR_W - 1, g->fx + dx * k));
    g->fy = MAX(0, MIN(SCR_H - 1, g->fy - dy * k));     /* PS/2 y is up */
    if (g->title && g->fx >= TITLE_X0 && g->fx <= TITLE_X1 &&
        g->fy < TITLE_H) {
        g->title_hits++;        /* GEM would open that menu */
    }
    if (g->track) {
        double ux = g->lx1 - g->lx0, uy = g->ly1 - g->ly0;
        double d = hypot(ux, uy), px = g->fx - g->lx0, py = g->fy - g->ly0;

        g->off_max = MAX(g->off_max, fabs(px * uy - py * ux) / d);
        g->past_max = MAX(g->past_max, (px * ux + py * uy) / d - d);
    }
    if (g->hw) {
        fake_hw_cursor(g);
    } else if (lround(g->fx) != g->x || lround(g->fy) != g->y) {
        fake_draw(g, lround(g->fx), lround(g->fy));
    }
    if (g->caret) {
        fake_blink(g);
    }
}

/* Take what the mouse sent; true if there was something */
static bool fake_poll(FakeGuest *g)
{
    bool any = false;
    uint8_t st;

    while ((st = qtest_inb(g->s.qts, I8042_STATUS)) & I8042_OBF) {
        uint8_t b = qtest_inb(g->s.qts, I8042_DATA);

        any = true;
        if (!(st & I8042_AUX_OBF)) {
            if (g->log) {
                g_string_append_printf(g->log, "k%02x ", b);
            }
            continue;
        }
        if (!g->npkt && !(b & 0x08)) {
            continue;           /* not the start of a packet */
        }
        g->pkt[g->npkt++] = b;
        if (g->npkt == 3) {
            if (g->dclick_us && (g->pkt[0] & 1) && !g->gem_left) {
                g->press_us = g_get_monotonic_time();
                g->press_taken = false;
            }
            g->gem_left = g->pkt[0] & 1;
            if (g->log && (g->pkt[0] & 1) != g->left) {
                g->left = g->pkt[0] & 1;
                g_string_append(g->log, g->left ? "D " : "U ");
            }
            fake_packet(g, g->pkt);
            g->npkt = 0;
        }
    }
    return any;
}

/* Enable the mouse port, then the mouse, and take its ACK */
static void fake_mouse_on(FakeGuest *g)
{
    uint8_t st;

    qtest_outb(g->s.qts, I8042_CMD, 0xa8);
    qtest_outb(g->s.qts, I8042_CMD, 0xd4);
    qtest_outb(g->s.qts, I8042_DATA, 0xf4);
    for (;;) {
        st = qtest_inb(g->s.qts, I8042_STATUS);
        if (st & I8042_OBF) {
            uint8_t b = qtest_inb(g->s.qts, I8042_DATA);

            if (st & I8042_AUX_OBF) {
                g_assert_cmphex(b, ==, 0xfa);
                break;
            }
        }
    }
}

static void fake_init(FakeGuest *g, double gain, int accel)
{
    memset(g, 0, sizeof(*g));
    g->gain = gain;
    g->accel = accel;
    screen_init_machine(&g->s, "pc,vmport=off");
    g->x = g->y = -PTR_SIZE;
    g->fx = SCR_W / 2.0;
    g->fy = SCR_H / 2.0;
    fake_draw(g, SCR_W / 2, SCR_H / 2);
    fake_mouse_on(g);
}

static void fake_init_hw(FakeGuest *g, double gain, int accel)
{
    uint8_t img[ATI_IMG_SIZE];
    Screen *s = &g->s;

    memset(g, 0, sizeof(*g));
    g->gain = gain;
    g->accel = accel;
    g->hw = true;
    s->qts = qtest_init("-machine pc,vmport=off -nodefaults -display none"
                        " -device ati-vga,addr=02.0");
    s->bus = qpci_new_pc(s->qts, NULL);
    s->dev = qpci_device_find(s->bus, QPCI_DEVFN(2, 0));
    g_assert(s->dev);
    qpci_device_enable(s->dev);
    s->lfb = qpci_iomap(s->dev, 0, NULL);
    g->mmio = qpci_iomap(s->dev, 2, NULL);

    /* four images that differ, then 640x480 with the cursor on */
    memset(img, 0xaa, sizeof(img));
    qpci_memwrite(s->dev, s->lfb, ATI_IMG_ARROW, img, sizeof(img));
    memset(img, 0x55, sizeof(img));
    qpci_memwrite(s->dev, s->lfb, ATI_IMG_TEXT, img, sizeof(img));
    memset(img, 0x33, sizeof(img));
    qpci_memwrite(s->dev, s->lfb, ATI_IMG_RESIZE, img, sizeof(img));
    memset(img, 0xcc, sizeof(img));
    qpci_memwrite(s->dev, s->lfb, ATI_IMG_SCROLL, img, sizeof(img));
    qpci_io_writel(s->dev, g->mmio, ATI_CRTC_GEN_CNTL, ATI_CRTC_ON);
    qtest_inb(s->qts, 0x3da);
    qtest_outb(s->qts, 0x3c0, 0x20);

    g->fx = SCR_W / 2.0;
    g->fy = SCR_H / 2.0;
    fake_hw_cursor(g);
    fake_mouse_on(g);
}

static gpointer fake_reply(gpointer opaque)
{
    FakeGuest *g = opaque;

    g_atomic_pointer_set(&g->reply, wait_reply(g->s.qts));
    return NULL;
}

/*
 * Send @cmd and play the guest until the reply comes; it is read on
 * another thread, from the QMP socket, while this one talks qtest.
 * lemu paces input on the guest's clock, which moves only when the
 * test steps it.
 */
/* The next frame of the animation, when it is due */
static void fake_anim(FakeGuest *g)
{
    uint32_t row[ANIM_W];
    int64_t now = g_get_monotonic_time();
    int x, y;

    if (!g->anim || now < g->anim_next) {
        return;
    }
    g->anim_next = now + ANIM_US;
    g->anim_frame++;
    for (y = 0; y < ANIM_H; y++) {
        for (x = 0; x < ANIM_W; x++) {
            row[x] = (x + y + g->anim_frame * 3) / 4 % 2 ?
                     cpu_to_le32(0xffffff) : 0;
        }
        qpci_memwrite(g->s.dev, g->s.lfb,
                      ((ANIM_Y + y) * SCR_W + ANIM_X) * 4, row,
                      sizeof(row));
    }
}

static QDict *fake_run(FakeGuest *g, const char *cmd)
{
    GThread *t;
    QDict *rsp;

    qtest_qmp_send_raw(g->s.qts, "%s", cmd);
    t = g_thread_new("mcp-reply", fake_reply, g);
    while (!g_atomic_pointer_get(&g->reply)) {
        fake_anim(g);
        if (g->show_at && g_get_monotonic_time() >= g->show_at) {
            qpci_io_writel(g->s.dev, g->mmio, ATI_CRTC_GEN_CNTL, ATI_CRTC_ON);
            g->show_at = 0;
        }
        if (!fake_poll(g)) {
            qtest_clock_step(g->s.qts, SCALE_MS);
        }
        if (g->press_us && !g->press_taken &&
            g_get_monotonic_time() - g->press_us >= g->dclick_us) {
            g->press_taken = true;
            g->press_x = g->x;
            g->press_y = g->y;
        }
    }
    g_thread_join(t);
    rsp = g->reply;
    g->reply = NULL;
    fake_poll(g);
    return rsp;
}

/*
 * mouse-move to @x, @y, with the arguments @opts too, must land within
 * @slack px; @want in the summary
 */
static void fake_move_opts(FakeGuest *g, int x, int y, const char *opts,
                           int slack, const char *want)
{
    g_autofree char *cmd = g_strdup_printf("{'execute': 'mouse-move',"
                                           " 'arguments': {'x': %d, 'y': %d"
                                           "%s}}", x, y, opts);
    QDict *rsp = fake_run(g, cmd);
    QDict *ret = qdict_get_qdict(rsp, "return");
    const char *summary;

    g_assert(ret);
    summary = qdict_get_str(ret, "summary");
    g_test_message("to %d,%d, the guest has %d,%d: %s", x, y, g->x, g->y,
                   summary);
    g_assert(!want || strstr(summary, want));
    g_assert(!strstr(summary, "could not be measured"));
    g_assert_cmpint(abs(g->x - x), <=, slack);
    g_assert_cmpint(abs(g->y - y), <=, slack);
    qobject_unref(rsp);
}

static void fake_move(FakeGuest *g, int x, int y, int slack, const char *want)
{
    fake_move_opts(g, x, y, "", slack, want);
}

/*
 * A guest that scales mouse motion down, with a blinking text cursor
 * that must not be taken for part of the pointer
 */
static void test_pointer_slow(void)
{
    FakeGuest g;
    QDict *rsp, *ret;

    fake_init(&g, 0.35, 0);
    g.caret = true;

    /* keys say once that lemu has not placed the pointer */
    rsp = fake_run(&g, "{'execute': 'key', 'arguments': {'keys': ['a']}}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(qdict_haskey(ret, "warning"));
    g_assert(strstr(qdict_get_str(ret, "warning"), "not placed by lemu"));
    qobject_unref(rsp);
    rsp = fake_run(&g, "{'execute': 'key', 'arguments': {'keys': ['a']}}");
    g_assert(!qdict_haskey(qdict_get_qdict(rsp, "return"), "warning"));
    qobject_unref(rsp);

    fake_move(&g, 300, 200, 1, "a count moves 0.35 px");
    fake_move(&g, 500, 420, 2, NULL);
    fake_move(&g, 40, 30, 2, NULL);
    screen_free(&g.s);
}

/* Click at @x, @y with @opts; it must land within 1 px */
static void fake_click_at(FakeGuest *g, int x, int y, const char *opts,
                          const char *want)
{
    g_autofree char *cmd = g_strdup_printf("{'execute': 'mouse-click',"
                                           " 'arguments': {'x': %d, 'y': %d"
                                           "%s}}", x, y, opts);
    QDict *rsp = fake_run(g, cmd);
    const char *summary;

    g_assert(qdict_haskey(rsp, "return"));
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("click at %d,%d, the guest has %d,%d: %s", x, y, g->x,
                   g->y, summary);
    g_assert(!want || strstr(summary, want));
    g_assert_cmpint(abs(g->x - x), <=, 1);
    g_assert_cmpint(abs(g->y - y), <=, 1);
    qobject_unref(rsp);
}

/*
 * A guest that loses a quarter of the motion in the right half of the
 * screen, as X does over a busy window: before a click, lemu looks
 * where the pointer went and corrects, learning on the first hop how
 * far a count goes there
 */
static void test_pointer_lossy(void)
{
    FakeGuest g;
    QDict *rsp;

    fake_init(&g, 1, 4);
    fake_move(&g, 100, 200, 0, "steps of 1 count");
    g.loss = 0.25;
    fake_click_at(&g, 560, 400, "", "as the guest lost motion; corrected");
    fake_click_at(&g, 420, 80, "", NULL);
    fake_click_at(&g, 120, 300, "", NULL);
    fake_click_at(&g, 600, 250, "", NULL);

    /*
     * a short move alone does not look (a long one does, in big steps);
     * a click where the pointer is does
     */
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'x': 380, 'y': 420}}");
    qobject_unref(rsp);
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'x': 420, 'y': 380}}");
    qobject_unref(rsp);
    g_assert_cmpint(abs(g.x - 420) + abs(g.y - 380), >, 4);
    rsp = fake_run(&g, "{'execute': 'mouse-click'}");
    g_test_message("click: %s", qdict_get_str(qdict_get_qdict(rsp, "return"),
                                              "summary"));
    qobject_unref(rsp);
    g_assert_cmpint(abs(g.x - 420), <=, 1);
    g_assert_cmpint(abs(g.y - 380), <=, 1);

    /* method open-loop, given: no looks, so it lands short */
    rsp = fake_run(&g, "{'execute': 'mouse-click', 'arguments':"
                   " {'x': 330, 'y': 300, 'method': 'open-loop'}}");
    qobject_unref(rsp);
    g_assert_cmpint(abs(g.x - 330) + abs(g.y - 300), >, 4);

    /*
     * lemu thinks the pointer is at the left edge, but it stopped short:
     * a move further left must still go, and push it there
     */
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'x': 0, 'y': 300, 'method': 'open-loop'}}");
    qobject_unref(rsp);
    g_assert_cmpint(g.x, >, 4);
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'dx': -100, 'dy': 0}}");
    qobject_unref(rsp);
    g_assert_cmpint(g.x, ==, 0);
    screen_free(&g.s);
}

/*
 * A drawing program's ruler marks the pointer's x with a mark bigger
 * than the pointer: it moves with the mouse, but along one axis only,
 * so a look must not take it for the pointer
 */
static void test_pointer_ruler(void)
{
    FakeGuest g;
    QDict *rsp, *ptr;
    const char *summary;

    fake_init(&g, 1, 4);
    g.mark = true;
    fake_draw(&g, g.x, g.y);
    fake_move(&g, 100, 200, 0, "steps of 1 count");
    g.loss = 0.25;
    fake_click_at(&g, 560, 380, "", "as the guest lost motion; corrected");
    fake_click_at(&g, 400, 300, "", NULL);
    rsp = fake_run(&g, "{'execute': 'pointer-locate'}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("locate: %s; the guest has %d,%d", summary, g.x, g.y);
    g_assert(strstr(summary, "middle of the pointer image"));
    ptr = qdict_get_qdict(qdict_get_qdict(rsp, "return"), "pointer");
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "x") - g.x), <=, 1);
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "y") - g.y), <=, 1);
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * GEM opens a menu when the pointer rests on its title, and the first one
 * is near the top-left corner: homing, calibration and a move from the
 * corner must not pass over it, or the next click only closes the menu
 */
static void test_pointer_menu_bar(void)
{
    FakeGuest g;

    fake_init(&g, 1, 0);
    g.title = true;
    fake_move(&g, 195, 35, 0, NULL);
    g_assert_cmpint(g.title_hits, ==, 0);
    fake_move_opts(&g, 100, 300, ", 'home': 'always'", 0, NULL);
    g_assert_cmpint(g.title_hits, ==, 0);
    screen_free(&g.s);
}

/*
 * An arrow on a dithered desktop, as X draws it on a one-bit screen: only
 * about half of its pixels differ from the desktop, but it is not
 * symmetric, so pointer-locate must give its tip, not its middle.  The
 * guest moves the pointer @gain px a count.
 */
static void pointer_arrow(double gain)
{
    FakeGuest g;
    g_autofree uint32_t *rows = g_new(uint32_t, SCR_W * SCR_H);
    QDict *rsp, *ptr;
    const char *summary;
    int x, y;

    fake_init(&g, gain, 0);
    g.arrow = true;
    for (y = 0; y < SCR_H; y++) {
        for (x = 0; x < SCR_W; x++) {
            rows[y * SCR_W + x] = fake_desktop(&g, x, y);
        }
    }
    qpci_memwrite(g.s.dev, g.s.lfb, 0, rows, SCR_W * SCR_H * 4);
    fake_draw(&g, g.x, g.y);
    fake_move(&g, 300, 200, 0, NULL);
    rsp = fake_run(&g, "{'execute': 'pointer-locate'}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("locate: %s; the guest has %d,%d", summary, g.x, g.y);
    g_assert(strstr(summary, "the tip of an arrow"));
    ptr = qdict_get_qdict(qdict_get_qdict(rsp, "return"), "pointer");
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "x") - g.x), <=, 1);
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "y") - g.y), <=, 1);
    qobject_unref(rsp);
    screen_free(&g.s);
}

static void test_pointer_arrow(void)
{
    pointer_arrow(1);
}

/*
 * The same, where the look's wiggle moves the arrow further than it is
 * big, as on A/UX, which speeds up steps of 4 counts: the screen moved
 * by an odd number of pixels is the inverse of a two-colour
 * checkerboard, so every pixel that changed also fits such a move
 */
static void test_pointer_arrow_far(void)
{
    pointer_arrow(2);
}

/*
 * X's own arrow, in its menus, points up and to the right: its hotspot
 * is the top-right corner of its image.  pointer-locate must find it
 * there, on a dithered desktop, and natural moves on a guest that loses
 * a quarter of each move must land within 10 px.
 */
static void test_pointer_rarrow(void)
{
    static const int to[][2] = {
        { 450, 120 }, { 560, 300 }, { 380, 400 }, { 600, 90 }, { 480, 250 },
    };
    FakeGuest g;
    g_autofree uint32_t *rows = g_new(uint32_t, SCR_W * SCR_H);
    QDict *rsp, *ptr;
    const char *summary;
    int i, x, y;

    fake_init(&g, 1, 0);
    g.arrow = true;
    g.rarrow = true;
    for (y = 0; y < SCR_H; y++) {
        for (x = 0; x < SCR_W; x++) {
            rows[y * SCR_W + x] = fake_desktop(&g, x, y);
        }
    }
    qpci_memwrite(g.s.dev, g.s.lfb, 0, rows, SCR_W * SCR_H * 4);
    fake_draw(&g, g.x, g.y);
    fake_move(&g, 300, 200, 0, NULL);
    rsp = fake_run(&g, "{'execute': 'pointer-locate'}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("locate: %s; the guest has %d,%d", summary, g.x, g.y);
    ptr = qdict_get_qdict(qdict_get_qdict(rsp, "return"), "pointer");
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "x") - g.x), <=, 2);
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "y") - g.y), <=, 2);
    qobject_unref(rsp);
    g.loss = 0.25;
    for (i = 0; i < ARRAY_SIZE(to); i++) {
        fake_move_opts(&g, to[i][0], to[i][1], ", 'motion': 'natural'", 10,
                       NULL);
    }
    screen_free(&g.s);
}

/*
 * Right of CORNER_X the guest draws the resize pointer of a frame's
 * corner, whose hotspot is where its bars meet, not its top-left
 * corner.  Natural moves there, on a guest that loses motion, must find
 * the pointer there and land, and pointer-locate must say where it is.
 * The desktop is plain: on a patterned one a bar can fit a short move
 * along itself better than the pointer's own move, and a look then
 * sees nothing.
 */
static void test_pointer_corner(void)
{
    static const int to[][2] = {
        { 450, 120 }, { 560, 300 }, { 440, 400 }, { 600, 90 }, { 480, 250 },
    };
    FakeGuest g;
    QDict *rsp, *ptr;
    const char *summary;
    int i, looked = 0;

    fake_init(&g, 0.99, 0);
    g.corner = true;
    fake_move(&g, 120, 110, 1, NULL);
    g.loss = 0.25;
    for (i = 0; i < ARRAY_SIZE(to); i++) {
        g_autofree char *cmd = g_strdup_printf("{'execute': 'mouse-move',"
                                               " 'arguments': {'x': %d,"
                                               " 'y': %d, 'motion':"
                                               " 'natural'}}", to[i][0],
                                               to[i][1]);

        rsp = fake_run(&g, cmd);
        summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
        g_test_message("to %d,%d, the guest has %d,%d: %s", to[i][0],
                       to[i][1], g.x, g.y, summary);
        looked += !!strstr(summary, "looked where the pointer was");
        g_assert_cmpint(abs(g.x - to[i][0]), <=, 6);
        g_assert_cmpint(abs(g.y - to[i][1]), <=, 6);
        qobject_unref(rsp);
    }
    g_assert_cmpint(looked, >=, 3);

    rsp = fake_run(&g, "{'execute': 'pointer-locate'}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("locate: %s; the guest has %d,%d", summary, g.x, g.y);
    g_assert(strstr(summary, "resize pointer"));
    ptr = qdict_get_qdict(qdict_get_qdict(rsp, "return"), "pointer");
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "x") - g.x), <=, 2);
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "y") - g.y), <=, 2);
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * A big X pointer: a wiggle or a move along one of its strokes shows
 * only the other, which is not the same as its mirror image, but is
 * the same turned half round.  pointer-locate must find its middle, and
 * natural moves on a guest that loses motion must land.
 */
static void test_pointer_xcur(void)
{
    static const int to[][2] = {
        { 450, 120 }, { 560, 300 }, { 440, 400 }, { 600, 90 }, { 480, 250 },
    };
    FakeGuest g;
    QDict *rsp, *ptr;
    const char *summary;
    int i;

    fake_init(&g, 1, 0);
    g.xcur = true;
    fake_draw(&g, g.x, g.y);
    fake_move(&g, 120, 110, 0, NULL);
    rsp = fake_run(&g, "{'execute': 'pointer-locate'}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("locate: %s; the guest has %d,%d", summary, g.x, g.y);
    g_assert(strstr(summary, "the middle of the pointer image"));
    ptr = qdict_get_qdict(qdict_get_qdict(rsp, "return"), "pointer");
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "x") - g.x), <=, 1);
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "y") - g.y), <=, 1);
    qobject_unref(rsp);

    g.loss = 0.25;
    for (i = 0; i < ARRAY_SIZE(to); i++) {
        fake_move_opts(&g, to[i][0], to[i][1], ", 'motion': 'natural'", 6,
                       NULL);
    }
    screen_free(&g.s);
}

/*
 * A guest that lost nothing for a while starts to lose a quarter of
 * each move in its right half, as X does over a busy window: a natural
 * move there must still look, and land
 */
static void test_pointer_gate(void)
{
    FakeGuest g;

    fake_init(&g, 1, 0);
    fake_move(&g, 120, 110, 0, NULL);
    fake_move_opts(&g, 250, 300, ", 'motion': 'natural'", 4, NULL);
    fake_move_opts(&g, 100, 200, ", 'motion': 'natural'", 4, NULL);
    fake_move_opts(&g, 200, 120, ", 'motion': 'natural'", 4, NULL);
    g.loss = 0.25;
    fake_move_opts(&g, 360, 200, ", 'motion': 'natural'", 6, NULL);
    screen_free(&g.s);
}

/*
 * The first move is a natural one, as when a recording starts on a
 * guest lemu has not moved the pointer of: it calibrates, then glides
 * from the corner, on a screen whose size it knows only from this move.
 */
static void test_pointer_first(void)
{
    FakeGuest g;

    fake_init(&g, 1, 0);
    fake_move_opts(&g, 600, 420, ", 'motion': 'natural'", 6, NULL);
    fake_move_opts(&g, 200, 150, ", 'motion': 'natural'", 6, NULL);
    screen_free(&g.s);
}

/*
 * A button just inside a window's frame, as X draws the pointer: the
 * root window's X, the frame's resize pointer, then the window's arrow.
 * The last look of a natural move there crosses the frame, and sees
 * nothing move: the pointer is another image after the move.  Natural
 * moves on a guest that loses a quarter of each must still land, from
 * what differs from the screen before the move.
 */
static void test_pointer_frame(void)
{
    static const int from[][2] = {
        { 120, 110 }, { 150, 400 }, { 200, 250 }, { 100, 60 },
    };
    FakeGuest g;
    int i;

    fake_init(&g, 1, 0);
    g.frame = true;
    fake_draw(&g, g.x, g.y);
    fake_move(&g, 120, 110, 0, NULL);
    g.loss = 0.25;
    for (i = 0; i < ARRAY_SIZE(from); i++) {
        g.loss = 0;
        fake_move_opts(&g, from[i][0], from[i][1], ", 'motion': 'natural'",
                       6, NULL);
        g.loss = 0.25;
        fake_move_opts(&g, FRAME_X + FRAME_W + 6, 250,
                       ", 'motion': 'natural'", 6, NULL);
    }
    screen_free(&g.s);
}

/*
 * pointer-locate on @g, which draws its pointer at @x, @y: its summary
 * must say @how, and its x and y be within @sx and @sy px
 */
static void fake_locate_at(FakeGuest *g, int x, int y, const char *how,
                           int sx, int sy)
{
    QDict *rsp, *ptr;
    const char *summary;

    fake_draw(g, g->x, g->y);
    fake_move(g, x, y, 0, NULL);
    rsp = fake_run(g, "{'execute': 'pointer-locate'}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("locate: %s; the guest has %d,%d", summary, g->x, g->y);
    g_assert(strstr(summary, how));
    ptr = qdict_get_qdict(qdict_get_qdict(rsp, "return"), "pointer");
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "x") - g->x), <=, sx);
    g_assert_cmpint(abs((int)qdict_get_int(ptr, "y") - g->y), <=, sy);
    qobject_unref(rsp);
}

/*
 * A press-and-hold menu, as X draws one: the row under the pointer is
 * shown inverted.  Held natural moves down its column, on a guest that
 * loses a quarter of each move, must end on the row they aim at, or the
 * wrong item is picked.
 */
static void test_pointer_menu(void)
{
    static const int rows[] = { 9, 2, 17, 22, 6 };
    FakeGuest g;
    QDict *rsp;
    int i;

    fake_init(&g, 1, 0);
    g.menu = true;
    g.menu_row = -1;
    fake_draw(&g, g.x, g.y);
    fake_move(&g, 470, MENU_Y0 + MENU_ROW / 2, 0, NULL);
    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'down'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    g.loss = 0.25;
    for (i = 0; i < ARRAY_SIZE(rows); i++) {
        fake_move_opts(&g, 470 + (i % 2) * 20,
                       MENU_Y0 + rows[i] * MENU_ROW + MENU_ROW / 2,
                       ", 'motion': 'natural'", MENU_ROW / 2 - 2, NULL);
        g_assert_cmpint(g.menu_row, ==, rows[i]);
    }
    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'up'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * X's own menus show X's arrow, which points up and to the right.  A
 * held move onto a row, then along it to open a cascade, as in mwm's
 * root menu, on a guest that loses a quarter of each move, must never
 * leave the row: each time the lit row changes, Motif takes the
 * cascade down.
 */
static void test_pointer_rmenu(void)
{
    static const int rows[] = { 9, 3, 16, 21, 6, 12 };
    FakeGuest g;
    QDict *rsp;
    int i, y;

    fake_init(&g, 1, 0);
    g.menu = true;
    g.rarrow = true;
    g.menu_row = -1;
    fake_draw(&g, g.x, g.y);
    fake_move(&g, 450, MENU_Y0 + MENU_ROW / 2, 0, NULL);
    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'down'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    g.loss = 0.25;
    for (i = 0; i < ARRAY_SIZE(rows); i++) {
        y = MENU_Y0 + rows[i] * MENU_ROW + MENU_ROW / 2;
        fake_move_opts(&g, i % 2 ? 560 : 440, y, ", 'motion': 'natural'",
                       MENU_ROW / 2 - 2, NULL);
        g_assert_cmpint(g.menu_row, ==, rows[i]);
        g.menu_flips = 0;
        fake_move_opts(&g, i % 2 ? 440 : 560, y, ", 'motion': 'natural'",
                       MENU_ROW / 2 - 2, NULL);
        g_assert_cmpint(g.menu_row, ==, rows[i]);
        g_assert_cmpint(g.menu_flips, ==, 0);
    }
    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'up'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * xeyes: its pupils follow the pointer, a few px for each move of it,
 * and a look on the way may take them for it.  Natural moves to its
 * title, 20 px above the eyes, on a guest that loses a quarter of each,
 * from four sides.  lemu learns where things follow the pointer and
 * leaves them out; before that, it missed by up to 15 px.
 */
static void test_pointer_eyes(void)
{
    static const int from[][2] = {
        { 600, 420 }, { 560, 60 }, { 200, 300 }, { 620, 240 },
    };
    FakeGuest g;
    int i;

    fake_init(&g, 1, 0);
    g.eyes = true;
    fake_draw(&g, g.x, g.y);
    for (i = 0; i < ARRAY_SIZE(from); i++) {
        g.loss = 0;
        fake_move_opts(&g, from[i][0], from[i][1], ", 'motion': 'natural'",
                       6, NULL);
        g.loss = 0.25;
        fake_move_opts(&g, EYES_X + 4, EYES_Y - EYE_R - 20,
                       ", 'motion': 'natural'", 6, NULL);
    }
    screen_free(&g.s);
}

/*
 * An arrow that points straight up, as X's resize pointer at the top of
 * a frame whose bar has the frame's colour: its hotspot is its tip, in
 * the middle across
 */
static void test_pointer_side(void)
{
    FakeGuest g;

    fake_init(&g, 1, 0);
    g.side = true;
    fake_locate_at(&g, 300, 200, "points straight up", 1, 1);
    screen_free(&g.s);
}

/*
 * xterm's I-beam with its top cut off by the top of the screen: its
 * bottom is not a bar, and its hotspot is at the top, in the middle
 */
static void test_pointer_edge(void)
{
    FakeGuest g;

    fake_init(&g, 1, 0);
    g.ibeam = true;
    fake_locate_at(&g, 300, 3, "the screen's edge", 1, 3);
    screen_free(&g.s);
}

/*
 * The root window's X just left of a window's frame: a wiggle down and
 * right takes it onto the frame, where X shows the resize pointer, then
 * the window's arrow, so no image moved with the mouse.  pointer-locate
 * must wiggle the other way and find the middle of the X.
 */
static void test_pointer_turn(void)
{
    FakeGuest g;

    fake_init(&g, 1, 0);
    g.frame = true;
    fake_draw(&g, g.x, g.y);
    fake_move(&g, 120, 110, 0, NULL);
    fake_locate_at(&g, FRAME_X - 4, 250, "the middle of the pointer image",
                   1, 1);
    screen_free(&g.s);
}

/*
 * mwm resizing a window (Alt+F8): the outline's corner follows the
 * pointer, so the pointer is part of a change too big to be one, and a
 * label in the middle of the screen shows the size, its text changing
 * in place with every move.  pointer-locate must not take the label for
 * the pointer: it finds the pointer, or says it cannot.
 */
static void test_pointer_label(void)
{
    static const int at[][2] = {
        { 200, 150 }, { 230, 190 }, { 260, 170 }, { 190, 210 },
    };
    FakeGuest g;
    int i;

    fake_init(&g, 1, 0);
    g.resize = true;
    for (i = 0; i < ARRAY_SIZE(at); i++) {
        QDict *rsp, *ret;

        fake_draw(&g, at[i][0], at[i][1]);
        g.fx = g.x;
        g.fy = g.y;
        rsp = fake_run(&g, "{'execute': 'pointer-locate'}");
        ret = qdict_get_qdict(rsp, "return");
        if (ret) {
            QDict *ptr = qdict_get_qdict(ret, "pointer");

            g_test_message("locate: %s at %d,%d; the guest has %d,%d",
                           qdict_get_str(ret, "summary"),
                           (int)qdict_get_int(ptr, "x"),
                           (int)qdict_get_int(ptr, "y"), g.x, g.y);
            g_assert_cmpint(abs((int)qdict_get_int(ptr, "x") - g.x), <=, 3);
            g_assert_cmpint(abs((int)qdict_get_int(ptr, "y") - g.y), <=, 3);
        } else {
            const char *desc = qdict_get_str(qdict_get_qdict(rsp, "error"),
                                             "desc");

            g_test_message("locate: %s; the guest has %d,%d", desc, g.x,
                           g.y);
            g_assert(strstr(desc, "give pointer-locate its x and y"));
        }
        qobject_unref(rsp);
    }
    screen_free(&g.s);
}

/*
 * When the user tells where the pointer is (the guest moved it, and
 * nothing could find it), lemu takes that, and moves from there
 */
static void test_pointer_told(void)
{
    FakeGuest g;
    QDict *rsp, *ptr;
    const char *summary;

    fake_init(&g, 1, 0);
    fake_move(&g, 300, 200, 0, NULL);
    /* the guest moves the pointer by itself */
    fake_draw(&g, 420, 260);
    g.fx = g.x = 420;
    g.fy = g.y = 260;
    rsp = fake_run(&g, "{'execute': 'pointer-locate', 'arguments':"
                   " {'x': 420, 'y': 260}}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("told: %s", summary);
    g_assert(strstr(summary, "as you saw it"));
    ptr = qdict_get_qdict(qdict_get_qdict(rsp, "return"), "pointer");
    g_assert_cmpint(qdict_get_int(ptr, "x"), ==, 420);
    g_assert_cmpint(qdict_get_int(ptr, "y"), ==, 260);
    qobject_unref(rsp);
    fake_move(&g, 500, 300, 1, NULL);

    rsp = fake_run(&g, "{'execute': 'pointer-locate', 'arguments':"
                   " {'x': 420}}");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    rsp = fake_run(&g, "{'execute': 'pointer-locate', 'arguments':"
                   " {'x': 420, 'y': 9999}}");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * A click without x and y after a move by dx, dy goes where the pointer
 * is, even when the guest lost motion: it must not hop to where lemu
 * thought the pointer was
 */
static void test_pointer_here(void)
{
    FakeGuest g;
    QDict *rsp;
    const char *summary;
    int x, y;

    fake_init(&g, 1, 4);
    fake_move(&g, 100, 200, 0, "steps of 1 count");
    g.loss = 0.25;
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'x': 600, 'y': 300}}");
    qobject_unref(rsp);
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'dx': 20, 'dy': 20}}");
    qobject_unref(rsp);
    x = g.x;
    y = g.y;
    g_assert_cmpint(abs(x - 620) + abs(y - 320), >, 8);
    rsp = fake_run(&g, "{'execute': 'mouse-click'}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("click at %d,%d, the guest has %d,%d: %s", x, y, g.x,
                   g.y, summary);
    g_assert(strstr(summary, "left there, as no x and y were given"));
    g_assert_cmpint(abs(g.x - x), <=, 1);
    g_assert_cmpint(abs(g.y - y), <=, 1);
    qobject_unref(rsp);
    screen_free(&g.s);
}

/* A guest that moves the pointer 2 px per count */
static void test_pointer_fast(void)
{
    FakeGuest g;

    fake_init(&g, 2, 0);
    fake_move(&g, 301, 201, 1, "a count moves 2.00 px");
    fake_move(&g, 100, 400, 1, NULL);
    screen_free(&g.s);
}

/* A guest that speeds up moves of 4 counts or more, as X does */
static void test_pointer_accel(void)
{
    FakeGuest g;

    fake_init(&g, 1, 4);
    fake_move(&g, 150, 100, 0, "steps of 1 count, and a count moves 1.00");
    fake_move(&g, 90, 160, 0, NULL);
    screen_free(&g.s);
}

/*
 * A guest that speeds up every step bigger than one count, the more the
 * bigger it is, as Mac OS does: in steps of one count, a move across
 * the screen takes over 1000 steps, and each waits for the guest.  So
 * long moves go most of the way in big steps, and look where they got
 * to.  When the guest's mouse speed changes (Mac OS's Mouse control
 * panel), the first look sees it, and lemu measures again.
 */
static void test_pointer_curve(void)
{
    FakeGuest g;
    QDict *rsp, *ret;
    const char *summary;

    fake_init(&g, 0.4, 0);
    g.curve = true;
    fake_move(&g, 600, 440, 1, "speeds up bigger steps, not steps of 1 count");
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'x': 20, 'y': 30}}");
    ret = qdict_get_qdict(rsp, "return");
    summary = qdict_get_str(ret, "summary");
    g_test_message("to 20,30, the guest has %d,%d in %" PRId64 " steps: %s",
                   g.x, g.y, qdict_get_int(ret, "steps"), summary);
    g_assert(strstr(summary, "went most of the way in steps of 16 counts"));
    g_assert_cmpint(qdict_get_int(ret, "steps"), <, 150);
    g_assert_cmpint(abs(g.x - 20), <=, 1);
    g_assert_cmpint(abs(g.y - 30), <=, 1);
    qobject_unref(rsp);
    fake_click_at(&g, 320, 240, "", NULL);

    g_test_message("the guest's mouse goes twice as fast now");
    g.gain = 0.8;
    fake_move(&g, 470, 140, 1, "so lemu measured again");
    fake_move(&g, 40, 400, 1, NULL);
    screen_free(&g.s);
}

/*
 * Where the pointer cannot be seen, as an I-beam over a text field in a
 * Mac browser, the look after the first big steps of a move finds
 * nothing, so lemu measures again, and that fails too: it must keep the
 * gain it measured before, and moves after must land.
 */
static void test_pointer_keep_gain(void)
{
    FakeGuest g;
    QDict *rsp;
    const char *summary;

    fake_init(&g, 0.4, 0);
    g.curve = true;
    fake_move(&g, 600, 440, 1, "speeds up bigger steps");
    g.hidden = true;
    fake_draw(&g, g.x, g.y);
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'x': 60, 'y': 50}}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("to 60,50 unseen, the guest has %d,%d: %s", g.x, g.y,
                   summary);
    g_assert(strstr(summary, "goes by what lemu measured before, 0.4"));
    g_assert(!strstr(summary, "taken as a pixel"));
    qobject_unref(rsp);
    g.hidden = false;
    fake_draw(&g, g.x, g.y);
    fake_move(&g, 500, 400, 1, NULL);
    fake_click_at(&g, 120, 300, "", NULL);
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'x': 610, 'y': 90}}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("to 610,90, the guest has %d,%d: %s", g.x, g.y, summary);
    g_assert(!strstr(summary, "calibrated") && !strstr(summary, "homed"));
    g_assert_cmpint(abs(g.x - 610), <=, 1);
    g_assert_cmpint(abs(g.y - 90), <=, 1);
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * Down a press-and-hold menu on a guest that speeds up big steps, as
 * Mac OS does: in steps of one count, a held move down a menu took 13
 * to 43 s.  Held moves go most of the way in big steps too, and look
 * sideways along the row where they got to; never to the corner.  A
 * look over a lit row may take the hotspot a few px off, as in
 * test_pointer_menu: the row must be right.
 */
static void test_pointer_held_fast(void)
{
    static const int rows[] = { 21, 3, 16, 22 };
    FakeGuest g;
    QDict *rsp;
    int i;

    fake_init(&g, 0.4, 0);
    g.curve = true;
    fake_move(&g, 470, MENU_Y0 + MENU_ROW / 2, 1, "speeds up bigger steps");
    /* the menu opens as the button goes down */
    g.menu = true;
    g.menu_row = -1;
    fake_draw(&g, g.x, g.y);
    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'down'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    for (i = 0; i < ARRAY_SIZE(rows); i++) {
        int y = MENU_Y0 + rows[i] * MENU_ROW + MENU_ROW / 2;
        g_autofree char *cmd =
            g_strdup_printf("{'execute': 'mouse-move', 'arguments':"
                            " {'x': %d, 'y': %d}}", 470 + (i % 2) * 40, y);
        QDict *ret;

        rsp = fake_run(&g, cmd);
        ret = qdict_get_qdict(rsp, "return");
        g_test_message("held to row %d, the guest has %d,%d in %" PRId64
                       " steps: %s", rows[i], g.x, g.y,
                       qdict_get_int(ret, "steps"),
                       qdict_get_str(ret, "summary"));
        g_assert(strstr(qdict_get_str(ret, "summary"),
                        "went most of the way in steps of"));
        g_assert_cmpint(qdict_get_int(ret, "steps"), <, 150);
        g_assert_cmpint(abs(g.x - (470 + (i % 2) * 40)), <=, MENU_ROW / 2 - 2);
        g_assert_cmpint(abs(g.y - y), <=, MENU_ROW / 2 - 2);
        g_assert_cmpint(g.menu_row, ==, rows[i]);
        qobject_unref(rsp);
    }
    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'up'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * A guest that sped the pointer up while lemu calibrated, as a busy X
 * may: moves after fall short.  A move without a click looks while the
 * gain is unsure: two looks set it right, the third agrees, and then
 * moves land without a look.
 */
static void test_pointer_regain(void)
{
    FakeGuest g;
    QDict *rsp;
    const char *summary;

    fake_init(&g, 1.15, 0);
    fake_move(&g, 100, 80, 1, "a count moves 1.15 px");
    g.gain = 1;
    fake_move(&g, 500, 400, 1, "lost motion; corrected");
    fake_move(&g, 120, 300, 1, "a count moves 1.00 px, not 1.15");
    g_test_message("now it looks no more, nor homes");
    fake_move(&g, 560, 120, 1, NULL);
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'x': 100, 'y': 420}}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("to 100,420, the guest has %d,%d: %s", g.x, g.y, summary);
    g_assert(!strstr(summary, "looked") && !strstr(summary, "homed"));
    g_assert_cmpint(abs(g.x - 100), <=, 1);
    g_assert_cmpint(abs(g.y - 420), <=, 1);
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * When lemu placed the pointer more than 10 s ago, a move looks where
 * it is first, and homes only if the look fails: homing takes 10 s on
 * A/UX.  The guest moved the pointer itself in the meantime.
 */
static void test_pointer_stale(void)
{
    FakeGuest g;

    fake_init(&g, 1, 0);
    fake_move(&g, 100, 80, 1, "a count moves 1.00 px");
    g_test_message("the guest moves the pointer, then 10 s go by");
    g.fx = 300;
    g.fy = 200;
    fake_draw(&g, 300, 200);
    g_usleep(10200 * 1000);
    fake_move(&g, 500, 400, 1, "the guest had moved it");
    fake_move(&g, 120, 300, 1, NULL);
    screen_free(&g.s);
}

/*
 * Keys held for a shift-click or an Option-drag go down before the
 * button and come up after it, in reverse order
 */
static void test_pointer_modifiers(void)
{
    FakeGuest g;
    QDict *rsp;
    uint8_t st;

    fake_init(&g, 1, 0);
    /* scancode translation on, so the keys come as set 1 */
    qtest_outb(g.s.qts, I8042_CMD, 0x60);
    qtest_outb(g.s.qts, I8042_DATA, 0x47);
    g.log = g_string_new(NULL);

    fake_click_at(&g, 200, 150, ", 'modifiers': 'shift'", "with shift");
    g_assert_cmpstr(g.log->str, ==, "k2a D U kaa ");

    g_string_truncate(g.log, 0);
    fake_click_at(&g, 300, 200, ", 'modifiers': 'ctrl-alt', 'count': 2",
                  "double left-click with ctrl-alt");
    g_assert_cmpstr(g.log->str, ==, "k1d k38 D U D U kb8 k9d ");

    g_string_truncate(g.log, 0);
    rsp = fake_run(&g, "{'execute': 'mouse-drag', 'arguments':"
                   " {'from': {'x': 100, 'y': 100}, 'to': {'x': 400,"
                   " 'y': 300}, 'modifiers': 'alt'}}");
    g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "return"),
                                  "summary"), "with alt"));
    qobject_unref(rsp);
    g_assert_cmpstr(g.log->str, ==, "k38 D U kb8 ");

    /* bad modifiers fail before anything is sent */
    rsp = qtest_qmp(g.s.qts, "{'execute': 'mouse-click', 'arguments':"
                    " {'modifiers': 'shift*2'}}");
    g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"),
                    "repeat"));
    qobject_unref(rsp);
    rsp = qtest_qmp(g.s.qts, "{'execute': 'mouse-drag', 'arguments':"
                    " {'from': {'x': 1, 'y': 1}, 'to': {'x': 2, 'y': 2},"
                    " 'modifiers': 'shift-nokey'}}");
    g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"),
                    "unknown key 'nokey'"));
    qobject_unref(rsp);
    st = qtest_inb(g.s.qts, I8042_STATUS);
    g_assert(!(st & I8042_OBF));

    g_string_free(g.log, true);
    screen_free(&g.s);
}

/*
 * GEM waits out the double-click time after a press (up to 450 ms),
 * then takes the pointer's position for it: a drag on a window's size
 * box that moves sooner starts inside the window, and sizes nothing
 */
static void test_pointer_drag_gem(void)
{
    FakeGuest g;
    QDict *rsp;

    fake_init(&g, 1, 0);
    g.dclick_us = 400 * 1000;
    rsp = fake_run(&g, "{'execute': 'mouse-drag', 'arguments':"
                   " {'from': {'x': 100, 'y': 100}, 'to': {'x': 400,"
                   " 'y': 300}}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    g_test_message("the press counts at %d,%d; the drag ends at %d,%d",
                   g.press_x, g.press_y, g.x, g.y);
    g_assert(g.press_taken);
    g_assert_cmpint(abs(g.press_x - 100), <=, 1);
    g_assert_cmpint(abs(g.press_y - 100), <=, 1);
    g_assert_cmpint(abs(g.x - 400), <=, 2);
    g_assert_cmpint(abs(g.y - 300), <=, 2);
    screen_free(&g.s);
}

/*
 * mouse-click at @x, @y, with the arguments @opts too, must leave the
 * pointer exactly there
 */
static void fake_click_opts(FakeGuest *g, int x, int y, const char *opts)
{
    g_autofree char *cmd = g_strdup_printf("{'execute': 'mouse-click',"
                                           " 'arguments': {'x': %d, 'y': %d"
                                           "%s}}", x, y, opts);
    QDict *rsp = fake_run(g, cmd);

    g_assert(qdict_get_qdict(rsp, "return"));
    g_test_message("click at %d,%d, the guest has %d,%d: %s", x, y, g->x,
                   g->y, qdict_get_str(qdict_get_qdict(rsp, "return"),
                                       "summary"));
    g_assert_cmpint(g->x, ==, x);
    g_assert_cmpint(g->y, ==, y);
    qobject_unref(rsp);
}

/*
 * Natural motion, for videos, lands a click as exactly as a direct
 * move, and a mouse-move up to 3 px off, in the open loop on a guest
 * that speeds up moves of 4 counts or more
 */
static void test_pointer_natural(void)
{
    FakeGuest g;
    QDict *rsp;
    int i;

    fake_init(&g, 1, 4);
    fake_move(&g, 150, 100, 0, "steps of 1 count");
    fake_move_opts(&g, 400, 300, ", 'motion': 'natural'", 3, NULL);
    fake_move_opts(&g, 60, 420, ", 'motion': 'natural',"
                   " 'duration-ms': 300", 3, NULL);
    /* every path is another: overshoots, corrections, hesitations */
    for (i = 0; i < 6; i++) {
        fake_click_opts(&g, i & 1 ? 600 : 30, i & 2 ? 20 : 450,
                        ", 'motion': 'natural'");
    }
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments': {'x': 1,"
                   " 'y': 1, 'motion': 'direct', 'duration-ms': 100}}");
    g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"),
                    "duration-ms is for natural motion"));
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * On a guest that does not speed up big steps, natural motion goes
 * about as fast as a hand, up to 16 counts each 8 ms tick, and keeps
 * close to duration-ms.  It must not crawl a count a tick.  Without
 * duration-ms, a long move takes about as long as a hand's.
 */
static void test_pointer_natural_fast(void)
{
    FakeGuest g;
    QDict *rsp, *ret;

    fake_init(&g, 1, 0);
    fake_move(&g, 100, 100, 0, "steps of 16 counts");
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments': {'x': 600,"
                   " 'y': 400, 'motion': 'natural', 'duration-ms': 600}}");
    ret = qdict_get_qdict(rsp, "return");
    g_test_message("580 px in %" PRId64 " moves of up to %" PRId64
                   " counts: %s", qdict_get_int(ret, "steps"),
                   qdict_get_int(ret, "step-px"),
                   qdict_get_str(ret, "summary"));
    g_assert_cmpint(qdict_get_int(ret, "step-px"), ==, 16);
    g_assert_cmpint(qdict_get_int(ret, "steps"), >=, 20);
    g_assert_cmpint(qdict_get_int(ret, "steps"), <=, 200);
    g_assert_cmpint(abs(g.x - 600), <=, 3);
    g_assert_cmpint(abs(g.y - 400), <=, 3);
    qobject_unref(rsp);

    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments': {'x': 60,"
                   " 'y': 80, 'motion': 'natural'}}");
    ret = qdict_get_qdict(rsp, "return");
    g_test_message("640 px back in %" PRId64 " ms, %" PRId64 " moves: %s",
                   qdict_get_int(ret, "elapsed-ms"),
                   qdict_get_int(ret, "steps"),
                   qdict_get_str(ret, "summary"));
    g_assert_cmpint(qdict_get_int(ret, "elapsed-ms"), <=, 1600);
    g_assert_cmpint(abs(g.x - 60), <=, 3);
    g_assert_cmpint(abs(g.y - 80), <=, 3);
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * A guest that turns busy after calibration and then loses most of a
 * big step, as X does once xeyes runs: the looks before clicks find
 * the motion lost and make the step smaller, and the clicks land close
 * (the PS/2 mouse merges some hops into packets the guest cuts)
 */
static void test_pointer_busy(void)
{
    static const int to[][2] = {
        { 560, 400 }, { 120, 300 }, { 600, 250 }, { 300, 100 }, { 80, 420 },
    };
    FakeGuest g;
    QDict *rsp;
    int i, step;

    fake_init(&g, 1, 0);
    fake_move(&g, 100, 100, 0, "steps of 16 counts");
    g.pkt_max = 8;
    for (i = 0; i < ARRAY_SIZE(to); i++) {
        g_autofree char *cmd = g_strdup_printf("{'execute': 'mouse-click',"
                                               " 'arguments': {'x': %d,"
                                               " 'y': %d}}", to[i][0],
                                               to[i][1]);

        rsp = fake_run(&g, cmd);
        g_test_message("click at %d,%d, the guest has %d,%d: %s", to[i][0],
                       to[i][1], g.x, g.y,
                       qdict_get_str(qdict_get_qdict(rsp, "return"),
                                     "summary"));
        g_assert_cmpint(abs(g.x - to[i][0]), <=, 4);
        g_assert_cmpint(abs(g.y - to[i][1]), <=, 4);
        qobject_unref(rsp);
    }
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                   " {'x': 500, 'y': 300}}");
    step = qdict_get_int(qdict_get_qdict(rsp, "return"), "step-px");
    g_test_message("now steps of %d counts; the guest has %d,%d", step,
                   g.x, g.y);
    g_assert_cmpint(step, ==, 8);
    g_assert_cmpint(abs(g.x - 500) + abs(g.y - 300), <=, 60);
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * With a button held, as in a press-and-hold menu, natural moves keep
 * close to the straight line and hardly pass the target, or the menu
 * would close.  Their last 10 px go sideways, along the row, where they
 * look.
 */
static void test_pointer_natural_held(void)
{
    static const int to[][2] = {
        { 500, 200 }, { 520, 330 }, { 140, 330 }, { 140, 60 }, { 600, 60 },
        { 330, 420 },
    };
    FakeGuest g;
    QDict *rsp;
    int i;

    fake_init(&g, 1, 4);
    fake_move(&g, 100, 200, 0, "steps of 1 count");
    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'down'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    for (i = 0; i < ARRAY_SIZE(to); i++) {
        g.track = true;
        g.lx0 = g.fx;
        g.ly0 = g.fy;
        g.lx1 = to[i][0];
        g.ly1 = to[i][1];
        g.off_max = g.past_max = 0;
        fake_move_opts(&g, to[i][0], to[i][1], ", 'motion': 'natural'", 1,
                       NULL);
        g_test_message("off the line by up to %.1f px, past the end by %.1f",
                       g.off_max, g.past_max);
        g_assert_cmpfloat(g.off_max, <=, 8 + 10);
        g_assert_cmpfloat(g.past_max, <=, 15);
    }
    g.track = false;
    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'up'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * Natural moves look where the pointer is on the way, in what moved
 * with the last part of the move, with no wiggle: on the right half the
 * guest loses a quarter of the motion, and the moves still land.  The
 * first leg starts on the left half, where nothing is lost.  With a
 * button held, as in a menu, the part looked at goes sideways, and the
 * held moves land too: else a menu row is missed.
 */
static void test_pointer_look_on_way(void)
{
    static const int to[][2] = {
        { 500, 300 }, { 420, 120 }, { 600, 400 }, { 380, 260 },
    };
    FakeGuest g;
    QDict *rsp;
    int i, looked = 0;

    /* a count is a little less than a px, as on many guests */
    fake_init(&g, 0.99, 0);
    fake_move(&g, 100, 100, 1, "steps of 16 counts");
    g.loss = 0.25;
    for (i = 0; i < ARRAY_SIZE(to); i++) {
        g_autofree char *cmd = g_strdup_printf("{'execute': 'mouse-move',"
                                               " 'arguments': {'x': %d,"
                                               " 'y': %d, 'motion':"
                                               " 'natural'}}", to[i][0],
                                               to[i][1]);
        const char *summary;

        rsp = fake_run(&g, cmd);
        summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
        g_test_message("to %d,%d, the guest has %d,%d: %s", to[i][0],
                       to[i][1], g.x, g.y, summary);
        looked += !!strstr(summary, "looked where the pointer was");
        /*
         * a hover lands up to 3 px off on purpose, and the loss of the
         * rest is guessed from a short part
         */
        g_assert_cmpint(abs(g.x - to[i][0]), <=, 6);
        g_assert_cmpint(abs(g.y - to[i][1]), <=, 6);
        qobject_unref(rsp);
    }
    g_assert_cmpint(looked, >=, 3);

    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'down'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    for (i = 0; i < 2; i++) {
        const char *summary;

        rsp = fake_run(&g, i ? "{'execute': 'mouse-move', 'arguments':"
                       " {'x': 560, 'y': 420, 'motion': 'natural'}}" :
                       "{'execute': 'mouse-move', 'arguments': {'x': 560,"
                       " 'y': 180, 'motion': 'natural'}}");
        summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
        g_test_message("held, the guest has %d,%d: %s", g.x, g.y, summary);
        g_assert(strstr(summary, "looked where the pointer was"));
        g_assert_cmpint(abs(g.x - 560), <=, 6);
        g_assert_cmpint(abs(g.y - (i ? 420 : 180)), <=, 6);
        qobject_unref(rsp);
    }
    rsp = fake_run(&g, "{'execute': 'mouse-button', 'arguments':"
                   " {'action': 'up'}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * An animation on the screen, as ico, changes while a look waits for a
 * still screen: the looks must see it is not the pointer, and still
 * find the pointer as the guest loses motion.  Later looks know it from
 * the first, and wait less.
 */
static void test_pointer_look_anim(void)
{
    static const int to[][2] = {
        { 500, 300 }, { 420, 120 }, { 600, 380 }, { 380, 260 },
        { 560, 160 },
    };
    FakeGuest g;
    int i, looked = 0;

    fake_init(&g, 0.99, 0);
    fake_move(&g, 100, 100, 1, "steps of 16 counts");
    g.anim = true;
    g.loss = 0.25;
    for (i = 0; i < ARRAY_SIZE(to); i++) {
        g_autofree char *cmd = g_strdup_printf("{'execute': 'mouse-move',"
                                               " 'arguments': {'x': %d,"
                                               " 'y': %d, 'motion':"
                                               " 'natural'}}", to[i][0],
                                               to[i][1]);
        QDict *rsp = fake_run(&g, cmd), *ret;
        const char *summary;

        ret = qdict_get_qdict(rsp, "return");
        summary = qdict_get_str(ret, "summary");
        g_test_message("to %d,%d in %" PRId64 " ms, the guest has %d,%d: %s",
                       to[i][0], to[i][1], qdict_get_int(ret, "elapsed-ms"),
                       g.x, g.y, summary);
        looked += !!strstr(summary, "looked where the pointer was");
        g_assert_cmpint(abs(g.x - to[i][0]), <=, 6);
        g_assert_cmpint(abs(g.y - to[i][1]), <=, 6);
        qobject_unref(rsp);
    }
    g_assert_cmpint(looked, >=, 3);
    screen_free(&g.s);
}

/*
 * A click or a key can make the guest busy (a window opens), and a busy
 * guest loses much more motion than it did before.  So the first
 * natural move after one looks, even a short one on a guest that lost
 * nothing so far.
 */
static void test_pointer_look_stirred(void)
{
    FakeGuest g;
    QDict *rsp;
    const char *summary;

    fake_init(&g, 0.99, 0);
    fake_move(&g, 380, 100, 1, "steps of 16 counts");
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments': {'x': 480,"
                   " 'y': 100, 'motion': 'natural'}}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("quiet, the guest has %d,%d: %s", g.x, g.y, summary);
    g_assert(!strstr(summary, "looked where the pointer was"));
    qobject_unref(rsp);

    rsp = fake_run(&g, "{'execute': 'key', 'arguments':"
                   " {'keys': ['shift']}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);
    g.loss = 0.3;               /* on the right half */
    rsp = fake_run(&g, "{'execute': 'mouse-move', 'arguments': {'x': 480,"
                   " 'y': 220, 'motion': 'natural'}}");
    summary = qdict_get_str(qdict_get_qdict(rsp, "return"), "summary");
    g_test_message("after a key, the guest has %d,%d: %s", g.x, g.y,
                   summary);
    g_assert(strstr(summary, "looked where the pointer was"));
    g_assert_cmpint(abs(g.x - 480), <=, 6);
    g_assert_cmpint(abs(g.y - 220), <=, 6);
    qobject_unref(rsp);
    screen_free(&g.s);
}

/*
 * And in the closed loop, where it learns how far the guest moves
 * steps of each size, through the cursor images of the windows
 */
static void test_pointer_natural_hw(void)
{
    FakeGuest g;
    int i;

    fake_init_hw(&g, 1, 4);
    fake_move(&g, 100, 300, 0, "homed first");
    fake_move_opts(&g, 500, 200, ", 'motion': 'natural'", 3, NULL);
    fake_move_opts(&g, 330, 400, ", 'motion': 'natural'", 3, NULL);
    fake_move_opts(&g, 20, 10, ", 'motion': 'natural'", 3, NULL);
    fake_move_opts(&g, 600, 450, ", 'motion': 'natural',"
                   " 'duration-ms': 400", 3, NULL);
    for (i = 0; i < 4; i++) {
        fake_click_opts(&g, i & 1 ? 610 : 25, i & 2 ? 15 : 460,
                        ", 'motion': 'natural'");
    }
    screen_free(&g.s);
}

/*
 * The closed loop on a hardware cursor whose image, and so hotspot,
 * changes with the window under the pointer.  Homing measures the
 * hotspot of the text cursor in the bottom-right corner; the arrow's
 * must be measured on the way into the left half, or every click
 * there lands 15 px off.  Moves that cross the border must not stop
 * at its resize cursor; a move onto the border measures that one.  At
 * the scrollbar on the right edge the guest stops the pointer short,
 * so a step there must not be used to measure its cursor.
 */
static void test_pointer_hw_cursor(void)
{
    FakeGuest g;

    fake_init_hw(&g, 1, 4);
    fake_move(&g, 100, 300, 0, "homed first");
    fake_move(&g, 500, 200, 0, NULL);
    fake_move(&g, 330, 400, 0, NULL);
    fake_move(&g, 300, 90, 0, NULL);
    fake_move(&g, 20, 10, 0, NULL);
    fake_move(&g, 319, 250, 0, NULL);
    fake_move(&g, 600, 450, 0, NULL);
    fake_move(&g, 311, 250, 0, NULL);
    fake_move(&g, 636, 100, 0, NULL);
    fake_move(&g, 400, 120, 0, NULL);
    fake_move(&g, 634, 60, 0, NULL);
    screen_free(&g.s);
}

/*
 * A guest whose count moves the pointer 2 px, as on a screen that shows
 * its pixels doubled: a target between two places the pointer can take
 * is reached as near as a count goes, in a few steps, not in hundreds
 * that go to and fro around it
 */
static void fake_move_steps(FakeGuest *g, int x, int y, int max_steps)
{
    g_autofree char *cmd = g_strdup_printf("{'execute': 'mouse-move',"
                                           " 'arguments': {'x': %d,"
                                           " 'y': %d}}", x, y);
    QDict *rsp = fake_run(g, cmd);
    QDict *ret = qdict_get_qdict(rsp, "return");

    g_assert(ret);
    g_test_message("to %d,%d, the guest has %d,%d: %s, %" PRId64 " steps",
                   x, y, g->x, g->y, qdict_get_str(ret, "summary"),
                   qdict_get_int(ret, "steps"));
    g_assert(strstr(qdict_get_str(ret, "summary"), "closed-loop"));
    g_assert_cmpint(abs(g->x - x), <=, 1);
    g_assert_cmpint(abs(g->y - y), <=, 1);
    g_assert_cmpint(qdict_get_int(ret, "steps"), <=, max_steps);
    qobject_unref(rsp);
}

static void test_pointer_hw_cursor_coarse(void)
{
    FakeGuest g;

    fake_init_hw(&g, 2, 0);
    fake_move(&g, 100, 300, 1, "homed first");
    fake_move_steps(&g, 301, 251, 30);
    fake_move_steps(&g, 300, 250, 30);
    fake_move_steps(&g, 300, 250, 10);
    fake_move_steps(&g, 41, 120, 30);
    screen_free(&g.s);
}

/*
 * A guest that hides its hardware cursor for a moment, as GEM does while
 * it draws under it: a move waits for it to show again and stays in the
 * closed loop, instead of falling back to the open loop
 */
static void test_pointer_hw_cursor_hidden(void)
{
    FakeGuest g;

    fake_init_hw(&g, 1, 4);
    fake_move(&g, 100, 300, 0, "closed-loop");
    qpci_io_writel(g.s.dev, g.mmio, ATI_CRTC_GEN_CNTL,
                   ATI_CRTC_ON & ~ATI_CRTC_CUR_EN);
    g.show_at = g_get_monotonic_time() + 100 * 1000;
    fake_move(&g, 200, 120, 0, "closed-loop");
    g_assert_cmpint(g.show_at, ==, 0);
    screen_free(&g.s);
}

/*
 * A guest that keeps the whole cursor image on the screen at the bottom,
 * as Solaris's m64 driver does: in the bottom-right corner the image's
 * last row is on the edge, whatever the hotspot, so homing must measure
 * the hotspot in the top-left corner.  First with one image everywhere,
 * then with the text cursor in the bottom-right corner and the arrow in
 * the top-left one.  Targets stay above the rows where the image stops.
 */
static void test_pointer_hw_cursor_clamped(void)
{
    FakeGuest g;

    fake_init_hw(&g, 1, 4);
    g.clamp = g.one_image = true;
    fake_move(&g, 100, 300, 0, "homed first");
    fake_move(&g, 500, 200, 0, NULL);
    fake_move(&g, 20, 10, 0, NULL);
    fake_move(&g, 600, 410, 0, NULL);
    screen_free(&g.s);

    fake_init_hw(&g, 1, 4);
    g.clamp = true;
    fake_move(&g, 100, 300, 0, "homed first");
    fake_move(&g, 500, 200, 0, NULL);
    fake_move(&g, 20, 10, 0, NULL);
    fake_move(&g, 600, 400, 0, NULL);
    fake_move(&g, 330, 400, 0, NULL);
    screen_free(&g.s);
}

/* Serial */

#define COM1            0x3f8
#define UART_LSR        5
#define UART_LSR_DR     0x01

static QTestState *serial_init(void)
{
    return qtest_init("-machine pc -display none -serial null");
}

static void uart_puts(QTestState *qts, const char *s)
{
    for (; *s; s++) {
        qtest_outb(qts, COM1, *s);
    }
}

/* The guest's tty does not echo, as after stty -echo */
static bool uart_noecho;

/* Read a line typed into COM1, echoing it as a terminal does */
static char *uart_gets(QTestState *qts)
{
    GString *line = g_string_new(NULL);
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    char c;

    for (;;) {
        if (!(qtest_inb(qts, COM1 + UART_LSR) & UART_LSR_DR)) {
            g_assert_cmpint(g_get_monotonic_time(), <, deadline);
            g_usleep(1000);
            continue;
        }
        c = qtest_inb(qts, COM1);
        if (c == '\r') {
            if (!uart_noecho) {
                uart_puts(qts, "\r\n");
            }
            return g_string_free(line, false);
        }
        if (!uart_noecho) {
            qtest_outb(qts, COM1, c);
        }
        g_string_append_c(line, c);
    }
}

/*
 * Be the shell for one serial-run: echo the line it types, then print
 * @answer, in which each @mark stands for the start of the end marker.
 * Returns the line.
 */
static char *shell_answer_mark(QTestState *qts, const char *answer,
                               char mark)
{
    char *line = uart_gets(qts);
    const char *m = g_strrstr(line, "echo __lemu");
    g_autoptr(GString) out = g_string_new(NULL);
    g_autofree char *marker = NULL;
    const char *p;

    if (m) {
        m += strlen("echo ");
        marker = g_strndup(m, strchr(m, '$') - m);
    }
    for (p = answer; *p; p++) {
        if (*p == mark) {
            g_assert(marker);
            g_string_append(out, marker);
        } else {
            g_string_append_c(out, *p);
        }
    }
    uart_puts(qts, out->str);
    return line;
}

/* The same, with "@" for the end marker */
static char *shell_answer(QTestState *qts, const char *answer)
{
    return shell_answer_mark(qts, answer, '@');
}

/* serial-run with @args, the shell answering @answer; the line to @line */
static QDict *run(QTestState *qts, const char *args, const char *answer,
                  char **line)
{
    QDict *rsp;
    char *typed;

    qtest_qmp_send(qts, "{'execute': 'serial-run', 'arguments': %p}",
                   qobject_from_json(args, &error_abort));
    typed = shell_answer(qts, answer);
    if (line) {
        *line = typed;
    } else {
        g_free(typed);
    }
    rsp = wait_reply(qts);
    g_assert(qdict_haskey(rsp, "return"));
    return rsp;
}

/* vm-window says so when the VM has no window on the host */
static void test_vm_window(void)
{
    QTestState *qts = qtest_init("-machine pc -display none");
    QDict *rsp;
    int raise;

    for (raise = 0; raise < 2; raise++) {
        rsp = qtest_qmp(qts, "{'execute': 'vm-window', 'arguments':"
                        " {'raise': %i}}", raise);
        g_assert(qdict_haskey(rsp, "error"));
        g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"),
                        "has no window on this host"));
        qobject_unref(rsp);
    }
    qtest_quit(qts);
}

/* vm-stats measures for the time asked, at least 100 ms, every vCPU */
static void test_vm_stats(void)
{
    QTestState *qts = qtest_init("-machine pc -display none -smp 2");
    QDict *rsp, *ret;

    rsp = qtest_qmp(qts, "{'execute': 'vm-stats', 'arguments':"
                    " {'interval-ms': 300}}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    g_assert_cmpint(qdict_get_int(ret, "interval-ms"), >=, 300);
    g_assert_cmpint(qdict_get_int(ret, "interval-ms"), <, 5000);
    g_assert_cmpfloat(qdict_get_double(ret, "cpu-percent"), >=, 0);
    g_assert_cmpint(qdict_get_int(ret, "paused-percent"), ==, 0);
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "vcpus")), ==, 2);
    g_assert(strstr(qdict_get_str(ret, "summary"), "host CPU"));
    qobject_unref(rsp);

    /* a paused VM runs no CPU */
    qtest_qmp_assert_success(qts, "{'execute': 'stop'}");
    rsp = qtest_qmp(qts, "{'execute': 'vm-stats', 'arguments':"
                    " {'interval-ms': 1}}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    g_assert_cmpint(qdict_get_int(ret, "interval-ms"), >=, 100);
    g_assert_cmpint(qdict_get_int(ret, "paused-percent"), ==, 100);
    g_assert(strstr(qdict_get_str(ret, "summary"), "paused"));
    qobject_unref(rsp);
    qtest_quit(qts);
}

/* serial-expect waits for text, and its cursor moves past the match */
static void test_serial_expect(void)
{
    QTestState *qts = serial_init();
    QDict *rsp, *ret;

    uart_puts(qts, "boot...\r\nlogin: ");
    rsp = qtest_qmp(qts, "{'execute': 'serial-expect', 'arguments':"
                    " {'pattern': '(?i)LOGIN: $', 'timeout-ms': 5000}}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    g_assert(qdict_get_bool(ret, "matched"));
    g_assert_cmpstr(qdict_get_str(ret, "match"), ==, "login: ");
    g_assert_cmpint(qdict_get_int(ret, "cursor"), ==, 16);
    qobject_unref(rsp);

    rsp = qtest_qmp(qts, "{'execute': 'serial-expect', 'arguments':"
                    " {'pattern': 'login', 'timeout-ms': 200}}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    g_assert(!qdict_get_bool(ret, "matched"));
    qobject_unref(rsp);

    /*
     * A failed serial-expect leaves the cursor before the prompt, but the
     * answer typed after it moves the cursor: the next serial-expect
     * waits for the next prompt, not the old one.
     */
    uart_puts(qts, "Erase? [y/n]: ");
    rsp = qtest_qmp(qts, "{'execute': 'serial-expect', 'arguments':"
                    " {'pattern': 'Password:', 'timeout-ms': 200}}");
    g_assert(!qdict_get_bool(qdict_get_qdict(rsp, "return"), "matched"));
    qobject_unref(rsp);
    qtest_qmp_assert_success(qts, "{'execute': 'serial-write', 'arguments':"
                             " {'text': 'n'}}");
    g_assert_cmpint(qtest_inb(qts, COM1), ==, 'n');
    uart_puts(qts, "n\r\nKeep? [y/n]: ");
    rsp = qtest_qmp(qts, "{'execute': 'serial-expect', 'arguments':"
                    " {'pattern': '[A-Za-z]+\\\\? \\\\[y/n\\\\]',"
                    " 'timeout-ms': 5000}}");
    ret = qdict_get_qdict(rsp, "return");
    g_assert(qdict_get_bool(ret, "matched"));
    g_assert_cmpstr(qdict_get_str(ret, "match"), ==, "Keep? [y/n]");
    qobject_unref(rsp);
    qtest_quit(qts);
}

/* a serial-expect with @args, which must end within @min_ms to @max_ms */
static QDict *expect_timed(QTestState *qts, const char *args, int min_ms,
                           int max_ms)
{
    QObject *a = qobject_from_json(args, &error_abort);
    int64_t t0 = g_get_monotonic_time();
    QDict *rsp = qtest_qmp(qts, "{'execute': 'serial-expect',"
                           " 'arguments': %p}", a);
    int64_t ms = (g_get_monotonic_time() - t0) / 1000;

    g_test_message("%s: %d ms", args, (int)ms);
    g_assert(qdict_haskey(rsp, "return"));
    g_assert_cmpint(ms, >=, min_ms);
    g_assert_cmpint(ms, <, max_ms);
    return rsp;
}

/* serial-expect with quiet-ms waits for the end of a redraw */
static void test_serial_expect_quiet(void)
{
    QTestState *qts = serial_init();
    QDict *rsp, *ret;
    int64_t t0;
    int i;

    /* the output stopped before the call; the cursor moves past it all */
    uart_puts(qts, "screen one");
    rsp = expect_timed(qts, "{'quiet-ms': 300, 'timeout-ms': 20000}",
                       300, 10000);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(qdict_get_bool(ret, "matched"));
    g_assert(qdict_get_bool(ret, "quiet"));
    g_assert(!qdict_haskey(ret, "match"));
    g_assert_cmpint(qdict_get_int(ret, "cursor"), ==, 10);
    g_assert(strstr(qdict_get_str(ret, "summary"), "screen one"));
    qobject_unref(rsp);

    /* nothing new: quiet needs some output first */
    rsp = expect_timed(qts, "{'quiet-ms': 100, 'timeout-ms': 600}",
                       600, 10000);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(!qdict_get_bool(ret, "matched"));
    g_assert(!qdict_haskey(ret, "quiet"));
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "no 100 ms of quiet within 600 ms"));
    qobject_unref(rsp);

    /* a pattern that comes first wins */
    uart_puts(qts, "login: ");
    rsp = expect_timed(qts, "{'pattern': 'login: ', 'quiet-ms': 5000}",
                       0, 5000);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(qdict_get_bool(ret, "matched"));
    g_assert(!qdict_haskey(ret, "quiet"));
    g_assert_cmpstr(qdict_get_str(ret, "match"), ==, "login: ");
    qobject_unref(rsp);

    rsp = qtest_qmp(qts, "{'execute': 'serial-expect'}");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    rsp = qtest_qmp(qts, "{'execute': 'serial-expect', 'arguments':"
                    " {'quiet-ms': 0}}");
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);

    /* a redraw in pieces, with gaps shorter than quiet-ms, comes whole */
    qtest_qmp_send(qts, "{'execute': 'serial-expect', 'arguments':"
                   " {'pattern': 'never', 'quiet-ms': 1000}}");
    for (i = 0; i < 6; i++) {
        g_autofree char *part = g_strdup_printf("\033[%d;1Hpart%d\r\n", i, i);

        g_usleep(200 * 1000);
        uart_puts(qts, part);
    }
    t0 = g_get_monotonic_time();
    rsp = wait_reply(qts);
    g_assert_cmpint(g_get_monotonic_time() - t0, >=, 900 * 1000);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    g_assert(qdict_get_bool(ret, "quiet"));
    g_assert(strstr(qdict_get_str(ret, "summary"), "no match, but quiet"));
    g_assert(strstr(qdict_get_str(ret, "summary"), "part0"));
    g_assert(strstr(qdict_get_str(ret, "summary"), "part5"));
    qobject_unref(rsp);
    qtest_quit(qts);
}

static void test_serial_run(void)
{
    QTestState *qts = serial_init();
    g_autofree char *too_long = g_strnfill(250, 'x');
    QDict *rsp, *ret;
    gint64 t0;
    char *line;

    /* a command that fails: its output without the echo, and its status */
    rsp = run(qts, "{'command': 'ls /nope'}",
              "ls: /nope: No such file\r\n@2__\r\n$ ", &line);
    g_assert(g_str_has_prefix(line, "ls /nope; echo __lemu"));
    g_assert(g_str_has_suffix(line, "_$?__"));
    g_free(line);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(qdict_get_bool(ret, "done"));
    g_assert_cmpint(qdict_get_int(ret, "exit-status"), ==, 2);
    g_assert_cmpint(qdict_get_int(ret, "lines"), ==, 1);
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"),
                              ", 1 line:\nls: /nope: No such file"));
    qobject_unref(rsp);

    /* a progress meter's line shows once, as the terminal shows it */
    rsp = run(qts, "{'command': 'pkg update'}",
              "Fetching 1%\rFetching 50%\rFetching 100%\r\n"
              "Done\r\n@0__\r\n$ ", NULL);
    ret = qdict_get_qdict(rsp, "return");
    g_assert_cmpint(qdict_get_int(ret, "lines"), ==, 2);
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"),
                              ", 2 lines:\nFetching 100%\nDone"));
    qobject_unref(rsp);

    /* one drawn over with backspaces, as pkg does on a console */
    rsp = run(qts, "{'command': 'pkg refresh'}",
              "Refreshing 1 kB\b\b\b\b2 kB\b\b\b\b10 MB\r\n"
              "abc\b\bX\r\n@0__\r\n$ ", NULL);
    ret = qdict_get_qdict(rsp, "return");
    g_assert_cmpint(qdict_get_int(ret, "lines"), ==, 2);
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"),
                              ", 2 lines:\nRefreshing 10 MB\naXc"));
    qobject_unref(rsp);

    /* output with no newline at its end */
    rsp = run(qts, "{'command': 'printf foo'}", "foo@0__\r\n$ ", NULL);
    ret = qdict_get_qdict(rsp, "return");
    g_assert_cmpint(qdict_get_int(ret, "exit-status"), ==, 0);
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"), ":\nfoo"));
    qobject_unref(rsp);

    /* only the last lines */
    rsp = run(qts, "{'command': 'seq 5', 'max-lines': 2, 'tail': true}",
              "1\r\n2\r\n3\r\n4\r\n5\r\n@0__\r\n$ ", NULL);
    ret = qdict_get_qdict(rsp, "return");
    g_assert_cmpint(qdict_get_int(ret, "lines"), ==, 5);
    g_assert(strstr(qdict_get_str(ret, "summary"), ", showing the last 2 "));
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"), ":\n4\n5"));
    qobject_unref(rsp);

    /* csh; after "&" comes no ";" */
    rsp = run(qts, "{'command': 'sleep 9 &', 'shell': 'csh'}",
              "@0__\r\n% ", &line);
    g_assert(g_str_has_prefix(line, "sleep 9 & echo __lemu"));
    g_assert(g_str_has_suffix(line, "_${status}__"));
    g_free(line);
    ret = qdict_get_qdict(rsp, "return");
    g_assert_cmpint(qdict_get_int(ret, "exit-status"), ==, 0);
    g_assert_cmpint(qdict_get_int(ret, "lines"), ==, 0);
    qobject_unref(rsp);

    /* an escaped ";" or "&" at the end stays: it is a word, not an operator */
    rsp = run(qts, "{'command': 'find . -exec ls {} \\\\;'}",
              "@0__\r\n$ ", &line);
    g_assert(g_str_has_prefix(line, "find . -exec ls {} \\; ; echo __lemu"));
    g_free(line);
    qobject_unref(rsp);
    rsp = run(qts, "{'command': 'echo one \\\\&'}", "one &\r\n@0__\r\n$ ",
              &line);
    g_assert(g_str_has_prefix(line, "echo one \\& ; echo __lemu"));
    g_free(line);
    qobject_unref(rsp);
    /* after "\\" the ";" is the operator again */
    rsp = run(qts, "{'command': 'echo a\\\\\\\\;'}", "a\\\r\n@0__\r\n$ ",
              &line);
    g_assert(g_str_has_prefix(line, "echo a\\\\; echo __lemu"));
    g_free(line);
    qobject_unref(rsp);

    /* csh reads "$?__" as "is __ set?"; the agent is told to say csh */
    rsp = run(qts, "{'command': 'true'}", "@0\r\n% ", NULL);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(qdict_get_bool(ret, "done"));
    g_assert(!qdict_haskey(ret, "exit-status"));
    g_assert(strstr(qdict_get_str(ret, "summary"), "use shell \"csh\""));
    qobject_unref(rsp);

    /* not a Unix shell: the prompt ends the output */
    rsp = run(qts, "{'command': 'help', 'shell': 'none', 'prompt': '^ok $'}",
              "one\r\ntwo\r\nok ", &line);
    g_assert_cmpstr(line, ==, "help");
    g_free(line);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(qdict_get_bool(ret, "done"));
    g_assert(!qdict_haskey(ret, "exit-status"));
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"),
                              ", 2 lines:\none\ntwo"));
    qobject_unref(rsp);

    /* after typing by hand, it lets the port go quiet before it types */
    qtest_qmp_assert_success(qts, "{'execute': 'serial-write',"
                             " 'arguments': {'text': 'q'}}");
    g_assert_cmpint(qtest_inb(qts, COM1), ==, 'q');
    t0 = g_get_monotonic_time();
    qtest_qmp_send(qts, "{'execute': 'serial-run', 'arguments':"
                   " {'command': 'true'}}");
    while (!(qtest_inb(qts, COM1 + UART_LSR) & UART_LSR_DR)) {
        g_assert_cmpint(g_get_monotonic_time() - t0, <, 10 * G_USEC_PER_SEC);
        g_usleep(1000);
    }
    g_assert_cmpint(g_get_monotonic_time() - t0, >=, 80 * 1000);
    g_free(shell_answer(qts, "@0__\r\n$ "));
    qobject_unref(wait_reply(qts));

    /*
     * An old sh leaves out the rest of a line after an error in cd: its
     * prompt comes back with no end marker, and that ends the command
     */
    uart_puts(qts, "\r\nhost # ");
    rsp = run(qts, "{'command': 'cd /nope && ls', 'timeout-ms': 20000}",
              "/nope: bad directory\r\nhost # ", NULL);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(qdict_get_bool(ret, "done"));
    g_assert(!qdict_haskey(ret, "exit-status"));
    g_assert(strstr(qdict_get_str(ret, "summary"), "back at the prompt"));
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"),
                              ", 1 line:\n/nope: bad directory"));
    qobject_unref(rsp);

    /* the same prompt in the middle of the output does not end it */
    rsp = run(qts, "{'command': 'cat f'}", "host # \r\nx\r\n@0__\r\nhost # ",
              NULL);
    ret = qdict_get_qdict(rsp, "return");
    g_assert_cmpint(qdict_get_int(ret, "exit-status"), ==, 0);
    g_assert_cmpint(qdict_get_int(ret, "lines"), ==, 2);
    qobject_unref(rsp);

    /*
     * Output that ends with the prompt for a moment goes on: a slow
     * serial line in the middle of a file with "# " comment lines
     */
    {
        g_autofree char *typed = NULL, *marker = NULL, *rest = NULL;
        const char *m;

        qtest_qmp_send(qts, "{'execute': 'serial-run', 'arguments':"
                       " {'command': 'cat g'}}");
        typed = shell_answer(qts, "# a\r\nhost # ");
        g_usleep(300 * 1000);
        m = g_strrstr(typed, "echo __lemu");
        g_assert(m);
        m += strlen("echo ");
        marker = g_strndup(m, strchr(m, '$') - m);
        rest = g_strdup_printf("b\r\n%s0__\r\nhost # ", marker);
        uart_puts(qts, rest);
        rsp = wait_reply(qts);
        ret = qdict_get_qdict(rsp, "return");
        g_assert_cmpint(qdict_get_int(ret, "exit-status"), ==, 0);
        g_assert_cmpint(qdict_get_int(ret, "lines"), ==, 2);
        qobject_unref(rsp);
    }

    /* a command that is still running at the timeout */
    rsp = run(qts, "{'command': 'sleep 99', 'timeout-ms': 300}", "", NULL);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(!qdict_get_bool(ret, "done"));
    g_assert(qdict_haskey(ret, "end-pattern"));
    qobject_unref(rsp);

    /* a line longer than the guest takes is not typed at all */
    rsp = qtest_qmp(qts, "{'execute': 'serial-run', 'arguments':"
                    " {'command': %s}}", too_long);
    g_assert(qdict_haskey(rsp, "error"));
    qobject_unref(rsp);
    g_assert(!(qtest_inb(qts, COM1 + UART_LSR) & UART_LSR_DR));

    qtest_quit(qts);
}

/*
 * A command with '#' or '@': serial-run first types a line that shows
 * what the tty does with them.  Old Unix takes them as the erase and kill
 * keys, and a '\' before one makes it an ordinary character.  In the
 * answers "%" stands for the end marker.
 */
static QDict *run_tty(QTestState *qts, const char *args, const char *probe,
                      const char *answer, char **line)
{
    char *typed;

    qtest_qmp_send(qts, "{'execute': 'serial-run', 'arguments': %p}",
                   qobject_from_json(args, &error_abort));
    typed = shell_answer_mark(qts, probe, '%');
    g_assert(g_str_has_prefix(typed, "echo __lemuk_@echo __lemue_"));
    g_free(typed);
    if (answer) {
        *line = shell_answer_mark(qts, answer, '%');
    }
    return wait_reply(qts);
}

static void test_serial_run_tty(void)
{
    QTestState *qts = serial_init();
    QDict *rsp, *ret;
    char *line;

    /* a modern tty: the command goes as it is */
    rsp = run_tty(qts, "{'command': \"grep -c '^#' f; echo u@h\"}",
                  "__lemuk_@echo __lemue_\\#\\@ echo __lemuf_x#y__\r\n"
                  "%0__\r\n$ ", "3\r\nu@h\r\n%0__\r\n$ ", &line);
    g_assert(g_str_has_prefix(line, "grep -c '^#' f; echo u@h; echo __lemu"));
    g_free(line);
    ret = qdict_get_qdict(rsp, "return");
    g_assert_cmpint(qdict_get_int(ret, "exit-status"), ==, 0);
    g_assert(!strstr(qdict_get_str(ret, "summary"), "the tty takes"));
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"), ":\n3\nu@h"));
    qobject_unref(rsp);

    /* the same after stty -echo: the first line is output, not the echo */
    uart_noecho = true;
    rsp = run_tty(qts, "{'command': \"grep -c '^#' f; echo u@h\"}",
                  "__lemuk_@echo __lemue_\\#\\@ echo __lemuf_x#y__\r\n"
                  "%0__\r\n$ ", "3\r\nu@h\r\n%0__\r\n$ ", &line);
    uart_noecho = false;
    g_assert(g_str_has_prefix(line, "grep -c '^#' f; echo u@h; echo __lemu"));
    g_free(line);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"), ":\n3\nu@h"));
    qobject_unref(rsp);

    /* System V's own keys: a '\' before each, also after the user's '\' */
    rsp = run_tty(qts, "{'command': \"echo u@h 'a\\\\#b'\"}",
                  "__lemue_#@ echo __lemuf_y__\r\n%0__\r\n$ ",
                  "u@h a\\#b\r\n%0__\r\n$ ", &line);
    g_assert(g_str_has_prefix(line, "echo u\\@h 'a\\\\#b'; echo __lemu"));
    g_free(line);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "the tty takes # and @ as its erase and kill keys"));
    qobject_unref(rsp);

    /* only '#' is special: '@' stays as it is */
    rsp = run_tty(qts, "{'command': 'echo a#b c@d'}",
                  "__lemuk_@echo __lemue_#\\@ echo __lemuf_y__\r\n"
                  "%0__\r\n$ ", "a#b c@d\r\n%0__\r\n$ ", &line);
    g_assert(g_str_has_prefix(line, "echo a\\#b c@d; echo __lemu"));
    g_free(line);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(strstr(qdict_get_str(ret, "summary"), "# as its erase key"));
    qobject_unref(rsp);

    /* the '\' does not help: the command is not typed at all */
    rsp = run_tty(qts, "{'command': 'echo a#b'}",
                  "__lemuf_y__\r\n%0__\r\n$ ", NULL, NULL);
    g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"),
                    "stty erase"));
    qobject_unref(rsp);
    g_assert(!(qtest_inb(qts, COM1 + UART_LSR) & UART_LSR_DR));

    /* not a Unix shell: no test line */
    rsp = run(qts, "{'command': 'x #1', 'shell': 'none', 'prompt': '^ok $'}",
              "ok ", &line);
    g_assert_cmpstr(line, ==, "x #1");
    g_free(line);
    qobject_unref(rsp);

    qtest_quit(qts);
}

/*
 * A serial-run cancelled while it types still types the whole line: half
 * a line would be glued to the next command.  The next serial-run waits
 * for its turn, and for the end of the command left running.
 */
static void test_serial_run_cancel(void)
{
    g_autofree char *dir = g_dir_make_tmp("mcp-test-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "mcp.sock", NULL);
    const char *typed = "make world; echo ";
    gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    g_autofree char *answer = NULL;
    char *line, *marker;
    QTestState *qts;
    QDict *rsp, *ret;
    int fd, i;

    qts = qtest_initf("-machine pc -display none -serial null "
                      "-mcp unix:%s,server=on,wait=off", path);
    fd = mcp_connect(path);
    mcp_send(fd, "{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\": "
             "\"initialize\", \"params\": {\"protocolVersion\": "
             "\"2025-11-25\", \"capabilities\": {}, \"clientInfo\": "
             "{\"name\": \"mcp-test\", \"version\": \"1\"}}}");
    g_free(mcp_recv(fd));
    mcp_send(fd, "{\"jsonrpc\": \"2.0\", \"id\": 2, \"method\": "
             "\"tools/call\", \"params\": {\"name\": \"serial-run\", "
             "\"arguments\": {\"command\": \"make world\"}}}");
    mcp_send(fd, "{\"jsonrpc\": \"2.0\", \"method\": "
             "\"notifications/cancelled\", \"params\": {\"requestId\": 2}}");

    /* once it types, start a second call */
    while (!(qtest_inb(qts, COM1 + UART_LSR) & UART_LSR_DR)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
    qtest_qmp_send(qts, "{'execute': 'serial-run', 'arguments':"
                   " {'command': 'true'}}");

    line = uart_gets(qts);
    g_assert(g_str_has_prefix(line, typed));
    g_assert(g_str_has_suffix(line, "_$?__"));
    marker = g_strndup(line + strlen(typed),
                       strlen(line) - strlen(typed) - strlen("$?__"));
    g_free(line);

    /* the second call types nothing while "make world" runs */
    for (i = 0; i < 100; i++) {
        g_assert(!(qtest_inb(qts, COM1 + UART_LSR) & UART_LSR_DR));
        g_usleep(1000);
    }
    answer = g_strdup_printf("%s0__\r\n$ ", marker);
    g_free(marker);
    uart_puts(qts, answer);

    line = shell_answer(qts, "@0__\r\n$ ");
    g_assert(g_str_has_prefix(line, "true; echo __lemu"));
    g_free(line);
    rsp = wait_reply(qts);
    ret = qdict_get_qdict(rsp, "return");
    g_assert(ret);
    g_assert_cmpint(qdict_get_int(ret, "exit-status"), ==, 0);
    g_assert_cmpint(qdict_get_int(ret, "lines"), ==, 0);
    qobject_unref(rsp);

    close(fd);
    qtest_quit(qts);
    unlink(path);
    rmdir(dir);
}

/* A serial-run over MCP on @fd as call @id: @args as JSON */
static void mcp_serial_run(int fd, int id, const char *args)
{
    g_autofree char *msg = g_strdup_printf(
        "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"tools/call\", "
        "\"params\": {\"name\": \"serial-run\", \"arguments\": %s}}",
        id, args);

    mcp_send(fd, msg);
}

/* serial-run's error after @args, with nothing typed */
static void run_error(QTestState *qts, const char *args, const char *want)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'serial-run', 'arguments': %p}",
                           qobject_from_json(args, &error_abort));
    const char *desc;

    g_assert(qdict_haskey(rsp, "error"));
    desc = qdict_get_str(qdict_get_qdict(rsp, "error"), "desc");
    if (!strstr(desc, want)) {
        g_test_message("error: %s", desc);
        g_assert_not_reached();
    }
    qobject_unref(rsp);
    g_assert(!(qtest_inb(qts, COM1 + UART_LSR) & UART_LSR_DR));
}

/*
 * A command that hangs (an NFS mount), and a serial-write after it was
 * typed: the caller took the terminal over, and the shell may have
 * thrown the line away.  A call that still waits for its end gives up
 * its turn to the next serial-run, and after its timeout the next one
 * does not wait for that end either.  Without a serial-write the next
 * one waits, and says what for.  A cancel ends the wait and the turn.
 */
static void test_serial_run_takeover(void)
{
    g_autofree char *dir = g_dir_make_tmp("mcp-test-XXXXXX", NULL);
    g_autofree char *path = g_build_filename(dir, "mcp.sock", NULL);
    QTestState *qts;
    QDict *rsp, *ret;
    char *line;
    gint64 t0;
    int fd;

    qts = qtest_initf("-machine pc -display none -serial null "
                      "-mcp unix:%s,server=on,wait=off", path);
    fd = mcp_connect(path);
    mcp_send(fd, "{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\": "
             "\"initialize\", \"params\": {\"protocolVersion\": "
             "\"2025-11-25\", \"capabilities\": {}, \"clientInfo\": "
             "{\"name\": \"mcp-test\", \"version\": \"1\"}}}");
    g_free(mcp_recv(fd));

    /* the call times out after the serial-write */
    mcp_serial_run(fd, 2, "{\"command\": \"mount h:/a /a\", "
                   "\"timeout-ms\": 1500}");
    line = uart_gets(qts);
    g_assert(g_str_has_prefix(line, "mount h:/a /a; echo __lemu"));
    g_free(line);
    qtest_qmp_assert_success(qts, "{'execute': 'serial-write',"
                             " 'arguments': {'text': '\\\\x7f'}}");
    g_assert_cmpint(qtest_inb(qts, COM1), ==, 0x7f);
    uart_puts(qts, "\r\n# ");
    line = mcp_recv(fd);
    g_assert(strstr(line, "still running after"));
    g_assert(strstr(line, "the next serial-run does not wait for it"));
    g_free(line);
    t0 = g_get_monotonic_time();
    rsp = run(qts, "{'command': 'true'}", "@0__\r\n# ", &line);
    g_assert_cmpint(g_get_monotonic_time() - t0, <, 3 * G_USEC_PER_SEC);
    g_assert(g_str_has_prefix(line, "true; echo __lemu"));
    g_free(line);
    g_assert_cmpint(qdict_get_int(qdict_get_qdict(rsp, "return"),
                                  "exit-status"), ==, 0);
    qobject_unref(rsp);

    /* the call still waits: the next serial-run takes the port over */
    mcp_serial_run(fd, 3, "{\"command\": \"mount h:/b /b\", "
                   "\"timeout-ms\": 60000}");
    g_free(uart_gets(qts));
    qtest_qmp_assert_success(qts, "{'execute': 'serial-write',"
                             " 'arguments': {'text': '\\\\x7f'}}");
    g_assert_cmpint(qtest_inb(qts, COM1), ==, 0x7f);
    uart_puts(qts, "\r\n# ");
    t0 = g_get_monotonic_time();
    rsp = run(qts, "{'command': 'echo hi'}", "hi\r\n@0__\r\n# ", NULL);
    ret = qdict_get_qdict(rsp, "return");
    g_assert_cmpint(qdict_get_int(ret, "exit-status"), ==, 0);
    g_assert(g_str_has_suffix(qdict_get_str(ret, "summary"), ":\nhi"));
    qobject_unref(rsp);
    line = mcp_recv(fd);
    g_assert_cmpint(g_get_monotonic_time() - t0, <, 10 * G_USEC_PER_SEC);
    g_assert(strstr(line, "another serial-run took the port over"));
    g_free(line);

    /* no serial-write: the next waits for its turn, and says what for */
    mcp_serial_run(fd, 4, "{\"command\": \"mount h:/c /c\", "
                   "\"timeout-ms\": 60000}");
    g_free(uart_gets(qts));
    run_error(qts, "{'command': 'true', 'timeout-ms': 300}",
              "another serial-run still waits on serial0 for the end of "
              "the line it typed (pattern \"__lemu");

    /* a cancel ends that wait; the command itself runs on */
    mcp_send(fd, "{\"jsonrpc\": \"2.0\", \"method\": "
             "\"notifications/cancelled\", \"params\": {\"requestId\": 4}}");
    run_error(qts, "{'command': 'true', 'timeout-ms': 1000}",
              "the command that serial-run typed before is still running");
    qtest_qmp_assert_success(qts, "{'execute': 'serial-write',"
                             " 'arguments': {'text': '\\\\x03'}}");
    g_assert_cmpint(qtest_inb(qts, COM1), ==, 0x03);
    uart_puts(qts, "^C\r\n# ");
    rsp = run(qts, "{'command': 'true'}", "@0__\r\n# ", NULL);
    g_assert_cmpint(qdict_get_int(qdict_get_qdict(rsp, "return"),
                                  "exit-status"), ==, 0);
    qobject_unref(rsp);

    close(fd);
    qtest_quit(qts);
    unlink(path);
    rmdir(dir);
}

#define TN_IAC     "\xff"
#define TN_DONT    "\xfe"
#define TN_DO      "\xfd"
#define TN_WONT    "\xfc"
#define TN_WILL    "\xfb"
#define TN_SB      "\xfa"
#define TN_NOP     "\xf1"
#define TN_SE      "\xf0"
#define TN_BINARY  "\x00"
#define TN_ECHO    "\x01"
#define TN_SGA     "\x03"
#define TN_TM      "\x06"
#define TN_TTYPE   "\x18"
#define TN_NAWS    "\x1f"
#define TN_NEWENV  "\x27"

typedef struct TelnetServer {
    int fd;                     /* listens */
    int port;
    GThread *thread;
    char *failed;               /* what went wrong in the thread */
} TelnetServer;

static int telnet_listen(int *port, bool keep)
{
    struct sockaddr_in a = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    socklen_t len = sizeof(a);
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    g_assert(fd >= 0);
    g_assert(!bind(fd, (struct sockaddr *)&a, sizeof(a)));
    g_assert(!getsockname(fd, (struct sockaddr *)&a, &len));
    *port = ntohs(a.sin_port);
    if (!keep) {
        close(fd);              /* a port where nothing listens */
        return -1;
    }
    g_assert(!listen(fd, 1));
    return fd;
}

static void telnet_send(int fd, const char *data, size_t len)
{
    g_assert_cmpint(send(fd, data, len, 0), ==, len);
}

/* Read exactly what the client should send next */
static bool telnet_expect(TelnetServer *ts, int fd, const char *what,
                          const char *want, size_t len)
{
    g_autofree char *buf = g_malloc0(len + 1);
    size_t got = 0;

    while (got < len) {
        ssize_t n = recv(fd, buf + got, len - got, 0);

        if (n <= 0) {
            break;
        }
        got += n;
    }
    if (got != len || memcmp(buf, want, len)) {
        ts->failed = g_strdup_printf("%s: %zu of %zu bytes%s", what, got, len,
                                     got == len ? ", not the ones wanted"
                                                : "");
        return false;
    }
    return true;
}

static int telnet_accept(int lfd)
{
    struct timeval tv = { .tv_sec = 10 };
    int fd = accept(lfd, NULL, NULL);

    g_assert(fd >= 0);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/* String literals, with the NULs in them */
#define TN_SEND(fd, s) telnet_send(fd, s, sizeof(s) - 1)
#define TN_EXPECT(ts, fd, what, s) telnet_expect(ts, fd, what, s, sizeof(s) - 1)

static gpointer telnet_server(gpointer opaque)
{
    TelnetServer *ts = opaque;
    char c;
    int fd = telnet_accept(ts->fd);

    /* what a BSD telnetd asks first, and an option nobody knows */
    TN_SEND(fd, TN_IAC TN_DO TN_TTYPE TN_IAC TN_WILL TN_ECHO
                TN_IAC TN_WILL TN_SGA TN_IAC TN_DO TN_NAWS
                TN_IAC TN_DO TN_NEWENV TN_IAC TN_WILL "\x63");
    if (!TN_EXPECT(ts, fd, "option answers",
                   TN_IAC TN_WILL TN_TTYPE TN_IAC TN_DO TN_ECHO
                   TN_IAC TN_DO TN_SGA TN_IAC TN_WONT TN_NAWS
                   TN_IAC TN_WONT TN_NEWENV TN_IAC TN_DONT "\x63")) {
        goto out;
    }
    /* asked again: no answer, or the two ends could loop */
    TN_SEND(fd, TN_IAC TN_WILL TN_ECHO
                TN_IAC TN_SB TN_TTYPE "\x01" TN_IAC TN_SE);
    if (!TN_EXPECT(ts, fd, "terminal type",
                   TN_IAC TN_SB TN_TTYPE "\x00" "VT100" TN_IAC TN_SE)) {
        goto out;
    }
    /* a CR NUL, a doubled IAC and a NOP in the text */
    TN_SEND(fd, "line1\r\na\r\0b" TN_IAC TN_IAC "c" TN_IAC TN_NOP
                "\r\nlogin: ");
    if (!TN_EXPECT(ts, fd, "a lone CR", "root\r\0") ||
        !TN_EXPECT(ts, fd, "CR LF and IAC", "a\r\nb" TN_IAC TN_IAC) ||
        !TN_EXPECT(ts, fd, "one byte at a time", "x\r\ny\r\0")) {
        goto out;
    }
    TN_SEND(fd, "bye\r\n");
    close(fd);

    /*
     * The second session asks for binary, as QEMU's telnet server does:
     * a CR goes alone.  Then it ends from the client's side.
     */
    fd = telnet_accept(ts->fd);
    TN_SEND(fd, TN_IAC TN_WILL TN_ECHO TN_IAC TN_WILL TN_SGA
                TN_IAC TN_WILL TN_BINARY TN_IAC TN_DO TN_BINARY
                "again\r\nlogin: ");
    if (!TN_EXPECT(ts, fd, "binary answers",
                   TN_IAC TN_DO TN_ECHO TN_IAC TN_DO TN_SGA
                   TN_IAC TN_DO TN_BINARY TN_IAC TN_WILL TN_BINARY) ||
        !TN_EXPECT(ts, fd, "a CR alone", "root\r")) {
        goto out;
    }
    if (recv(fd, &c, 1, 0) != 0) {
        ts->failed = g_strdup("serial-connect close left the session open");
    }
out:
    close(fd);
    return NULL;
}

/* A short greeting: the options QEMU's telnet server asks, then @text */
static bool telnet_greet(TelnetServer *ts, int fd, const char *text)
{
    TN_SEND(fd, TN_IAC TN_WILL TN_ECHO TN_IAC TN_WILL TN_SGA);
    telnet_send(fd, text, strlen(text));
    return TN_EXPECT(ts, fd, "option answers",
                     TN_IAC TN_DO TN_ECHO TN_IAC TN_DO TN_SGA);
}

/* Drop the connection with a reset, as a host that restarted answers */
static void telnet_reset(int fd)
{
    struct linger l = { .l_onoff = 1, .l_linger = 0 };

    setsockopt(fd, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
    close(fd);
}

static gpointer telnet_probe_server(gpointer opaque)
{
    TelnetServer *ts = opaque;
    int fd1, fd2 = -1, fd3 = -1;
    char c;

    fd1 = telnet_accept(ts->fd);
    if (!telnet_greet(ts, fd1, "first\r\nlogin: ")) {
        goto out;
    }
    /* connecting again: a probe, which this server answers */
    if (!TN_EXPECT(ts, fd1, "a probe", TN_IAC TN_DO TN_TM)) {
        goto out;
    }
    TN_SEND(fd1, TN_IAC TN_WILL TN_TM);
    /* new: a second session to the same port */
    fd2 = telnet_accept(ts->fd);
    if (!telnet_greet(ts, fd2, "second\r\n$ ")) {
        goto out;
    }
    /* a probe again, with no answer to the WILL before it: a reset */
    if (!TN_EXPECT(ts, fd1, "a second probe", TN_IAC TN_DO TN_TM)) {
        goto out;
    }
    telnet_reset(fd1);
    fd1 = -1;
    fd3 = telnet_accept(ts->fd);
    if (!telnet_greet(ts, fd3, "back\r\nlogin: ")) {
        goto out;
    }
    /* close ends the first open session, then the other */
    if (recv(fd3, &c, 1, 0) != 0 || recv(fd2, &c, 1, 0) != 0) {
        ts->failed = g_strdup("serial-connect close left a session open");
    }
out:
    if (fd1 >= 0) {
        close(fd1);
    }
    if (fd2 >= 0) {
        close(fd2);
    }
    if (fd3 >= 0) {
        close(fd3);
    }
    return NULL;
}

static QDict *telnet_call(QTestState *qts, const char *cmd, QDict *args,
                          char **error)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': %s, 'arguments': %p}", cmd,
                           args);
    QDict *ret = qdict_get_qdict(rsp, "return");
    QDict *err = qdict_get_qdict(rsp, "error");

    *error = err ? g_strdup(qdict_get_str(err, "desc")) : NULL;
    if (ret) {
        g_test_message("%s: %s", cmd, qdict_get_str(ret, "summary"));
        qobject_ref(ret);
    }
    qobject_unref(rsp);
    return ret;
}

static QDict *telnet_ok(QTestState *qts, const char *cmd, QDict *args)
{
    g_autofree char *err = NULL;
    QDict *ret = telnet_call(qts, cmd, args, &err);

    if (err) {
        g_test_message("%s: %s", cmd, err);
        g_assert_not_reached();
    }
    return ret;
}

static void telnet_error(QTestState *qts, const char *cmd, QDict *args,
                         const char *want)
{
    g_autofree char *err = NULL;

    g_assert(!telnet_call(qts, cmd, args, &err));
    if (!strstr(err, want)) {
        g_test_message("%s: '%s' lacks '%s'", cmd, err, want);
        g_assert_not_reached();
    }
}

static QDict *telnet_args(const char *key, const char *val, const char *key2,
                          const char *val2)
{
    QDict *args = qdict_new();

    qdict_put_str(args, key, val);
    if (key2) {
        qdict_put_str(args, key2, val2);
    }
    return args;
}

static void telnet_summary(QDict *ret, const char *want)
{
    const char *sum = qdict_get_str(ret, "summary");

    if (!strstr(sum, want)) {
        g_test_message("'%s' lacks '%s'", sum, want);
        g_assert_not_reached();
    }
    qobject_unref(ret);
}

/* vm-info's list of serial ports, one per line */
static char *telnet_ports(QTestState *qts)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'vm-info'}");
    QList *list = qdict_get_qlist(qdict_get_qdict(rsp, "return"), "serial");
    GString *s = g_string_new(NULL);
    QListEntry *e;

    QLIST_FOREACH_ENTRY(list, e) {
        g_string_append_printf(s, "%s\n",
                               qstring_get_str(qobject_to(QString,
                                                          e->value)));
    }
    qobject_unref(rsp);
    return g_string_free(s, false);
}

static void test_serial_telnet(void)
{
    TelnetServer ts = { 0 };
    QTestState *qts = qtest_init("-machine none -display none");
    g_autofree char *addr = NULL;
    g_autofree char *gone1 = NULL;
    g_autofree char *gone2 = NULL;
    g_autofree char *ports = NULL;
    g_autofree char *want = NULL;
    QDict *args, *ret;
    gint64 start;
    int port1, port2;

    ts.fd = telnet_listen(&ts.port, true);
    ts.thread = g_thread_new("telnet", telnet_server, &ts);
    addr = g_strdup_printf("%d", ts.port);

    ret = telnet_ok(qts, "serial-connect",
                    telnet_args("address", addr, NULL, NULL));
    g_assert_cmpstr(qdict_get_str(ret, "port"), ==, "telnet0");
    g_assert_cmpint(qdict_get_int(ret, "cursor"), ==, 0);
    telnet_summary(ret, "login: ");
    ret = telnet_ok(qts, "serial-expect",
                    telnet_args("port", "telnet0", "pattern", "login: $"));
    g_assert(qdict_get_bool(ret, "matched"));
    qobject_unref(ret);

    qobject_unref(telnet_ok(qts, "serial-write",
                            telnet_args("port", "telnet0", "text",
                                        "root\\r")));
    qobject_unref(telnet_ok(qts, "serial-write",
                            telnet_args("port", "telnet0", "text",
                                        "a\\r\\nb\\xff")));
    args = telnet_args("port", "telnet0", "text", "x\\r\\ny\\r");
    qdict_put_int(args, "char-delay-ms", 1);
    qobject_unref(telnet_ok(qts, "serial-write", args));

    /* the server says bye and hangs up: the wait ends at once */
    start = g_get_monotonic_time();
    args = telnet_args("port", "telnet0", "pattern", "never");
    qdict_put_int(args, "timeout-ms", 20000);
    ret = telnet_ok(qts, "serial-expect", args);
    g_assert(!qdict_get_bool(ret, "matched"));
    g_assert_cmpint(g_get_monotonic_time() - start, <, 10 * G_USEC_PER_SEC);
    telnet_summary(ret, "closed (the other end closed it)");
    telnet_error(qts, "serial-write",
                 telnet_args("port", "telnet0", "text", "ls\\r"),
                 "the telnet session on telnet0 is closed");

    /* telnet commands taken out, CR NUL made a lone CR, IAC IAC kept */
    args = telnet_args("port", "telnet0", NULL, NULL);
    qdict_put_int(args, "cursor", 0);
    qdict_put_bool(args, "strip-ansi", false);
    ret = telnet_ok(qts, "serial-read", args);
    telnet_summary(ret, "line1\r\na\rb\xef\xbf\xbd" "c\r\nlogin: bye\r\n");

    /* tail: the last bytes the port printed, whatever the cursor is */
    args = telnet_args("port", "telnet0", NULL, NULL);
    qdict_put_int(args, "max-bytes", 5);
    qdict_put_bool(args, "tail", true);
    qdict_put_bool(args, "strip-ansi", false);
    ret = telnet_ok(qts, "serial-read", args);
    telnet_summary(ret, ":\nbye\r\n");
    args = telnet_args("port", "telnet0", NULL, NULL);
    qdict_put_int(args, "cursor", 0);
    qdict_put_bool(args, "tail", true);
    telnet_error(qts, "serial-read", args, "give cursor or tail, not both");

    /* a new session on the same port, in binary, then closed from here */
    ret = telnet_ok(qts, "serial-connect",
                    telnet_args("address", addr, NULL, NULL));
    g_assert_cmpstr(qdict_get_str(ret, "port"), ==, "telnet0");
    telnet_summary(ret, "again");
    qobject_unref(telnet_ok(qts, "serial-write",
                            telnet_args("port", "telnet0", "text",
                                        "root\\r")));
    args = telnet_args("address", addr, NULL, NULL);
    qdict_put_bool(args, "close", true);
    telnet_summary(telnet_ok(qts, "serial-connect", args),
                   "closed the session");
    g_thread_join(ts.thread);
    close(ts.fd);
    if (ts.failed) {
        g_test_message("telnet server: %s", ts.failed);
        g_assert_not_reached();
    }

    /* nothing listens: a hint, and failed ports do not pile up */
    telnet_listen(&port1, false);
    gone1 = g_strdup_printf("127.0.0.1:%d", port1);
    telnet_error(qts, "serial-connect",
                 telnet_args("address", gone1, NULL, NULL), "hostfwd_add");
    telnet_listen(&port2, false);
    gone2 = g_strdup_printf("localhost:%d", port2);
    telnet_error(qts, "serial-connect",
                 telnet_args("address", gone2, NULL, NULL), "cannot connect");
    ports = telnet_ports(qts);
    want = g_strdup_printf("telnet0: telnet to 127.0.0.1:%d, closed "
                           "(serial-connect closed it)\ntelnet1: telnet to "
                           "localhost:%d, closed (", ts.port, port2);
    if (!strstr(ports, want) || strstr(ports, "telnet2")) {
        g_test_message("ports: %s", ports);
        g_assert_not_reached();
    }

    args = telnet_args("address", gone1, NULL, NULL);
    qdict_put_bool(args, "close", true);
    telnet_error(qts, "serial-connect", args, "no telnet session");
    telnet_error(qts, "serial-connect", telnet_args("address", "", NULL, NULL),
                 "is not host:port");
    qtest_quit(qts);
}

static void test_serial_telnet_probe(void)
{
    TelnetServer ts = { 0 };
    QTestState *qts = qtest_init("-machine none -display none");
    g_autofree char *addr = NULL;
    QDict *args, *ret;

    ts.fd = telnet_listen(&ts.port, true);
    ts.thread = g_thread_new("telnet", telnet_probe_server, &ts);
    addr = g_strdup_printf("%d", ts.port);

    ret = telnet_ok(qts, "serial-connect",
                    telnet_args("address", addr, NULL, NULL));
    g_assert_cmpstr(qdict_get_str(ret, "port"), ==, "telnet0");
    telnet_summary(ret, "first");

    /* the server answers the probe: the session stays */
    ret = telnet_ok(qts, "serial-connect",
                    telnet_args("address", addr, NULL, NULL));
    g_assert_cmpstr(qdict_get_str(ret, "port"), ==, "telnet0");
    telnet_summary(ret, "already connected");

    args = telnet_args("address", addr, NULL, NULL);
    qdict_put_bool(args, "new", true);
    ret = telnet_ok(qts, "serial-connect", args);
    g_assert_cmpstr(qdict_get_str(ret, "port"), ==, "telnet1");
    telnet_summary(ret, "second");

    /* the server forgot the first session: a new one takes its place */
    ret = telnet_ok(qts, "serial-connect",
                    telnet_args("address", addr, NULL, NULL));
    g_assert_cmpstr(qdict_get_str(ret, "port"), ==, "telnet0");
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "the old session was dead ("));
    telnet_summary(ret, "back");

    args = telnet_args("address", addr, NULL, NULL);
    qdict_put_bool(args, "close", true);
    telnet_summary(telnet_ok(qts, "serial-connect", args),
                   "telnet0: closed the session");
    args = telnet_args("address", addr, NULL, NULL);
    qdict_put_bool(args, "close", true);
    telnet_summary(telnet_ok(qts, "serial-connect", args),
                   "telnet1: closed the session");
    g_thread_join(ts.thread);
    close(ts.fd);
    if (ts.failed) {
        g_test_message("telnet server: %s", ts.failed);
        g_assert_not_reached();
    }

    args = telnet_args("address", addr, NULL, NULL);
    qdict_put_bool(args, "close", true);
    qdict_put_bool(args, "new", true);
    telnet_error(qts, "serial-connect", args, "not both");
    qtest_quit(qts);
}

/* A VM with an MCP socket of its own, and a client that said hello */
typedef struct StepsVm {
    QTestState *qts;
    char *dir;
    char *path;
    int fd;
} StepsVm;

static void steps_vm_start(StepsVm *v, const char *args)
{
    v->dir = g_dir_make_tmp("mcp-test-XXXXXX", NULL);
    v->path = g_build_filename(v->dir, "mcp.sock", NULL);
    v->qts = qtest_initf("%s -display none -serial null "
                         "-mcp unix:%s,server=on,wait=off", args, v->path);
    v->fd = mcp_connect(v->path);
    mcp_send(v->fd, "{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\": "
             "\"initialize\", \"params\": {\"protocolVersion\": "
             "\"2025-11-25\", \"capabilities\": {}, \"clientInfo\": "
             "{\"name\": \"mcp-test\", \"version\": \"1\"}}}");
    g_free(mcp_recv(v->fd));
}

static void steps_vm_stop(StepsVm *v)
{
    close(v->fd);
    qtest_quit(v->qts);
    unlink(v->path);
    rmdir(v->dir);
    g_free(v->path);
    g_free(v->dir);
}

/* Call @tool with @args (JSON) over MCP; it must not fail */
static void mcp_tool_ok(int fd, int id, const char *tool, const char *args)
{
    g_autofree char *req = g_strdup_printf(
        "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"tools/call\", "
        "\"params\": {\"name\": \"%s\", \"arguments\": %s}}",
        id, tool, args);
    g_autofree char *line = NULL;

    mcp_send(fd, req);
    line = mcp_recv(fd);
    g_test_message("%s: %s", tool, line);
    g_assert(strstr(line, "\"isError\": false"));
}

/*
 * The sidecar of a recording lists every MCP call with when it began
 * and ended, also the record stop that was still running as it was
 * written
 */
static void test_record_calls(void)
{
    g_autofree char *base = NULL;
    g_autofree char *json = NULL;
    g_autofree char *start = NULL;
    g_autofree char *data = NULL;
    g_autofree char *avi = NULL;
    StepsVm v;
    QDict *sc;
    QList *calls;
    QListEntry *e;
    int n = 0;

    steps_vm_start(&v, "-machine pc -vga std");
    base = g_build_filename(v.dir, "take", NULL);
    json = g_strdup_printf("%s.json", base);
    avi = g_strdup_printf("%s.avi", base);
    start = g_strdup_printf("{\"action\": \"start\", \"file\": \"%s\"}",
                            base);
    mcp_tool_ok(v.fd, 2, "record", start);
    mcp_tool_ok(v.fd, 3, "screenshot", "{}");
    mcp_tool_ok(v.fd, 4, "record", "{\"action\": \"stop\"}");
    g_assert(g_file_get_contents(json, &data, NULL, NULL));
    sc = qobject_to(QDict, qobject_from_json(data, &error_abort));
    calls = qdict_get_qlist(sc, "calls");
    QLIST_FOREACH_ENTRY(calls, e) {
        QDict *c = qobject_to(QDict, qlist_entry_obj(e));

        g_assert(qdict_haskey(c, "end-ms"));
        g_assert_cmpint(qdict_get_int(c, "end-ms"), >=,
                        qdict_get_int(c, "at-ms"));
        n++;
    }
    g_assert_cmpint(n, ==, 2);         /* the screenshot and the stop */
    qobject_unref(sc);
    unlink(json);
    unlink(avi);
    steps_vm_stop(&v);
}

static int64_t record_skipped_ms(StepsVm *v)
{
    QDict *rsp = qtest_qmp(v->qts, "{'execute': 'record', 'arguments':"
                           " {'action': 'status'}}");
    QDict *ret = qdict_get_qdict(rsp, "return");
    int64_t ms;

    g_assert(ret);
    ms = qdict_get_try_int(ret, "skipped-ms", 0);
    qobject_unref(rsp);
    return ms;
}

/*
 * Send @tool with @args (JSON) and step the guest's clock by @steps times
 * 50 ms while it runs.  Returns how much the recorder has skipped then.
 */
static int64_t mcp_tool_step(StepsVm *v, int id, const char *tool,
                             const char *args, int steps)
{
    g_autofree char *req = g_strdup_printf(
        "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"tools/call\", "
        "\"params\": {\"name\": \"%s\", \"arguments\": %s}}",
        id, tool, args);
    GPollFD pfd = { .fd = v->fd, .events = G_IO_IN };
    g_autofree char *line = NULL;
    int64_t skipped;
    int i;

    mcp_send(v->fd, req);
    g_usleep(200 * 1000);               /* the call has begun */
    for (i = 0; i < steps; i++) {
        qtest_clock_step(v->qts, 50 * SCALE_MS);
    }
    skipped = record_skipped_ms(v);
    /* the input tools wait by the guest's clock: let the call end */
    while (g_poll(&pfd, 1, 10) == 0) {
        qtest_clock_step(v->qts, 50 * SCALE_MS);
    }
    line = mcp_recv(v->fd);
    g_test_message("%s: %s", tool, line);
    g_assert(strstr(line, "\"isError\": false"));
    return skipped;
}

/*
 * skip-still-ms leaves out the time a call only waits on a still screen,
 * and keeps the time a call acts
 */
static void test_record_skip(void)
{
    g_autofree char *base = NULL;
    g_autofree char *json = NULL;
    g_autofree char *start = NULL;
    g_autofree char *avi = NULL;
    int64_t skipped, before;
    StepsVm v;

    steps_vm_start(&v, "-machine pc -vga std");
    base = g_build_filename(v.dir, "take", NULL);
    json = g_strdup_printf("%s.json", base);
    avi = g_strdup_printf("%s.avi", base);
    start = g_strdup_printf("{\"action\": \"start\", \"file\": \"%s\", "
                            "\"skip-still-ms\": 500}", base);
    mcp_tool_ok(v.fd, 2, "record", start);
    /* 5 s of the guest's time in each wait */
    skipped = mcp_tool_step(&v, 3, "wait-screen", "{\"until\": \"change\", "
                            "\"timeout-ms\": 3000}", 100);
    g_assert_cmpint(skipped, >=, 3000);
    before = skipped;
    skipped = mcp_tool_step(&v, 4, "serial-expect", "{\"pattern\": "
                            "\"never\", \"timeout-ms\": 3000}", 100);
    g_assert_cmpint(skipped - before, >=, 3000);
    /* a key held down is an action: 2 s of it stay in the video */
    before = record_skipped_ms(&v);
    skipped = mcp_tool_step(&v, 5, "key", "{\"keys\": [\"a\"], "
                            "\"hold-ms\": 4000}", 40);
    g_assert_cmpint(skipped - before, <=, 200);
    mcp_tool_ok(v.fd, 6, "record", "{\"action\": \"stop\"}");
    unlink(json);
    unlink(avi);
    steps_vm_stop(&v);
}

/*
 * The record JSON has the pointer's path: [ms, x, y] each time it
 * moved, also in the middle of a move, in time order
 */
static void test_record_pointer(void)
{
    g_autofree char *dir = g_dir_make_tmp("mcp-test-XXXXXX", NULL);
    g_autofree char *cmd = NULL;
    g_autofree char *data = NULL;
    g_autofree char *json = NULL;
    g_autofree char *avi = NULL;
    int64_t last_ms = -1;
    int n = 0, lx = -1, ly = -1, mid = 0, seen = 0, gx0, gy0;
    FakeGuest g;
    QDict *rsp, *sc;
    QList *path;
    QListEntry *e;

    g_assert(dir);
    fake_init(&g, 1, 0);
    fake_move(&g, 100, 80, 0, NULL);
    cmd = g_strdup_printf("{'execute': 'record', 'arguments':"
                          " {'action': 'start', 'file': '%s/take'}}", dir);
    qobject_unref(fake_run(&g, cmd));
    /* direct moves: natural ones would look on the way, and land */
    qobject_unref(fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                           " {'x': 500, 'y': 300, 'motion': 'direct'}}"));
    /*
     * the guest loses motion now: the path lemu thought it took is
     * corrected when the look before the click finds where it went
     */
    g.loss = 0.25;
    qobject_unref(fake_run(&g, "{'execute': 'mouse-move', 'arguments':"
                           " {'x': 600, 'y': 420, 'motion': 'direct'}}"));
    gx0 = g.x;
    gy0 = g.y;
    g_assert_cmpint(abs(gx0 - 600) + abs(gy0 - 420), >, 6);
    qobject_unref(fake_run(&g, "{'execute': 'mouse-click'}"));
    rsp = fake_run(&g, "{'execute': 'record', 'arguments':"
                   " {'action': 'stop'}}");
    json = g_strdup(qdict_get_str(qdict_get_qdict(rsp, "return"),
                                  "sidecar"));
    qobject_unref(rsp);
    g_assert(g_file_get_contents(json, &data, NULL, NULL));
    sc = qobject_to(QDict, qobject_from_json(data, &error_abort));
    g_assert(sc);
    path = qdict_get_qlist(sc, "pointer");
    g_assert(path);
    QLIST_FOREACH_ENTRY(path, e) {
        QList *pt = qobject_to(QList, qlist_entry_obj(e));
        QListEntry *f;
        int64_t v[4];
        int i = 0;

        g_assert(pt && qlist_size(pt) == 4);
        QLIST_FOREACH_ENTRY(pt, f) {
            v[i++] = qnum_get_int(qobject_to(QNum, qlist_entry_obj(f)));
        }
        lx = v[1];
        ly = v[2];
        g_assert_cmpint(v[0], >=, last_ms);
        last_ms = v[0];
        if (lx > 150 && lx < 450 && ly < 300) {
            mid++;              /* on the way, not a jump */
        }
        /* before the look, the path does not go where it did not */
        g_assert(seen || abs(lx - 600) + abs(ly - 420) > 2);
        if (v[3] && !seen++) {
            /* the look found the pointer where it was */
            g_test_message("first seen at %d,%d, the guest had %d,%d",
                           lx, ly, gx0, gy0);
            g_assert_cmpint(abs(lx - gx0), <=, 2);
            g_assert_cmpint(abs(ly - gy0), <=, 2);
        }
        n++;
    }
    g_test_message("%d points, the last %d,%d, the guest's %d,%d", n, lx,
                   ly, g.x, g.y);
    g_assert_cmpint(n, >=, 5);
    g_assert_cmpint(mid, >=, 2);
    g_assert_cmpint(seen, >=, 1);
    g_assert_cmpint(abs(lx - g.x), <=, 1);
    g_assert_cmpint(abs(ly - g.y), <=, 1);
    qobject_unref(sc);
    unlink(json);
    avi = g_strdup_printf("%s/take.avi", dir);
    unlink(avi);
    rmdir(dir);
    screen_free(&g.s);
}

/* Call "steps" with @steps (JSON) over MCP; the text and *@json blocks */
static char *steps_call(int fd, int id, const char *steps, bool *is_error,
                        bool *image, QDict **json)
{
    g_autofree char *req = g_strdup_printf(
        "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"tools/call\", "
        "\"params\": {\"name\": \"steps\", \"arguments\": {\"steps\": %s}}}",
        id, steps);
    g_autofree char *line = NULL;
    QDict *rsp, *result;
    QList *content;
    QListEntry *e;
    char *text = NULL;

    mcp_send(fd, req);
    line = mcp_recv(fd);
    rsp = qobject_to(QDict, qobject_from_json(line, &error_abort));
    g_assert_cmpint(qdict_get_int(rsp, "id"), ==, id);
    result = qdict_get_qdict(rsp, "result");
    *is_error = qdict_get_bool(result, "isError");
    *image = false;
    *json = NULL;
    content = qdict_get_qlist(result, "content");
    QLIST_FOREACH_ENTRY(content, e) {
        QDict *b = qobject_to(QDict, qlist_entry_obj(e));
        const char *type = qdict_get_str(b, "type");

        if (!strcmp(type, "image")) {
            *image = true;
        } else if (!text) {
            text = g_strdup(qdict_get_str(b, "text"));
        } else if (!*json) {
            *json = qobject_to(QDict,
                               qobject_from_json(qdict_get_str(b, "text"),
                                                 &error_abort));
        }
    }
    g_test_message("steps: %s", text);
    qobject_unref(rsp);
    return text;
}

static void steps_has(const char *text, const char *want, bool has)
{
    if (!strstr(text, want) != !has) {
        g_test_message("'%s' %s '%s'", text, has ? "lacks" : "has", want);
        g_assert_not_reached();
    }
}

static bool uart_ready(QTestState *qts)
{
    return qtest_inb(qts, COM1 + UART_LSR) & UART_LSR_DR;
}

/*
 * "steps" runs tools in order in one call and stops at the first that
 * fails or whose wait is not met.  A bad tool name, or a step for
 * another VM, stops it before anything runs.
 */
static void test_steps(void)
{
    g_autofree char *mine = NULL;
    StepsVm v;
    QDict *json;
    bool is_error, image;
    char *text;

    steps_vm_start(&v, "-machine pc -name mine");

    /* the wait that is not met stops it: the hmp step does not run */
    text = steps_call(v.fd, 2, "[{\"tool\": \"vm-info\"}, "
                      "{\"tool\": \"serial-write\", \"args\": "
                      "{\"text\": \"x\", \"vm\": \"mine\"}}, "
                      "{\"tool\": \"serial-expect\", \"args\": "
                      "{\"pattern\": \"never\", \"timeout-ms\": 100}}, "
                      "{\"tool\": \"hmp\", \"args\": "
                      "{\"command\": \"info status\"}}]",
                      &is_error, &image, &json);
    g_assert(!is_error);
    g_assert(g_str_has_prefix(text, "stopped after step 3 of 4: no match, "
                              "so the rest did not run\n1. vm-info: "));
    steps_has(text, "\n2. serial-write: sent 1 bytes", true);
    steps_has(text, "\n3. serial-expect: serial0: no match", true);
    steps_has(text, "4. hmp", false);
    g_assert_cmpint(qdict_get_int(json, "steps-done"), ==, 3);
    g_assert_cmpint(qdict_get_int(json, "steps"), ==, 4);
    g_assert(!qdict_get_bool(qdict_get_qdict(json, "last"), "matched"));
    g_assert(uart_ready(v.qts));
    g_assert_cmpint(qtest_inb(v.qts, COM1), ==, 'x');
    qobject_unref(json);
    g_free(text);

    /* all of them: hmp text, and the screenshot's image */
    text = steps_call(v.fd, 3, "[{\"tool\": \"hmp\", \"args\": "
                      "{\"command\": \"info status\"}}, "
                      "{\"tool\": \"screenshot\"}]",
                      &is_error, &image, &json);
    g_assert(!is_error);
    g_assert(image);
    g_assert(g_str_has_prefix(text, "ran all 2 steps\n1. hmp: VM status: "
                              "running\n2. screenshot: "));
    g_assert_cmpint(qdict_get_int(json, "steps-done"), ==, 2);
    qobject_unref(json);
    g_free(text);

    /* the last step's wait is not met: it says so */
    text = steps_call(v.fd, 4, "[{\"tool\": \"serial-expect\", \"args\": "
                      "{\"pattern\": \"never\", \"timeout-ms\": 100}}]",
                      &is_error, &image, &json);
    g_assert(!is_error);
    g_assert(g_str_has_prefix(text, "step 1 of 1: no match\n"));
    qobject_unref(json);
    g_free(text);

    /* a typo: nothing runs */
    text = steps_call(v.fd, 5, "[{\"tool\": \"serial-write\", \"args\": "
                      "{\"text\": \"y\"}}, {\"tool\": \"kye\"}]",
                      &is_error, &image, &json);
    g_assert(is_error);
    g_assert_cmpstr(text, ==, "step 2: unknown tool 'kye'");
    g_assert(!uart_ready(v.qts));
    g_free(text);

    /* a step that fails stops the rest */
    text = steps_call(v.fd, 6, "[{\"tool\": \"serial-write\", \"args\": "
                      "{\"text\": \"z\"}}, {\"tool\": \"serial-write\"}, "
                      "{\"tool\": \"serial-write\", \"args\": "
                      "{\"text\": \"w\"}}]",
                      &is_error, &image, &json);
    g_assert(is_error);
    g_assert(g_str_has_prefix(text, "step 2 of 3 failed, so the rest did "
                              "not run\n1. serial-write: sent 1 bytes"));
    steps_has(text, "\n2. serial-write failed: Parameter 'text' is missing",
              true);
    g_assert_cmpint(qdict_get_int(json, "steps-done"), ==, 1);
    g_assert(!qdict_haskey(json, "last"));
    g_assert(uart_ready(v.qts));
    g_assert_cmpint(qtest_inb(v.qts, COM1), ==, 'z');
    g_assert(!uart_ready(v.qts));
    qobject_unref(json);
    g_free(text);

    /* a step for another VM: nothing runs; this VM's PID is fine */
    text = steps_call(v.fd, 7, "[{\"tool\": \"serial-write\", \"args\": "
                      "{\"text\": \"p\"}}, {\"tool\": \"serial-write\", "
                      "\"args\": {\"text\": \"q\", \"vm\": \"other\"}}]",
                      &is_error, &image, &json);
    g_assert(is_error);
    steps_has(text, "step 2: its vm is not this VM; all steps run on mine "
              "(pid ", true);
    g_assert(!uart_ready(v.qts));
    g_free(text);
    mine = g_strdup_printf("[{\"tool\": \"serial-write\", \"args\": "
                           "{\"text\": \"p\", \"vm\": %d}}]",
                           (int)qtest_pid(v.qts));
    text = steps_call(v.fd, 8, mine, &is_error, &image, &json);
    g_assert(!is_error);
    g_assert(uart_ready(v.qts));
    g_assert_cmpint(qtest_inb(v.qts, COM1), ==, 'p');
    qobject_unref(json);
    g_free(text);

    text = steps_call(v.fd, 9, "[{\"tool\": \"steps\"}]", &is_error, &image,
                      &json);
    g_assert(is_error);
    steps_has(text, "steps cannot hold steps", true);
    g_free(text);
    text = steps_call(v.fd, 10, "[{\"tool\": \"vm-wait\"}]", &is_error,
                      &image, &json);
    steps_has(text, "the bridge's own tools cannot be steps", true);
    g_free(text);
    text = steps_call(v.fd, 11, "[]", &is_error, &image, &json);
    g_assert(is_error);
    steps_has(text, "at least one step", true);
    g_free(text);
    /* a "then" beside "args" would run the step without its wait */
    text = steps_call(v.fd, 12, "[{\"tool\": \"key\", \"args\": "
                      "{\"keys\": [\"ret\"]}, \"then\": {\"wait\": "
                      "\"text\", \"text\": \"x\"}}]", &is_error, &image,
                      &json);
    g_assert(is_error);
    steps_has(text, "put 'then' in 'args'", true);
    g_free(text);

    steps_vm_stop(&v);
}

/* Write @s at @row, @col of the 80-column VGA text screen, in @attr */
static void text_put(QTestState *qts, int row, int col, const char *s,
                     uint8_t attr)
{
    size_t i, n = strlen(s);
    g_autofree uint8_t *cells = g_new(uint8_t, n * 2);

    for (i = 0; i < n; i++) {
        cells[i * 2] = s[i];
        cells[i * 2 + 1] = attr;
    }
    qtest_memwrite(qts, 0xb8000 + (row * 80 + col) * 2, cells, n * 2);
}

/* A wait-screen reply: where it found its text, or NULL */
static QDict *text_found(QDict *rsp)
{
    QDict *ret = qdict_get_qdict(rsp, "return");
    QDict *wait;

    if (!ret) {
        g_autoptr(GString) json = qobject_to_json(QOBJECT(rsp));

        g_test_message("reply: %s", json->str);
        g_assert_not_reached();
    }
    wait = qdict_get_qdict(ret, "wait");
    g_test_message("wait-screen: %s", qdict_get_str(ret, "summary"));
    g_assert(qdict_get_bool(wait, "matched") ==
             qdict_haskey(wait, "found"));
    return qdict_get_qdict(wait, "found");
}

static void text_found_at(QDict *rsp, int row, int col, const char *line)
{
    QDict *found = text_found(rsp);

    g_assert(found);
    g_assert_cmpint(qdict_get_int(found, "row"), ==, row);
    g_assert_cmpint(qdict_get_int(found, "col"), ==, col);
    g_assert_cmpstr(qdict_get_str(found, "line"), ==, line);
    qobject_unref(rsp);
}

static void text_error(QDict *rsp, const char *want)
{
    const char *desc;

    g_assert(qdict_haskey(rsp, "error"));
    desc = qdict_get_str(qdict_get_qdict(rsp, "error"), "desc");
    if (!strstr(desc, want)) {
        g_test_message("error '%s' lacks '%s'", desc, want);
        g_assert_not_reached();
    }
    qobject_unref(rsp);
}

/*
 * SeaBIOS on a text screen.  The VM starts with -S, and one "steps"
 * call starts it, waits for the boot menu prompt and answers it: that
 * is how an agent catches a prompt that shows only for seconds.  Then a
 * regular expression, a wait that times out, the chosen line of a menu
 * (on blue, which a wrong colour bit once hid), and bad arguments.
 */
static void test_screen_text(void)
{
    StepsVm v;
    QDict *json, *rsp, *found;
    QListEntry *e;
    bool is_error, image, seen = false;
    char *text;

    steps_vm_start(&v, "-accel tcg -machine pc -nodefaults -vga std"
                   " -boot menu=on,splash-time=30000 -S");
    text = steps_call(v.fd, 2, "[{\"tool\": \"vm-power\", \"args\": "
                      "{\"action\": \"resume\"}}, "
                      "{\"tool\": \"wait-screen\", \"args\": "
                      "{\"until\": \"text\", \"text\": \"Press ESC for boot"
                      " menu\", \"timeout-ms\": 60000, "
                      "\"screenshot\": false}}, "
                      "{\"tool\": \"key\", \"args\": {\"keys\": [\"esc\"], "
                      "\"then\": {\"wait\": \"text\", \"text\": \"Select"
                      " boot device\", \"timeout-ms\": 30000}}}]",
                      &is_error, &image, &json);
    g_assert(!is_error);
    g_assert(g_str_has_prefix(text, "ran all 3 steps\n"));
    steps_has(text, "\n2. wait-screen: text \"Press ESC for boot menu\" "
              "found after ", true);
    steps_has(text, "; text \"Select boot device\" found after ", true);
    g_assert_cmpint(qdict_get_int(json, "steps-done"), ==, 3);
    qobject_unref(json);
    g_free(text);

    /* ^ and $ match at the ends of each row, without its trailing spaces */
    rsp = qtest_qmp(v.qts, "{'execute': 'wait-screen', 'arguments':"
                    " {'until': 'text', 'regex': true,"
                    " 'text': '^SeaBIOS [(]version [^)]+[)]$',"
                    " 'timeout-ms': 1000, 'screenshot': false}}");
    found = text_found(rsp);
    g_assert(found);
    g_assert_cmpint(qdict_get_int(found, "row"), ==, 0);
    g_assert_cmpint(qdict_get_int(found, "col"), ==, 0);
    g_assert(g_str_has_prefix(qdict_get_str(found, "line"),
                              "SeaBIOS (version "));
    qobject_unref(rsp);

    /* not there: it says so when the time is up */
    rsp = qtest_qmp(v.qts, "{'execute': 'wait-screen', 'arguments':"
                    " {'until': 'text', 'text': 'No such words',"
                    " 'timeout-ms': 300, 'screenshot': false}}");
    g_assert(!text_found(rsp));
    g_assert(strstr(qdict_get_str(qdict_get_qdict(rsp, "return"),
                                  "summary"),
                    "text \"No such words\" not found within "));
    qobject_unref(rsp);

    /* a key's "then" takes text only with wait "text" */
    text_error(qtest_qmp(v.qts, "{'execute': 'key', 'arguments':"
                         " {'keys': ['shift'], 'then': {'text': 'x'}}}"),
               "go with wait \"text\"");

    /*
     * A menu: the chosen line is a bar of white on blue, with a space
     * at each end; the other line is not highlighted.
     */
    qtest_qmp_assert_success(v.qts, "{'execute': 'stop'}");
    text_put(v.qts, 20, 4, " Chosen line ", 0x1f);
    text_put(v.qts, 21, 4, "Other line", 0x07);
    text_found_at(qtest_qmp(v.qts, "{'execute': 'wait-screen', 'arguments':"
                            " {'until': 'text', 'text': 'line',"
                            " 'highlighted': true, 'timeout-ms': 1000,"
                            " 'screenshot': false}}"),
                  20, 12, "Chosen line");
    text_found_at(qtest_qmp(v.qts, "{'execute': 'wait-screen', 'arguments':"
                            " {'until': 'text', 'text': '^Chosen line$',"
                            " 'regex': true, 'highlighted': true,"
                            " 'timeout-ms': 1000, 'screenshot': false}}"),
                  20, 5, "Chosen line");
    rsp = qtest_qmp(v.qts, "{'execute': 'wait-screen', 'arguments':"
                    " {'until': 'text', 'text': 'Other',"
                    " 'highlighted': true, 'timeout-ms': 300,"
                    " 'screenshot': false}}");
    g_assert(!text_found(rsp));
    qobject_unref(rsp);
    /* without highlighted, any text counts, and line is the whole row */
    text_found_at(qtest_qmp(v.qts, "{'execute': 'wait-screen', 'arguments':"
                            " {'until': 'text', 'text': 'Other line',"
                            " 'timeout-ms': 1000, 'screenshot': false}}"),
                  21, 4, "    Other line");

    /* screen-text lists the chosen line as highlighted, and only it */
    rsp = qtest_qmp(v.qts, "{'execute': 'screen-text'}");
    QLIST_FOREACH_ENTRY(qdict_get_qlist(qdict_get_qdict(rsp, "return"),
                                        "highlights"), e) {
        QDict *hl = qobject_to(QDict, qlist_entry_obj(e));

        g_assert_cmpint(qdict_get_int(hl, "row"), ==, 20);
        g_assert_cmpint(qdict_get_int(hl, "col"), ==, 4);
        g_assert_cmpint(qdict_get_int(hl, "len"), ==, 13);
        g_assert_cmpstr(qdict_get_str(hl, "text"), ==, "Chosen line");
        g_assert(!seen);
        seen = true;
    }
    g_assert(seen);
    qobject_unref(rsp);

    text_error(qtest_qmp(v.qts, "{'execute': 'wait-screen', 'arguments':"
                         " {'until': 'text'}}"), "needs text");
    text_error(qtest_qmp(v.qts, "{'execute': 'wait-screen', 'arguments':"
                         " {'until': 'text', 'text': '(', 'regex': true}}"),
               "not a regular expression");
    text_error(qtest_qmp(v.qts, "{'execute': 'wait-screen', 'arguments':"
                         " {'until': 'stable', 'text': 'x'}}"),
               "go with until \"text\"");

    steps_vm_stop(&v);
}

/* A card without a text mode: the wait says so at once */
static void test_screen_text_none(void)
{
    QTestState *qts = qtest_init("-machine pc -nodefaults"
                                 " -device bochs-display");
    int64_t start = g_get_monotonic_time();

    text_error(qtest_qmp(qts, "{'execute': 'wait-screen', 'arguments':"
                         " {'until': 'text', 'text': 'x'}}"),
               "has no text mode; use wait-screen until change or stable");
    g_assert_cmpint(g_get_monotonic_time() - start, <, 30 * G_USEC_PER_SEC);
    text_error(qtest_qmp(qts, "{'execute': 'screen-text'}"),
               "has no text mode; use screenshot");
    text_error(qtest_qmp(qts, "{'execute': 'type-text', 'arguments':"
                         " {'text': 'ls\\n', 'then': {'wait': 'text',"
                         " 'text': '$'}}}"),
               "nothing was sent: console 0 has no text mode for then.wait"
               " \"text\"; use then.wait \"change-then-stable\"");
    qtest_quit(qts);
}

/*
 * A BIOS of three bytes at the reset vector: inc ax at 0xfffffff0,
 * then jmp short back to it at 0xfffffff1.  Halts everywhere else.
 */
static char *debug_bios(void)
{
    g_autofree uint8_t *rom = g_malloc(64 * KiB);
    char *path = NULL;
    int fd = g_file_open_tmp("mcp-bios-XXXXXX", &path, NULL);

    g_assert(fd >= 0);
    memset(rom, 0xf4, 64 * KiB);
    rom[0xfff0] = 0x40;
    rom[0xfff1] = 0xeb;
    rom[0xfff2] = 0xfd;
    g_assert_cmpint(write(fd, rom, 64 * KiB), ==, 64 * KiB);
    close(fd);
    return path;
}

static QDict *debug_ok(QTestState *qts, const char *cmd, const char *args)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': %s, 'arguments': %p}", cmd,
                           qobject_from_json(args, &error_abort));
    QDict *ret = qdict_get_qdict(rsp, "return");

    if (!ret) {
        g_test_message("%s: %s", cmd,
                       qdict_get_str(qdict_get_qdict(rsp, "error"), "desc"));
    }
    g_assert(ret);
    qobject_ref(ret);
    qobject_unref(rsp);
    return ret;
}

static char *debug_error(QTestState *qts, const char *cmd, const char *args)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': %s, 'arguments': %p}", cmd,
                           qobject_from_json(args, &error_abort));
    QDict *err = qdict_get_qdict(rsp, "error");
    char *desc;

    g_assert(err);
    desc = g_strdup(qdict_get_str(err, "desc"));
    qobject_unref(rsp);
    return desc;
}

/* A register from the summary: "EAX=0000002a" or "RAX=00000000..." */
static uint64_t debug_reg(QDict *ret, const char *name)
{
    const char *summary = qdict_get_str(ret, "summary");
    g_autofree char *key = g_strdup_printf("%s=", name);
    const char *p = strstr(summary, key);

    g_assert(p);
    return g_ascii_strtoull(p + strlen(key), NULL, 16);
}

static void debug_check_error(QTestState *qts, const char *cmd,
                              const char *args, const char *want)
{
    g_autofree char *desc = debug_error(qts, cmd, args);

    if (!strstr(desc, want)) {
        g_test_message("%s: '%s' lacks '%s'", cmd, desc, want);
        g_assert_not_reached();
    }
}

/* debug-step and debug-run walk the loop, from the first instruction */
static void test_debug_run(void)
{
    g_autofree char *bios = debug_bios();
    QTestState *qts;
    QDict *ret;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    ret = debug_ok(qts, "debug-step", "{}");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xfffffff1");
    g_assert_cmpint(qdict_get_int(ret, "steps"), ==, 1);
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(!qdict_get_bool(ret, "running"));
    g_assert_cmpint(debug_reg(ret, "AX") & 0xffff, ==, 1);
    g_assert(strstr(qdict_get_str(ret, "summary"), "inc"));
    qobject_unref(ret);

    /* jmp, inc, jmp, inc */
    ret = debug_ok(qts, "debug-step", "{'count': 4}");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xfffffff1");
    g_assert_cmpint(qdict_get_int(ret, "steps"), ==, 4);
    g_assert_cmpint(debug_reg(ret, "AX") & 0xffff, ==, 3);
    qobject_unref(ret);

    /* the CPU stands at the address: it goes on to the next arrivals */
    ret = debug_ok(qts, "debug-run", "{'address': '0xfffffff1', 'hits': 3,"
                   " 'memory': [{'address': '0x1000', 'words': 2,"
                   " 'physical': true}]}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(!qdict_get_bool(ret, "running"));
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 3);
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xfffffff1");
    g_assert_cmpint(debug_reg(ret, "AX") & 0xffff, ==, 6);
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "Memory at physical 0x1000"));
    qobject_unref(ret);

    /* nothing gets there: the guest goes on */
    ret = debug_ok(qts, "debug-run", "{'address': '0x12345678',"
                   " 'timeout-ms': 200}");
    g_assert(!qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(ret, "running"));
    qobject_unref(ret);
    ret = debug_ok(qts, "query-status", "{}");
    g_assert(qdict_get_bool(ret, "running"));
    qobject_unref(ret);

    /* a running VM stops with the CPU at the address */
    ret = debug_ok(qts, "debug-run", "{'address': '0xfffffff0'}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xfffffff0");
    g_assert_cmpint(qdict_get_int(ret, "cpu"), ==, 0);
    qobject_unref(ret);

    debug_check_error(qts, "debug-run", "{'address': 'fffffff0'}",
                      "not a number");
    debug_check_error(qts, "debug-step", "{'count': 0}", "count");
    debug_check_error(qts, "debug-step", "{'cpu': 5}", "no CPU 5");
    qtest_quit(qts);
    unlink(bios);
}

/*
 * A BIOS whose loop takes a fault that comes back to the instruction,
 * as a TLB miss does.  At f000:0000, after a far jump from the reset
 * vector, so that the IRET comes back to the same address:
 *
 *  0000  xor ax,ax / mov ds,ax           the divide error vector is
 *  0004  mov word [0],001e               f000:001e
 *  000a  mov word [2],f000
 *  0010  mov ss,ax / mov sp,7c00
 *  0015  xor bx,bx                       loop
 *  0017  mov ax,1
 *  001a  div bl                          faults while bl is 0
 *  001c  jmp 0015
 *  001e  inc bx / iret                   the handler: bl = 1, again
 */
#define FAULT_DIV       0xf001a
#define FAULT_HANDLER   0xf001e

/*
 * A 64 KiB BIOS file: @code at f000:0000, a far jump to it at the
 * reset vector, and hlt everywhere else
 */
static char *debug_bios_code(const uint8_t *code, size_t len)
{
    static const uint8_t reset[] = { 0xea, 0x00, 0x00, 0x00, 0xf0 };
    g_autofree uint8_t *rom = g_malloc(64 * KiB);
    char *path = NULL;
    int fd = g_file_open_tmp("mcp-bios-XXXXXX", &path, NULL);

    g_assert(fd >= 0);
    g_assert(len <= 0xfff0);
    memset(rom, 0xf4, 64 * KiB);
    memcpy(rom, code, len);
    memcpy(rom + 0xfff0, reset, sizeof(reset));
    g_assert_cmpint(write(fd, rom, 64 * KiB), ==, 64 * KiB);
    close(fd);
    return path;
}

static char *debug_bios_fault(void)
{
    static const uint8_t code[] = {
        0x31, 0xc0, 0x8e, 0xd8,
        0xc7, 0x06, 0x00, 0x00, 0x1e, 0x00,
        0xc7, 0x06, 0x02, 0x00, 0x00, 0xf0,
        0x8e, 0xd0, 0xbc, 0x00, 0x7c,
        0x31, 0xdb,
        0xb8, 0x01, 0x00,
        0xf6, 0xf3,
        0xeb, 0xf7,
        0x43, 0xcf,
    };

    return debug_bios_code(code, sizeof(code));
}

/*
 * An arrival that comes right after the instruction took an
 * interruption may be the CPU running it again: debug-run says so,
 * and debug-step marks the instruction.  The profile has the
 * physical addresses, which in real mode are the same.
 */
static void test_debug_retry(void)
{
    g_autofree char *bios = debug_bios_fault();
    g_autofree char *at = g_strdup_printf("{'address': '0x%x'}", FAULT_DIV);
    QTestState *qts;
    QDict *ret, *top;
    QList *list;

    /* from the reset, so that the first arrival is with bl = 0 */
    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    /* the first arrival: the div has not run yet */
    ret = debug_ok(qts, "debug-run", at);
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(!qdict_get_try_bool(ret, "retry", false));
    g_assert_cmpint(debug_reg(ret, "BX") & 0xff, ==, 0);
    qobject_unref(ret);

    /* going on, the div faults, and the handler comes back to it */
    ret = debug_ok(qts, "debug-run", at);
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_try_bool(ret, "retry", false));
    g_assert(strstr(qdict_get_str(ret, "summary"), "coming back"));
    g_assert_cmpint(debug_reg(ret, "BX") & 0xff, ==, 1);
    qobject_unref(ret);

    /* now it runs, and the loop gets there anew */
    ret = debug_ok(qts, "debug-run", at);
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(!qdict_get_try_bool(ret, "retry", false));
    g_assert_cmpint(debug_reg(ret, "BX") & 0xff, ==, 0);
    qobject_unref(ret);

    /* a step into the fault says where the CPU went */
    ret = debug_ok(qts, "debug-step", "{}");
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "-> it took an interruption: the CPU went to 0xf001e"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf001e");
    qobject_unref(ret);

    /* and the next run finds it back at the div: that is a retry too */
    ret = debug_ok(qts, "debug-run", at);
    g_assert(qdict_get_try_bool(ret, "retry", false));
    g_assert_cmpint(debug_reg(ret, "BX") & 0xff, ==, 1);
    qobject_unref(ret);

    qobject_unref(debug_ok(qts, "cont", "{}"));
    ret = debug_ok(qts, "debug-profile", "{'interval-ms': 300}");
    list = qdict_get_qlist(ret, "top");
    g_assert(!qlist_empty(list));
    top = qobject_to(QDict, qlist_peek(list));
    g_assert_cmpstr(qdict_get_str(top, "physical"), ==,
                    qdict_get_str(top, "pc"));
    g_assert(qdict_haskey(top, "instruction"));
    qobject_unref(ret);

    qtest_quit(qts);
    unlink(bios);
}

/*
 * A BIOS that puts the address of a string in ESI and 0x7c00 in ESP,
 * then loops at REGS_LOOP.  At f000:0000, after a far jump:
 *
 *  0000  mov esi,000f0040
 *  0006  mov esp,00007c00
 *  000c  jmp 000c
 *  0040  the string
 */
#define REGS_LOOP       0xf000c

static char *debug_bios_regs(void)
{
    static const uint8_t code[] = {
        0x66, 0xbe, 0x40, 0x00, 0x0f, 0x00,
        0x66, 0xbc, 0x00, 0x7c, 0x00, 0x00,
        0xeb, 0xfe,
    };
    static const char str[] = "Hi, \"MCP\"\n\x01";
    uint8_t buf[0x40 + sizeof(str)];

    memset(buf, 0xf4, sizeof(buf));
    memcpy(buf, code, sizeof(code));
    memcpy(buf + 0x40, str, sizeof(str));
    return debug_bios_code(buf, sizeof(buf));
}

static void debug_summary_has(QDict *ret, const char *want)
{
    const char *summary = qdict_get_str(ret, "summary");

    if (!strstr(summary, want)) {
        g_test_message("'%s' lacks '%s'", summary, want);
        g_assert_not_reached();
    }
}

/* Memory at a register plus or minus an offset, and C strings */
static void test_debug_registers(void)
{
    g_autofree char *bios = debug_bios_regs();
    g_autofree char *args = NULL;
    QTestState *qts;
    QDict *ret;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    args = g_strdup_printf("{'address': '0x%x', 'memory': ["
                           " {'address': 'esi', 'string': true},"
                           " {'address': '$ESI+4', 'string': true},"
                           " {'address': 'pc+0x100', 'string': true},"
                           " {'address': 'esp-4', 'words': 1},"
                           " {'address': 'pc', 'words': 1}]}", REGS_LOOP);
    ret = debug_ok(qts, "debug-run", args);
    g_assert(qdict_get_bool(ret, "reached"));
    debug_summary_has(ret, "String at esi = 0xf0040: "
                      "\"Hi, \\\"MCP\\\"\\n\\x01\"\n");
    debug_summary_has(ret, "String at $ESI+4 = 0xf0044: "
                      "\"\\\"MCP\\\"\\n\\x01\"\n");
    debug_summary_has(ret, "String at pc+0x100 = 0xf010c: \"\\xf4\\xf4");
    debug_summary_has(ret, "(no zero byte in the first 256 bytes)");
    debug_summary_has(ret, "Memory at esp-4 = 0x7bfc:\n");
    debug_summary_has(ret, "Memory at pc = 0xf000c:\n000f000c: 0xf4f4feeb");
    qobject_unref(ret);

    /* a base and a register, as for a segment or a space */
    ret = debug_ok(qts, "debug-step", "{'memory': [{'address':"
                   " '0x10 + esi - 0x50', 'words': 1},"
                   " {'address': '0x1000', 'words': 1}]}");
    debug_summary_has(ret, "Memory at 0x10 + esi - 0x50 = 0xf0000:\n"
                      "000f0000: 0x0040be66");
    debug_summary_has(ret, "Memory at 0x1000:\n");
    qobject_unref(ret);

    /* sp is the stack pointer on every CPU, as pc is the pc: esp here */
    ret = debug_ok(qts, "debug-step", "{'memory': ["
                   " {'address': 'sp-4', 'words': 1},"
                   " {'address': 'u32(SP) + 4', 'words': 1}]}");
    debug_summary_has(ret, "Memory at sp-4 = 0x7bfc:\n");
    debug_summary_has(ret, "Memory at u32(SP) + 4 = 0x7c04:\n");
    qobject_unref(ret);

    debug_check_error(qts, "debug-step", "{'memory': [{'address': 'foo'}]}",
                      "'foo' is not a number, a register or a symbol"
                      " (debug-symbols loads them); the registers are pc,"
                      " sp (esp), eax, ecx");
    debug_check_error(qts, "debug-step",
                      "{'memory': [{'address': 'esp+0xzz'}]}",
                      "'0xzz' is not a number");
    debug_check_error(qts, "debug-step",
                      "{'memory': [{'address': 'esp+'}]}",
                      "'' is not a number, a register or a symbol");
    debug_check_error(qts, "debug-step",
                      "{'memory': [{'address': '1+2+3+4+5'}]}",
                      "more than 4 parts");

    /*
     * A pointer in memory, as in a condition: the code's mov esi holds
     * 0xf0040 at 0xf0002
     */
    ret = debug_ok(qts, "debug-step", "{'memory': ["
                   " {'address': 'u32[pc-10]', 'string': true},"
                   " {'address': 'u32[esi-0x3e] + 4', 'string': true},"
                   " {'address': 'u16(esi) * 2', 'words': 1},"
                   " {'address': 'esi / (eax & 0)'}]}");
    debug_summary_has(ret, "String at u32[pc-10] = 0xf0040: "
                      "\"Hi, \\\"MCP\\\"\\n\\x01\"\n");
    debug_summary_has(ret, "String at u32[esi-0x3e] + 4 = 0xf0044: "
                      "\"\\\"MCP\\\"\\n\\x01\"\n");
    debug_summary_has(ret, "Memory at u16(esi) * 2 = 0x80:\n");
    debug_summary_has(ret, "Memory at esi / (eax & 0): it divided by"
                      " zero\n");
    qobject_unref(ret);
    debug_check_error(qts, "debug-step",
                      "{'memory': [{'address': 'u32[esp'}]}",
                      "memory address 'u32[esp': a ']' is missing");
    debug_check_error(qts, "debug-step",
                      "{'memory': [{'address': 'u32[esp] = 1'}]}",
                      "memory address 'u32[esp] = 1': '= 1' does not fit"
                      " there; compare with ==");
    qtest_quit(qts);
    unlink(bios);
}

/*
 * A BIOS that writes a counter to 0x1000 and reads it back, in a loop.
 * At f000:0000, after a far jump:
 *
 *  0000  xor ax,ax / mov ds,ax
 *  0004  mov bx,1000
 *  0007  inc ax                          loop
 *  0008  mov [bx],ax                     WATCH_WRITER
 *  000a  mov cx,[bx]                     WATCH_READER
 *  000c  jmp 0007
 */
#define WATCH_WRITER    0xf0008
#define WATCH_READER    0xf000a

static char *debug_bios_watch(void)
{
    static const uint8_t code[] = {
        0x31, 0xc0, 0x8e, 0xd8,
        0xbb, 0x00, 0x10,
        0x40,
        0x89, 0x07,
        0x8b, 0x0f,
        0xeb, 0xf9,
    };

    return debug_bios_code(code, sizeof(code));
}

static void debug_check_watch(QDict *ret, const char *access, uint64_t pc,
                              uint64_t next)
{
    QDict *watch = qdict_get_qdict(ret, "watch");
    g_autofree char *want_pc = g_strdup_printf("0x%" PRIx64, pc);
    g_autofree char *want_next = g_strdup_printf("0x%" PRIx64, next);

    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(watch);
    g_assert_cmpstr(qdict_get_str(watch, "address"), ==, "0x1000");
    g_assert_cmpstr(qdict_get_str(watch, "access"), ==, access);
    g_assert_cmpstr(qdict_get_str(watch, "pc"), ==, want_pc);
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, want_next);
}

/* debug-run stops after a CPU writes or reads watched memory */
static void test_debug_watch(void)
{
    g_autofree char *bios = debug_bios_watch();
    QTestState *qts;
    QDict *ret;
    int i;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    ret = debug_ok(qts, "debug-run",
                   "{'watch': {'address': '0x1000', 'length': 2}}");
    debug_check_watch(ret, "write", WATCH_WRITER, WATCH_READER);
    debug_summary_has(ret, "CPU 0 wrote to 0x1000; the VM is stopped after"
                      " the instruction that did it:\n0x000f0008:");
    debug_summary_has(ret, "Memory at 0x1000:\n00001000: 0x00000001\n");
    qobject_unref(ret);

    /* the next write, then the read after it */
    ret = debug_ok(qts, "debug-run",
                   "{'watch': {'address': '0x1000', 'length': 2}}");
    debug_check_watch(ret, "write", WATCH_WRITER, WATCH_READER);
    debug_summary_has(ret, "00001000: 0x00000002\n");
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run",
                   "{'watch': {'address': '0x1001', 'access': 'read'}}");
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(ret, "watch"), "access"),
                    ==, "read");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf000c");
    debug_summary_has(ret, "CPU 0 read 0x1001;");
    qobject_unref(ret);

    /* the third write from here; a register needs the VM stopped */
    ret = debug_ok(qts, "debug-run",
                   "{'watch': {'address': 'ebx', 'length': 2}, 'hits': 3}");
    debug_check_watch(ret, "write", WATCH_WRITER, WATCH_READER);
    debug_summary_has(ret, "(access 3)");
    debug_summary_has(ret, "00001000: 0x00000005\n");
    qobject_unref(ret);

    /*
     * A breakpoint and a watch.  The CPU at the address steps past it,
     * and that step reads the watched memory; next time it steps past
     * the jmp, and the write comes first; then the breakpoint does.
     */
    ret = debug_ok(qts, "debug-run", "{'address': '0xf000a',"
                   " 'watch': {'address': '0x1000', 'access': 'access'}}");
    debug_check_watch(ret, "read", WATCH_READER, 0xf000c);
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run", "{'address': '0xf000c',"
                   " 'watch': {'address': '0x1000', 'access': 'access'}}");
    debug_check_watch(ret, "write", WATCH_WRITER, WATCH_READER);
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run", "{'address': '0xf0007',"
                   " 'watch': {'address': '0x1000'}}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(!qdict_haskey(ret, "watch"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf0007");
    qobject_unref(ret);

    /*
     * The time runs out while the guest keeps writing, maybe just as a
     * CPU writes: either way, the reply says whether the VM runs
     */
    for (i = 0; i < 10; i++) {
        bool running;

        ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0x1000'},"
                       " 'hits': 1000000, 'timeout-ms': 20}");
        running = qdict_get_bool(ret, "running");
        qobject_unref(ret);
        g_usleep(50 * 1000);
        ret = debug_ok(qts, "query-status", "{}");
        g_assert_cmpint(qdict_get_bool(ret, "running"), ==, running);
        qobject_unref(ret);
    }

    /* nobody touches 0x2000: the guest goes on */
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0x2000'},"
                   " 'timeout-ms': 200}");
    g_assert(!qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(ret, "running"));
    debug_summary_has(ret, "no CPU wrote to 0x2000, and no device wrote to"
                      " 0x2000 in 0.2 s;");
    qobject_unref(ret);

    debug_check_error(qts, "debug-run", "{'watch': {'address': 'ebx'}}",
                      "needs the VM stopped");
    debug_check_error(qts, "debug-run", "{}", "or more of them");
    debug_check_error(qts, "debug-run",
                      "{'watch': {'address': '0x1000', 'length': 0}}",
                      "watch length must be 1 to 4096");
    qtest_quit(qts);
    unlink(bios);
}

/*
 * A BIOS that counts at DMA_COUNTER as it loops, so a test sees it run,
 * and that starts a fw_cfg DMA transfer itself when the byte at DMA_GO
 * is set.  fw_cfg reads the transfer at DMA_DESC and writes its
 * signature, "QEMU", to DMA_BUF.  At f000:0000, after a far jump:
 *
 *  0000  xor ax,ax / mov ds,ax
 *  0004  inc word [8000]                 loop
 *  0008  cmp byte [8002],0
 *  000d  je 0004
 *  000f  mov byte [8002],0
 *  0014  mov dx,0514 / xor eax,eax
 *  001a  out dx,eax                      the high half of DMA_DESC
 *  001c  mov dx,0518 / mov eax,00900000
 *  0025  out dx,eax                      the low half, big-endian:
 *  0027  jmp 0004                        fw_cfg writes DMA_BUF in it
 */
#define DMA_COUNTER     0x8000
#define DMA_GO          0x8002
#define DMA_DESC        0x9000
#define DMA_BUF         0xa000
#define DMA_PORT        0x514
#define DMA_QEMU        0x554d4551      /* "QEMU", little-endian */

static char *debug_bios_dma(void)
{
    static const uint8_t code[] = {
        0x31, 0xc0, 0x8e, 0xd8,
        0xff, 0x06, 0x00, 0x80,
        0x80, 0x3e, 0x02, 0x80, 0x00,
        0x74, 0xf5,
        0xc6, 0x06, 0x02, 0x80, 0x00,
        0xba, 0x14, 0x05, 0x66, 0x31, 0xc0,
        0x66, 0xef,
        0xba, 0x18, 0x05, 0x66, 0xb8, 0x00, 0x00, 0x90, 0x00,
        0x66, 0xef,
        0xeb, 0xdb,
    };

    return debug_bios_code(code, sizeof(code));
}

/* The transfer at DMA_DESC: select fw_cfg's signature, read 4 bytes */
static void debug_dma_arm(QTestState *qts)
{
    uint8_t desc[16];

    stl_be_p(desc, 0x0a);
    stl_be_p(desc + 4, 4);
    stq_be_p(desc + 8, DMA_BUF);
    qtest_memwrite(qts, DMA_DESC, desc, sizeof(desc));
}

/* fw_cfg does the transfer now, for qtest: from the main loop */
static void debug_dma_start(QTestState *qts)
{
    qtest_outl(qts, DMA_PORT, 0);
    qtest_outl(qts, DMA_PORT + 4, bswap32(DMA_DESC));
}

/* Wait until the guest runs, after a call that starts it was sent */
static void debug_dma_wait_running(QTestState *qts)
{
    uint16_t was = qtest_readw(qts, DMA_COUNTER);
    int i;

    for (i = 0; i < 1000 && qtest_readw(qts, DMA_COUNTER) == was; i++) {
        g_usleep(10 * 1000);
    }
    g_assert_cmpint(qtest_readw(qts, DMA_COUNTER), !=, was);
}

/* The reply to a debug call sent with qtest_qmp_send() */
static QDict *debug_wait_ok(QTestState *qts)
{
    QDict *rsp = wait_reply(qts);
    QDict *ret = qdict_get_qdict(rsp, "return");

    if (!ret) {
        g_test_message("%s", qdict_get_str(qdict_get_qdict(rsp, "error"),
                                           "desc"));
    }
    g_assert(ret);
    qobject_ref(ret);
    qobject_unref(rsp);
    return ret;
}

/*
 * Send a debug call with the VM stopped, and wait until the guest runs:
 * then the call watches
 */
static void debug_dma_send(QTestState *qts, const char *cmd,
                           const char *args)
{
    qobject_unref(debug_ok(qts, "stop", "{}"));
    debug_dma_arm(qts);
    qtest_qmp_send(qts, "{'execute': %s, 'arguments': %p}", cmd,
                   qobject_from_json(args, &error_abort));
    debug_dma_wait_running(qts);
}

/* That, and the transfer from the main loop */
static QDict *debug_dma_call(QTestState *qts, const char *cmd,
                             const char *args)
{
    debug_dma_send(qts, cmd, args);
    debug_dma_start(qts);
    return debug_wait_ok(qts);
}

static QDict *debug_dma_device(QDict *ret, const char *from)
{
    QDict *watch = qdict_get_qdict(ret, "watch");
    QDict *dev;

    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(watch);
    g_assert_cmpstr(qdict_get_str(watch, "address"), ==, "0xa000");
    g_assert_cmpstr(qdict_get_str(watch, "access"), ==, "write");
    g_assert(!qdict_haskey(watch, "pc"));
    dev = qdict_get_qdict(watch, "device");
    g_assert(dev);
    g_assert_cmpstr(qdict_get_str(dev, "physical"), ==, "0xa000");
    g_assert_cmpint(qdict_get_int(dev, "length"), ==, 4);
    g_assert_cmpstr(qdict_get_str(dev, "from"), ==, from);
    return dev;
}

/*
 * A device that writes watched memory itself (DMA) stops debug-run and
 * is logged by debug-trace: fw_cfg's DMA, started by qtest from the
 * main loop, or by the guest's own I/O access
 */
static void test_debug_dma(void)
{
    g_autofree char *bios = debug_bios_dma();
    QTestState *qts;
    QDict *ret, *dev;
    const char *pc;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    /* from the main loop: no CPU did it */
    ret = debug_dma_call(qts, "debug-run", "{'watch': {'address': '0xa000'}}");
    dev = debug_dma_device(ret, "main-loop");
    g_assert(!qdict_haskey(dev, "cpu"));
    debug_summary_has(ret, "a device wrote to 0xa000 (physical 0xa000) from"
                      " the main loop, 4 bytes in all; the VM is stopped"
                      " right after it; CPU 0:\n");
    debug_summary_has(ret, "Memory at 0xa000:\n0000a000: 0x554d4551\n");
    g_assert(!qdict_get_bool(ret, "running"));
    qobject_unref(ret);

    /* the guest's I/O access: its CPU stops right after it */
    qtest_writel(qts, DMA_BUF, 0);
    debug_dma_send(qts, "debug-run", "{'watch': {'address': '0xa000'}}");
    qtest_writeb(qts, DMA_GO, 1);
    ret = debug_wait_ok(qts);
    dev = debug_dma_device(ret, "cpu");
    g_assert_cmpint(qdict_get_int(dev, "cpu"), ==, 0);
    g_assert_cmpint(qdict_get_int(ret, "cpu"), ==, 0);
    pc = qdict_get_str(ret, "pc");
    g_assert(!strcmp(pc, "0xf0027") || !strcmp(pc, "0xf0004"));
    debug_summary_has(ret, "a device wrote to 0xa000 (physical 0xa000)"
                      " during CPU 0's I/O access, 4 bytes in all; the VM"
                      " is stopped right after it, though CPU 0 may have"
                      " run on to the end of its block of code\n");
    debug_summary_has(ret, "0000a000: 0x554d4551\n");
    qobject_unref(ret);

    /* a physical address */
    ret = debug_dma_call(qts, "debug-run",
                         "{'watch': {'address': '0xa000', 'physical': true}}");
    debug_dma_device(ret, "main-loop");
    debug_summary_has(ret, "a device wrote to physical 0xa000 from the main"
                      " loop, 4 bytes in all;");
    debug_summary_has(ret, "Memory at physical 0xa000:\n0000a000:"
                      " 0x554d4551\n");
    qobject_unref(ret);

    /* devices left out: the write happens, the VM goes on */
    qtest_writel(qts, DMA_BUF, 0);
    ret = debug_dma_call(qts, "debug-run", "{'watch': {'address': '0xa000',"
                         " 'devices': false}, 'timeout-ms': 1000}");
    g_assert(!qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(ret, "running"));
    debug_summary_has(ret, "no CPU wrote to 0xa000 in 1.0 s;");
    g_assert_cmphex(qtest_readl(qts, DMA_BUF), ==, DMA_QEMU);
    qobject_unref(ret);

    /* a condition is worked out with the VM stopped for the write */
    ret = debug_dma_call(qts, "debug-run", "{'watch': {'address': '0xa000'},"
                         " 'condition': 'u32[0xa000] == 0x1234',"
                         " 'timeout-ms': 1000}");
    g_assert(!qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(ret, "running"));
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 1);
    debug_summary_has(ret, "no CPU wrote to 0xa000, and no device wrote to"
                      " 0xa000 in 1.0 s");
    qobject_unref(ret);
    ret = debug_dma_call(qts, "debug-run", "{'watch': {'address': '0xa000'},"
                         " 'condition': 'u32[0xa000] == 0x554d4551'}");
    debug_dma_device(ret, "main-loop");
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 0);
    qobject_unref(ret);

    /* debug-trace logs each write, and counts them apart */
    debug_dma_send(qts, "debug-trace", "{'watch': {'address': '0xa000'},"
                   " 'count': 2, 'duration-ms': 10000}");
    debug_dma_start(qts);
    debug_dma_arm(qts);
    debug_dma_start(qts);
    ret = debug_wait_ok(qts);
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 2);
    g_assert_cmpint(qdict_get_int(ret, "device-writes"), ==, 2);
    debug_summary_has(ret, "Traced writes to 0xa000 (4 bytes), and devices'"
                      " writes to 0xa000 for ");
    debug_summary_has(ret, ": 2 hits (2 by devices), as many as asked for;");
    debug_summary_has(ret, "By instruction:\n       2 x no instruction: a"
                      " device did it\n");
    debug_summary_has(ret, "#1 a device wrote to 0xa000 (physical 0xa000)"
                      " from the main loop, 4 bytes in all (now 0x554d4551);"
                      " CPU 0 at ");
    debug_summary_has(ret, "#2 a device wrote to 0xa000");
    qobject_unref(ret);

    /* nothing writes 0xb000 */
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0xb000',"
                   " 'physical': true}, 'timeout-ms': 200}");
    debug_summary_has(ret, "no CPU wrote to physical 0xb000, and no device"
                      " wrote to physical 0xb000 in 0.2 s;");
    qobject_unref(ret);

    /* a physical address catches the CPU's writes and reads too */
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0x8000',"
                   " 'length': 2, 'physical': true}}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(qdict_get_qdict(ret, "watch"), "physical"));
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(ret, "watch"), "pc"), ==,
                    "0xf0004");
    debug_summary_has(ret, "CPU 0 wrote to physical 0x8000; the VM is stopped"
                      " after the instruction that did it:\n");
    debug_summary_has(ret, "Memory at physical 0x8000:\n");
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0x8002',"
                   " 'length': 1, 'physical': true, 'access': 'read'}}");
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(ret, "watch"), "pc"), ==,
                    "0xf0008");
    debug_summary_has(ret, "CPU 0 read physical 0x8002;");
    qobject_unref(ret);

    /* the PCI hole: devices' registers, if any were there */
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0xd0000000',"
                   " 'physical': true}, 'timeout-ms': 100}");
    debug_summary_has(ret, "no CPU wrote to physical 0xd0000000, and no"
                      " device wrote to physical 0xd0000000 in 0.1 s;");
    debug_summary_has(ret, "\n\nNo device was at physical 0xd0000000 during"
                      " the run.");
    g_assert(!strstr(qdict_get_str(ret, "summary"), "address spaces are"));
    qobject_unref(ret);

    /* the CPU's own memory space is physical */
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0xb000',"
                   " 'space': 'memory'}, 'timeout-ms': 100}");
    debug_summary_has(ret, "no CPU wrote to physical 0xb000, and no device"
                      " wrote to physical 0xb000 in 0.1 s;");
    qobject_unref(ret);

    debug_check_error(qts, "debug-run", "{'watch': {'address': '0x60',"
                      " 'space': 'nope'}}",
                      "there is no address space 'nope'; they are: ");
    debug_check_error(qts, "debug-run", "{'watch': {'address': '0x60',"
                      " 'space': 'I/O', 'physical': true}}",
                      "give physical or space, not both");
    qtest_quit(qts);
    unlink(bios);
}

/*
 * The registers of a device in another address space, the I/O ports:
 * the guest's out instructions, and qtest's from the main loop
 */
static void test_debug_ports(void)
{
    g_autofree char *bios = debug_bios_dma();
    QTestState *qts;
    QDict *ret, *watch, *dev;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    /* a CPU's out: no watchpoint sees it, so it stops after its block */
    debug_dma_send(qts, "debug-run", "{'watch': {'address': '0x518',"
                   " 'space': 'I/O'}}");
    qtest_writeb(qts, DMA_GO, 1);
    ret = debug_wait_ok(qts);
    g_assert(qdict_get_bool(ret, "reached"));
    watch = qdict_get_qdict(ret, "watch");
    g_assert_cmpstr(qdict_get_str(watch, "address"), ==, "0x518");
    g_assert_cmpstr(qdict_get_str(watch, "space"), ==, "I/O");
    g_assert_cmpstr(qdict_get_str(watch, "access"), ==, "write");
    g_assert_cmpstr(qdict_get_str(watch, "value"), ==, "0x900000");
    g_assert_cmpint(qdict_get_int(watch, "size"), ==, 4);
    g_assert_cmpstr(qdict_get_str(watch, "region"), ==,
                    "fwcfg.dma (fw_cfg_io)");
    g_assert_cmpstr(qdict_get_str(watch, "offset"), ==, "0x4");
    g_assert(qdict_get_bool(watch, "block-end"));
    g_assert(!qdict_haskey(watch, "pc"));
    g_assert(!qdict_haskey(watch, "device"));
    /* x86's out ends its block */
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf0027");
    debug_summary_has(ret, "CPU 0 wrote 0x900000 to I/O 0x518: 4 bytes at"
                      " 0x4 in fwcfg.dma (fw_cfg_io); the VM is stopped"
                      " where the CPU's block of code ended: right after"
                      " the instruction that did it, or a few instructions"
                      " on\n");
    /* the I/O ports are not shown as memory */
    g_assert(!strstr(qdict_get_str(ret, "summary"), "Memory at"));
    qobject_unref(ret);

    /* qtest's from the main loop: a device's access */
    ret = debug_dma_call(qts, "debug-run", "{'watch': {'address': '0x518',"
                         " 'space': 'I/O'}}");
    g_assert(qdict_get_bool(ret, "reached"));
    watch = qdict_get_qdict(ret, "watch");
    dev = qdict_get_qdict(watch, "device");
    g_assert(dev);
    g_assert_cmpstr(qdict_get_str(dev, "from"), ==, "main-loop");
    g_assert(!qdict_haskey(dev, "physical"));
    g_assert_cmpint(qdict_get_int(dev, "length"), ==, 4);
    debug_summary_has(ret, "to I/O 0x518 from the main loop: 4 bytes at 0x4"
                      " in fwcfg.dma (fw_cfg_io); the VM is stopped right"
                      " after it; CPU 0:\n");
    qobject_unref(ret);

    /* devices left out: only CPUs' accesses count */
    ret = debug_dma_call(qts, "debug-run", "{'watch': {'address': '0x518',"
                         " 'space': 'I/O', 'devices': false},"
                         " 'timeout-ms': 500}");
    g_assert(!qdict_get_bool(ret, "reached"));
    debug_summary_has(ret, "no CPU wrote to I/O 0x518 in 0.5 s;");
    g_assert(!strstr(qdict_get_str(ret, "summary"), "No device was"));
    qobject_unref(ret);

    /* a port no device has: the summary says so, and where to look */
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0x2f8',"
                   " 'space': 'I/O'}, 'timeout-ms': 100}");
    g_assert(!qdict_get_bool(ret, "reached"));
    debug_summary_has(ret, "\n\nNo device was at I/O 0x2f8 during the run."
                      " The address spaces are: ");
    debug_summary_has(ret, "I/O, ");
    debug_summary_has(ret, "; hmp's \"info mtree\" shows what each holds.");
    qobject_unref(ret);

    /*
     * debug-trace counts them by register and by block of code; the
     * ports have fw_cfg's two regions, and none between them
     */
    debug_dma_send(qts, "debug-trace", "{'watch': {'address': '0x510',"
                   " 'length': 16, 'space': 'I/O'}, 'count': 2,"
                   " 'duration-ms': 10000}");
    qtest_writeb(qts, DMA_GO, 1);
    ret = debug_wait_ok(qts);
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 2);
    debug_summary_has(ret, "Traced writes to I/O 0x510 (16 bytes), and"
                      " devices' writes to I/O 0x510 for ");
    g_assert(!strstr(qdict_get_str(ret, "summary"), "No device was"));
    debug_summary_has(ret, "By instruction:\n       1 x in the block of code"
                      " that ended before 0xf001c\n       1 x in the block"
                      " of code that ended before 0xf0027\n");
    debug_summary_has(ret, "By device register:\n       1 x write to 0x0 in"
                      " fwcfg.dma (fw_cfg_io), I/O 0x514 (last 0x0)\n"
                      "       1 x write to 0x4 in fwcfg.dma (fw_cfg_io),"
                      " I/O 0x518 (last 0x900000)\n");
    debug_summary_has(ret, "#1 CPU 0 at 0xf001c wrote 0x0 to I/O 0x514: 4"
                      " bytes at 0x0 in fwcfg.dma (fw_cfg_io) (in the block"
                      " of code that ended here)\n");
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(bios);
}

/*
 * A BIOS that counts at DMA_COUNTER as it loops, and when the byte at
 * DMA_GO is set, maps the bus master registers of the PIIX3's IDE
 * (00:01.1, BAR 4) at I/O 0xc100, as a BIOS does, then writes to the
 * first channel's PRD address at 0xc104.  At f000:0000, after a far
 * jump:
 *
 *  0000  xor ax,ax / mov ds,ax
 *  0004  inc word [8000]                 loop
 *  0008  cmp byte [8002],0
 *  000d  je 0004
 *  000f  mov byte [8002],0
 *  0014  mov dx,0cf8 / mov eax,80000920
 *  001d  out dx,eax                      00:01.1, BAR 4
 *  001f  mov dx,0cfc / mov eax,0000c100
 *  0028  out dx,eax
 *  002a  mov dx,0cf8 / mov eax,80000904
 *  0033  out dx,eax                      its command register
 *  0035  mov dx,0cfc / mov ax,0001
 *  003b  out dx,ax                       I/O on: the BAR is mapped
 *  003c  mov dx,c104 / mov eax,12345678
 *  0045  out dx,eax
 *  0047  jmp 0004
 */
#define BMDMA_PRD       0xc104
#define PIIX_IDE_CMD    0x80000904      /* 00:01.1, PCI_COMMAND */

static char *debug_bios_bar(void)
{
    static const uint8_t code[] = {
        0x31, 0xc0, 0x8e, 0xd8,
        0xff, 0x06, 0x00, 0x80,
        0x80, 0x3e, 0x02, 0x80, 0x00,
        0x74, 0xf5,
        0xc6, 0x06, 0x02, 0x80, 0x00,
        0xba, 0xf8, 0x0c, 0x66, 0xb8, 0x20, 0x09, 0x00, 0x80,
        0x66, 0xef,
        0xba, 0xfc, 0x0c, 0x66, 0xb8, 0x00, 0xc1, 0x00, 0x00,
        0x66, 0xef,
        0xba, 0xf8, 0x0c, 0x66, 0xb8, 0x04, 0x09, 0x00, 0x80,
        0x66, 0xef,
        0xba, 0xfc, 0x0c, 0xb8, 0x01, 0x00,
        0xef,
        0xba, 0x04, 0xc1, 0x66, 0xb8, 0x78, 0x56, 0x34, 0x12,
        0x66, 0xef,
        0xeb, 0xbb,
    };

    return debug_bios_code(code, sizeof(code));
}

/* Turn the I/O decoding of the PIIX3's IDE on or off, from qtest */
static void debug_ide_io(QTestState *qts, bool on)
{
    qtest_outl(qts, 0xcf8, PIIX_IDE_CMD);
    qtest_outw(qts, 0xcfc, on);
}

/*
 * A watch follows the memory map during the run: a device mapped at the
 * watched port after the run began is watched, as when the guest sets a
 * PCI BAR; one taken away is not
 */
static void test_debug_ports_mapped(void)
{
    g_autofree char *bios = debug_bios_bar();
    QTestState *qts;
    QDict *ret, *watch, *dev;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    /* the guest maps the BAR, then writes there: in its vCPU's thread */
    debug_dma_send(qts, "debug-run", "{'watch': {'address': '0xc104',"
                   " 'space': 'I/O'}, 'timeout-ms': 20000}");
    qtest_writeb(qts, DMA_GO, 1);
    ret = debug_wait_ok(qts);
    g_assert(qdict_get_bool(ret, "reached"));
    watch = qdict_get_qdict(ret, "watch");
    g_assert_cmpstr(qdict_get_str(watch, "address"), ==, "0xc104");
    g_assert_cmpstr(qdict_get_str(watch, "value"), ==, "0x12345678");
    g_assert_cmpstr(qdict_get_str(watch, "region"), ==, "bmdma (piix3-ide)");
    g_assert(!qdict_haskey(watch, "device"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf0047");
    debug_summary_has(ret, "CPU 0 wrote 0x12345678 to I/O 0xc104: 4 bytes"
                      " at 0x0 in bmdma (piix3-ide); the VM is stopped");
    debug_summary_has(ret, "\n\nNo device was at I/O 0xc104 as the run"
                      " began; during the run, bmdma (piix3-ide) was mapped"
                      " there, and the watch saw its accesses there.");
    g_assert(!strstr(qdict_get_str(ret, "summary"), "address spaces are"));
    qobject_unref(ret);

    /* taken away from the main loop: a write there finds nothing */
    debug_dma_send(qts, "debug-run", "{'watch': {'address': '0xc104',"
                   " 'space': 'I/O'}, 'timeout-ms': 20000}");
    debug_ide_io(qts, false);
    qtest_outl(qts, BMDMA_PRD, 0x87654321);
    ret = debug_wait_ok(qts);
    g_assert(qdict_get_bool(ret, "reached"));
    watch = qdict_get_qdict(ret, "watch");
    dev = qdict_get_qdict(watch, "device");
    g_assert(dev);
    g_assert_cmpstr(qdict_get_str(dev, "from"), ==, "main-loop");
    g_assert_cmpstr(qdict_get_str(watch, "value"), ==, "0x87654321");
    debug_summary_has(ret, "a device wrote 0x87654321 to I/O 0xc104 from"
                      " the main loop, where nothing is;");
    debug_summary_has(ret, "\n\nDuring the run, bmdma (piix3-ide) was taken"
                      " away from I/O 0xc104: the watch saw none of its"
                      " accesses after that.");
    g_assert(!strstr(qdict_get_str(ret, "summary"), "No device was"));
    qobject_unref(ret);

    /* mapped from the main loop, and nobody writes: the time runs out */
    debug_dma_send(qts, "debug-run", "{'watch': {'address': '0xc104',"
                   " 'space': 'I/O'}, 'timeout-ms': 1000}");
    debug_ide_io(qts, true);
    ret = debug_wait_ok(qts);
    g_assert(!qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(ret, "running"));
    debug_summary_has(ret, "no CPU wrote to I/O 0xc104, and no device wrote"
                      " to I/O 0xc104 in 1.0 s; the VM keeps running");
    debug_summary_has(ret, "\n\nNo device was at I/O 0xc104 as the run"
                      " began; during the run, bmdma (piix3-ide) was mapped"
                      " there, and the watch saw its accesses there.");
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(bios);
}

/* f000:0000: write a byte to the VGA's memory at 0xb8000, read the next */
static char *debug_bios_vga(void)
{
    static const uint8_t code[] = {
        0xb8, 0x00, 0xb8,                       /* f0000 mov ax,0xb800 */
        0x8e, 0xd8,                             /* f0003 mov ds,ax */
        0xc6, 0x06, 0x00, 0x00, 0x41,           /* f0005 mov byte [0],0x41 */
        0xa0, 0x01, 0x00,                       /* f000a mov al,[1] */
        0xeb, 0xf6,                             /* f000d jmp f0005 */
    };

    return debug_bios_code(code, sizeof(code));
}

/*
 * The registers of a device in memory: a VGA's memory, which is not RAM
 * as the machine starts.  A CPU's watchpoint stops right after the
 * instruction, and the summary has the value.
 */
static void test_debug_mmio(void)
{
    g_autofree char *bios = debug_bios_vga();
    QTestState *qts;
    QDict *ret, *watch;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga std "
                      "-bios %s -S", bios);

    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0xb8000',"
                   " 'length': 1, 'physical': true}}");
    g_assert(qdict_get_bool(ret, "reached"));
    watch = qdict_get_qdict(ret, "watch");
    g_assert_cmpstr(qdict_get_str(watch, "pc"), ==, "0xf0005");
    g_assert_cmpstr(qdict_get_str(watch, "value"), ==, "0x41");
    g_assert_cmpint(qdict_get_int(watch, "size"), ==, 1);
    g_assert_cmpstr(qdict_get_str(watch, "region"), ==, "vga-lowmem (VGA)");
    g_assert_cmpstr(qdict_get_str(watch, "offset"), ==, "0x18000");
    g_assert(!qdict_haskey(watch, "block-end"));
    debug_summary_has(ret, "CPU 0 wrote 0x41 to physical 0xb8000: a byte at"
                      " 0x18000 in vga-lowmem (VGA); the VM is stopped after"
                      " the instruction that did it:\n");
    /* a read may change a device: not done */
    debug_summary_has(ret, "Memory at physical 0xb8000: a device's"
                      " registers, not read, as a read may change the"
                      " device\n");
    qobject_unref(ret);

    /* a read, through a virtual address */
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0xb8001',"
                   " 'length': 1, 'access': 'read'}}");
    watch = qdict_get_qdict(ret, "watch");
    g_assert_cmpstr(qdict_get_str(watch, "pc"), ==, "0xf000a");
    g_assert(qdict_haskey(watch, "value"));
    debug_summary_has(ret, " from 0xb8001: a byte at 0x18001 in vga-lowmem"
                      " (VGA); the VM is stopped after the instruction that"
                      " did it:\n");
    qobject_unref(ret);

    /* debug-trace counts the accesses by register */
    ret = debug_ok(qts, "debug-trace", "{'watch': {'address': '0xb8000',"
                   " 'length': 2, 'physical': true, 'access': 'access'},"
                   " 'count': 4}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 4);
    debug_summary_has(ret, "By device register:\n       2 x write to 0x18000"
                      " in vga-lowmem (VGA), physical 0xb8000 (last 0x41)\n"
                      "       2 x read of 0x18001 in vga-lowmem (VGA),"
                      " physical 0xb8001 (last 0x");
    debug_summary_has(ret, "#1 CPU 0 at 0xf0005 wrote 0x41 to physical"
                      " 0xb8000: a byte at 0x18000 in vga-lowmem (VGA)");
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(bios);
}

/*
 * A BIOS that counts down in a loop of one instruction, writes 0x1000,
 * then stays in a jump to itself.  At f000:0000, after a far jump:
 *
 *  0000  mov cx,1000
 *  0003  loop 0003
 *  0005  mov [1000],ax
 *  0008  jmp 0008
 */
static char *debug_bios_history(void)
{
    static const uint8_t code[] = {
        0xb9, 0xe8, 0x03,
        0xe2, 0xfe,
        0xa3, 0x00, 0x10,
        0xeb, 0xfe,
    };

    return debug_bios_code(code, sizeof(code));
}

/* The history entry @i of @ret */
static const char *debug_history(QDict *ret, int i)
{
    QList *hist = qdict_get_qlist(ret, "history");
    QListEntry *e;

    g_assert(hist);
    QLIST_FOREACH_ENTRY(hist, e) {
        if (!i--) {
            return qstring_get_str(qobject_to(QString, qlist_entry_obj(e)));
        }
    }
    g_assert_not_reached();
}

/* The loop at 0xf0003 ran @lo to @hi times in a row */
static void debug_check_loop(const char *entry, unsigned long lo,
                             unsigned long hi)
{
    unsigned long n;

    g_assert(g_str_has_prefix(entry, "0xf0003-0xf0004 x"));
    n = g_ascii_strtoull(entry + strlen("0xf0003-0xf0004 x"), NULL, 10);
    g_assert_cmpuint(n, >=, lo);
    g_assert_cmpuint(n, <=, hi);
}

/* debug-run with history shows the blocks of code that led there */
static void test_debug_history(void)
{
    g_autofree char *bios = debug_bios_history();
    QTestState *qts;
    QDict *ret;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    /* the loop is one block, run 999 times in a row: one entry */
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0x1000'},"
                   " 'history': 3}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "history")), ==, 3);
    g_assert_cmpstr(debug_history(ret, 0), ==, "0xf0000-0xf0004");
    debug_check_loop(debug_history(ret, 1), 999, 1001);
    g_assert_cmpstr(debug_history(ret, 2), ==, "0xf0005-0xf0009");
    debug_summary_has(ret, "\n\nHow it got here, the last 3 blocks of code"
                      " CPU 0 ran, oldest first:\n  0xf0000-0xf0004\n"
                      "  0xf0003-0xf0004 x");
    qobject_unref(ret);

    /* fewer blocks than asked: only the step past the jump */
    ret = debug_ok(qts, "debug-run", "{'address': '0xf0008',"
                   " 'history': 4}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "history")), ==, 1);
    g_assert_cmpstr(debug_history(ret, 0), ==, "0xf0008-0xf0009");
    debug_summary_has(ret, "the last 1 block of code CPU 0 ran");
    qobject_unref(ret);

    /* the time runs out with the VM running: no history, it goes on */
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0x2000'},"
                   " 'history': 4, 'timeout-ms': 200}");
    g_assert(!qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(ret, "running"));
    g_assert(!qdict_haskey(ret, "history"));
    qobject_unref(ret);
    ret = debug_ok(qts, "query-status", "{}");
    g_assert(qdict_get_bool(ret, "running"));
    qobject_unref(ret);

    debug_check_error(qts, "debug-run", "{'address': '0xf0008',"
                      " 'history': 1025}", "history must be 0 to 1024");
    qtest_quit(qts);

    /*
     * A breakpoint on the page makes each instruction there a block:
     * the loop is the same block 1000 times
     */
    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);
    ret = debug_ok(qts, "debug-run", "{'address': '0xf0008',"
                   " 'history': 3}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpstr(debug_history(ret, 0), ==, "0xf0000-0xf0002");
    debug_check_loop(debug_history(ret, 1), 1000, 1002);
    g_assert_cmpstr(debug_history(ret, 2), ==, "0xf0005-0xf0007");
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(bios);
}

/*
 * A BIOS that puts a far return at 1000:0008 and at 2000:0008, then
 * calls the first once and the second twice, over and over.  At
 * f000:0000, after a far jump:
 *
 *  0000  xor ax,ax / mov ss,ax / mov sp,7c00
 *  0007  mov ax,1000 / mov es,ax / mov byte [es:0008],cb
 *  0012  mov ax,2000 / mov es,ax / mov byte [es:0008],cb
 *  001d  call 1000:0008
 *  0022  call 2000:0008
 *  0027  call 2000:0008
 *  002c  jmp 001d
 */
static char *debug_bios_mask(void)
{
    static const uint8_t code[] = {
        0x31, 0xc0, 0x8e, 0xd0, 0xbc, 0x00, 0x7c,
        0xb8, 0x00, 0x10, 0x8e, 0xc0, 0x26, 0xc6, 0x06, 0x08, 0x00, 0xcb,
        0xb8, 0x00, 0x20, 0x8e, 0xc0, 0x26, 0xc6, 0x06, 0x08, 0x00, 0xcb,
        0x9a, 0x08, 0x00, 0x00, 0x10,
        0x9a, 0x08, 0x00, 0x00, 0x20,
        0x9a, 0x08, 0x00, 0x00, 0x20,
        0xeb, 0xef,
    };

    return debug_bios_code(code, sizeof(code));
}

/* How often the trace in @ret counted @pc, 0 if never */
static int64_t debug_trace_count(QDict *ret, const char *pc)
{
    QList *list = qdict_get_qlist(ret, "instructions");
    QListEntry *e;

    g_assert(list);
    QLIST_FOREACH_ENTRY(list, e) {
        QDict *in = qobject_to(QDict, qlist_entry_obj(e));

        if (!strcmp(qdict_get_str(in, "pc"), pc)) {
            return qdict_get_int(in, "count");
        }
    }
    return 0;
}

/* A breakpoint with a mask stops at every address with those bits */
static void test_debug_mask(void)
{
    g_autofree char *bios = debug_bios_mask();
    QTestState *qts;
    QDict *ret;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    /* the low 16 bits: the first call, then the second */
    ret = debug_ok(qts, "debug-run", "{'address': '0x10008',"
                   " 'address-mask': '0xffff', 'hits': 2}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0x20008");
    debug_summary_has(ret, "CPU 0 reached 0x20008 (arrival 2); the VM is"
                      " stopped");
    qobject_unref(ret);

    /* all the bits: past the second call of the second, to the first */
    ret = debug_ok(qts, "debug-run", "{'address': '0x10008'}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0x10008");
    qobject_unref(ret);

    /* the CPU there steps past it, then goes 10 times round the loop */
    ret = debug_ok(qts, "debug-trace", "{'address': '0x10008',"
                   " 'address-mask': '0xffff', 'count': 30}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 30);
    g_assert_cmpint(debug_trace_count(ret, "0x20008"), ==, 20);
    g_assert_cmpint(debug_trace_count(ret, "0x10008"), ==, 10);
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "entries")), ==, 20);
    debug_summary_has(ret, "Traced arrivals at 0x10008 (mask 0xffff) for ");
    debug_summary_has(ret, "\n\nBy instruction:\n      20 x 0x00020008:");
    debug_summary_has(ret, "\n      10 x 0x00010008:");
    debug_summary_has(ret, "\n\nHits (the first 20, then the first arrival"
                      " at each new address):\n#1 CPU 0 at 0x20008\n"
                      "#2 CPU 0 at 0x20008\n#3 CPU 0 at 0x10008\n");
    qobject_unref(ret);

    /* the guest runs on; any 6 arrivals in a row are 2 and 4 */
    ret = debug_ok(qts, "debug-trace", "{'address': '0x10008',"
                   " 'address-mask': '0xffff', 'count': 6, 'list': 0}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 6);
    g_assert_cmpint(debug_trace_count(ret, "0x20008"), ==, 4);
    g_assert_cmpint(debug_trace_count(ret, "0x10008"), ==, 2);
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "entries")), ==, 2);
    debug_summary_has(ret, "\n\nHits (the first arrival at each"
                      " address):\n#");
    qobject_unref(ret);

    debug_check_error(qts, "debug-run", "{'watch': {'address': '0x2000'},"
                      " 'address-mask': '0xffff'}",
                      "address-mask needs an address");
    debug_check_error(qts, "debug-run", "{'address': '0x10008',"
                      " 'address-mask': '0'}",
                      "address-mask must keep at least one bit");
    debug_check_error(qts, "debug-trace", "{'address': '0x10008',"
                      " 'address-mask': 'ffff'}",
                      "address-mask 'ffff' is not a number");
    qtest_quit(qts);
    unlink(bios);
}

/* debug-run and debug-trace take several addresses and watched areas */
static void test_debug_several(void)
{
    g_autofree char *bios = debug_bios_mask();
    g_autofree char *bios_watch = debug_bios_watch();
    g_autoptr(GString) many = g_string_new("{'address': [");
    QTestState *qts;
    QDict *ret;
    int i;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    /* each loop calls the first once and the second twice */
    ret = debug_ok(qts, "debug-run", "{'address': ['0x10008', '0x20008'],"
                   " 'hits': 3}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 3);
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0x20008");
    debug_summary_has(ret, "CPU 0 reached 0x20008 (arrival 3); the VM is"
                      " stopped");
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run", "{'address': ['0x20008', '0x10008']}");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0x10008");
    qobject_unref(ret);

    /* the trace counts them by address */
    ret = debug_ok(qts, "debug-trace", "{'address': ['0x10008', '0x20008'],"
                   " 'count': 9, 'list': 3}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 9);
    g_assert_cmpint(debug_trace_count(ret, "0x20008"), ==, 6);
    g_assert_cmpint(debug_trace_count(ret, "0x10008"), ==, 3);
    debug_summary_has(ret, "Traced arrivals at 0x10008 and 0x20008 for ");
    debug_summary_has(ret, "\n\nHits (the first 3, then the first arrival"
                      " at each new address):\n#1 CPU 0 at 0x20008\n"
                      "#2 CPU 0 at 0x20008\n#3 CPU 0 at 0x10008");
    qobject_unref(ret);

    /* the same address twice is one */
    ret = debug_ok(qts, "debug-trace", "{'address': ['0x10008', '0x10008'],"
                   " 'count': 2}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 2);
    g_assert(!qdict_haskey(ret, "instructions"));
    debug_summary_has(ret, "Traced arrivals at 0x10008 for ");
    qobject_unref(ret);

    /* nothing gets there: the summary names the first ones */
    ret = debug_ok(qts, "debug-run", "{'address': ['0x1', '0x2', '0x3',"
                   " '0x4', '0x5', '0x6', '0x7', '0x8', '0x9'],"
                   " 'timeout-ms': 100}");
    g_assert(!qdict_get_bool(ret, "reached"));
    debug_summary_has(ret, "no CPU reached 0x1, 0x2, 0x3, 0x4, 0x5, 0x6,"
                      " 0x7 or 2 more in 0.1 s;");
    qobject_unref(ret);

    for (i = 0; i < 65; i++) {
        g_string_append_printf(many, "%s'0x%x'", i ? ", " : "", 0x100 + i);
    }
    g_string_append(many, "]}");
    debug_check_error(qts, "debug-run", many->str,
                      "give at most 64 addresses");
    debug_check_error(qts, "debug-run", "{'address': []}",
                      "give at least one address");
    debug_check_error(qts, "debug-trace", "{'address': ['0x1000', 'zz']}",
                      "address 'zz' is not a number");
    qtest_quit(qts);

    /* the guest at 0xf0008 writes 0x1000 and at 0xf000a reads it */
    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios_watch);
    ret = debug_ok(qts, "debug-run", "{'watch': [{'address': '0x2000'},"
                   " {'address': '0x1000', 'access': 'read'}]}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(ret, "watch"), "access"),
                    ==, "read");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf000c");
    debug_summary_has(ret, "CPU 0 read 0x1000;");
    debug_summary_has(ret, "Memory at 0x2000:\n00002000: 0x00000000\n");
    debug_summary_has(ret, "Memory at 0x1000:\n00001000: 0x00000001\n");
    qobject_unref(ret);

    ret = debug_ok(qts, "debug-trace", "{'watch': [{'address': '0x1000',"
                   " 'length': 2}, {'address': '0x1000', 'length': 2,"
                   " 'access': 'read'}], 'count': 6, 'list': 0}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 6);
    g_assert_cmpint(debug_trace_count(ret, "0xf0008"), ==, 3);
    g_assert_cmpint(debug_trace_count(ret, "0xf000a"), ==, 3);
    debug_summary_has(ret, "Traced writes to 0x1000 (2 bytes) and reads of"
                      " 0x1000 (2 bytes), and devices' writes to 0x1000"
                      " for ");
    qobject_unref(ret);

    ret = debug_ok(qts, "debug-run", "{'watch': [{'address': '0x2000'},"
                   " {'address': '0x3000', 'access': 'read'}],"
                   " 'timeout-ms': 100}");
    g_assert(!qdict_get_bool(ret, "reached"));
    debug_summary_has(ret, "no CPU wrote to 0x2000 or read 0x3000, and no"
                      " device wrote to 0x2000 in 0.1 s;");
    qobject_unref(ret);

    g_string_assign(many, "{'watch': [");
    for (i = 0; i < 17; i++) {
        g_string_append_printf(many, "%s{'address': '0x%x'}", i ? ", " : "",
                               0x2000 + 4 * i);
    }
    g_string_append(many, "]}");
    debug_check_error(qts, "debug-run", many->str, "watch at most 16 areas");
    debug_check_error(qts, "debug-run", "{'watch': []}",
                      "give at least one area to watch");
    qtest_quit(qts);
    unlink(bios);
    unlink(bios_watch);
}

/* The exception in @ret: @number, taken at @pc, handled at @handler */
static void debug_check_excp(QDict *ret, int number, uint64_t pc,
                             uint64_t handler)
{
    QDict *e = qdict_get_qdict(ret, "exception");
    g_autofree char *want_pc = g_strdup_printf("0x%" PRIx64, pc);
    g_autofree char *want_handler = g_strdup_printf("0x%" PRIx64, handler);

    g_assert(e);
    g_assert_cmpint(qdict_get_int(e, "number"), ==, number);
    g_assert_cmpstr(qdict_get_str(e, "pc"), ==, want_pc);
    g_assert_cmpstr(qdict_get_str(e, "handler"), ==, want_handler);
}

/*
 * debug-run stops at the handler of an exception, and debug-trace
 * counts them.  Each loop of the fault BIOS divides by zero once: x86
 * exception 0, the divide error.
 */
static void test_debug_exception(void)
{
    g_autofree char *bios = debug_bios_fault();
    g_autoptr(GString) many = g_string_new("{'exception': {'numbers': [");
    QTestState *qts;
    QDict *ret, *x;
    QList *list;
    int i;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    ret = debug_ok(qts, "debug-run", "{'exception': {}}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf001e");
    debug_check_excp(ret, 0, FAULT_DIV, FAULT_HANDLER);
    debug_summary_has(ret, "CPU 0 took exception 0 at 0xf001a; the VM is"
                      " stopped at the first instruction of the guest's"
                      " handler for it, 0xf001e. The instruction that took"
                      " it:\n0x000f001a:");
    debug_summary_has(ret, "Next instruction:\n0x000f001e:");
    g_assert_cmpint(debug_reg(ret, "BX") & 0xff, ==, 0);
    qobject_unref(ret);

    /* the third from here; the handler has not run, so bl is still 0 */
    ret = debug_ok(qts, "debug-run", "{'exception': {'numbers': [0]},"
                   " 'hits': 3}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 3);
    debug_check_excp(ret, 0, FAULT_DIV, FAULT_HANDLER);
    debug_summary_has(ret, "CPU 0 took exception 0 at 0xf001a (exception"
                      " 3); the VM is stopped");
    g_assert_cmpint(debug_reg(ret, "BX") & 0xff, ==, 0);
    qobject_unref(ret);

    /*
     * Back at the div from the handler, bl is 1; at the next loop, 0.
     * A CPU stopped there steps past it, into the handler.
     */
    ret = debug_ok(qts, "debug-run", "{'address': '0xf001a'}");
    g_assert_cmpint(debug_reg(ret, "BX") & 0xff, ==, 1);
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run", "{'address': '0xf001a'}");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf001a");
    g_assert_cmpint(debug_reg(ret, "BX") & 0xff, ==, 0);
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run", "{'address': '0xf001a', 'exception':"
                   " {}}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 1);
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf001e");
    debug_check_excp(ret, 0, FAULT_DIV, FAULT_HANDLER);
    qobject_unref(ret);

    /* the guest takes no other: the time runs out, the guest goes on */
    ret = debug_ok(qts, "debug-run", "{'exception': {'skip': [0]},"
                   " 'timeout-ms': 200}");
    g_assert(!qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(ret, "running"));
    g_assert(!qdict_haskey(ret, "exception"));
    debug_summary_has(ret, "no CPU took an exception other than 0 in 0.2 s;"
                      " the VM keeps running");
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run", "{'exception': {'numbers': [6, 13]},"
                   " 'timeout-ms': 100}");
    debug_summary_has(ret, "no CPU took exceptions 6 or 13 in 0.1 s;");
    qobject_unref(ret);

    /* counted by number and by instruction, each listed */
    ret = debug_ok(qts, "debug-trace", "{'exception': {}, 'count': 5,"
                   " 'registers': ['ebx']}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 5);
    g_assert(qdict_get_bool(ret, "running"));
    list = qdict_get_qlist(ret, "exceptions");
    g_assert_cmpint(qlist_size(list), ==, 1);
    x = qobject_to(QDict, qlist_peek(list));
    g_assert_cmpint(qdict_get_int(x, "number"), ==, 0);
    g_assert_cmpint(qdict_get_int(x, "count"), ==, 5);
    g_assert_cmpstr(qdict_get_str(x, "handler"), ==, "0xf001e");
    g_assert_cmpint(debug_trace_count(ret, "0xf001a"), ==, 5);
    x = qobject_to(QDict, qlist_peek(qdict_get_qlist(ret, "entries")));
    debug_check_excp(x, 0, FAULT_DIV, FAULT_HANDLER);
    debug_summary_has(ret, "Traced exceptions for ");
    debug_summary_has(ret, "\n\nBy exception:\n       5 x exception 0,"
                      " handler 0xf001e\n\nBy instruction:\n"
                      "       5 x 0x000f001a:");
    debug_summary_has(ret, "\n\nHits:\n#1 CPU 0 at 0xf001a took exception"
                      " 0, went to 0xf001e: ebx=0x0\n#2 ");
    qobject_unref(ret);

    /* with an address: arrivals at the loop and the exceptions */
    ret = debug_ok(qts, "debug-trace", "{'address': '0xf0015',"
                   " 'exception': {'numbers': [0]}, 'count': 6, 'list': 0}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 6);
    debug_summary_has(ret, "Traced arrivals at 0xf0015 and exception 0 for ");
    debug_summary_has(ret, "Hits (the first exception taken by each"
                      " instruction):\n#");
    qobject_unref(ret);

    for (i = 0; i < 33; i++) {
        g_string_append_printf(many, "%s%d", i ? ", " : "", i);
    }
    g_string_append(many, "]}}");
    debug_check_error(qts, "debug-run", many->str,
                      "give at most 32 exception numbers");
    debug_check_error(qts, "debug-run", "{'exception': {'numbers': [1],"
                      " 'skip': [2]}}", "not both");
    debug_check_error(qts, "debug-trace", "{'exception': {'skip':"
                      " [65536]}}", "exception numbers are 0 to 65535");
    qtest_quit(qts);
    unlink(bios);
}

/*
 * register-write sets a register by GDB's name, or the pc.  In real
 * mode the pc adds the code segment's base to EIP, so the pc moves EIP,
 * and CS moves the pc.
 */
static void test_debug_register(void)
{
    g_autofree char *bios = debug_bios_fault();
    QTestState *qts;
    QDict *ret;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    /* at the div with bl = 0: make it 1, and the div does not fault */
    ret = debug_ok(qts, "debug-run", "{'address': '0xf001a'}");
    g_assert_cmpint(debug_reg(ret, "BX") & 0xff, ==, 0);
    qobject_unref(ret);
    ret = debug_ok(qts, "register-write", "{'register': 'ebx',"
                   " 'value': '1'}");
    g_assert_cmpstr(qdict_get_str(ret, "before"), ==, "0x0");
    g_assert_cmpstr(qdict_get_str(ret, "after"), ==, "0x1");
    g_assert_cmpstr(qdict_get_str(ret, "summary"), ==,
                    "set ebx of CPU 0 to 0x1 (it was 0x0)");
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-step", "{}");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf001c");
    qobject_unref(ret);

    /* back to the div, with bl = 0 again: now it faults */
    ret = debug_ok(qts, "register-write", "{'register': 'pc',"
                   " 'value': '0xf001a'}");
    g_assert_cmpstr(qdict_get_str(ret, "before"), ==, "0xf001c");
    g_assert_cmpstr(qdict_get_str(ret, "after"), ==, "0xf001a");
    g_assert_cmpstr(qdict_get_str(ret, "summary"), ==,
                    "set the pc of CPU 0 to 0xf001a (it was 0xf001c), in eip"
                    " (0x1c to 0x1a)");
    qobject_unref(ret);
    ret = debug_ok(qts, "register-write", "{'register': 'EBX',"
                   " 'value': '-256'}");
    g_assert_cmpstr(qdict_get_str(ret, "after"), ==, "0xffffff00");
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-step", "{}");
    debug_summary_has(ret, "-> it took an interruption: the CPU went to"
                      " 0xf001e");
    qobject_unref(ret);

    /* a pc it can't get to changes nothing */
    debug_check_error(qts, "register-write", "{'register': 'pc',"
                      " 'value': '0x100000000'}", "CPU 0 stays at 0xf001e:"
                      " setting its pc to 0x100000000 would put it at 0x0"
                      " instead");
    ret = debug_ok(qts, "debug-step", "{}");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf001f");
    qobject_unref(ret);

    /* the code segment takes the pc with it */
    ret = debug_ok(qts, "register-write", "{'register': 'cs',"
                   " 'value': '0xe000'}");
    debug_summary_has(ret, "set cs of CPU 0 to 0xe000 (it was 0xf000); the"
                      " pc moved with it, to 0xe001f (it was 0xf001f)");
    qobject_unref(ret);
    qobject_unref(debug_ok(qts, "register-write", "{'register': 'cs',"
                           " 'value': '0xf000'}"));

    /* sp is the stack pointer, esp */
    ret = debug_ok(qts, "register-write", "{'register': 'sp',"
                   " 'value': '0x7000'}");
    g_assert_cmpstr(qdict_get_str(ret, "after"), ==, "0x7000");
    debug_summary_has(ret, "set esp of CPU 0 to 0x7000");
    qobject_unref(ret);

    debug_check_error(qts, "register-write", "{'register': 'nope',"
                      " 'value': '0'}", "'nope' is not a register; the"
                      " registers are pc, sp (esp), eax");
    debug_check_error(qts, "register-write", "{'register': 'eax',"
                      " 'value': '0x100000000'}",
                      "value 0x100000000 does not fit in 4 bytes");
    debug_check_error(qts, "register-write", "{'register': 'eax',"
                      " 'value': '-2147483649'}", "does not fit in 4 bytes");
    debug_check_error(qts, "register-write", "{'register': 'eax',"
                      " 'value': 'zz'}", "is not a number");
    debug_check_error(qts, "register-write", "{'register': 'st0',"
                      " 'value': '0'}", "st0 has 10 bytes");
    debug_check_error(qts, "register-write", "{'register': 'eax',"
                      " 'value': '0', 'cpu': 3}", "there is no CPU 3");
    qobject_unref(debug_ok(qts, "cont", "{}"));
    debug_check_error(qts, "register-write", "{'register': 'eax',"
                      " 'value': '0'}", "the VM is running");
    qtest_quit(qts);
    unlink(bios);
}

/* debug-trace logs the hits and lets the guest go on */
static void test_debug_trace(void)
{
    g_autofree char *bios = debug_bios_watch();
    QTestState *qts;
    QDict *ret, *e;
    QList *list;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    /* arrivals at the write: ax counts up, the word follows it */
    ret = debug_ok(qts, "debug-trace", "{'address': '0xf0008', 'count': 3,"
                   " 'registers': ['eax'], 'memory': [{'address': 'ebx'}]}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 3);
    g_assert(qdict_get_bool(ret, "running"));
    g_assert(!qdict_haskey(ret, "instructions"));
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "entries")), ==, 3);
    debug_summary_has(ret, "Traced arrivals at 0xf0008 for ");
    debug_summary_has(ret, ": 3 hits, as many as asked for; the guest runs"
                      " on.\n\nHits:\n"
                      "#1 CPU 0 at 0xf0008: eax=0x1 [ebx]=0x00000000\n"
                      "#2 CPU 0 at 0xf0008: eax=0x2 [ebx]=0x00000001\n"
                      "#3 CPU 0 at 0xf0008: eax=0x3 [ebx]=0x00000002");
    qobject_unref(ret);

    /* what touches 0x1000: each instruction three times, listed once */
    ret = debug_ok(qts, "debug-trace", "{'watch': {'address': '0x1000',"
                   " 'length': 2, 'access': 'access'}, 'count': 6,"
                   " 'list': 0}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 6);
    g_assert(qdict_get_bool(ret, "running"));
    list = qdict_get_qlist(ret, "instructions");
    g_assert_cmpint(qlist_size(list), ==, 2);
    e = qobject_to(QDict, qlist_peek(list));
    g_assert_cmpstr(qdict_get_str(e, "pc"), ==, "0xf0008");
    g_assert_cmpint(qdict_get_int(e, "count"), ==, 3);
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "entries")), ==, 2);
    debug_summary_has(ret, "Traced accesses to 0x1000 (2 bytes), and"
                      " devices' writes to 0x1000 for ");
    debug_summary_has(ret, "\n\nBy instruction:\n"
                      "       3 x 0x000f0008:");
    debug_summary_has(ret, "\n       3 x 0x000f000a:");
    debug_summary_has(ret, "\n\nHits (the first access by each"
                      " instruction):\n#");
    debug_summary_has(ret, " CPU 0 at 0xf0008 wrote to 0x1000 (now 0x");
    debug_summary_has(ret, " CPU 0 at 0xf000a read 0x1000 (now 0x");
    qobject_unref(ret);

    /* an address and a watch: arrivals are not accesses */
    ret = debug_ok(qts, "debug-trace", "{'address': '0xf000c',"
                   " 'watch': {'address': '0x1000'}, 'count': 4}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 4);
    list = qdict_get_qlist(ret, "instructions");
    g_assert_cmpint(qlist_size(list), ==, 1);
    e = qobject_to(QDict, qlist_peek(list));
    g_assert_cmpint(qdict_get_int(e, "count"), ==, 2);
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "entries")), ==, 4);
    qobject_unref(ret);

    /* nobody touches 0x2000 */
    ret = debug_ok(qts, "debug-trace", "{'watch': {'address': '0x2000'},"
                   " 'duration-ms': 200}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 0);
    g_assert(qdict_get_bool(ret, "running"));
    /* not the time: a busy host takes a little longer than 0.2 s */
    debug_summary_has(ret, " s: no hits; the guest runs on.");
    qobject_unref(ret);

    debug_check_error(qts, "debug-trace", "{}", "or more of them");
    debug_check_error(qts, "debug-trace", "{'address': '0xf0008',"
                      " 'registers': ['nope']}",
                      "'nope' is not a register; the registers are pc,");
    debug_check_error(qts, "debug-trace", "{'address': '0xf0008',"
                      " 'count': 0}", "count must be 1 to 100000");
    debug_check_error(qts, "debug-trace", "{'address': '0xf0008',"
                      " 'list': 501}", "list must be 0 to 500");
    qtest_quit(qts);
    unlink(bios);
}

/*
 * "vm-power" quit as the last step: the reply, with a screenshot bigger
 * than the socket's buffer, still arrives whole before QEMU ends
 */
static void test_steps_quit(void)
{
    g_autofree uint32_t *noise = g_new(uint32_t, SCR_W * SCR_H);
    StepsVm v;
    Screen s;
    QDict *json;
    bool is_error, image;
    char *text;
    int i;

    steps_vm_start(&v, "-machine pc -vga std");
    s.qts = v.qts;
    screen_setup(&s);
    for (i = 0; i < SCR_W * SCR_H; i++) {
        noise[i] = g_random_int();      /* a PNG of 900 KB */
    }
    qpci_memwrite(s.dev, s.lfb, 0, noise, SCR_W * SCR_H * 4);

    text = steps_call(v.fd, 2, "[{\"tool\": \"screenshot\"}, "
                      "{\"tool\": \"vm-power\", \"args\": "
                      "{\"action\": \"quit\"}}]",
                      &is_error, &image, &json);
    g_assert(!is_error);
    g_assert(image);
    steps_has(text, "\n2. vm-power: quitting", true);
    g_assert_cmpint(qdict_get_int(json, "steps-done"), ==, 2);
    qobject_unref(json);
    g_free(text);
    qtest_wait_qemu(v.qts);
    g_free(s.dev);
    qpci_free_pc(s.bus);
    steps_vm_stop(&v);
}

/*
 * A debug-run step that does not get to its address stops the steps,
 * and a debug-step that does all its steps lets them go on
 */
static void test_steps_debug(void)
{
    g_autofree char *bios = debug_bios();
    g_autofree char *args = g_strdup_printf("-accel tcg -machine pc -bios %s",
                                            bios);
    StepsVm v;
    QDict *json;
    bool is_error, image;
    char *text;

    steps_vm_start(&v, args);
    text = steps_call(v.fd, 2, "[{\"tool\": \"debug-run\", \"args\": "
                      "{\"address\": \"0x12345678\", \"timeout-ms\": 200}}, "
                      "{\"tool\": \"serial-write\", \"args\": "
                      "{\"text\": \"q\"}}]", &is_error, &image, &json);
    g_assert(!is_error);
    g_assert(g_str_has_prefix(text, "stopped after step 1 of 2: the CPU did "
                              "not get there, so the rest did not run\n"));
    g_assert(!qdict_get_bool(qdict_get_qdict(json, "last"), "reached"));
    g_assert(!uart_ready(v.qts));
    qobject_unref(json);
    g_free(text);

    text = steps_call(v.fd, 3, "[{\"tool\": \"debug-step\"}, "
                      "{\"tool\": \"vm-power\", \"args\": "
                      "{\"action\": \"resume\"}}, "
                      "{\"tool\": \"serial-write\", \"args\": "
                      "{\"text\": \"r\"}}]", &is_error, &image, &json);
    g_assert(!is_error);
    g_assert(g_str_has_prefix(text, "ran all 3 steps\n1. debug-step: "));
    g_assert(uart_ready(v.qts));
    g_assert_cmpint(qtest_inb(v.qts, COM1), ==, 'r');
    qobject_unref(json);
    g_free(text);

    steps_vm_stop(&v);
    unlink(bios);
}

/* Match @i of a memory-search result */
static QDict *search_match(QDict *ret, int i)
{
    QListEntry *e;
    int n = 0;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(ret, "matches"), e) {
        if (n++ == i) {
            return qobject_to(QDict, qlist_entry_obj(e));
        }
    }
    g_assert_not_reached();
}

/* The lookups of a debug-symbols result, one to a line */
static char *symbols_lookups(QDict *ret)
{
    GString *s = g_string_new(NULL);
    QListEntry *e;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(ret, "lookups"), e) {
        g_string_append_printf(s, "%s\n",
                               qstring_get_str(qobject_to(QString,
                                                          qlist_entry_obj(e))));
    }
    return g_string_free(s, false);
}

static char *hmp(QTestState *qts, const char *cmd)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'human-monitor-command',"
                           " 'arguments': {'command-line': %s}}", cmd);
    char *out = g_strdup(qdict_get_str(rsp, "return"));

    qobject_unref(rsp);
    return out;
}

/*
 * debug-symbols reads nm and link map lines; the tools then take names
 * for addresses, and show names next to the addresses they print
 */
static void test_debug_symbols(void)
{
    static const char list[] =
        "Symbols from bios:\n"
        "fffffff0 T reset_loop\n"
        "fffffff1 t loop_jump\n"
        "         U printf\n"
        "00001000 00000010 D counter\n"
        "sized_fn T 5000 20\n"
        "[45]\t|0x00002000|0x00000010|OBJT |GLOB |0    |3      |sysv_obj\n"
        "hpux_func           |0x00003000|extern|entry  |$CODE$\n"
        " 0001:00000000       _ms_main          00004000 f   main.obj\n"
        "6000 plain\n"
        "_under T 7000\n"
        ".dot T 8000\n"
        "dot D 9000\n"
        "add T 00001100 00000008\n"
        "00001200 T cafe\n"
        "beef 00001300\n"
        "00000400 A KERNBASE\n";
    static const char want[] =
        "reset_loop = 0xfffffff0 (T)\n"
        "loop_jump+1 = 0xfffffff2 (loop_jump: t)\n"
        "0xfffffff2 = loop_jump+0x1\n"
        "counter = 0x1000 (D, 0x10 bytes)\n"
        "0x100f = counter+0xf\n"
        "0x1010: no symbol there\n"
        "sized_fn = 0x5000 (T, 0x20 bytes)\n"
        "sysv_obj = 0x2000 (D, 0x10 bytes)\n"
        "hpux_func = 0x3000 (T)\n"
        "ms_main = 0x4000 (_ms_main: T)\n"
        "plain = 0x6000 (?)\n"
        "under = 0x7000 (_under: T)\n"
        "dot = 0x9000 (D)\n"
        "add = 0x1100 (T, 0x8 bytes)\n"
        "cafe = 0x1200 (T)\n"
        "beef = 0x1300 (?)\n"
        "KERNBASE = 0x400 (A)\n"
        "0x400: no symbol there\n"
        "nope: no such symbol\n";
    g_autofree char *bios = debug_bios();
    g_autofree char *path = NULL;
    g_autofree char *args = NULL;
    g_autofree char *got = NULL;
    g_autofree char *out = NULL;
    g_autofree char *many = NULL;
    GString *l;
    QTestState *qts;
    QDict *ret, *top;
    int fd, i;

    fd = g_file_open_tmp("mcp-syms-XXXXXX", &path, NULL);
    g_assert(fd >= 0);
    g_assert_cmpint(write(fd, list, strlen(list)), ==, strlen(list));
    close(fd);
    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    args = g_strdup_printf("{'file': '%s', 'lookup': ['reset_loop',"
                           " 'loop_jump+1', '0xfffffff2', 'counter', '0x100f',"
                           " '0x1010', 'sized_fn', 'sysv_obj', 'hpux_func',"
                           " 'ms_main', 'plain', 'under', 'dot', 'add',"
                           " 'cafe', 'beef', 'KERNBASE', '0x400', 'nope']}",
                           path);
    ret = debug_ok(qts, "debug-symbols", args);
    g_assert_cmpint(qdict_get_int(ret, "loaded"), ==, 15);
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 15);
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 2);
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "such as \"Symbols from bios:\""));
    got = symbols_lookups(ret);
    g_assert_cmpstr(got, ==, want);
    qobject_unref(ret);

    /* again: nothing new; and a module at a base */
    ret = debug_ok(qts, "debug-symbols", args);
    g_assert_cmpint(qdict_get_int(ret, "loaded"), ==, 0);
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 15);
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-symbols", "{'text': '0 T mod_start\\n"
                   "10 t mod_fn\\n', 'base': '0x20000',"
                   " 'lookup': ['mod_fn']}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 17);
    g_free(got);
    got = symbols_lookups(ret);
    g_assert_cmpstr(got, ==, "mod_fn = 0x20010 (t)\n");
    qobject_unref(ret);

    /* names in the disassembly, also hmp's, and for the pc */
    ret = debug_ok(qts, "debug-step", "{'count': 2}");
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "0xfffffff1 <loop_jump>:  "));
    g_assert_cmpstr(qdict_get_str(ret, "symbol"), ==, "reset_loop");
    qobject_unref(ret);
    out = hmp(qts, "x /1i 0xfffffff1");
    g_assert(strstr(out, "0xfffffff1 <loop_jump>:  "));

    /*
     * Elsewhere only a symbol's own address gets its name: not an
     * immediate, nor a place inside a symbol (mov ax, [0x1000]; mov ax,
     * 0x1000; mov ax, [0x1004])
     */
    ret = debug_ok(qts, "memory-write", "{'address': '0x2000',"
                   " 'bytes': 'a1 00 10 b8 00 10 a1 04 10'}");
    qobject_unref(ret);
    g_free(out);
    out = hmp(qts, "x /3i 0x2000");
    g_assert(strstr(out, "0x1000 <counter>, %ax"));
    g_assert(strstr(out, "$0x1000, %ax"));
    g_assert(strstr(out, "0x1004, %ax"));

    /* names for addresses to stop at and memory to show */
    ret = debug_ok(qts, "debug-run", "{'address': 'loop_jump',"
                   " 'memory': [{'address': 'counter+4', 'words': 1}]}");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xfffffff1");
    g_assert_cmpstr(qdict_get_str(ret, "symbol"), ==, "loop_jump");
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "reached 0xfffffff1 <loop_jump>"));
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "Memory at 0x1004 <counter+0x4>:"));
    qobject_unref(ret);

    /* a name to stop at is code: .dot, not the data called dot */
    ret = debug_ok(qts, "debug-run", "{'address': 'dot', 'timeout-ms': 100}");
    g_assert(strstr(qdict_get_str(ret, "summary"),
                    "no CPU reached 0x8000 <.dot>"));
    qobject_unref(ret);

    /* the profile names the loop */
    ret = debug_ok(qts, "debug-profile", "{'interval-ms': 300}");
    top = qobject_to(QDict, qlist_peek(qdict_get_qlist(ret, "top")));
    g_free(out);
    out = g_strdup_printf("most at %s <%s>", qdict_get_str(top, "pc"),
                          !strcmp(qdict_get_str(top, "pc"), "0xfffffff0") ?
                          "reset_loop" : "loop_jump");
    g_assert(strstr(qdict_get_str(ret, "summary"), out));
    qobject_unref(ret);

    /* memory-write and memory-search take names too */
    ret = debug_ok(qts, "memory-write", "{'address': 'counter',"
                   " 'bytes': '48 69'}");
    qobject_unref(ret);
    ret = debug_ok(qts, "memory-search", "{'text': 'Hi',"
                   " 'address': 'counter', 'length': 16}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    g_assert_cmpstr(qdict_get_str(search_match(ret, 0), "symbol"), ==,
                    "counter");
    g_assert(strstr(qdict_get_str(ret, "summary"), "0x1000 <counter> ("));
    qobject_unref(ret);

    debug_check_error(qts, "debug-run", "{'address': 'nope'}",
                      "'nope' is not a number or a symbol");
    debug_check_error(qts, "debug-symbols", "{'file': 'x', 'text': 'y'}",
                      "not both");
    debug_check_error(qts, "debug-symbols", "{'base': '1'}",
                      "base goes with file or text");
    debug_check_error(qts, "debug-symbols",
                      "{'file': '/nonexistent/lemu-syms'}",
                      "can't read the symbol list");
    l = g_string_new("{'lookup': [");
    for (i = 0; i < 65; i++) {
        g_string_append_printf(l, "%s'x'", i ? ", " : "");
    }
    g_string_append(l, "]}");
    many = g_string_free(l, false);
    debug_check_error(qts, "debug-symbols", many, "at most 64");

    /* forgotten: names are errors again, with a hint */
    ret = debug_ok(qts, "debug-symbols", "{'clear': true}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 0);
    qobject_unref(ret);
    debug_check_error(qts, "debug-run", "{'address': 'reset_loop'}",
                      "load symbols with debug-symbols");
    g_free(out);
    out = hmp(qts, "x /1i 0xfffffff1");
    g_assert(!strstr(out, "<"));
    qtest_quit(qts);
    unlink(path);
    unlink(bios);
}

/* debug-run at the loop's jmp refuses @cond, saying @want */
static void debug_cond_error(QTestState *qts, const char *cond,
                             const char *want)
{
    g_autofree char *args = g_strdup_printf("{'address': '0xfffffff1',"
                                            " 'condition': '%s'}", cond);

    debug_check_error(qts, "debug-run", args, want);
}

/* debug-run at the loop's jmp until @cond holds, with @skipped others */
static QDict *debug_cond_run(QTestState *qts, const char *cond,
                             int64_t skipped)
{
    g_autofree char *args = g_strdup_printf("{'address': '0xfffffff1',"
                                            " 'condition': '%s'}", cond);
    QDict *ret = debug_ok(qts, "debug-run", args);

    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xfffffff1");
    if (skipped >= 0) {
        g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, skipped);
    }
    return ret;
}

/* The same, where the condition can't be worked out: the guest goes on */
static void debug_cond_fails(QTestState *qts, const char *cond,
                             const char *want)
{
    g_autofree char *args = g_strdup_printf("{'address': '0xfffffff1',"
                                            " 'condition': '%s',"
                                            " 'timeout-ms': 100}", cond);
    QDict *ret = debug_ok(qts, "debug-run", args);

    g_assert(!qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(ret, "running"));
    g_assert_cmpint(qdict_get_int(ret, "skipped"), >, 0);
    debug_summary_has(ret, " times, first because ");
    debug_summary_has(ret, want);
    qobject_unref(ret);
}

/*
 * debug-run and debug-trace count only the hits where a condition holds,
 * as the CPU works it out itself.  The loop BIOS counts in ax, so it
 * gets to the jmp with ax 1, 2, 3...
 */
static void test_debug_condition(void)
{
    g_autofree char *bios = debug_bios();
    g_autofree char *digits = g_strnfill(513, '1');
    g_autoptr(GString) deep = g_string_new("1");
    g_autoptr(GString) parts = g_string_new("1");
    QTestState *qts;
    QDict *ret;
    int i;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);

    debug_cond_error(qts, "eax = 5", "'= 5' does not fit there; compare"
                     " with ==");
    debug_cond_error(qts, "eax == 1 )", "')' does not fit there");
    debug_cond_error(qts, "foo == 1", "'foo' is not a register or a symbol"
                     " (debug-symbols loads them); the registers are pc,"
                     " sp (esp), eax,");
    debug_cond_error(qts, "u24[0] == 1", "'u24[' is no memory read");
    debug_cond_error(qts, "(eax == 1", "a ')' is missing");
    debug_cond_error(qts, "u8[0 == 1", "a ']' is missing");
    debug_cond_error(qts, "u8(eax == 1", "a ')' is missing");
    debug_cond_error(qts, "eax ==", "is missing at the end");
    debug_cond_error(qts, "12ab == 1", "'12ab' is not a number: write hex"
                     " with 0x, or decimal");
    debug_cond_error(qts, digits, "at most 512 characters");
    for (i = 0; i < 40; i++) {
        g_string_prepend_c(deep, '(');
        g_string_append_c(deep, ')');
    }
    debug_cond_error(qts, deep->str, "nests deeper than 32");
    for (i = 0; i < 70; i++) {
        g_string_append(parts, "+1");
    }
    debug_cond_error(qts, parts->str, "has more than 128 parts");

    /* ax 1 to 4 do not stop it */
    ret = debug_cond_run(qts, "(eax & 0xffff) == 5", 4);
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 1);
    g_assert_cmpint(debug_reg(ret, "AX") & 0xffff, ==, 5);
    debug_summary_has(ret, "CPU 0 reached 0xfffffff1 (the condition was"
                      " false 4 times); the VM is stopped");
    qobject_unref(ret);

    /* only the arrivals that meet it count */
    ret = debug_ok(qts, "debug-run", "{'address': '0xfffffff1', 'hits': 2,"
                   " 'condition': '(eax & 1) == 0'}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 2);
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 1);
    g_assert_cmpint(debug_reg(ret, "AX") & 0xffff, ==, 8);
    debug_summary_has(ret, "(arrival 2; the condition was false 1 time)");
    qobject_unref(ret);

    ret = debug_ok(qts, "debug-trace", "{'address': '0xfffffff1', 'count': 3,"
                   " 'registers': ['eax'], 'condition': '(eax & 3) == 0'}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 3);
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 9);
    g_assert(qdict_get_bool(ret, "running"));
    debug_summary_has(ret, "3 hits, as many as asked for; the condition was"
                      " false 9 times; the guest runs on.");
    debug_summary_has(ret, "#1 CPU 0 at 0xfffffff1: eax=0xc\n"
                      "#2 CPU 0 at 0xfffffff1: eax=0x10\n"
                      "#3 CPU 0 at 0xfffffff1: eax=0x14");
    qobject_unref(ret);

    /* a hit where it can't be worked out does not stop the VM */
    debug_cond_fails(qts, "eax / 0 == 1", "it divided by zero");
    debug_cond_fails(qts, "u8[0x7fffffffff] == 1",
                     "memory at 0x7fffffffff could not be read");
    debug_cond_fails(qts, "xmm0 == 0",
                     "register xmm0 is not a number of up to 64 bits");

    /* the guest ran on: from a known ax */
    qobject_unref(debug_cond_run(qts, "u16(eax) == 0x7ff0", -1));

    /* signed, ax goes negative at 0x8000 */
    ret = debug_cond_run(qts, "s16(eax) < 0", 15);
    g_assert_cmpint(debug_reg(ret, "AX") & 0xffff, ==, 0x8000);
    qobject_unref(ret);
    ret = debug_cond_run(qts, "u16($eax) == 0x8005 && s8(0xff) == -1 &&"
                         " s8(0x80) >> 4 == s8(0xf8) && -7 / 2 != -3 &&"
                         " s32(-7) / 2 == -3 && s32(-7) % 2 == -1 &&"
                         " s64(0x8000000000000000) / -1 == 0x8000000000000000"
                         " && 1 < 2 < 3 && !(2 > 3) && ~0 == -1", 4);
    g_assert_cmpint(debug_reg(ret, "AX") & 0xffff, ==, 0x8005);
    qobject_unref(ret);

    /* memory, as the CPU sees it: the jmp itself */
    ret = debug_cond_run(qts, "u8[0xfffffff1] == 0xeb && s8[pc + 1] == -3 &&"
                         " u16[pc] == 0xfdeb && u32[0xfffffff0] == 0xf4fdeb40"
                         " && u64[0xfffffff0] == 0xf4f4f4f4f4fdeb40 &&"
                         " (eax & 0xff) == 0x10", 10);
    qobject_unref(ret);

    /* symbols are their addresses */
    ret = debug_ok(qts, "debug-symbols", "{'text': 'fffffff1 T loop_jump\\n'}");
    qobject_unref(ret);
    ret = debug_cond_run(qts, "pc == loop_jump && (eax & 0xff) == 0x20", 15);
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-symbols", "{'clear': true}");
    qobject_unref(ret);

    /* without one, no count */
    ret = debug_ok(qts, "debug-run", "{'address': '0xfffffff1'}");
    g_assert(!qdict_haskey(ret, "skipped"));
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(bios);
}

/*
 * A condition on watched memory is worked out after the access; on an
 * exception, at the first instruction of its handler
 */
static void test_debug_condition_hits(void)
{
    g_autofree char *watch = debug_bios_watch();
    g_autofree char *fault = debug_bios_fault();
    QTestState *qts;
    QDict *ret;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", watch);
    ret = debug_ok(qts, "debug-run", "{'watch': {'address': '0x1000',"
                   " 'access': 'write'}, 'condition': 'u16(eax) == 7 &&"
                   " u16[0x1000] == 7'}");
    debug_check_watch(ret, "write", WATCH_WRITER, WATCH_READER);
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 6);
    qobject_unref(ret);

    /*
     * At the writer with ax 8, and its write: two hits that do not meet
     * it.  The CPU runs the write again for the watchpoint, but that is
     * not one more.
     */
    ret = debug_ok(qts, "debug-run", "{'address': '0xf0008', 'watch':"
                   " {'address': '0x1000', 'access': 'write'},"
                   " 'condition': 'u16(eax) == 9'}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert(!qdict_haskey(ret, "watch"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xf0008");
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 2);
    qobject_unref(ret);

    /*
     * The CPU steps past the writer first, and its write stops it before
     * it looks at the condition itself: debug-run looks for it
     */
    ret = debug_ok(qts, "debug-run", "{'address': '0xf0008', 'watch':"
                   " {'address': '0x1000', 'access': 'write'},"
                   " 'condition': 'u16(eax) == 11'}");
    g_assert(!qdict_haskey(ret, "watch"));
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 3);
    g_assert_cmpint(debug_reg(ret, "AX") & 0xffff, ==, 11);
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run", "{'address': '0xf0008', 'watch':"
                   " {'address': '0x1000', 'access': 'write'},"
                   " 'condition': 'u16(eax) == 11'}");
    debug_check_watch(ret, "write", WATCH_WRITER, WATCH_READER);
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 0);
    qobject_unref(ret);
    qtest_quit(qts);

    /* in the handler, the CPU has pushed flags, cs and ip */
    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", fault);
    ret = debug_ok(qts, "debug-run", "{'exception': {}, 'condition':"
                   " 'esp == 0x7bfa && u16[esp] == 0x1a'}");
    g_assert(qdict_get_bool(ret, "reached"));
    debug_check_excp(ret, 0, FAULT_DIV, FAULT_HANDLER);
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 0);
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-run", "{'exception': {}, 'condition':"
                   " 'esp == 0x7c00', 'timeout-ms': 200}");
    g_assert(!qdict_get_bool(ret, "reached"));
    g_assert(qdict_get_bool(ret, "running"));
    g_assert_cmpint(qdict_get_int(ret, "skipped"), >, 0);
    debug_summary_has(ret, "no CPU took an exception in 0.2 s (the"
                      " condition was false ");
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(watch);
    unlink(fault);
}

/*
 * For a 64-bit MIPS, which starts at 0xffffffffbfc00000: addiu $t0,
 * $t0, 1, then b back to it, with a nop in its delay slot.  The words
 * are big-endian: Malta swaps them for a little-endian CPU.
 */
static char *debug_bios_mips(void)
{
    static const uint8_t code[] = {
        0x25, 0x08, 0x00, 0x01, 0x10, 0x00, 0xff, 0xfe, 0x00, 0x00, 0x00, 0x00,
    };
    g_autofree uint8_t *rom = g_malloc0(64 * KiB);
    char *path = NULL;
    int fd = g_file_open_tmp("mcp-bios-XXXXXX", &path, NULL);

    g_assert(fd >= 0);
    memcpy(rom, code, sizeof(code));
    g_assert_cmpint(write(fd, rom, 64 * KiB), ==, 64 * KiB);
    close(fd);
    return path;
}

/*
 * A 64-bit CPU that runs a 32-bit system may extend its addresses with
 * the sign, as MIPS does: a 32-bit symbol list still names them
 */
static void test_debug_symbols_sign(void)
{
    g_autofree char *bios = debug_bios_mips();
    g_autofree char *got = NULL;
    g_autofree char *out = NULL;
    const char *back;
    QTestState *qts;
    QDict *ret;

    qts = qtest_initf("-accel tcg -machine malta -nodefaults -bios %s -S",
                      bios);
    ret = debug_ok(qts, "debug-symbols", "{'text': 'bfc00000 T loop\\n"
                   "bfc00004 t loop_back\\n', 'lookup': ['loop_back+4',"
                   " '0xffffffffbfc00008', '0xbfc00008']}");
    got = symbols_lookups(ret);
    g_assert_cmpstr(got, ==,
                    "loop_back+4 = 0xffffffffbfc00008 (loop_back: t)\n"
                    "0xffffffffbfc00008 = loop_back+0x4\n"
                    "0xbfc00008 = loop_back+0x4\n");
    qobject_unref(ret);

    ret = debug_ok(qts, "debug-run", "{'address': 'loop_back'}");
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xffffffffbfc00004");
    g_assert_cmpstr(qdict_get_str(ret, "symbol"), ==, "loop_back");
    qobject_unref(ret);
    out = hmp(qts, "x /2i 0xffffffffbfc00000");
    g_assert(strstr(out, "0xffffffffbfc00000 <loop>:"));
    back = strstr(out, "0xffffffffbfc00004 <loop_back>:");
    g_assert(back);
    /* the branch to loop, however the disassembler writes the address */
    g_assert(strstr(back, " <loop>"));
    qtest_quit(qts);
    unlink(bios);
}

/*
 * Conditions on a 64-bit MIPS: registers are rN, the pc and symbols
 * extend the sign.  The loop gets to the branch with t0 (r8) 1, 2, 3...
 * Its blocks end by looking up the next one, which must not count an
 * arrival twice.
 */
static void test_debug_condition_mips(void)
{
    g_autofree char *bios = debug_bios_mips();
    QTestState *qts;
    QDict *ret;

    qts = qtest_initf("-accel tcg -machine malta -nodefaults -bios %s -S",
                      bios);
    ret = debug_ok(qts, "debug-symbols", "{'text': 'bfc00004 t loop_back'}");
    qobject_unref(ret);

    ret = debug_ok(qts, "debug-run", "{'address': 'loop_back', 'condition':"
                   " 'r8 == 5 && pc == loop_back && pc == 0xffffffffbfc00004"
                   " && u32[pc] == 0x1000fffe'}");
    g_assert(qdict_get_bool(ret, "reached"));
    g_assert_cmpstr(qdict_get_str(ret, "pc"), ==, "0xffffffffbfc00004");
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 4);
    qobject_unref(ret);

    /* from the stop: 6 meets it, 7 does not, 8 does */
    ret = debug_ok(qts, "debug-trace", "{'address': 'loop_back', 'count': 2,"
                   " 'registers': ['r8'], 'condition': '(r8 & 1) == 0'}");
    g_assert_cmpint(qdict_get_int(ret, "hits"), ==, 2);
    g_assert_cmpint(qdict_get_int(ret, "skipped"), ==, 1);
    debug_summary_has(ret, "#1 CPU 0 at 0xffffffffbfc00004 <loop_back>:"
                      " r8=0x6\n#2 CPU 0 at 0xffffffffbfc00004 <loop_back>:"
                      " r8=0x8");
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(bios);
}

static int64_t search_count(QTestState *qts, const char *args)
{
    QDict *ret = debug_ok(qts, "memory-search", args);
    int64_t count = qdict_get_int(ret, "count");

    qobject_unref(ret);
    return count;
}

/*
 * memory-search finds text and bytes in RAM and ROM, also across the
 * pieces it copies, and never reads a device
 */
static void test_memory_search(void)
{
    static const char wide[] = { 'N', 0, 'T', 0, ' ', 0, 'O', 0, 'S', 0 };
    g_autofree char *bios = debug_bios();
    g_autofree char *big = NULL;
    QTestState *qts;
    QDict *ret, *m;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);
    qtest_memwrite(qts, 0x2000, "Hello, LEMU", 11);
    /* across the 64 KiB pieces it copies */
    qtest_memwrite(qts, 0xfffd, "Chunky", 6);
    qtest_memwrite(qts, 0x3000, wide, sizeof(wide));

    /* all RAM and ROM */
    ret = debug_ok(qts, "memory-search", "{'text': 'Hello'}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    g_assert_cmpint(qdict_get_int(ret, "searched"), >=, 128 * MiB);
    m = search_match(ret, 0);
    g_assert_cmpstr(qdict_get_str(m, "address"), ==, "0x2000");
    g_assert_cmpstr(qdict_get_str(m, "region"), ==, "pc.ram");
    g_assert(!qdict_haskey(m, "physical"));
    g_assert(g_str_has_prefix(qdict_get_str(m, "bytes"),
                              "48 65 6c 6c 6f 2c 20 4c"));
    g_assert(g_str_has_prefix(qdict_get_str(m, "text"), "Hello, LEMU."));
    g_assert(strstr(qdict_get_str(ret, "summary"), "|Hello, LEMU."));
    qobject_unref(ret);

    ret = debug_ok(qts, "memory-search", "{'text': 'Chunky'}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    g_assert_cmpstr(qdict_get_str(search_match(ret, 0), "address"), ==,
                    "0xfffd");
    qobject_unref(ret);

    g_assert_cmpint(search_count(qts, "{'text': 'HELLO'}"), ==, 0);
    g_assert_cmpint(search_count(qts, "{'text': 'hELLO, lemu',"
                                 " 'ignore-case': true}"), ==, 1);

    /* UTF-16, as Windows NT keeps its strings */
    ret = debug_ok(qts, "memory-search", "{'text': 'nt os', 'wide': true,"
                   " 'ignore-case': true}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    m = search_match(ret, 0);
    g_assert_cmpstr(qdict_get_str(m, "address"), ==, "0x3000");
    g_assert(g_str_has_prefix(qdict_get_str(m, "text"), "NT OS"));
    qobject_unref(ret);
    g_assert_cmpint(search_count(qts, "{'text': 'nt os', 'wide': true}"),
                    ==, 0);

    /* the reset code, in both places the BIOS shows */
    ret = debug_ok(qts, "memory-search", "{'bytes': '40 eb fd'}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 2);
    g_assert_cmpstr(qdict_get_str(search_match(ret, 0), "address"), ==,
                    "0xffff0");
    m = search_match(ret, 1);
    g_assert_cmpstr(qdict_get_str(m, "address"), ==, "0xfffffff0");
    g_assert_cmpstr(qdict_get_str(m, "region"), ==, "pc.bios");
    qobject_unref(ret);

    /* the hlt filling the BIOS: counting stops, max lists fewer */
    ret = debug_ok(qts, "memory-search", "{'bytes': 'f4f4', 'max': 3}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 100000);
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "matches")), ==, 3);
    g_assert(strstr(qdict_get_str(ret, "summary"), "or more"));
    qobject_unref(ret);
    ret = debug_ok(qts, "memory-search", "{'bytes': '40eb', 'max': 0}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 2);
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "matches")), ==, 0);
    qobject_unref(ret);

    /* a range: virtual (paging is off), then physical */
    ret = debug_ok(qts, "memory-search", "{'text': 'Hello',"
                   " 'address': '0x1000', 'length': 4101}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    m = search_match(ret, 0);
    g_assert_cmpstr(qdict_get_str(m, "address"), ==, "0x2000");
    g_assert_cmpstr(qdict_get_str(m, "physical"), ==, "0x2000");
    qobject_unref(ret);
    /* the match must fit in the range, and start in it */
    g_assert_cmpint(search_count(qts, "{'text': 'Hello', 'address': '4096',"
                                 " 'length': 4100, 'physical': true}"), ==, 0);
    g_assert_cmpint(search_count(qts, "{'text': 'Hello',"
                                 " 'address': '0x2001', 'physical': true}"),
                    ==, 0);
    g_assert_cmpint(search_count(qts, "{'text': 'Hello',"
                                 " 'address': '0x2000', 'physical': true}"),
                    ==, 1);

    /* a device is never read */
    ret = debug_ok(qts, "memory-search", "{'bytes': '00',"
                   " 'address': '0xfec00000', 'length': 4096,"
                   " 'physical': true}");
    g_assert_cmpint(qdict_get_int(ret, "searched"), ==, 0);
    qobject_unref(ret);
    ret = debug_ok(qts, "memory-search", "{'bytes': '00',"
                   " 'address': '0xfec00000', 'length': 4096}");
    g_assert_cmpint(qdict_get_int(ret, "searched"), ==, 0);
    qobject_unref(ret);

    debug_check_error(qts, "memory-search", "{}", "give bytes, text or value");
    debug_check_error(qts, "memory-search", "{'bytes': '00', 'text': 'a'}",
                      "not more");
    debug_check_error(qts, "memory-search", "{'bytes': '00', 'wide': true}",
                      "go with text");
    debug_check_error(qts, "memory-search", "{'text': ''}", "empty");
    debug_check_error(qts, "memory-search", "{'text': 'a', 'length': 16}",
                      "goes with address");
    debug_check_error(qts, "memory-search", "{'text': 'a', 'max': 501}",
                      "max must be");
    debug_check_error(qts, "memory-search", "{'text': 'a', 'address': 'zz'}",
                      "not a number");
    debug_check_error(qts, "memory-search", "{'text': 'a',"
                      " 'address': '0x1000', 'length': 0}", "at least 1");
    debug_check_error(qts, "memory-search", "{'text': 'a',"
                      " 'address': '0x1000', 'length': 8589934592}",
                      "at most 4 GiB");
    big = g_strdup_printf("{'bytes': '%0514d'}", 0);
    debug_check_error(qts, "memory-search", big, "at most 256 bytes");
    qtest_quit(qts);
    unlink(bios);
}

/*
 * memory-search finds a number as the CPU keeps it, and refine narrows
 * the places down to the ones whose value changed, or that hold a new one
 */
static void test_memory_search_refine(void)
{
    g_autofree char *bios = debug_bios();
    QTestState *qts;
    QDict *ret, *m;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s -S", bios);
    debug_check_error(qts, "memory-search", "{'refine': true}",
                      "needs a memory-search before it");
    qtest_writel(qts, 0x4000, 0x12345678);
    qtest_writel(qts, 0x5000, 0x12345678);
    qtest_writel(qts, 0x6000, 0x12345678);

    /* little-endian, as this CPU keeps it */
    ret = debug_ok(qts, "memory-search", "{'value': '305419896'}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 3);
    g_assert(!qdict_haskey(ret, "places"));
    m = search_match(ret, 1);
    g_assert_cmpstr(qdict_get_str(m, "address"), ==, "0x5000");
    g_assert(g_str_has_prefix(qdict_get_str(m, "bytes"), "78 56 34 12 00"));
    g_assert(!qdict_haskey(m, "before"));
    debug_summary_has(ret, "305419896 is 78 56 34 12 in memory. Found 3 in"
                      " all RAM and ROM");
    debug_summary_has(ret, "search for the new one with refine: true.");
    qobject_unref(ret);

    /* nothing changed yet */
    ret = debug_ok(qts, "memory-search", "{'refine': true, 'changed': false}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 3);
    g_assert_cmpint(qdict_get_int(ret, "places"), ==, 3);
    g_assert_cmpint(qdict_get_int(ret, "searched"), ==, 12);
    debug_summary_has(ret, "Kept 3 of the 3 places the last search found;"
                      " they stayed the same:\n0x4000 (pc.ram): 78 56 34 12");
    debug_summary_has(ret, "|xV4.............|  was 78 56 34 12\n");
    qobject_unref(ret);
    ret = debug_ok(qts, "memory-search", "{'refine': true}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 0);
    debug_summary_has(ret, "None of the 3 places the last search found"
                      " changed. To start again, search without refine.");
    qobject_unref(ret);
    debug_check_error(qts, "memory-search", "{'refine': true}",
                      "found nothing to refine");

    /* two of them change */
    g_assert_cmpint(search_count(qts, "{'value': '0x12345678'}"), ==, 3);
    qtest_writel(qts, 0x5000, 0x12345679);
    qtest_writel(qts, 0x6000, 0x12345679);
    ret = debug_ok(qts, "memory-search", "{'refine': true}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 2);
    m = search_match(ret, 0);
    g_assert_cmpstr(qdict_get_str(m, "address"), ==, "0x5000");
    g_assert_cmpstr(qdict_get_str(m, "before"), ==, "78 56 34 12");
    g_assert(g_str_has_prefix(qdict_get_str(m, "bytes"), "79 56 34 12 00"));
    debug_summary_has(ret, "Kept 2 of the 3 places the last search found;"
                      " they changed:\n");
    debug_summary_has(ret, "Refine again when the value changes again.");
    qobject_unref(ret);

    /* one of those changes again: the new value finds the other */
    qtest_writel(qts, 0x6000, 0x1234567a);
    ret = debug_ok(qts, "memory-search", "{'refine': true,"
                   " 'value': '0x12345679'}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    g_assert_cmpint(qdict_get_int(ret, "places"), ==, 2);
    m = search_match(ret, 0);
    g_assert_cmpstr(qdict_get_str(m, "address"), ==, "0x5000");
    g_assert_cmpstr(qdict_get_str(m, "before"), ==, "79 56 34 12");
    debug_summary_has(ret, "Kept 1 of the 2 places the last search found;"
                      " it holds 0x12345679 (79 56 34 12) now:\n0x5000");
    qobject_unref(ret);
    ret = debug_ok(qts, "memory-search", "{'refine': true, 'value': '7'}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 0);
    g_assert_cmpint(qdict_get_int(ret, "places"), ==, 1);
    debug_summary_has(ret, "The place the last search found does not hold 7"
                      " (07 00 00 00) now.");
    qobject_unref(ret);

    /* a virtual search: refine looks through the same CPU's MMU */
    ret = debug_ok(qts, "memory-search", "{'value': '0x12345679',"
                   " 'address': '0x4000', 'length': 12288}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    qobject_unref(ret);
    qtest_writel(qts, 0x5000, 0x1234567b);
    ret = debug_ok(qts, "memory-search", "{'refine': true}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    m = search_match(ret, 0);
    g_assert_cmpstr(qdict_get_str(m, "address"), ==, "0x5000");
    g_assert_cmpstr(qdict_get_str(m, "physical"), ==, "0x5000");
    g_assert(g_str_has_prefix(qdict_get_str(m, "bytes"), "7b 56 34 12"));
    qobject_unref(ret);

    /* text: a refine finds as many bytes as it is given */
    qtest_memwrite(qts, 0x7000, "count 1", 7);
    qtest_memwrite(qts, 0x7100, "count 1", 7);
    g_assert_cmpint(search_count(qts, "{'text': 'count 1'}"), ==, 2);
    qtest_memwrite(qts, 0x7106, "2", 1);
    ret = debug_ok(qts, "memory-search", "{'refine': true,"
                   " 'text': 'COUNT 2', 'ignore-case': true}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    m = search_match(ret, 0);
    g_assert_cmpstr(qdict_get_str(m, "address"), ==, "0x7100");
    g_assert_cmpstr(qdict_get_str(m, "before"), ==, "63 6f 75 6e 74 20 31");
    debug_summary_has(ret, "it holds \"COUNT 2\" now");
    qobject_unref(ret);

    /* other sizes, and negative numbers */
    qtest_writew(qts, 0x8000, 0xfffe);
    ret = debug_ok(qts, "memory-search", "{'value': '-2', 'size': 2}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 1);
    g_assert_cmpstr(qdict_get_str(search_match(ret, 0), "address"), ==,
                    "0x8000");
    qobject_unref(ret);
    qtest_writeq(qts, 0x9000, 0x1122334455667788ULL);
    g_assert_cmpint(search_count(qts, "{'value': '0x1122334455667788',"
                                 " 'size': 8}"), ==, 1);
    g_assert_cmpint(search_count(qts, "{'value': '-128', 'size': 1,"
                                 " 'address': '0x9000', 'length': 8}"), ==, 0);

    /* the places a search stopped counting at */
    g_assert_cmpint(search_count(qts, "{'bytes': 'f4f4', 'max': 0}"), ==,
                    100000);
    ret = debug_ok(qts, "memory-search", "{'refine': true, 'max': 0}");
    g_assert_cmpint(qdict_get_int(ret, "count"), ==, 0);
    g_assert_cmpint(qdict_get_int(ret, "places"), ==, 100000);
    debug_summary_has(ret, "stopped counting at 100000 places");
    qobject_unref(ret);

    debug_check_error(qts, "memory-search", "{'value': '256', 'size': 1}",
                      "does not fit in 1 byte");
    debug_check_error(qts, "memory-search", "{'value': '-129', 'size': 1}",
                      "does not fit in 1 byte");
    debug_check_error(qts, "memory-search", "{'value': '4294967296'}",
                      "does not fit in 4 bytes");
    debug_check_error(qts, "memory-search", "{'value': '1', 'size': 3}",
                      "size must be 1, 2, 4 or 8");
    debug_check_error(qts, "memory-search", "{'value': '12ab'}",
                      "not a number");
    debug_check_error(qts, "memory-search", "{'text': 'a', 'size': 2}",
                      "size goes with value");
    debug_check_error(qts, "memory-search", "{'value': '1', 'wide': true}",
                      "go with text");
    debug_check_error(qts, "memory-search", "{'value': '1', 'bytes': '01'}",
                      "not more");
    debug_check_error(qts, "memory-search", "{'text': 'a', 'changed': true}",
                      "changed goes with refine");
    debug_check_error(qts, "memory-search", "{'refine': true, 'value': '1',"
                      " 'changed': true}", "changed goes with refine");
    debug_check_error(qts, "memory-search", "{'refine': true,"
                      " 'address': '0x1000'}", "give no address");
    qtest_quit(qts);
    unlink(bios);
}

/*
 * A BIOS that waits in a loop for the word at 0x500 to be other than
 * 0, then clears it and counts at 0x502, in a block of its own
 */
static char *debug_bios_cover(void)
{
    static const uint8_t code[] = {
        0xa1, 0x00, 0x05,                   /* f0100: mov ax, [0x500] */
        0x85, 0xc0,                         /* f0103: test ax, ax */
        0x75, 0x02,                         /* f0105: jnz f0109 */
        0xeb, 0xf7,                         /* f0107: jmp f0100 */
        0xc7, 0x06, 0x00, 0x05, 0x00, 0x00, /* f0109: mov [0x500], 0 */
        0xff, 0x06, 0x02, 0x05,             /* f010f: inc [0x502] */
        0xeb, 0xeb,                         /* f0113: jmp f0100 */
    };
    static const uint8_t reset[] = {
        0xea, 0x00, 0x01, 0x00, 0xf0,       /* jmp f000:0100 */
    };
    g_autofree uint8_t *rom = g_malloc(64 * KiB);
    char *path = NULL;
    int fd = g_file_open_tmp("mcp-bios-XXXXXX", &path, NULL);

    g_assert(fd >= 0);
    memset(rom, 0xf4, 64 * KiB);
    memcpy(rom + 0x100, code, sizeof(code));
    memcpy(rom + 0xfff0, reset, sizeof(reset));
    g_assert_cmpint(write(fd, rom, 64 * KiB), ==, 64 * KiB);
    close(fd);
    return path;
}

/* Write the word that BIOS waits for, and wait till it counted it */
static void cover_poke(QTestState *qts)
{
    uint16_t count = qtest_readw(qts, 0x502);
    int i;

    qtest_writew(qts, 0x500, 1);
    for (i = 0; i < 10000 && qtest_readw(qts, 0x502) == count; i++) {
        g_usleep(1000);
    }
    g_assert_cmpint(qtest_readw(qts, 0x502), ==, (uint16_t)(count + 1));
}

static QDict *cover_range(QDict *ret)
{
    return qobject_to(QDict, qlist_peek(qdict_get_qlist(ret, "ranges")));
}

/*
 * debug-coverage leaves out the code that runs anyway and finds the
 * block that handles the word; refine keeps it or drops it
 */
static void test_debug_coverage(void)
{
    g_autofree char *bios = debug_bios_cover();
    QTestState *qts;
    QDict *ret, *r;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s", bios);
    debug_check_error(qts, "debug-coverage", "{'action': 'stop'}",
                      "nothing is recording");
    ret = debug_ok(qts, "debug-coverage", "{'action': 'start',"
                   " 'quiet-ms': 0}");
    g_assert(qdict_get_bool(ret, "recording"));
    g_assert(!qdict_haskey(ret, "ran"));
    debug_summary_has(ret, "No quiet part. Recording now");
    qobject_unref(ret);
    debug_check_error(qts, "debug-coverage", "{'action': 'stop',"
                      " 'refine': true}", "stop once without refine first");
    qobject_unref(debug_ok(qts, "debug-coverage", "{'action': 'stop'}"));

    /* once the loop runs, it is all that runs while quiet */
    cover_poke(qts);
    ret = debug_ok(qts, "debug-coverage", "{'action': 'start',"
                   " 'quiet-ms': 300}");
    g_assert(qdict_get_bool(ret, "recording"));
    g_assert_cmpint(qdict_get_int(ret, "ran"), ==, 2);
    g_assert_cmpint(qdict_get_int(ret, "milliseconds"), >=, 300);
    debug_summary_has(ret, " ms), 2 blocks of code ran; stop leaves them"
                      " out. Recording now");
    qobject_unref(ret);
    cover_poke(qts);
    ret = debug_ok(qts, "debug-coverage", "{'action': 'stop'}");
    g_assert(!qdict_get_bool(ret, "recording"));
    g_assert_cmpint(qdict_get_int(ret, "ran"), ==, 3);
    g_assert_cmpint(qdict_get_int(ret, "quiet"), ==, 2);
    g_assert_cmpint(qdict_get_int(ret, "blocks"), ==, 1);
    r = cover_range(ret);
    g_assert_cmpstr(qdict_get_str(r, "address"), ==, "0xf0109");
    g_assert_cmpstr(qdict_get_str(r, "end"), ==, "0xf0114");
    g_assert_cmpstr(qdict_get_str(r, "physical"), ==, "0xf0109");
    g_assert_cmpint(qdict_get_int(r, "blocks"), ==, 1);
    g_assert_cmpint(qdict_get_int(r, "runs"), ==, 1);
    debug_summary_has(ret, "3 blocks of code ran; 2 of them ran in the quiet"
                      " part too and are left out.\nOn the list: 1 block,"
                      " in 1 range by address:\n0xf0109..0xf0114"
                      " (physical 0xf0109): 1 block, ran 1 time\n");
    debug_summary_has(ret, "give its address to debug-run.");
    qobject_unref(ret);

    /* the same again: it stays */
    qobject_unref(debug_ok(qts, "debug-coverage", "{'action': 'start',"
                           " 'quiet-ms': 0}"));
    cover_poke(qts);
    cover_poke(qts);
    ret = debug_ok(qts, "debug-coverage", "{'action': 'stop',"
                   " 'refine': true}");
    g_assert(!qdict_haskey(ret, "quiet"));
    g_assert_cmpint(qdict_get_int(ret, "blocks"), ==, 1);
    g_assert_cmpint(qdict_get_int(cover_range(ret), "runs"), ==, 2);
    debug_summary_has(ret, "Of the 1 block on the list, 1 ran again: it"
                      " stays on the list, in 1 range by address:\n");
    qobject_unref(ret);

    /* nothing happens: it did not run, so it stays */
    qobject_unref(debug_ok(qts, "debug-coverage", "{'action': 'start',"
                           " 'quiet-ms': 0}"));
    ret = debug_ok(qts, "debug-coverage", "{'action': 'stop',"
                   " 'refine': true, 'ran': false}");
    g_assert_cmpint(qdict_get_int(ret, "blocks"), ==, 1);
    debug_summary_has(ret, "Of the 1 block on the list, 1 did not run: it"
                      " stays on the list");
    qobject_unref(ret);

    /* it runs: it goes */
    qobject_unref(debug_ok(qts, "debug-coverage", "{'action': 'start',"
                           " 'quiet-ms': 0}"));
    cover_poke(qts);
    ret = debug_ok(qts, "debug-coverage", "{'action': 'stop',"
                   " 'refine': true, 'ran': false}");
    g_assert_cmpint(qdict_get_int(ret, "blocks"), ==, 0);
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "ranges")), ==, 0);
    debug_summary_has(ret, "Of the 1 block on the list, every one ran. The"
                      " list is empty");
    qobject_unref(ret);

    debug_check_error(qts, "debug-coverage", "{'action': 'stop'}",
                      "nothing is recording");
    debug_check_error(qts, "debug-coverage", "{'action': 'start',"
                      " 'quiet-ms': 60001}", "quiet-ms must be 0 to 60000");
    debug_check_error(qts, "debug-coverage", "{'action': 'start',"
                      " 'max': 5}", "go with stop");
    debug_check_error(qts, "debug-coverage", "{'action': 'stop',"
                      " 'quiet-ms': 5}", "quiet-ms goes with start");
    debug_check_error(qts, "debug-coverage", "{'action': 'stop',"
                      " 'ran': false}", "ran goes with refine");
    debug_check_error(qts, "debug-coverage", "{'action': 'stop',"
                      " 'max': 501}", "max must be 0 to 500");
    qtest_qmp_assert_success(qts, "{'execute': 'stop'}");
    debug_check_error(qts, "debug-coverage", "{'action': 'start'}",
                      "the VM is paused");
    qtest_quit(qts);
    unlink(bios);
}

/* The PC speaker plays 1 kHz while @on */
static void sound_beep(QTestState *qts, bool on)
{
    uint8_t ctl = qtest_inb(qts, 0x61);

    if (on) {
        qtest_outb(qts, 0x43, 0xb6);            /* PIT channel 2, mode 3 */
        qtest_outb(qts, 0x42, 1193 & 0xff);     /* 1193182 Hz / 1193 */
        qtest_outb(qts, 0x42, 1193 >> 8);
        qtest_outb(qts, 0x61, ctl | 3);         /* gate and speaker on */
    } else {
        qtest_outb(qts, 0x61, ctl & ~3);
    }
}

/* sound hears a beep of the PC speaker, and how long it was */
static void test_sound(void)
{
    g_autofree char *bios = debug_bios_cover();
    QTestState *qts;
    QDict *ret, *h;
    QList *l;

    qts = qtest_init("-machine pc -nodefaults -vga none");
    debug_check_error(qts, "sound", "{'action': 'start'}",
                      "this VM has no sound to hear: it has no audiodev");
    qtest_quit(qts);

    qts = qtest_initf("-accel tcg -machine pc,pcspk-audiodev=snd"
                      " -nodefaults -vga none -audiodev none,id=snd"
                      " -bios %s", bios);
    debug_check_error(qts, "sound", "{'action': 'stop'}",
                      "it is not listening");
    debug_check_error(qts, "sound", "{'action': 'start', 'quiet-ms': 0}",
                      "timeout-ms and quiet-ms go with wait");
    debug_check_error(qts, "sound", "{'action': 'wait',"
                      " 'threshold-db': -40}", "threshold-db goes with start");
    debug_check_error(qts, "sound", "{'action': 'start',"
                      " 'threshold-db': 0}", "threshold-db must be -90");
    debug_check_error(qts, "sound", "{'action': 'wait', 'quiet-ms': -1}",
                      "quiet-ms must be 0 to 60000");

    ret = debug_ok(qts, "sound", "{'action': 'start'}");
    g_assert(qdict_get_bool(ret, "listening"));
    debug_summary_has(ret, "Listening to audiodev 'snd' (none); audio"
                      " quieter than -50 dBFS counts as silence. Now do");
    qobject_unref(ret);

    /* the speaker is off */
    ret = debug_ok(qts, "sound", "{'action': 'wait', 'timeout-ms': 300}");
    g_assert(!qdict_get_bool(ret, "matched"));
    g_assert(!qdict_haskey(ret, "sounds"));
    debug_summary_has(ret, "No sound in ");
    debug_summary_has(ret, "the sound devices played nothing");
    qobject_unref(ret);

    /* a beep: wait for it, then for the quiet after it */
    sound_beep(qts, true);
    ret = debug_ok(qts, "sound", "{'action': 'wait', 'quiet-ms': 0,"
                   " 'timeout-ms': 10000}");
    g_assert(qdict_get_bool(ret, "matched"));
    debug_summary_has(ret, "Heard 1 sound; the last one plays now");
    qobject_unref(ret);
    g_usleep(400 * 1000);
    sound_beep(qts, false);
    ret = debug_ok(qts, "sound", "{'action': 'wait', 'quiet-ms': 300,"
                   " 'timeout-ms': 10000}");
    g_assert(qdict_get_bool(ret, "matched"));
    l = qdict_get_qlist(ret, "sounds");
    g_assert_cmpint(qlist_size(l), ==, 1);
    h = qobject_to(QDict, qlist_peek(l));
    g_test_message("beep: %s", qdict_get_str(ret, "summary"));
    g_assert_cmpint(qdict_get_int(h, "length-ms"), >=, 350);
    g_assert_cmpint(qdict_get_int(h, "length-ms"), <, 3000);
    g_assert_cmpfloat(qdict_get_double(h, "peak-db"), >, -10);
    g_assert_cmpfloat(qdict_get_double(h, "average-db"), <=,
                      qdict_get_double(h, "peak-db"));
    g_assert(!qdict_haskey(h, "channel"));
    g_assert(!qdict_haskey(h, "audiodev"));
    debug_summary_has(ret, "Heard 1 sound, then quiet for ");
    qobject_unref(ret);

    /* nothing new since */
    ret = debug_ok(qts, "sound", "{'action': 'wait', 'timeout-ms': 200}");
    g_assert(!qdict_get_bool(ret, "matched"));
    debug_summary_has(ret, "(It heard 1 sound before: stop lists them.)");
    qobject_unref(ret);

    ret = debug_ok(qts, "sound", "{'action': 'stop'}");
    g_assert(!qdict_get_bool(ret, "listening"));
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "sounds")), ==, 1);
    g_assert_cmpint(qdict_get_int(ret, "played-ms"), >=, 350);
    debug_summary_has(ret, ": heard 1 sound:\nat ");
    debug_summary_has(ret, "\nStopped listening.");
    qobject_unref(ret);
    debug_check_error(qts, "sound", "{'action': 'stop'}",
                      "it is not listening");

    /* wait listens by itself; a paused VM plays nothing */
    qtest_qmp_assert_success(qts, "{'execute': 'stop'}");
    ret = debug_ok(qts, "sound", "{'action': 'wait'}");
    g_assert(qdict_get_bool(ret, "listening"));
    g_assert(!qdict_get_bool(ret, "matched"));
    debug_summary_has(ret, "The VM is paused, so it plays no sound");
    debug_summary_has(ret, "(It was not listening before this call");
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(bios);
}

/*
 * memory-write changes RAM and ROM but no device, and code made from
 * the old bytes goes away; debug-profile finds the loop
 */
/* Whether @len bytes at @data hold @str, zero bytes and all */
static bool buf_has(const char *data, size_t len, const char *str)
{
    size_t n = strlen(str), i;

    for (i = 0; i + n <= len; i++) {
        if (!memcmp(data + i, str, n)) {
            return true;
        }
    }
    return false;
}

/* record: a video that plays, with its marks, captions and render command */
static void test_record(void)
{
    g_autofree char *dir = g_dir_make_tmp("mcp-record-XXXXXX", NULL);
    g_autofree char *base = g_build_filename(dir, "take", NULL);
    g_autofree char *avi = g_strdup_printf("%s.avi", base);
    g_autofree char *json = g_strdup_printf("%s.json", base);
    g_autofree char *srt = g_strdup_printf("%s.srt", base);
    g_autofree char *start = g_strdup_printf("{'action': 'start',"
                                             " 'file': '%s'}", base);
    char *data;
    Screen s;
    QDict *ret;
    gsize len;
    int i;

    g_assert(dir);
    screen_init_machine(&s, "pc,pcspk-audiodev=snd -audiodev none,id=snd");
    ret = debug_ok(s.qts, "record", "{'action': 'status'}");
    g_assert(!qdict_get_bool(ret, "recording"));
    qobject_unref(ret);
    debug_check_error(s.qts, "record", "{'action': 'stop'}",
                      "it does not record");
    debug_check_error(s.qts, "record", "{'action': 'start', 'fps': 0}",
                      "fps must be from 1 to 60");
    ret = debug_ok(s.qts, "record", start);
    g_assert(qdict_get_bool(ret, "recording"));
    debug_summary_has(ret, "at 30 fps with the sound of audiodev 'snd'");
    qobject_unref(ret);
    debug_check_error(s.qts, "record", start, "it records already");

    /* two seconds of guest time, with a box that comes up */
    for (i = 0; i < 40; i++) {
        if (i == 10) {
            screen_fill(&s, 100, 100, 200, 100, 0xff0000);
        }
        if (i == 20) {
            ret = debug_ok(s.qts, "record", "{'action': 'mark',"
                           " 'text': 'The box'}");
            qobject_unref(ret);
            debug_check_error(s.qts, "record", "{'action': 'mark',"
                              " 'kind': 'zoom'}", "a zoom needs a region");
            ret = debug_ok(s.qts, "record", "{'action': 'mark',"
                           " 'kind': 'caption', 'text': 'A red box',"
                           " 'duration-ms': 500}");
            qobject_unref(ret);
        }
        qtest_clock_step(s.qts, 50 * SCALE_MS);
    }
    ret = debug_ok(s.qts, "record", "{'action': 'status'}");
    g_assert(qdict_get_bool(ret, "recording"));
    g_assert_cmpint(qdict_get_int(ret, "frames"), >=, 59);
    qobject_unref(ret);

    /* 2 s at 30 fps, and the screen at the stop as the last frame */
    ret = debug_ok(s.qts, "record", "{'action': 'stop'}");
    g_assert(!qdict_get_bool(ret, "recording"));
    g_assert_cmpint(qdict_get_int(ret, "frames"), >=, 60);
    g_assert_cmpint(qdict_get_int(ret, "frames"), <=, 62);
    g_assert_cmpint(qdict_get_int(ret, "marks"), ==, 2);
    g_assert(qdict_get_bool(ret, "sound"));
    g_assert_cmpint(qlist_size(qdict_get_qlist(ret, "files")), ==, 1);
    g_assert(strstr(qdict_get_str(ret, "render"), "ffmpeg -i"));
    g_assert(strstr(qdict_get_str(ret, "chapters"), "0:01 The box"));
    debug_summary_has(ret, "Recorded 2.1 s (");
    qobject_unref(ret);

    /* an AVI with ZMBV video and an index, the sidecar, the captions */
    g_assert(g_file_get_contents(avi, &data, &len, NULL));
    g_assert_cmpint(len, >, 4096);
    g_assert(!memcmp(data, "RIFF", 4) && !memcmp(data + 8, "AVI LIST", 8));
    g_assert(buf_has(data, MIN(len, 1024), "ZMBV"));
    g_assert(buf_has(data, len, "idx1"));
    g_free(data);
    g_assert(g_file_get_contents(json, &data, NULL, NULL));
    g_assert(strstr(data, "\"The box\""));
    g_free(data);
    g_assert(g_file_get_contents(srt, &data, NULL, NULL));
    g_assert(strstr(data, "A red box"));
    g_free(data);

    /* it never writes over a recording */
    debug_check_error(s.qts, "record", start, "exists: give another file");
    screen_free(&s);
    unlink(avi);
    unlink(json);
    unlink(srt);
    rmdir(dir);
}

static void test_debug_memory(void)
{
    g_autofree char *bios = debug_bios();
    QTestState *qts;
    QDict *ret, *top;
    uint64_t ax, cx;

    qts = qtest_initf("-accel tcg -machine pc -nodefaults -vga none "
                      "-bios %s", bios);

    ret = debug_ok(qts, "memory-write", "{'address': '0x1000',"
                   " 'bytes': 'de ad be ef', 'physical': true}");
    g_assert_cmpstr(qdict_get_str(ret, "before"), ==, "00000000");
    g_assert_cmpstr(qdict_get_str(ret, "after"), ==, "deadbeef");
    g_assert_cmphex(qtest_readl(qts, 0x1000), ==, 0xefbeadde);
    qobject_unref(ret);

    /* paging is off, so the virtual address is the physical one */
    ret = debug_ok(qts, "memory-write", "{'address': '8192',"
                   " 'bytes': '0x01020304'}");
    g_assert_cmpstr(qdict_get_str(ret, "after"), ==, "01020304");
    g_assert_cmphex(qtest_readl(qts, 0x2000), ==, 0x04030201);
    qobject_unref(ret);

    debug_check_error(qts, "memory-write", "{'address': '0xfec00000',"
                      " 'bytes': '00', 'physical': true}", "not RAM or ROM");
    debug_check_error(qts, "memory-write", "{'address': '0x1000',"
                      " 'bytes': 'abc'}", "whole bytes");
    debug_check_error(qts, "memory-write", "{'address': '0x1000',"
                      " 'bytes': 'zz'}", "not hex");

    /* the loop runs in one block at its start */
    ret = debug_ok(qts, "debug-profile", "{'interval-ms': 300}");
    g_assert_cmpint(qdict_get_int(ret, "samples"), >, 10);
    g_assert_cmpint(qdict_get_int(ret, "halted-percent"), ==, 0);
    top = qobject_to(QDict, qlist_peek(qdict_get_qlist(ret, "top")));
    g_assert(top);
    g_assert_cmpstr(qdict_get_str(top, "pc"), ==, "0xfffffff0");
    g_assert_cmpfloat(qdict_get_double(top, "percent"), >, 50);
    g_assert(strstr(qdict_get_str(top, "instruction"), "inc"));
    qobject_unref(ret);

    /* inc cx into the running loop: AX stops, CX counts */
    ret = debug_ok(qts, "memory-write", "{'address': '0xfffffff0',"
                   " 'bytes': '41', 'physical': true}");
    g_assert_cmpstr(qdict_get_str(ret, "before"), ==, "40");
    qobject_unref(ret);
    g_usleep(50 * 1000);
    ret = debug_ok(qts, "debug-run", "{'address': '0xfffffff0'}");
    ax = debug_reg(ret, "AX") & 0xffff;
    cx = debug_reg(ret, "CX") & 0xffff;
    qobject_unref(ret);
    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");
    g_usleep(50 * 1000);
    ret = debug_ok(qts, "debug-run", "{'address': '0xfffffff0'}");
    g_assert_cmpint(debug_reg(ret, "AX") & 0xffff, ==, ax);
    g_assert_cmpint(debug_reg(ret, "CX") & 0xffff, !=, cx);
    qobject_unref(ret);

    /* a step into hlt halts; a halted CPU does not step */
    ret = debug_ok(qts, "memory-write", "{'address': '0xfffffff0',"
                   " 'bytes': 'f4', 'physical': true}");
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-step", "{}");
    g_assert_cmpint(qdict_get_int(ret, "steps"), ==, 1);
    g_assert(strstr(qdict_get_str(ret, "summary"), "it halted"));
    qobject_unref(ret);
    ret = debug_ok(qts, "debug-step", "{}");
    g_assert_cmpint(qdict_get_int(ret, "steps"), ==, 0);
    g_assert(!qdict_get_bool(ret, "reached"));
    qobject_unref(ret);

    /* a paused VM runs no CPU */
    ret = debug_ok(qts, "debug-profile", "{'interval-ms': 100}");
    g_assert_cmpint(qdict_get_int(ret, "paused-percent"), ==, 100);
    g_assert_cmpint(qdict_get_int(ret, "samples"), ==, 0);
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(bios);
}

#define MEDIA_ARGS  "-machine pc -display none -nodefaults" \
                    " -drive if=ide,index=2,media=cdrom" \
                    " -drive if=floppy,index=0"
#define ISO_SECTOR  2048

static const char *const media_names[] = {
    "readme.txt", "Long File Name.data", "run.sh", "docs", NULL
};

static void media_put(const char *dir, const char *name, const void *data,
                      size_t len)
{
    g_autofree char *path = g_build_filename(dir, name, NULL);

    g_assert(g_file_set_contents(path, data, len, NULL));
}

static uint8_t media_byte(int i)
{
    return i * 7 + 3;
}

/* A host folder with media_names in it */
static char *media_tree(void)
{
    char *dir = g_dir_make_tmp("mcp-media-XXXXXX", NULL);
    g_autofree char *docs = g_build_filename(dir, "docs", NULL);
    g_autofree char *deep = g_build_filename(docs, "deep", NULL);
    g_autofree char *run = g_build_filename(dir, "run.sh", NULL);
    uint8_t big[5000];
    int i;

    g_assert(dir);
    for (i = 0; i < sizeof(big); i++) {
        big[i] = media_byte(i);
    }
    g_assert(g_mkdir_with_parents(deep, 0755) == 0);
    media_put(dir, "readme.txt", "hello\n", 6);
    media_put(dir, "Long File Name.data", big, sizeof(big));
    media_put(dir, "run.sh", "#!/bin/sh\n", 10);
    g_assert(chmod(run, 0755) == 0);
    media_put(docs, "a.txt", "a\n", 2);
    media_put(docs, "empty", "", 0);
    media_put(deep, "x.c", "int x;\n", 7);
    return dir;
}

static void media_rmtree(const char *path)
{
    GDir *d = g_dir_open(path, 0, NULL);
    const char *e;

    if (!d) {
        g_assert(unlink(path) == 0);
        return;
    }
    while ((e = g_dir_read_name(d))) {
        g_autofree char *p = g_build_filename(path, e, NULL);

        media_rmtree(p);
    }
    g_dir_close(d);
    g_assert(rmdir(path) == 0);
}

/* @name is in @dir as it is, even on a host that ignores case */
static void media_check(const char *dir, const char *name, const void *want,
                        size_t len)
{
    g_autofree char *path = g_build_filename(dir, name, NULL);
    g_autofree char *base = g_path_get_basename(path);
    g_autofree char *up = g_path_get_dirname(path);
    g_autofree char *data = NULL;
    GDir *d = g_dir_open(up, 0, NULL);
    const char *e;
    bool found = false;
    gsize n;

    g_assert(d);
    while ((e = g_dir_read_name(d))) {
        found |= !strcmp(e, base);
    }
    g_dir_close(d);
    if (!found || !g_file_get_contents(path, &data, &n, NULL)) {
        g_test_message("copy-out did not make %s", path);
        g_assert_not_reached();
    }
    g_assert_cmpint(n, ==, len);
    g_assert(!memcmp(data, want, len));
}

/* Run "media" with @args; its return, or NULL and the error in @error */
static QDict *media(QTestState *qts, QDict *args, char **error)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'media', 'arguments': %p}",
                           args);
    QDict *ret = qdict_get_qdict(rsp, "return");
    QDict *err = qdict_get_qdict(rsp, "error");

    if (error) {
        *error = err ? g_strdup(qdict_get_str(err, "desc")) : NULL;
    } else if (err) {
        g_test_message("media: %s", qdict_get_str(err, "desc"));
        g_assert_not_reached();
    }
    if (ret) {
        g_test_message("media: %s", qdict_get_str(ret, "summary"));
        qobject_ref(ret);
    }
    qobject_unref(rsp);
    return ret;
}

static QDict *media_args(const char *action, const char *device)
{
    QDict *args = qdict_new();

    qdict_put_str(args, "action", action);
    if (device) {
        qdict_put_str(args, "device", device);
    }
    return args;
}

static void media_error(QTestState *qts, QDict *args, const char *want)
{
    g_autofree char *err = NULL;

    g_assert(!media(qts, args, &err));
    if (!strstr(err, want)) {
        g_test_message("media: '%s' lacks '%s'", err, want);
        g_assert_not_reached();
    }
}

static void media_summary(QDict *ret, const char *want)
{
    if (!strstr(qdict_get_str(ret, "summary"), want)) {
        g_test_message("media: no '%s' in the summary", want);
        g_assert_not_reached();
    }
}

/* Insert a medium made from media_names in @dir */
static QDict *media_insert(QTestState *qts, const char *device,
                           const char *dir)
{
    QDict *args = media_args("insert", device);
    QList *files = qlist_new();
    const char *const *n;

    for (n = media_names; *n; n++) {
        g_autofree char *p = g_build_filename(dir, *n, NULL);

        qlist_append_str(files, p);
    }
    qdict_put(args, "files", files);
    return media(qts, args, NULL);
}

static QDict *media_copy_out(QTestState *qts, const char *to, char **error)
{
    QDict *args = media_args("copy-out", "floppy0");

    qdict_put_str(args, "to", to);
    return media(qts, args, error);
}

/* The image file in @device */
static char *media_file(QTestState *qts, const char *device)
{
    QDict *ret = media(qts, media_args("list", NULL), NULL);
    QListEntry *e;
    char *file = NULL;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(ret, "drives"), e) {
        QDict *d = qobject_to(QDict, qlist_entry_obj(e));

        if (!strcmp(qdict_get_str(d, "device"), device)) {
            file = g_strdup(qdict_get_try_str(d, "file"));
        }
    }
    qobject_unref(ret);
    g_assert(file);
    return file;
}

/* The System Use entry @sig (Rock Ridge) of the disc record @r */
static const uint8_t *iso_su(const uint8_t *r, const char *sig)
{
    int i = 33 + r[32] + !(r[32] & 1);

    while (i + 4 <= r[0] && r[i + 2] >= 4) {
        if (!memcmp(r + i, sig, 2)) {
            return r + i;
        }
        i += r[i + 2];
    }
    return NULL;
}

/*
 * The record of @name in the folder of record @dir: by its Rock Ridge
 * name if @rr, else by its ISO 9660 name without ";1", as guests do
 */
static const uint8_t *iso_find(const uint8_t *iso, const uint8_t *dir,
                               const char *name, bool rr)
{
    uint32_t lba = ldl_le_p(dir + 2), size = ldl_le_p(dir + 10), off = 0;

    while (off < size) {
        const uint8_t *r = iso + lba * ISO_SECTOR + off;
        const uint8_t *nm = rr ? iso_su(r, "NM") : NULL;
        char id[256];
        char *end;

        if (!r[0]) {
            off = ROUND_UP(off + 1, ISO_SECTOR);
            continue;
        }
        if (rr) {
            snprintf(id, sizeof(id), "%.*s", nm ? nm[2] - 5 : 0,
                     nm ? (const char *)nm + 5 : "");
        } else {
            snprintf(id, sizeof(id), "%.*s", r[32], r + 33);
            end = strstr(id, ";1");
            if (end) {
                *end = 0;
                if (end > id && end[-1] == '.') {
                    end[-1] = 0;
                }
            }
        }
        if (!strcmp(id, name)) {
            return r;
        }
        off += r[0];
    }
    return NULL;
}

/* The disc names every guest reads, and the real names for Rock Ridge */
static void test_media_disc(void)
{
    g_autofree char *dir = media_tree();
    QTestState *qts = qtest_init(MEDIA_ARGS);
    g_autofree char *file = NULL;
    g_autofree uint8_t *iso = NULL;
    const uint8_t *pvd, *root, *r, *docs, *deep, *e, *pt;
    uint32_t off;
    gsize len;
    QDict *ret;
    int i, n;

    ret = media_insert(qts, "ide1-cd0", dir);
    media_summary(ret, "a disc lemu made from 6 files and 2 folders");
    media_summary(ret, "(read-only)");
    media_summary(ret, "LONG_FIL.DAT (Long File Name.data)");
    qobject_unref(ret);
    file = media_file(qts, "ide1-cd0");
    g_assert(g_file_get_contents(file, (char **)&iso, &len, NULL));
    g_assert_cmpint(len % ISO_SECTOR, ==, 0);

    pvd = iso + 16 * ISO_SECTOR;
    g_assert(pvd[0] == 1 && !memcmp(pvd + 1, "CD001", 5));
    g_assert_cmpint(ldl_le_p(pvd + 80), ==, len / ISO_SECTOR);
    g_assert_cmpint(ldl_be_p(pvd + 84), ==, len / ISO_SECTOR);
    g_assert_cmpint(iso[17 * ISO_SECTOR], ==, 255);
    root = pvd + 156;

    /* Rock Ridge says it is there in the "." record of the top folder */
    r = iso + ldl_le_p(root + 2) * ISO_SECTOR;
    g_assert(r[32] == 1 && r[33] == 0);
    e = iso_su(r, "SP");
    g_assert(e && e[4] == 0xbe && e[5] == 0xef);

    r = iso_find(iso, root, "readme.txt", true);
    g_assert(r && r == iso_find(iso, root, "README.TXT", false));
    g_assert_cmpint(ldl_le_p(r + 10), ==, 6);
    g_assert(!memcmp(iso + ldl_le_p(r + 2) * ISO_SECTOR, "hello\n", 6));

    r = iso_find(iso, root, "Long File Name.data", true);
    g_assert(r && r == iso_find(iso, root, "LONG_FIL.DAT", false));
    g_assert_cmpint(ldl_le_p(r + 10), ==, 5000);
    for (i = 0; i < 5000; i++) {
        g_assert(iso[ldl_le_p(r + 2) * ISO_SECTOR + i] == media_byte(i));
    }

    r = iso_find(iso, root, "run.sh", true);
    e = r ? iso_su(r, "PX") : NULL;
    g_assert(e && ldl_le_p(e + 4) == 0100755);

    docs = iso_find(iso, root, "docs", true);
    g_assert(docs && (docs[25] & 2) && docs == iso_find(iso, root, "DOCS",
                                                         false));
    deep = iso_find(iso, docs, "deep", true);
    g_assert(deep && (deep[25] & 2));
    r = iso_find(iso, deep, "x.c", true);
    g_assert(r && r == iso_find(iso, deep, "X.C", false));
    g_assert(!memcmp(iso + ldl_le_p(r + 2) * ISO_SECTOR, "int x;\n", 7));
    /* an empty file has a sector of its own, or AIX hides it */
    r = iso_find(iso, docs, "empty", true);
    g_assert(r && r == iso_find(iso, docs, "EMPTY", false));
    g_assert_cmpint(ldl_le_p(r + 10), ==, 0);
    g_assert_cmpint(ldl_le_p(r + 2), !=, 0);
    g_assert_cmpint(ldl_le_p(r + 2), !=,
                    ldl_le_p(iso_find(iso, docs, "a.txt", true) + 2));

    /* the path table has the 3 folders, the top one first */
    pt = iso + ldl_le_p(pvd + 140) * ISO_SECTOR;
    for (off = 0, n = 0; off < ldl_le_p(pvd + 132); n++) {
        off += 8 + pt[off] + (pt[off] & 1);
    }
    g_assert_cmpint(n, ==, 3);
    g_assert_cmpint(ldl_le_p(pt + 2), ==, ldl_le_p(root + 2));

    media_error(qts, media_args("insert", "ide1-cd0"), "'file' or 'files'");
    ret = media_args("insert", "ide1-cd0");
    qdict_put(ret, "files", qlist_new());
    media_error(qts, ret, "a disc needs something");
    ret = media_args("copy-out", "ide1-cd0");
    qdict_put_str(ret, "to", dir);
    media_error(qts, ret, "is a CD-ROM drive");

    /* lemu deletes the disc when the drive is emptied */
    qobject_unref(media(qts, media_args("eject", "ide1-cd0"), NULL));
    g_assert(!g_file_test(file, G_FILE_TEST_EXISTS));
    qtest_quit(qts);
    media_rmtree(dir);
}

static uint8_t media_lfn_sum(const char *name83)
{
    uint8_t s = 0;
    int i;

    for (i = 0; i < 11; i++) {
        s = ((s & 1) << 7) + (s >> 1) + name83[i];
    }
    return s;
}

/* Part @seq of the long name @name, the way Windows writes it */
static void media_lfn(uint8_t *e, int seq, bool last, const char *name,
                      uint8_t sum)
{
    static const uint8_t at[13] = {
        1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };
    size_t len = strlen(name), i;
    int k;

    memset(e, 0, 32);
    e[0] = seq | (last ? 0x40 : 0);
    e[11] = 0x0f;
    e[13] = sum;
    for (k = 0; k < 13; k++) {
        i = (seq - 1) * 13 + k;
        stw_le_p(e + at[k], i < len ? name[i] : i == len ? 0 : 0xffff);
    }
}

/* Set FAT12 entry @n of the first FAT to @v */
static void media_fat12(int fd, uint32_t n, uint16_t v)
{
    uint8_t p[2];
    off_t off = 512 + n * 3 / 2;

    g_assert(pread(fd, p, 2, off) == 2);
    if (n & 1) {
        p[0] = (p[0] & 0x0f) | (v << 4);
        p[1] = v >> 4;
    } else {
        p[0] = v;
        p[1] = (p[1] & 0xf0) | ((v >> 8) & 0x0f);
    }
    g_assert(pwrite(fd, p, 2, off) == 2);
}

/* An image of @size bytes, @sig at 0 and @vol at 1024 (an HFS volume) */
static char *media_image(const char *sig, const char *vol, size_t size)
{
    g_autofree uint8_t *b = g_malloc0(size);
    char *path;
    int fd = g_file_open_tmp("mcp-hfs-XXXXXX.img", &path, NULL);

    g_assert(fd >= 0);
    memcpy(b, sig, 2);
    memcpy(b + 1024, vol, 2);
    g_assert(write(fd, b, size) == size);
    close(fd);
    return path;
}

static QDict *media_insert_file(QTestState *qts, const char *device,
                                const char *file)
{
    QDict *args = media_args("insert", device);

    qdict_put_str(args, "file", file);
    qdict_put_str(args, "format", "raw");
    return media(qts, args, NULL);
}

/*
 * A CD image that is a bare HFS volume: Mac OS does not mount it, and
 * the summary says so; not for one with a partition map, nor a floppy
 */
static void test_media_hfs_disc(void)
{
    g_autofree char *bare = media_image("\0\0", "BD", 1474560);
    g_autofree char *apm = media_image("ER", "BD", 1474560);
    QTestState *qts = qtest_init(MEDIA_ARGS);
    QDict *ret;

    ret = media_insert_file(qts, "ide1-cd0", bare);
    media_summary(ret, "bare HFS volume");
    qobject_unref(ret);
    ret = media_insert_file(qts, "ide1-cd0", apm);
    g_assert(!strstr(qdict_get_str(ret, "summary"), "HFS"));
    qobject_unref(ret);
    ret = media_insert_file(qts, "floppy0", bare);
    g_assert(!strstr(qdict_get_str(ret, "summary"), "HFS"));
    qobject_unref(ret);
    qtest_quit(qts);
    unlink(bare);
    unlink(apm);
}

/*
 * A floppy from host files, its files back from copy-out, also a file
 * the "guest" (this test) wrote with a long name, and a damaged FAT
 */
/* A drive no device uses is not listed, and insert says why it fails */
static void test_media_unused_drive(void)
{
    QTestState *qts = qtest_init(MEDIA_ARGS " -drive if=none,id=lone");
    QDict *ret = media(qts, media_args("list", NULL), NULL);
    QDict *args;

    media_summary(ret, "2 removable drives");
    g_assert(!strstr(qdict_get_str(ret, "summary"), "lone"));
    qobject_unref(ret);
    args = media_args("insert", "lone");
    qdict_put(args, "files", qlist_new());
    media_error(qts, args, "no device of this machine uses drive 'lone'");
    qtest_quit(qts);
}

static void test_media_floppy(void)
{
    static const char sname[] = "LONGNA~1TXT";
    g_autofree char *dir = media_tree();
    g_autofree char *out = g_dir_make_tmp("mcp-media-XXXXXX", NULL);
    g_autofree char *out2 = g_dir_make_tmp("mcp-media-XXXXXX", NULL);
    g_autofree char *out3 = g_dir_make_tmp("mcp-media-XXXXXX", NULL);
    QTestState *qts = qtest_init(MEDIA_ARGS);
    g_autofree char *file = NULL;
    g_autofree char *err = NULL;
    uint8_t b[512], top[224 * 32], big[5000], *e;
    int fd, i, docs = -1, free_slot = -1;
    QDict *ret;

    ret = media_insert(qts, "floppy0", dir);
    media_summary(ret, "a floppy lemu made from 6 files and 2 folders");
    media_summary(ret, "LONG_FIL.DAT (Long File Name.data)");
    media_summary(ret, "copy-out");
    qobject_unref(ret);
    file = media_file(qts, "floppy0");

    /* a DOS 1.44 MB floppy */
    fd = open(file, O_RDWR);
    g_assert(fd >= 0);
    g_assert(pread(fd, b, sizeof(b), 0) == sizeof(b));
    g_assert(b[510] == 0x55 && b[511] == 0xaa);
    g_assert_cmpint(lduw_le_p(b + 11), ==, 512);
    g_assert_cmpint(lduw_le_p(b + 19), ==, 2880);
    g_assert_cmpint(b[21], ==, 0xf0);

    /* copy-out gives the files back, in lower case where NT shows that */
    ret = media_copy_out(qts, out, NULL);
    media_summary(ret, "copied 6 files and 2 folders");
    qobject_unref(ret);
    for (i = 0; i < sizeof(big); i++) {
        big[i] = media_byte(i);
    }
    media_check(out, "readme.txt", "hello\n", 6);
    media_check(out, "LONG_FIL.DAT", big, sizeof(big));
    media_check(out, "run.sh", "#!/bin/sh\n", 10);
    media_check(out, "docs/a.txt", "a\n", 2);
    media_check(out, "docs/empty", "", 0);
    media_check(out, "docs/deep/x.c", "int x;\n", 7);

    /* the guest writes "A long name.txt" into cluster 2000 */
    g_assert(pread(fd, top, sizeof(top), 19 * 512) == sizeof(top));
    for (i = 0; i < 224 && free_slot < 0; i++) {
        if (!memcmp(top + i * 32, "DOCS       ", 11)) {
            docs = lduw_le_p(top + i * 32 + 26);
        }
        if (!top[i * 32]) {
            free_slot = i;
        }
    }
    g_assert(docs >= 2 && free_slot >= 0);
    e = top + free_slot * 32;
    media_lfn(e, 2, true, "A long name.txt", media_lfn_sum(sname));
    media_lfn(e + 32, 1, false, "A long name.txt", media_lfn_sum(sname));
    memset(e + 64, 0, 32);
    memcpy(e + 64, sname, 11);
    e[64 + 11] = 0x20;
    stw_le_p(e + 64 + 26, 2000);
    stl_le_p(e + 64 + 28, 5);
    g_assert(pwrite(fd, e, 96, 19 * 512 + free_slot * 32) == 96);
    g_assert(pwrite(fd, "long\n", 5, (33 + 2000 - 2) * 512) == 5);
    media_fat12(fd, 2000, 0xfff);
    qobject_unref(media_copy_out(qts, out2, NULL));
    media_check(out2, "A long name.txt", "long\n", 5);
    media_check(out2, "readme.txt", "hello\n", 6);

    /* a FAT that loops a folder onto itself stops copy-out */
    media_fat12(fd, docs, docs);
    g_assert(!media_copy_out(qts, out3, &err));
    g_assert(strstr(err, "damaged"));
    close(fd);

    media_error(qts, media_args("copy-out", "floppy0"), "'to' is needed");
    ret = media_args("insert", "floppy0");
    qdict_put_str(ret, "file", file);
    qdict_put(ret, "files", qlist_new());
    media_error(qts, ret, "not both");

    /* and at exit */
    qtest_quit(qts);
    g_assert(!g_file_test(file, G_FILE_TEST_EXISTS));
    media_rmtree(dir);
    media_rmtree(out);
    media_rmtree(out2);
    media_rmtree(out3);
}

/* Run the emulator as the bridge, with @input on stdin; returns stdout */
static char *bridge_run(const char *arg, const char *input)
{
    const char *script = "printf '%s\\n' \"$2\" | \"$0\" -mcp-bridge $1";
    char *argv[] = {
        (char *)"/bin/sh", (char *)"-c", (char *)script,
        (char *)g_getenv("QTEST_QEMU_BINARY"), (char *)arg, (char *)input,
        NULL
    };
    g_autoptr(GError) err = NULL;
    char *out = NULL;
    int status;

    g_assert(g_spawn_sync(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL,
                          &out, NULL, &status, &err));
    g_assert_no_error(err);
    g_assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return out;
}

/*
 * Every system emulator is also the lemu-mcp bridge, so the kits need no
 * extra file.  initialize does not look for VMs, so this touches none.
 */
static void test_bridge(void)
{
    g_autofree char *usage = bridge_run("--help", "");
    g_autofree char *out = bridge_run("", "{\"jsonrpc\": \"2.0\", \"id\": 1,"
        " \"method\": \"initialize\", \"params\": {\"protocolVersion\":"
        " \"2025-06-18\", \"capabilities\": {}, \"clientInfo\": {\"name\":"
        " \"t\", \"version\": \"1\"}}}");
    g_autoptr(QDict) reply = NULL;
    QDict *result;

    g_assert(strstr(usage, " -mcp-bridge\n"));
    g_assert(strchr(out, '\n'));
    *strchr(out, '\n') = 0;
    reply = qobject_to(QDict, qobject_from_json(out, &error_abort));
    result = qdict_get_qdict(reply, "result");
    g_assert_cmpstr(qdict_get_str(qdict_get_qdict(result, "serverInfo"),
                                  "name"), ==, "lemu");
    g_assert(strstr(qdict_get_str(result, "instructions"), "screenshot"));
}

/* The bridge as a child, for calls that take a while */
typedef struct Bridge {
    GPid pid;
    int in;
    FILE *out;
} Bridge;

static void bridge_start(Bridge *b)
{
    char *argv[] = {
        (char *)g_getenv("QTEST_QEMU_BINARY"), (char *)"-mcp-bridge", NULL
    };
    g_autoptr(GError) err = NULL;
    int out;

    g_assert(g_spawn_async_with_pipes(NULL, argv, NULL,
                                      G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL,
                                      &b->pid, &b->in, &out, NULL, &err));
    g_assert_no_error(err);
    b->out = fdopen(out, "r");
    g_assert(b->out);
}

/* Send one request; returns the result of the reply */
static QDict *bridge_call(Bridge *b, const char *line)
{
    g_autofree char *buf = NULL;
    size_t cap = 0;
    QDict *reply, *result;

    g_assert(write(b->in, line, strlen(line)) == strlen(line));
    g_assert(write(b->in, "\n", 1) == 1);
    g_assert(getline(&buf, &cap, b->out) > 0);
    reply = qobject_to(QDict, qobject_from_json(buf, &error_abort));
    result = qdict_get_qdict(reply, "result");
    g_assert(result);
    qobject_ref(result);
    qobject_unref(reply);
    return result;
}

/* The text of content block @i of a tool result */
static const char *bridge_text(QDict *result, int i)
{
    QListEntry *e;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(result, "content"), e) {
        if (!i--) {
            return qdict_get_str(qobject_to(QDict, e->value), "text");
        }
    }
    g_assert_not_reached();
}

static void bridge_stop(Bridge *b)
{
    int status;

    close(b->in);               /* the client is done: the bridge ends */
    fclose(b->out);
    g_assert(waitpid(b->pid, &status, 0) == b->pid);
    g_assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    g_spawn_close_pid(b->pid);
}

/* Wait for the client to hang up */
static void telnet_drain(TelnetServer *ts, int fd)
{
    char buf[64];
    ssize_t n;

    while ((n = recv(fd, buf, sizeof(buf), 0)) > 0) {
        /* more answers do no harm */
    }
    if (n < 0 && !ts->failed) {
        ts->failed = g_strdup("vm-wait did not close the connection");
    }
}

/*
 * A telnetd that shows its login banner only after its options are
 * answered, as BSD telnetd does.  The first time, it never does.
 */
static gpointer telnet_banner_server(gpointer opaque)
{
    TelnetServer *ts = opaque;
    int fd = telnet_accept(ts->fd);

    TN_SEND(fd, TN_IAC TN_DO TN_TTYPE);
    TN_EXPECT(ts, fd, "first try's option answer", TN_IAC TN_WILL TN_TTYPE);
    telnet_drain(ts, fd);
    close(fd);
    if (ts->failed) {
        return NULL;
    }

    fd = telnet_accept(ts->fd);
    TN_SEND(fd, TN_IAC TN_DO TN_TTYPE TN_IAC TN_DO TN_NAWS);
    if (!TN_EXPECT(ts, fd, "option answers",
                   TN_IAC TN_WILL TN_TTYPE TN_IAC TN_WONT TN_NAWS)) {
        goto out;
    }
    TN_SEND(fd, TN_IAC TN_SB TN_TTYPE "\x01" TN_IAC TN_SE);
    if (!TN_EXPECT(ts, fd, "terminal type",
                   TN_IAC TN_SB TN_TTYPE "\x00" "VT100" TN_IAC TN_SE)) {
        goto out;
    }
    /* more options, with the banner in the same packet */
    TN_SEND(fd, TN_IAC TN_WILL TN_ECHO TN_IAC TN_WILL TN_SGA
                "\r\n\r\nUNIX System V\r\n\r\nlogin: ");
    if (TN_EXPECT(ts, fd, "answers before the banner",
                  TN_IAC TN_DO TN_ECHO TN_IAC TN_DO TN_SGA)) {
        telnet_drain(ts, fd);
    }
out:
    close(fd);
    return NULL;
}

/*
 * SVR4 in.telnetd (UnixWare, ICL DRS/NX) sends its greeting before its
 * first option, and the login prompt only after the terminal type.
 */
static gpointer telnet_greet_server(gpointer opaque)
{
    TelnetServer *ts = opaque;
    int fd = telnet_accept(ts->fd);

    TN_SEND(fd, "\r\n\r\nUnix(r) System V Release 4.2 (svr4)\r\n\r\n"
                TN_IAC TN_DO TN_TTYPE);
    if (!TN_EXPECT(ts, fd, "option answer", TN_IAC TN_WILL TN_TTYPE)) {
        goto out;
    }
    TN_SEND(fd, TN_IAC TN_SB TN_TTYPE "\x01" TN_IAC TN_SE);
    if (!TN_EXPECT(ts, fd, "terminal type",
                   TN_IAC TN_SB TN_TTYPE "\x00" "VT100" TN_IAC TN_SE)) {
        goto out;
    }
    TN_SEND(fd, "svr4 Login: ");
    telnet_drain(ts, fd);
out:
    close(fd);
    return NULL;
}

static void test_bridge_wait_telnet_greet(void)
{
    TelnetServer ts = { 0 };
    Bridge b;
    g_autofree char *call = NULL;
    g_autoptr(QDict) json = NULL;
    QDict *ret;

    ts.fd = telnet_listen(&ts.port, true);
    ts.thread = g_thread_new("telnet", telnet_greet_server, &ts);
    bridge_start(&b);

    call = g_strdup_printf("{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\":"
                           " \"tools/call\", \"params\": {\"name\":"
                           " \"vm-wait\", \"arguments\": {\"until\":"
                           " \"port\", \"port\": %d, \"expect\": \"Login:\","
                           " \"timeout-ms\": 20000}}}", ts.port);
    ret = bridge_call(&b, call);
    g_test_message("vm-wait: %s", bridge_text(ret, 0));
    g_assert(!qdict_get_bool(ret, "isError"));
    json = qobject_to(QDict, qobject_from_json(bridge_text(ret, 1),
                                               &error_abort));
    g_assert(qdict_get_bool(json, "done"));
    g_assert(qdict_get_bool(json, "telnet"));
    g_assert_cmpint(qdict_get_int(json, "tries"), ==, 1);
    g_assert(strstr(qdict_get_str(json, "answer"), "System V Release 4.2"));
    g_assert(strstr(qdict_get_str(json, "answer"), "svr4 Login: "));
    qobject_unref(ret);

    bridge_stop(&b);
    g_thread_join(ts.thread);
    close(ts.fd);
    if (ts.failed) {
        g_test_message("telnet server: %s", ts.failed);
        g_assert_not_reached();
    }
}

/*
 * A server that sends its banner at once and its login prompt 7 s later,
 * as a telnetd on a guest that is still busy booting may do.  A try that
 * ended 5 s after it began hung up before the prompt, again and again.
 */
static gpointer late_login_server(gpointer opaque)
{
    TelnetServer *ts = opaque;
    int fd = telnet_accept(ts->fd);
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    char c;

    TN_SEND(fd, "\r\nHP-UX hp9k370 7.0 A 9000/370\r\n\r\n");
    if (poll(&pfd, 1, 7000) > 0 && recv(fd, &c, 1, 0) <= 0) {
        ts->failed = g_strdup("vm-wait hung up before the login prompt");
        goto out;
    }
    TN_SEND(fd, "login: ");
    telnet_drain(ts, fd);
out:
    close(fd);
    return NULL;
}

static void test_bridge_wait_late_login(void)
{
    TelnetServer ts = { 0 };
    Bridge b;
    g_autofree char *call = NULL;
    g_autoptr(QDict) json = NULL;
    QDict *ret;

    ts.fd = telnet_listen(&ts.port, true);
    ts.thread = g_thread_new("telnet", late_login_server, &ts);
    bridge_start(&b);

    call = g_strdup_printf("{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\":"
                           " \"tools/call\", \"params\": {\"name\":"
                           " \"vm-wait\", \"arguments\": {\"until\":"
                           " \"port\", \"port\": %d, \"expect\": \"login:\","
                           " \"timeout-ms\": 20000}}}", ts.port);
    ret = bridge_call(&b, call);
    g_test_message("vm-wait: %s", bridge_text(ret, 0));
    g_assert(!qdict_get_bool(ret, "isError"));
    json = qobject_to(QDict, qobject_from_json(bridge_text(ret, 1),
                                               &error_abort));
    g_assert(qdict_get_bool(json, "done"));
    g_assert_cmpint(qdict_get_int(json, "tries"), ==, 1);
    g_assert(strstr(qdict_get_str(json, "answer"), "9000/370"));
    g_assert(strstr(qdict_get_str(json, "answer"), "login: "));
    qobject_unref(ret);

    bridge_stop(&b);
    g_thread_join(ts.thread);
    close(ts.fd);
    if (ts.failed) {
        g_test_message("telnet server: %s", ts.failed);
        g_assert_not_reached();
    }
}

/*
 * vm-wait until port with expect on a telnet port: it must answer the
 * options, or the server never shows the text expect waits for
 */
static void test_bridge_wait_telnet(void)
{
    TelnetServer ts = { 0 };
    Bridge b;
    g_autofree char *call = NULL;
    g_autoptr(QDict) json = NULL;
    QDict *ret;

    ts.fd = telnet_listen(&ts.port, true);
    ts.thread = g_thread_new("telnet", telnet_banner_server, &ts);
    bridge_start(&b);

    /* options answered, but no text: the timeout says so */
    call = g_strdup_printf("{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\":"
                           " \"tools/call\", \"params\": {\"name\":"
                           " \"vm-wait\", \"arguments\": {\"until\":"
                           " \"port\", \"port\": %d, \"expect\": \"login:\","
                           " \"timeout-ms\": 1500}}}", ts.port);
    ret = bridge_call(&b, call);
    g_test_message("vm-wait: %s", bridge_text(ret, 0));
    g_assert(!qdict_get_bool(ret, "isError"));
    g_assert(strstr(bridge_text(ret, 0), "a telnet server; vm-wait answered"
                                         " its options, but no text came"));
    qobject_unref(ret);

    g_free(call);
    call = g_strdup_printf("{\"jsonrpc\": \"2.0\", \"id\": 2, \"method\":"
                           " \"tools/call\", \"params\": {\"name\":"
                           " \"vm-wait\", \"arguments\": {\"until\":"
                           " \"port\", \"port\": %d, \"expect\": \"login:\","
                           " \"timeout-ms\": 20000}}}", ts.port);
    ret = bridge_call(&b, call);
    g_test_message("vm-wait: %s", bridge_text(ret, 0));
    g_assert(!qdict_get_bool(ret, "isError"));
    json = qobject_to(QDict, qobject_from_json(bridge_text(ret, 1),
                                               &error_abort));
    g_assert(qdict_get_bool(json, "done"));
    g_assert(qdict_get_bool(json, "telnet"));
    g_assert_cmpint(qdict_get_int(json, "tries"), ==, 1);
    g_assert_cmpstr(qdict_get_str(json, "answer"), ==,
                    "\\r\\n\\r\\nUNIX System V\\r\\n\\r\\nlogin: ");
    qobject_unref(ret);

    bridge_stop(&b);
    g_thread_join(ts.thread);
    close(ts.fd);
    if (ts.failed) {
        g_test_message("telnet server: %s", ts.failed);
        g_assert_not_reached();
    }
}

/*
 * A VM that runs an older build than the bridge, played by the test: it
 * does not know pointer-locate's x and y, which the bridge's tool list
 * offers, nor the tool screen-layout.  Old VMs answer as the QAPI
 * visitor does, "Parameter 'y' is unexpected", for the first argument.
 */
static gpointer old_vm_serve(gpointer opaque)
{
    int lfd = GPOINTER_TO_INT(opaque);
    int fd = accept(lfd, NULL, NULL);
    FILE *f = fd >= 0 ? fdopen(fd, "r+") : NULL;
    g_autofree char *line = NULL;
    size_t cap = 0;

    while (f && getline(&line, &cap, f) > 0) {
        g_autoptr(QDict) msg = qobject_to(QDict, qobject_from_json(line,
                                                                   NULL));
        const char *method = msg ? qdict_get_try_str(msg, "method") : NULL;
        QDict *params = msg ? qdict_get_qdict(msg, "params") : NULL;
        g_autoptr(QDict) reply = qdict_new();
        g_autoptr(GString) out = NULL;

        if (!method || !qdict_haskey(msg, "id")) {
            continue;           /* notifications */
        }
        qdict_put_str(reply, "jsonrpc", "2.0");
        qdict_put_obj(reply, "id", qobject_ref(qdict_get(msg, "id")));
        if (!strcmp(method, "initialize")) {
            QDict *r = qdict_new(), *info = qdict_new();

            qdict_put_str(r, "protocolVersion", "2025-06-18");
            qdict_put(r, "capabilities", qdict_new());
            qdict_put_str(info, "name", "lemu");
            qdict_put_str(info, "version", "11.1.92-mcp");
            qdict_put(r, "serverInfo", info);
            qdict_put(reply, "result", r);
        } else if (!strcmp(qdict_get_try_str(params, "name"),
                           "screen-layout")) {
            QDict *e = qdict_new();

            qdict_put_int(e, "code", -32602);
            qdict_put_str(e, "message", "unknown tool 'screen-layout'");
            qdict_put(reply, "error", e);
        } else {
            QDict *args = qdict_get_qdict(params, "arguments");
            QDict *r = qdict_new(), *b = qdict_new();
            QList *content = qlist_new();
            g_autofree char *text = g_strdup_printf(
                "Parameter '%s' is unexpected",
                qdict_entry_key(qdict_first(args)));

            qdict_put_str(b, "type", "text");
            qdict_put_str(b, "text", text);
            qlist_append(content, b);
            qdict_put(r, "content", content);
            qdict_put_bool(r, "isError", true);
            qdict_put(reply, "result", r);
        }
        out = qobject_to_json(QOBJECT(reply));
        g_string_append_c(out, '\n');
        fputs(out->str, f);
        fflush(f);
    }
    if (f) {
        fclose(f);
    }
    return NULL;
}

/* The text of the reply to tools/call @tool with @args on the old VM */
static char *old_vm_call(Bridge *b, int id, const char *tool,
                         const char *args, bool *is_error)
{
    g_autofree char *call = g_strdup_printf(
        "{\"jsonrpc\": \"2.0\", \"id\": %d, \"method\": \"tools/call\","
        " \"params\": {\"name\": \"%s\", \"arguments\": {\"vm\":"
        " \"mcp-test-old\", %s}}}", id, tool, args);
    g_autofree char *buf = NULL;
    size_t cap = 0;
    g_autoptr(QDict) reply = NULL;
    QDict *result, *err;
    char *text;

    g_assert(write(b->in, call, strlen(call)) == strlen(call));
    g_assert(write(b->in, "\n", 1) == 1);
    g_assert(getline(&buf, &cap, b->out) > 0);
    reply = qobject_to(QDict, qobject_from_json(buf, &error_abort));
    result = qdict_get_qdict(reply, "result");
    err = qdict_get_qdict(reply, "error");
    if (err) {
        *is_error = true;
        text = g_strdup(qdict_get_str(err, "message"));
    } else {
        *is_error = qdict_get_bool(result, "isError");
        text = g_strdup(bridge_text(result, 0));
    }
    g_test_message("%s %s: %s", tool, args, text);
    return text;
}

static void test_bridge_older_vm(void)
{
    g_autofree char *dir = g_strdup_printf("/tmp/lemu-%u",
                                           (unsigned)getuid());
    g_autofree char *reg = NULL;
    g_autofree char *json = NULL;
    g_autofree char *t1 = NULL, *t2 = NULL, *t3 = NULL;
    char *argv[] = { (char *)"sleep", (char *)"60", NULL };
    g_autoptr(GError) err = NULL;
    GThread *thread;
    GPid pid;
    Bridge b;
    bool is_error;
    int lfd, port;

    /* a live process for the registry entry, as a VM's own PID */
    g_assert(g_spawn_async(NULL, argv, NULL,
                           G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
                           NULL, NULL, &pid, &err));
    g_assert_no_error(err);
    lfd = telnet_listen(&port, true);
    thread = g_thread_new("old-vm", old_vm_serve, GINT_TO_POINTER(lfd));
    g_assert(!g_mkdir_with_parents(dir, 0700));
    reg = g_strdup_printf("%s/%d.json", dir, (int)pid);
    json = g_strdup_printf("{\"name\": \"mcp-test-old\", \"socket\": null,"
                           " \"endpoints\": {\"mcp\":"
                           " [\"tcp:127.0.0.1:%d\"]}, \"cwd\": \"/\","
                           " \"machine\": \"none\", \"started\":"
                           " \"2000-01-01T00:00:00Z\", \"by-agent\": false}",
                           port);
    g_assert(g_file_set_contents(reg, json, -1, NULL));
    bridge_start(&b);

    /* offered by the bridge: the VM is older */
    t1 = old_vm_call(&b, 1, "pointer-locate", "\"x\": 497, \"y\": 288",
                     &is_error);
    g_assert(is_error);
    g_assert(strstr(t1, "is unexpected"));
    g_assert(strstr(t1, "older lemu build"));
    /* not offered: the agent's own slip, said as the VM says it */
    t2 = old_vm_call(&b, 2, "pointer-locate", "\"z\": 1", &is_error);
    g_assert(is_error);
    g_assert_cmpstr(t2, ==, "Parameter 'z' is unexpected");
    /* a tool the VM does not have yet */
    t3 = old_vm_call(&b, 3, "screen-layout", "\"console\": 0", &is_error);
    g_assert(is_error);
    g_assert(strstr(t3, "unknown tool"));
    g_assert(strstr(t3, "older lemu build"));

    bridge_stop(&b);
    unlink(reg);
    kill(pid, SIGTERM);
    g_assert(waitpid(pid, NULL, 0) == pid);
    g_spawn_close_pid(pid);
    shutdown(lfd, SHUT_RDWR);
    close(lfd);
    g_thread_join(thread);
}

/*
 * A script that starts QEMU without exec: "run.sh &" gives the shell's
 * PID, and the VM is its child. vm-wait must find the VM by that PID.
 */
static void test_bridge_wrapper_pid(void)
{
    char *argv[] = {
        (char *)"/bin/sh", (char *)"-c",
        (char *)"\"$0\" -machine none -display none -nodefaults"
                " -name mcp-test-wrapper; :",
        (char *)g_getenv("QTEST_QEMU_BINARY"), NULL
    };
    g_autoptr(GError) err = NULL;
    g_autofree char *call = NULL;
    g_autoptr(QDict) json = NULL;
    GPid sh;
    int64_t vm;
    int status;
    Bridge b;
    QDict *ret;

    g_assert(g_spawn_async(NULL, argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD,
                           NULL, NULL, &sh, &err));
    g_assert_no_error(err);
    bridge_start(&b);

    call = g_strdup_printf("{\"jsonrpc\": \"2.0\", \"id\": 1, \"method\":"
                           " \"tools/call\", \"params\": {\"name\":"
                           " \"vm-wait\", \"arguments\": {\"vm\": \"%d\","
                           " \"timeout-ms\": 20000}}}", (int)sh);
    ret = bridge_call(&b, call);
    g_test_message("vm-wait: %s", bridge_text(ret, 0));
    g_assert(!qdict_get_bool(ret, "isError"));
    g_assert(strstr(bridge_text(ret, 0), "started by process"));
    json = qobject_to(QDict, qobject_from_json(bridge_text(ret, 1),
                                               &error_abort));
    vm = qdict_get_int(json, "pid");
    g_assert_cmpint(vm, !=, sh);
    g_assert_cmpstr(qdict_get_str(json, "name"), ==, "mcp-test-wrapper");
    qobject_unref(ret);

    kill(vm, SIGTERM);
    g_assert(waitpid(sh, &status, 0) == sh);
    g_spawn_close_pid(sh);
    bridge_stop(&b);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    /* the rest is the same on every CPU, and its guest code is for x86 */
    if (!strcmp(qtest_get_arch(), "mips64el")) {
        if (qtest_has_accel("tcg")) {
            qtest_add_func("/mcp/debug/symbols-sign",
                           test_debug_symbols_sign);
            qtest_add_func("/mcp/debug/condition-mips",
                           test_debug_condition_mips);
        }
        return g_test_run();
    }

    qtest_add_func("/mcp/bridge", test_bridge);
    qtest_add_func("/mcp/bridge/wait-telnet", test_bridge_wait_telnet);
    qtest_add_func("/mcp/bridge/wait-telnet-greet",
                   test_bridge_wait_telnet_greet);
    qtest_add_func("/mcp/bridge/wait-late-login",
                   test_bridge_wait_late_login);
    qtest_add_func("/mcp/bridge/wrapper-pid", test_bridge_wrapper_pid);
    qtest_add_func("/mcp/bridge/older-vm", test_bridge_older_vm);

    qtest_add_func("/mcp/keys", test_keys);
    qtest_add_func("/mcp/keys/text-console", test_keys_text_console);
    qtest_add_func("/mcp/screen/change", test_screen_change);
    qtest_add_func("/mcp/screen/change-before", test_screen_change_before);
    qtest_add_func("/mcp/screen/blink", test_screen_blink);
    qtest_add_func("/mcp/screen/layout", test_screen_layout);
    qtest_add_func("/mcp/screen/none", test_screen_none);
    if (qtest_has_device("bochs-display")) {
        qtest_add_func("/mcp/screen/text-none", test_screen_text_none);
    }
    qtest_add_data_func("/mcp/input/quit-key",
                        "{\"execute\": \"key\", \"arguments\":"
                        " {\"keys\": [\"a\", \"b\", \"c\"]}}",
                        test_input_quit);
    qtest_add_data_func("/mcp/input/quit-mouse",
                        "{\"execute\": \"mouse-move\", \"arguments\":"
                        " {\"x\": 100, \"y\": 100}}",
                        test_input_quit);
    qtest_add_func("/mcp/pointer/slow", test_pointer_slow);
    qtest_add_func("/mcp/pointer/lossy", test_pointer_lossy);
    qtest_add_func("/mcp/pointer/ruler", test_pointer_ruler);
    qtest_add_func("/mcp/pointer/menu-bar", test_pointer_menu_bar);
    qtest_add_func("/mcp/pointer/arrow", test_pointer_arrow);
    qtest_add_func("/mcp/pointer/arrow-far", test_pointer_arrow_far);
    qtest_add_func("/mcp/pointer/rarrow", test_pointer_rarrow);
    qtest_add_func("/mcp/pointer/corner", test_pointer_corner);
    qtest_add_func("/mcp/pointer/xcur", test_pointer_xcur);
    qtest_add_func("/mcp/pointer/side", test_pointer_side);
    qtest_add_func("/mcp/pointer/edge", test_pointer_edge);
    qtest_add_func("/mcp/pointer/turn", test_pointer_turn);
    qtest_add_func("/mcp/pointer/gate", test_pointer_gate);
    qtest_add_func("/mcp/pointer/first", test_pointer_first);
    qtest_add_func("/mcp/pointer/frame", test_pointer_frame);
    qtest_add_func("/mcp/pointer/eyes", test_pointer_eyes);
    qtest_add_func("/mcp/pointer/menu", test_pointer_menu);
    qtest_add_func("/mcp/pointer/rmenu", test_pointer_rmenu);
    qtest_add_func("/mcp/pointer/here", test_pointer_here);
    qtest_add_func("/mcp/pointer/fast", test_pointer_fast);
    qtest_add_func("/mcp/pointer/accel", test_pointer_accel);
    qtest_add_func("/mcp/pointer/curve", test_pointer_curve);
    qtest_add_func("/mcp/pointer/regain", test_pointer_regain);
    qtest_add_func("/mcp/pointer/keep-gain", test_pointer_keep_gain);
    qtest_add_func("/mcp/pointer/held-fast", test_pointer_held_fast);
    qtest_add_func("/mcp/pointer/stale", test_pointer_stale);
    qtest_add_func("/mcp/pointer/modifiers", test_pointer_modifiers);
    qtest_add_func("/mcp/pointer/drag-gem", test_pointer_drag_gem);
    qtest_add_func("/mcp/pointer/natural", test_pointer_natural);
    qtest_add_func("/mcp/pointer/natural-fast", test_pointer_natural_fast);
    qtest_add_func("/mcp/pointer/busy", test_pointer_busy);
    qtest_add_func("/mcp/pointer/natural-held", test_pointer_natural_held);
    qtest_add_func("/mcp/pointer/look-stirred", test_pointer_look_stirred);
    qtest_add_func("/mcp/pointer/told", test_pointer_told);
    qtest_add_func("/mcp/pointer/label", test_pointer_label);
    qtest_add_func("/mcp/pointer/look-anim", test_pointer_look_anim);
    qtest_add_func("/mcp/pointer/look-on-way", test_pointer_look_on_way);
    if (qtest_has_device("ati-vga")) {
        qtest_add_func("/mcp/pointer/hw-cursor", test_pointer_hw_cursor);
        qtest_add_func("/mcp/pointer/hw-cursor-clamped",
                       test_pointer_hw_cursor_clamped);
        qtest_add_func("/mcp/pointer/hw-cursor-coarse",
                       test_pointer_hw_cursor_coarse);
        qtest_add_func("/mcp/pointer/hw-cursor-hidden",
                       test_pointer_hw_cursor_hidden);
        qtest_add_func("/mcp/pointer/natural-hw", test_pointer_natural_hw);
    }
    qtest_add_func("/mcp/record", test_record);
    qtest_add_func("/mcp/record/calls", test_record_calls);
    qtest_add_func("/mcp/record/pointer", test_record_pointer);
    qtest_add_func("/mcp/record/skip", test_record_skip);
    qtest_add_func("/mcp/vm-stats", test_vm_stats);
    qtest_add_func("/mcp/vm-window", test_vm_window);
    qtest_add_func("/mcp/serial/expect", test_serial_expect);
    qtest_add_func("/mcp/serial/expect-quiet", test_serial_expect_quiet);
    qtest_add_func("/mcp/serial/run", test_serial_run);
    qtest_add_func("/mcp/serial/run-cancel", test_serial_run_cancel);
    qtest_add_func("/mcp/serial/run-takeover", test_serial_run_takeover);
    qtest_add_func("/mcp/serial/run-tty", test_serial_run_tty);
    qtest_add_func("/mcp/serial/telnet", test_serial_telnet);
    qtest_add_func("/mcp/serial/telnet-probe", test_serial_telnet_probe);
    qtest_add_func("/mcp/steps", test_steps);
    qtest_add_func("/mcp/media/disc", test_media_disc);
    qtest_add_func("/mcp/media/floppy", test_media_floppy);
    qtest_add_func("/mcp/media/unused-drive", test_media_unused_drive);
    qtest_add_func("/mcp/media/hfs-disc", test_media_hfs_disc);
    if (qtest_has_accel("tcg")) {
        qtest_add_func("/mcp/screen/text", test_screen_text);
        qtest_add_func("/mcp/debug/run", test_debug_run);
        qtest_add_func("/mcp/debug/memory", test_debug_memory);
        qtest_add_func("/mcp/debug/search", test_memory_search);
        qtest_add_func("/mcp/debug/search-refine",
                       test_memory_search_refine);
        qtest_add_func("/mcp/debug/coverage", test_debug_coverage);
        qtest_add_func("/mcp/sound", test_sound);
        qtest_add_func("/mcp/debug/symbols", test_debug_symbols);
        qtest_add_func("/mcp/debug/condition", test_debug_condition);
        qtest_add_func("/mcp/debug/condition-hits",
                       test_debug_condition_hits);
        qtest_add_func("/mcp/steps/debug", test_steps_debug);
        qtest_add_func("/mcp/steps/quit", test_steps_quit);
        qtest_add_func("/mcp/debug/retry", test_debug_retry);
        qtest_add_func("/mcp/debug/registers", test_debug_registers);
        qtest_add_func("/mcp/debug/watch", test_debug_watch);
        qtest_add_func("/mcp/debug/dma", test_debug_dma);
        qtest_add_func("/mcp/debug/ports", test_debug_ports);
        qtest_add_func("/mcp/debug/ports-mapped", test_debug_ports_mapped);
        qtest_add_func("/mcp/debug/mmio", test_debug_mmio);
        qtest_add_func("/mcp/debug/trace", test_debug_trace);
        qtest_add_func("/mcp/debug/history", test_debug_history);
        qtest_add_func("/mcp/debug/mask", test_debug_mask);
        qtest_add_func("/mcp/debug/several", test_debug_several);
        qtest_add_func("/mcp/debug/exception", test_debug_exception);
        qtest_add_func("/mcp/debug/register", test_debug_register);
    }
    return g_test_run();
}
