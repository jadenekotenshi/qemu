/*
 * QTest testcase for the AMD Am79C965 (VESA local bus PCnet-32)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"

#define BASE    0x300
#define RDP     (BASE + 0x10)
#define RAP     (BASE + 0x12)
#define BDP     (BASE + 0x16)

#define INIT    0x100000
#define RXRING  0x101000
#define TXRING  0x102000
#define TXBUF   0x103000
#define RXBUF   0x104000
#define LEN     100

static uint16_t csr_read(QTestState *qts, int reg)
{
    qtest_outw(qts, RAP, reg);
    return qtest_inw(qts, RDP);
}

static void csr_write(QTestState *qts, int reg, uint16_t val)
{
    qtest_outw(qts, RAP, reg);
    qtest_outw(qts, RDP, val);
}

static void bcr_write(QTestState *qts, int reg, uint16_t val)
{
    qtest_outw(qts, RAP, reg);
    qtest_outw(qts, BDP, val);
}

static QTestState *start(void)
{
    return qtest_init("-M pc -nic none "
                      "-device am79c965,mac=52:54:00:12:34:56");
}

/* What NEXTSTEP 3.3's driver looks at before it takes the card */
static void test_id(void)
{
    QTestState *qts = start();
    uint32_t id;

    id = csr_read(qts, 88);
    id |= csr_read(qts, 89) << 16;
    g_assert_cmphex(id & 0x0fffffff, ==, 0x02430003);
    g_assert_cmphex(qtest_inb(qts, BASE), ==, 0x52);
    g_assert_cmphex(qtest_inb(qts, BASE + 5), ==, 0x56);
    qtest_quit(qts);
}

/* Loop a frame back through the rings */
static void loopback(bool set_lengths)
{
    QTestState *qts = start();
    uint8_t init[28] = {
        0x44, 0x00, 0x00, 0x00,                 /* INTL, LOOP; 1 + 1 rings */
        0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
    };
    uint8_t out[LEN], in[LEN];
    int i;

    stl_le_p(init + 20, RXRING);
    stl_le_p(init + 24, TXRING);
    qtest_memwrite(qts, INIT, init, sizeof(init));

    for (i = 0; i < LEN; i++) {
        out[i] = i < 6 ? init[4 + i] : i;
    }
    qtest_memwrite(qts, TXBUF, out, LEN);
    qtest_writel(qts, RXRING, RXBUF);
    qtest_writel(qts, RXRING + 4, 0x80000000 | (0xffff & -1536));
    qtest_writel(qts, RXRING + 8, 0);
    qtest_writel(qts, TXRING, TXBUF);
    qtest_writel(qts, TXRING + 4, 0x83000000 | (0xffff & -LEN));
    qtest_writel(qts, TXRING + 8, 0);

    bcr_write(qts, 20, 2);
    csr_write(qts, 1, INIT & 0xffff);
    csr_write(qts, 2, INIT >> 16);
    csr_write(qts, 0, 0x0001);                  /* INIT */
    g_assert_cmphex(csr_read(qts, 0) & 0x0100, ==, 0x0100);
    if (set_lengths) {
        csr_write(qts, 0, 0x0004);
        csr_write(qts, 76, 0xffff);
        csr_write(qts, 78, 0xffff);
    }
    csr_write(qts, 0, 0x010a);                  /* STRT, TDMD */
    g_assert_cmphex(csr_read(qts, 0) & 0x0600, ==, 0x0600);

    g_assert_cmphex(qtest_readl(qts, TXRING + 4) & 0xc0000000, ==, 0);
    g_assert_cmphex(qtest_readl(qts, RXRING + 4) & 0xff000000, ==, 0x03000000);
    qtest_memread(qts, RXBUF, in, LEN);
    g_assert_cmpmem(in, LEN, out, LEN);
    qtest_quit(qts);
}

static void test_loopback(void)
{
    loopback(false);
}

/* NEXTSTEP's driver sets the ring lengths itself before it starts */
static void test_loopback_lengths(void)
{
    loopback(true);
}

/* CSR76 and CSR78 hold the ring lengths as two's complements */
static void test_ring_length(void)
{
    QTestState *qts = start();
    uint8_t init[28] = { 0x00, 0x00, 0x60, 0x50 };      /* 64 + 32 rings */

    qtest_memwrite(qts, INIT, init, sizeof(init));
    bcr_write(qts, 20, 2);
    csr_write(qts, 1, INIT & 0xffff);
    csr_write(qts, 2, INIT >> 16);
    csr_write(qts, 0, 0x0001);
    g_assert_cmphex(csr_read(qts, 76), ==, 0xffc0);
    g_assert_cmphex(csr_read(qts, 78), ==, 0xffe0);
    csr_write(qts, 0, 0x0004);
    csr_write(qts, 76, 0xfff0);
    g_assert_cmphex(csr_read(qts, 76), ==, 0xfff0);
    qtest_quit(qts);
}

/* BCR21 picks the interrupt, and moves one that is already pending */
static void test_irq(void)
{
    static const int irqs[] = { 10, 5, 3, 15 };
    QTestState *qts = start();
    int i, j;

    qtest_irq_intercept_in(qts, "ioapic");
    csr_write(qts, 1, INIT & 0xffff);
    csr_write(qts, 2, INIT >> 16);
    csr_write(qts, 0, 0x0041);                  /* INEA, INIT */
    for (i = 0; i < 4; i++) {
        bcr_write(qts, 21, i);
        for (j = 0; j < 4; j++) {
            g_assert_cmpint(qtest_get_irq(qts, irqs[j]), ==, i == j);
        }
    }
    csr_write(qts, 0, 0x0140);                  /* clear IDON */
    g_assert_false(qtest_get_irq(qts, 15));
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/pcnet-vl/id", test_id);
    qtest_add_func("/pcnet-vl/loopback", test_loopback);
    qtest_add_func("/pcnet-vl/loopback-lengths", test_loopback_lengths);
    qtest_add_func("/pcnet-vl/ring-length", test_ring_length);
    qtest_add_func("/pcnet-vl/irq", test_irq);
    return g_test_run();
}
