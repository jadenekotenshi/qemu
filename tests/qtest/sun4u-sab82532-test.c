/*
 * QTest: held interrupts and BREAK on the Ultra 5's SAB 82532 (se ports)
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
#include "qobject/qdict.h"

#define SAB             (0x1ff00000000ULL + 0xf1000000 + 0x400000)
#define XFIFO           (SAB + 0x00)
#define CMDR            (SAB + 0x20)
#define IPC             (SAB + 0x39)
#define ISR0            (SAB + 0x3a)    /* write: IMR0 */
#define ISR1            (SAB + 0x3b)    /* write: IMR1 */
#define GIS             (SAB + 0x38)

#define CMDR_XF         0x08
#define CMDR_XRES       0x01
#define IPC_VIS         0x80
#define IPC_ICPL        0x01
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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4u-sab82532/held-xpr", test_held_xpr);
    qtest_add_func("sun4u-sab82532/vis", test_vis);
    qtest_add_func("sun4u-sab82532/break", test_break);

    return g_test_run();
}
