/*
 * QTest for the receive ring of the 82596 in the HP 9000/715
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define LAN             0xf0107000
#define LAN_PORT        (LAN + 4)
#define LAN_CA          (LAN + 8)
#define PORT_ALTSCP     2

#define SCP             0x100000
#define ISCP            0x100020
#define SCB             0x100040
#define DUMMY_RBD       0x100100
#define RFD(n)          (0x110000 + (n) * 0x1000)
#define RFD_DATA        0x10

#define SYSBUS          0x84        /* big endian, linear mode */
#define SCB_RNR         0x1000
#define SCB_ACK_ALL     0xf000
#define SCB_RU_START    0x0010
#define STAT_C          0x8000
#define CMD_EL          0x8000
#define CMD_FLEX        0x0008

#define FRAME_LEN       60

typedef struct {
    QTestState *qts;
    int fd;
} Lan;

static void write_swapped(QTestState *qts, uint32_t addr, uint32_t val)
{
    qtest_writew(qts, addr, val & 0xffff);
    qtest_writew(qts, addr + 2, val >> 16);
}

static void set_rfd(QTestState *qts, int n, int next, uint16_t cmd)
{
    qtest_writew(qts, RFD(n) + 2, cmd | CMD_FLEX);
    qtest_writel(qts, RFD(n) + 4, RFD(next));
    qtest_writel(qts, RFD(n) + 8, DUMMY_RBD);
    qtest_writew(qts, RFD(n) + 0xc, 0);
    qtest_writew(qts, RFD(n) + 0xe, 0x0800);
    qtest_writew(qts, RFD(n), 0);
}

static void ru_start(QTestState *qts, int n)
{
    qtest_writel(qts, SCB + 8, RFD(n));
    qtest_writew(qts, SCB + 2, SCB_ACK_ALL | SCB_RU_START);
    qtest_writel(qts, LAN_CA, 0);
}

/* A ring of three RFDs, the last one with EL, and the RU started on @first */
static Lan lan_start(int first)
{
    Lan lan;
    int sv[2];

    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    lan.fd = sv[0];
    lan.qts = qtest_initf("-M 715 -display none "
                          "-nic socket,fd=%d,model=lasi_82596", sv[1]);
    close(sv[1]);

    qtest_writew(lan.qts, SCP + 2, SYSBUS);
    write_swapped(lan.qts, SCP + 8, ISCP);
    write_swapped(lan.qts, ISCP + 4, SCB);
    qtest_writel(lan.qts, LAN_PORT, (SCP & 0xffff) | PORT_ALTSCP);
    qtest_writel(lan.qts, LAN_PORT, SCP >> 16);
    qtest_writel(lan.qts, LAN_CA, 0);

    set_rfd(lan.qts, 0, 1, 0);
    set_rfd(lan.qts, 1, 2, 0);
    set_rfd(lan.qts, 2, 0, CMD_EL);
    ru_start(lan.qts, first);
    return lan;
}

static void lan_stop(Lan *lan)
{
    close(lan->fd);
    qtest_quit(lan->qts);
}

static void send_frame(Lan *lan, uint8_t tag)
{
    uint8_t buf[4 + FRAME_LEN] = { 0 };

    buf[3] = FRAME_LEN;
    memset(buf + 4, 0xff, 6);
    buf[4 + 6] = 0x02;
    buf[4 + 14] = tag;
    g_assert_cmpint(send(lan->fd, buf, sizeof(buf), 0), ==, sizeof(buf));
}

static bool rfd_done(Lan *lan, int n)
{
    return qtest_readw(lan->qts, RFD(n)) & STAT_C;
}

/* The frame crosses a socket: wait for it in real time */
static void wait_frame(Lan *lan, int n, uint8_t tag)
{
    for (int i = 0; i < 5000 && !rfd_done(lan, n); i++) {
        g_usleep(1000);
    }
    g_assert_true(rfd_done(lan, n));
    g_assert_cmphex(qtest_readb(lan->qts, RFD(n) + RFD_DATA + 14), ==, tag);
}

static bool rnr(Lan *lan)
{
    return qtest_readw(lan->qts, SCB) & SCB_RNR;
}

/* The last RFD is left alone until the driver hands another one back */
static void test_hold(void)
{
    Lan lan = lan_start(0);

    for (int i = 0; i < 4; i++) {
        send_frame(&lan, 0xa0 + i);
    }
    wait_frame(&lan, 0, 0xa0);
    wait_frame(&lan, 1, 0xa1);
    g_usleep(50 * 1000);
    qtest_clock_step(lan.qts, 5 * 1000 * 1000);
    g_assert_false(rfd_done(&lan, 2));
    g_assert_false(rnr(&lan));

    /* the way drivers do it: a new end first, then EL off the old one */
    set_rfd(lan.qts, 0, 1, 0);
    set_rfd(lan.qts, 1, 2, CMD_EL);
    qtest_writew(lan.qts, RFD(2) + 2, CMD_FLEX);
    qtest_clock_step(lan.qts, 1000 * 1000);
    wait_frame(&lan, 2, 0xa2);
    wait_frame(&lan, 0, 0xa3);
    g_assert_false(rfd_done(&lan, 1));
    g_assert_false(rnr(&lan));
    lan_stop(&lan);
}

/* A driver that hands nothing back sees what the chip does */
static void test_timeout(void)
{
    Lan lan = lan_start(0);

    for (int i = 0; i < 3; i++) {
        send_frame(&lan, 0xb0 + i);
    }
    wait_frame(&lan, 1, 0xb1);
    g_usleep(50 * 1000);
    for (int i = 0; i < 30; i++) {
        qtest_clock_step(lan.qts, 1000 * 1000);
    }
    wait_frame(&lan, 2, 0xb2);
    g_assert_true(rnr(&lan));
    lan_stop(&lan);
}

/*
 * A driver that leaves EL alone until the RU stops pays for one hold only.
 * Once it moves EL on while the RU waits on the last RFD, frames are held
 * again.
 */
static void test_adaptive(void)
{
    Lan lan = lan_start(0);

    for (int i = 0; i < 3; i++) {
        send_frame(&lan, 0xd0 + i);
    }
    wait_frame(&lan, 1, 0xd1);
    g_usleep(50 * 1000);
    for (int i = 0; i < 30; i++) {
        qtest_clock_step(lan.qts, 1000 * 1000);
    }
    wait_frame(&lan, 2, 0xd2);
    g_assert_true(rnr(&lan));

    /* the clock stands still: a hold would not end */
    set_rfd(lan.qts, 0, 1, 0);
    set_rfd(lan.qts, 1, 2, 0);
    set_rfd(lan.qts, 2, 0, CMD_EL);
    ru_start(lan.qts, 0);
    for (int i = 0; i < 3; i++) {
        send_frame(&lan, 0xe0 + i);
    }
    wait_frame(&lan, 2, 0xe2);
    g_assert_true(rnr(&lan));

    /* the RU waits on RFD 2 when the driver moves EL on to RFD 1 */
    set_rfd(lan.qts, 0, 1, 0);
    set_rfd(lan.qts, 1, 2, 0);
    set_rfd(lan.qts, 2, 0, CMD_EL);
    ru_start(lan.qts, 0);
    send_frame(&lan, 0xf0);
    send_frame(&lan, 0xf1);
    wait_frame(&lan, 1, 0xf1);
    set_rfd(lan.qts, 0, 1, 0);
    set_rfd(lan.qts, 1, 2, CMD_EL);
    qtest_writew(lan.qts, RFD(2) + 2, CMD_FLEX);
    for (int i = 2; i < 5; i++) {
        send_frame(&lan, 0xf0 + i);
    }
    wait_frame(&lan, 2, 0xf2);
    wait_frame(&lan, 0, 0xf3);
    g_usleep(50 * 1000);
    g_assert_false(rfd_done(&lan, 1));
    g_assert_false(rnr(&lan));
    lan_stop(&lan);
}

/* An RFD the RU is started on is filled at once, also with EL */
static void test_single(void)
{
    Lan lan = lan_start(2);

    for (int i = 0; i < 3; i++) {
        send_frame(&lan, 0xc0 + i);
        wait_frame(&lan, 2, 0xc0 + i);
        g_assert_true(rnr(&lan));
        set_rfd(lan.qts, 2, 0, CMD_EL);
        ru_start(lan.qts, 2);
        g_assert_false(rnr(&lan));
    }
    lan_stop(&lan);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/hppa/i82596/rx-hold-last", test_hold);
    qtest_add_func("/hppa/i82596/rx-timeout", test_timeout);
    qtest_add_func("/hppa/i82596/rx-adaptive", test_adaptive);
    qtest_add_func("/hppa/i82596/rx-single", test_single);
    return g_test_run();
}
