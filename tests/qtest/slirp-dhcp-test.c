/*
 * QTest testcase for DHCP with the user mode network
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <poll.h>
#include <sys/socket.h>
#include "libqtest.h"
#include "qemu/bswap.h"

#define TIMEOUT_MS  10000

/* Offsets in an Ethernet frame with a DHCP message */
#define ETH_TYPE    12
#define IP          14
#define IP_SRC      (IP + 12)
#define IP_DST      (IP + 16)
#define UDP         (IP + 20)
#define DHCP        (UDP + 8)
#define DHCP_XID    (DHCP + 4)
#define DHCP_YIADDR (DHCP + 16)
#define DHCP_CHADDR (DHCP + 28)
#define DHCP_COOKIE (DHCP + 236)
#define DHCP_OPTS   (DHCP + 240)
#define FRAME_SIZE  (DHCP + 548)

#define XID         0x12345678

static const uint8_t client_mac[6] = { 0x08, 0x00, 0x69, 0x12, 0x34, 0x56 };
static const uint8_t broadcast_mac[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

static uint16_t ip_checksum(const uint8_t *p)
{
    uint32_t sum = 0;

    for (int i = 0; i < 20; i += 2) {
        sum += lduw_be_p(p + i);
    }
    sum = (sum & 0xffff) + (sum >> 16);
    sum = (sum & 0xffff) + (sum >> 16);
    return ~sum;
}

/* Send a DHCPDISCOVER from an IP address, and get the DHCPOFFER */
static void discover(int fd, uint32_t src, uint16_t port, uint8_t *reply)
{
    uint8_t f[FRAME_SIZE] = { 0 };
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    ssize_t len;

    memcpy(f, broadcast_mac, 6);
    memcpy(f + 6, client_mac, 6);
    stw_be_p(f + ETH_TYPE, 0x0800);

    f[IP] = 0x45;
    stw_be_p(f + IP + 2, FRAME_SIZE - IP);
    f[IP + 8] = 60;
    f[IP + 9] = 17;
    stl_be_p(f + IP_SRC, src);
    stl_be_p(f + IP_DST, 0xffffffff);
    stw_be_p(f + IP + 10, ip_checksum(f + IP));

    stw_be_p(f + UDP, port);
    stw_be_p(f + UDP + 2, 67);
    stw_be_p(f + UDP + 4, FRAME_SIZE - UDP);

    f[DHCP] = 1;
    f[DHCP + 1] = 1;
    f[DHCP + 2] = 6;
    stl_be_p(f + DHCP_XID, XID);
    memcpy(f + DHCP_CHADDR, client_mac, 6);
    stl_be_p(f + DHCP_COOKIE, 0x63825363);
    f[DHCP_OPTS] = 53;
    f[DHCP_OPTS + 1] = 1;
    f[DHCP_OPTS + 2] = 1;
    f[DHCP_OPTS + 3] = 255;

    len = send(fd, f, sizeof(f), 0);
    g_assert_cmpint(len, ==, sizeof(f));

    /* Skip what is not a DHCP reply, such as ARP */
    do {
        g_assert_cmpint(poll(&pfd, 1, TIMEOUT_MS), ==, 1);
        len = recv(fd, reply, FRAME_SIZE, 0);
        g_assert_cmpint(len, >, 0);
    } while (len < DHCP_OPTS + 3 || lduw_be_p(reply + ETH_TYPE) != 0x0800 ||
             lduw_be_p(reply + UDP) != 67);

    g_assert_cmpint(reply[DHCP], ==, 2);
    g_assert_cmphex(ldl_be_p(reply + DHCP_XID), ==, XID);
    g_assert_cmphex(ldl_be_p(reply + DHCP_YIADDR), ==, 0x0a00020f);
    g_assert_cmpint(reply[DHCP_OPTS], ==, 53);
    g_assert_cmpint(reply[DHCP_OPTS + 2], ==, 2);
}

static void test_dhcp(void)
{
    uint8_t reply[FRAME_SIZE];
    QTestState *qts;
    int sv[2];

    g_assert_cmpint(socketpair(PF_UNIX, SOCK_DGRAM, 0, sv), ==, 0);
    qts = qtest_initf("-nodefaults -M none -netdev user,id=u "
                      "-netdev dgram,id=d,local.type=fd,local.str=%d "
                      "-netdev hubport,id=h0,hubid=0,netdev=u "
                      "-netdev hubport,id=h1,hubid=0,netdev=d", sv[1]);
    close(sv[1]);

    /* A client as in the RFC: slirp broadcasts the reply */
    discover(sv[0], 0, 68, reply);
    g_assert_cmpmem(reply, 6, broadcast_mac, 6);

    /* IRIX 5.3: from 255.255.255.0, and it wants the reply for itself */
    discover(sv[0], 0xffffff00, 1066, reply);
    g_assert_cmpmem(reply, 6, client_mac, 6);

    qtest_quit(qts);
    close(sv[0]);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/slirp/dhcp", test_dhcp);

    return g_test_run();
}
