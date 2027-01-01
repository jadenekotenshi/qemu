/*
 * QTest: held interrupts, BREAK and the receiver's pace on the Ultra 5's
 * SAB 82532 (se ports)
 *
 * The SAB 82532 holds an interrupt whose bit is masked in IMR0/IMR1: unless
 * VIS is set in IPC, a read of ISR0/ISR1 shows only the unmasked bits and
 * clears only those, and a held bit interrupts as soon as its mask bit is
 * cleared. NetBSD's and OpenBSD's sab driver rely on it: they start output
 * by clearing the mask of XPR (transmit pool ready), which the end of the
 * previous frame left held while it was masked. The model showed and
 * cleared the masked bits too, so the held XPR was gone when the driver
 * cleared its mask, no interrupt came, and the console's output stopped
 * after the first lines the userland wrote (under Sun's OpenBoot, whose
 * console on ttya is this chip). NetBSD's polled console sets VIS, which
 * shows the masked bits again.
 *
 * A BREAK on the chardev (telnet's BRK here) gives BRK and BRKT, which
 * NetBSD takes as its console's magic (into ddb) and Solaris as Stop-A.
 *
 * A byte that arrives between the read of TIME and the RFRD command gives
 * TIME again, next to the TCD of that command. Linux answers TIME with
 * another RFRD and leaves the block alone: it must get TCD again, or no
 * input comes any more.
 *
 * The receiver takes one character per character time at the programmed
 * rate. NetBSD's polled console takes one character and frees all that the
 * FIFO holds, so a line that arrived at once lost the rest.
 *
 * A PROM file that starts with OpenBoot's magic gives the machine the
 * Ultra 5 layout with the chip on the ebus; the CPU never runs it. The
 * ebus's BAR1 is also where OpenBoot finds it before it sets up PCI, at
 * PCI memory 0xf1000000, with the chip at 0x400000 in it. The chip's
 * interrupt line goes to the test.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qapi/error.h"
#include "qemu/sockets.h"
#include "qemu/timer.h"
#include "qobject/qdict.h"

#define SAB             (0x1ff00000000ULL + 0xf1000000 + 0x400000)
#define XFIFO           (SAB + 0x00)
#define CMDR            (SAB + 0x20)
#define STAR            (SAB + 0x20)
#define DAFO            (SAB + 0x27)
#define RFC             (SAB + 0x28)
#define RBCL            (SAB + 0x2a)
#define CCR0            (SAB + 0x2c)
#define CCR1            (SAB + 0x2d)
#define CCR2            (SAB + 0x2e)
#define BGR             (SAB + 0x34)
#define CCR4            (SAB + 0x3f)
#define IPC             (SAB + 0x39)
#define ISR0            (SAB + 0x3a)    /* write: IMR0 */
#define ISR1            (SAB + 0x3b)    /* write: IMR1 */
#define GIS             (SAB + 0x38)

#define STAR_RFNE       0x20
#define CMDR_RMC        0x80
#define CMDR_RFRD       0x20
#define CMDR_XF         0x08
#define CMDR_XRES       0x01
#define IPC_VIS         0x80
#define IPC_ICPL        0x01
#define ISR0_TCD        0x80
#define ISR0_TIME       0x40
#define ISR0_RPF        0x01
#define RFC_RFTH_32     0x0c
#define ISR1_BRK        0x80
#define ISR1_BRKT       0x40
#define ISR1_ALLS       0x20
#define ISR1_XPR        0x01
#define GIS_ISA1        0x08
#define GIS_ISB1        0x02

static char *obp_file, *sock_dir, *sock_path;
static const char *sab;

/* A PROM that the machine takes for Sun's OpenBoot (its magic, "OBMD") */
static char *make_obp_file(void)
{
    static const char magic[64] = "OBMD";
    char *path = NULL;
    int fd = g_file_open_tmp("sun4u-obp-XXXXXX.bin", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, magic, sizeof(magic)), ==, sizeof(magic));
    close(fd);
    return path;
}

static const char *find_sab(QTestState *qts)
{
    static char path[64];
    int i;

    for (i = 0; i < 64; i++) {
        QDict *rsp;
        bool found;

        snprintf(path, sizeof(path), "/machine/unattached/device[%d]", i);
        rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': "
                        "{ 'path': %s, 'property': 'type' } }", path);
        found = qdict_haskey(rsp, "return") &&
                !strcmp(qdict_get_str(rsp, "return"), "sab82532");
        qobject_unref(rsp);
        if (found) {
            return path;
        }
    }
    g_assert_not_reached();
}

/* ttya on a telnet socket, for the BREAK */
static QTestState *setup(void)
{
    QTestState *qts;

    obp_file = make_obp_file();
    sock_dir = g_dir_make_tmp("sun4u-sab-XXXXXX", NULL);
    g_assert_nonnull(sock_dir);
    sock_path = g_build_filename(sock_dir, "ttya.sock", NULL);
    qts = qtest_initf("-machine sun4u -nodefaults -bios %s "
                      "-chardev socket,id=ttya,path=%s,server=on,wait=off,"
                      "telnet=on -serial chardev:ttya", obp_file, sock_path);
    sab = find_sab(qts);
    qtest_irq_intercept_out_named(qts, sab, "sysbus-irq");

    /* What NetBSD's sab_attach() and sabtty_reset() leave */
    qtest_writeb(qts, IPC, IPC_ICPL);
    qtest_writeb(qts, ISR0, 0xff);
    qtest_writeb(qts, ISR1, 0xff);
    qtest_writeb(qts, CMDR, CMDR_XRES);
    return qts;
}

static void teardown(QTestState *qts)
{
    qtest_quit(qts);
    unlink(sock_path);
    rmdir(sock_dir);
    unlink(obp_file);
    g_free(sock_path);
    g_free(sock_dir);
    g_free(obp_file);
}

static bool irq(QTestState *qts)
{
    return qtest_get_irq(qts, 0);
}

/* One frame, as sabtty_intr() sends it */
static void send_frame(QTestState *qts, const char *s)
{
    while (*s) {
        qtest_writeb(qts, XFIFO, *s++);
    }
    qtest_writeb(qts, CMDR, CMDR_XF);
}

/*
 * A masked XPR is held, not shown and not cleared by a read, and
 * interrupts when its mask is cleared: NetBSD's way of starting output.
 */
static void test_held_xpr(void)
{
    QTestState *qts = setup();

    /* the transmitter's reset gave XPR and ALLS, both masked */
    g_assert_false(irq(qts));
    g_assert_cmphex(qtest_readb(qts, ISR1), ==, 0);
    g_assert_cmphex(qtest_readb(qts, GIS), ==, 0);

    /* sabtty_start(): XPR and ALLS unmasked */
    qtest_writeb(qts, ISR1, (uint8_t)~(ISR1_XPR | ISR1_ALLS));
    g_assert_true(irq(qts));
    g_assert_cmphex(qtest_readb(qts, GIS), ==, GIS_ISA1);

    /* sabtty_intr(): the last frame, then XPR masked; ALLS stays open */
    g_assert_cmphex(qtest_readb(qts, ISR1), ==, ISR1_XPR | ISR1_ALLS);
    g_assert_false(irq(qts));
    send_frame(qts, "ok\r\n");
    qtest_writeb(qts, ISR1, (uint8_t)~ISR1_ALLS);
    g_assert_true(irq(qts));

    /* the next interrupt: ALLS only, the frame's XPR is held */
    g_assert_cmphex(qtest_readb(qts, ISR1), ==, ISR1_ALLS);
    g_assert_false(irq(qts));
    qtest_writeb(qts, ISR1, 0xff);
    g_assert_cmphex(qtest_readb(qts, ISR1), ==, 0);

    /* the next sabtty_start(): the held XPR interrupts at once */
    qtest_writeb(qts, ISR1, (uint8_t)~(ISR1_XPR | ISR1_ALLS));
    g_assert_true(irq(qts));
    g_assert_cmphex(qtest_readb(qts, ISR1), ==, ISR1_XPR);
    g_assert_false(irq(qts));
    teardown(qts);
}

/* With VIS a read shows the masked bits too and clears them (polling) */
static void test_vis(void)
{
    QTestState *qts = setup();

    /* channel B holds its reset's XPR and ALLS too */
    qtest_writeb(qts, IPC, IPC_VIS | IPC_ICPL);
    g_assert_cmphex(qtest_readb(qts, GIS), ==, GIS_ISA1 | GIS_ISB1);
    g_assert_cmphex(qtest_readb(qts, ISR1), ==, ISR1_XPR | ISR1_ALLS);
    g_assert_cmphex(qtest_readb(qts, ISR1), ==, 0);

    qtest_writeb(qts, IPC, IPC_ICPL);
    qtest_writeb(qts, ISR1, (uint8_t)~(ISR1_XPR | ISR1_ALLS));
    g_assert_false(irq(qts));
    teardown(qts);
}

/* A BREAK (telnet's IAC BRK) gives BRK and BRKT */
static void test_break(void)
{
    static const uint8_t iac_brk[] = { 0xff, 0xf3 };
    QTestState *qts = setup();
    int fd, i;

    /* NetBSD's mask: BRK masked, BRKT open */
    qtest_writeb(qts, ISR1, (uint8_t)~ISR1_BRKT);
    g_assert_false(irq(qts));

    fd = unix_connect(sock_path, &error_abort);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, iac_brk, sizeof(iac_brk)), ==, sizeof(iac_brk));
    /* Let the main loop read the socket */
    for (i = 0; i < 500 && !irq(qts); i++) {
        g_usleep(10000);
        qtest_clock_step(qts, 1000000);
    }
    g_assert_true(irq(qts));
    g_assert_cmphex(qtest_readb(qts, ISR1), ==, ISR1_BRKT);
    g_assert_false(irq(qts));

    /* BRK was held under its mask */
    qtest_writeb(qts, ISR1, (uint8_t)~(ISR1_BRK | ISR1_BRKT));
    g_assert_true(irq(qts));
    g_assert_cmphex(qtest_readb(qts, ISR1), ==, ISR1_BRK);
    close(fd);
    teardown(qts);
}

static void wait_irq(QTestState *qts)
{
    int i;

    for (i = 0; i < 500 && !irq(qts); i++) {
        g_usleep(10000);
        qtest_clock_step(qts, 1000000);
    }
    g_assert_true(irq(qts));
}

/* Linux' way with TIME next to a block: RFRD gives the block again */
static void test_late_byte(void)
{
    static const char more[] = "0123456789abcdef0123456789abcdef";
    QTestState *qts = setup();
    int fd, i;

    qtest_writeb(qts, RFC, RFC_RFTH_32);
    qtest_writeb(qts, ISR0, (uint8_t)~(ISR0_TCD | ISR0_TIME | ISR0_RPF));
    fd = unix_connect(sock_path, &error_abort);
    g_assert_cmpint(fd, >=, 0);

    g_assert_cmpint(write(fd, "a", 1), ==, 1);
    wait_irq(qts);
    g_assert_cmphex(qtest_readb(qts, ISR0), ==, ISR0_TIME);
    g_assert_cmpint(write(fd, "b", 1), ==, 1);
    wait_irq(qts);
    qtest_writeb(qts, CMDR, CMDR_RFRD);
    g_assert_cmphex(qtest_readb(qts, ISR0), ==, ISR0_TCD | ISR0_TIME);
    g_assert_false(irq(qts));
    qtest_writeb(qts, CMDR, CMDR_RFRD);
    g_assert_cmphex(qtest_readb(qts, ISR0), ==, ISR0_TCD);
    g_assert_cmpint(qtest_readb(qts, RBCL), ==, 2);
    g_assert_cmpint(qtest_readb(qts, XFIFO), ==, 'a');
    g_assert_cmpint(qtest_readb(qts, XFIFO), ==, 'b');
    qtest_writeb(qts, CMDR, CMDR_RMC);
    g_assert_false(irq(qts));

    /* the same when the threshold is reached with a timeout pending */
    g_assert_cmpint(write(fd, "c", 1), ==, 1);
    wait_irq(qts);
    g_assert_cmpint(write(fd, more, 31), ==, 31);
    /* a character takes 1.04 ms at 9600 baud */
    for (i = 0; i < 100; i++) {
        g_usleep(10000);
        qtest_clock_step(qts, 1100000);
    }
    g_assert_cmphex(qtest_readb(qts, ISR0), ==, ISR0_RPF | ISR0_TIME);
    qtest_writeb(qts, CMDR, CMDR_RFRD);
    g_assert_cmphex(qtest_readb(qts, ISR0), ==, ISR0_RPF);
    /* FreeBSD goes by this count, which was still that of the last block */
    g_assert_cmpint(qtest_readb(qts, RBCL), ==, 32);

    /* a RFRD before the block is freed leaves nothing behind */
    qtest_writeb(qts, CMDR, CMDR_RFRD);
    qtest_writeb(qts, CMDR, CMDR_RMC);
    g_assert_cmphex(qtest_readb(qts, ISR0), ==, 0);
    close(fd);
    teardown(qts);
}

/* Let the main loop see the socket, with the virtual clock standing still */
static bool rx_ready(QTestState *qts, bool want)
{
    int i;

    for (i = 0; i < (want ? 500 : 20); i++) {
        if (qtest_readb(qts, STAR) & STAR_RFNE) {
            return true;
        }
        g_usleep(10000);
    }
    return false;
}

/* NetBSD's sabtty_cnpollc(): masked bits visible, a threshold of 32 bytes */
static void cnpollc(QTestState *qts)
{
    qtest_writeb(qts, IPC, IPC_VIS | IPC_ICPL);
    qtest_writeb(qts, RFC, 0x4c);
}

/* NetBSD's sabtty_cngetc(): one character, then the whole FIFO freed */
static char cngetc(QTestState *qts, int *count)
{
    char ch;

    qtest_writeb(qts, CMDR, CMDR_RFRD);
    g_assert_cmphex(qtest_readb(qts, ISR0) & ISR0_TCD, ==, ISR0_TCD);
    *count = qtest_readb(qts, RBCL);
    ch = qtest_readb(qts, XFIFO);
    qtest_writeb(qts, CMDR, CMDR_RMC);
    return ch;
}

/*
 * A line written to the chardev at once arrives a character at a time, at
 * the rate that the guest programmed: @char_ns, less 1% is too early
 */
static void check_pace(QTestState *qts, int fd, const char *line,
                       int64_t char_ns)
{
    const char *p;
    int count;

    g_assert_cmpint(write(fd, line, strlen(line)), ==, strlen(line));
    for (p = line; *p; p++) {
        g_assert_true(rx_ready(qts, true));
        g_assert_cmpint(cngetc(qts, &count), ==, *p);
        g_assert_cmpint(count, ==, 1);
        qtest_clock_step(qts, char_ns * 99 / 100);
        g_assert_false(rx_ready(qts, false));
        qtest_clock_step(qts, char_ns * 2 / 100);
    }
    g_assert_false(rx_ready(qts, false));
}

static void test_rx_pace(void)
{
    QTestState *qts = setup();
    int fd = unix_connect(sock_path, &error_abort);

    g_assert_cmpint(fd, >=, 0);
    cnpollc(qts);

    /* The chip not set up: 9600 baud, 8 data bits, no parity, 1 stop bit */
    check_pace(qts, fd, "c\r", 10 * NANOSECONDS_PER_SECOND / 9600);

    /* 9600 as sabtty_reset() and sabttyparam() program it: 47, 2 */
    qtest_writeb(qts, CCR0, 0xc3);
    qtest_writeb(qts, CCR1, 0x1f);
    qtest_writeb(qts, CCR2, 0x38);
    qtest_writeb(qts, CCR4, 0xd0);
    qtest_writeb(qts, BGR, 47 | 2 << 6);
    check_pace(qts, fd, "bt\r", 10 * NANOSECONDS_PER_SECOND / 9600);

    /* 7 data bits, parity, 2 stop bits */
    qtest_writeb(qts, DAFO, 0x20 | 0x04 | 0x01);
    check_pace(qts, fd, "x\r", 11 * NANOSECONDS_PER_SECOND / 9600);
    qtest_writeb(qts, DAFO, 0);

    /* 300 baud: 47, 7, with BR8 in CCR2 */
    qtest_writeb(qts, BGR, (47 | 7 << 6) & 0xff);
    qtest_writeb(qts, CCR2, 0x38 | 0x40);
    check_pace(qts, fd, "x\r", 10 * NANOSECONDS_PER_SECOND / 300);

    /* 9600 without the enhanced mode: 29491200 / 16 / 2 / (95 + 1) */
    qtest_writeb(qts, CCR4, 0x90);
    qtest_writeb(qts, CCR2, 0x38);
    qtest_writeb(qts, BGR, 95);
    check_pace(qts, fd, "x\r", 10 * NANOSECONDS_PER_SECOND / 9600);

    close(fd);
    teardown(qts);
}

/* The time left of a character on the line goes with a snapshot's state */
static void test_rx_pace_migrate(void)
{
    const int64_t char_ns = 10 * NANOSECONDS_PER_SECOND / 9600;
    QTestState *qts = setup();
    g_autofree char *state = g_strdup_printf("%s/state", sock_dir);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    g_autofree char *sock2 = g_strdup_printf("%s/ttya2.sock", sock_dir);
    QTestState *to;
    int fd = unix_connect(sock_path, &error_abort), count;

    g_assert_cmpint(fd, >=, 0);
    cnpollc(qts);
    g_assert_cmpint(write(fd, "a", 1), ==, 1);
    g_assert_true(rx_ready(qts, true));
    g_assert_cmpint(cngetc(qts, &count), ==, 'a');
    qtest_clock_step(qts, char_ns / 2);

    qtest_qmp_assert_success(qts, "{ 'execute': 'migrate',"
                             " 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(qts, "STOP");
    while (true) {
        QDict *rsp = qtest_qmp_assert_success_ref(qts,
                                         "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(rsp, "status");
        bool done = status && !strcmp(status, "completed");

        g_assert_false(status && !strcmp(status, "failed"));
        qobject_unref(rsp);
        if (done) {
            break;
        }
        g_usleep(10000);
    }

    to = qtest_initf("-machine sun4u -nodefaults -bios %s "
                     "-chardev socket,id=ttya,path=%s,server=on,wait=off "
                     "-serial chardev:ttya -incoming defer", obp_file, sock2);
    /* qtest's virtual clock does not migrate */
    qtest_clock_step(to, char_ns / 2);
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming',"
                             " 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(to, "RESUME");
    close(fd);
    fd = unix_connect(sock2, &error_abort);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, "b", 1), ==, 1);
    g_assert_false(rx_ready(to, false));
    qtest_clock_step(to, char_ns * 49 / 100);
    g_assert_false(rx_ready(to, false));
    qtest_clock_step(to, char_ns * 2 / 100);
    g_assert_true(rx_ready(to, true));
    g_assert_cmpint(cngetc(to, &count), ==, 'b');
    close(fd);
    qtest_quit(to);
    unlink(sock2);
    unlink(state);
    teardown(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4u-sab82532/held-xpr", test_held_xpr);
    qtest_add_func("sun4u-sab82532/vis", test_vis);
    qtest_add_func("sun4u-sab82532/break", test_break);
    qtest_add_func("sun4u-sab82532/late-byte", test_late_byte);
    qtest_add_func("sun4u-sab82532/rx-pace", test_rx_pace);
    qtest_add_func("sun4u-sab82532/rx-pace-migrate", test_rx_pace_migrate);

    return g_test_run();
}
