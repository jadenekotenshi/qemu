/*
 * QTest: the chips of the SGI Indy (IP24)
 *
 * The IDs that the PROM and IRIX look at, the power button, and the end of
 * the Ethernet's transmit chain.  Nothing runs on the CPU: the test drives
 * the registers itself.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define MC_SYSID        0x1fa0001cULL
#define MC_MEMCFG0      0x1fa000c4ULL

#define HPC3            0x1fb80000ULL
#define ENET_RESET      (HPC3 + 0x15014)
#define ENET_TX_NBDP    (HPC3 + 0x16004)
#define ENET_TX_CTRL    (HPC3 + 0x17004)
#define IOC             (HPC3 + 0x59800)
#define IOC_PANEL       (IOC + 0x53)
#define IOC_SYS_ID      (IOC + 0x5b)
#define IOC_L1_STAT     (IOC + 0x8b)

#define SYS_ID_INDY     0x26
#define PANEL_POWER     0x01
#define PANEL_POWER_INT 0x02
#define PANEL_IDLE      0xf2
#define L1_PANEL        0x02

#define RESET_CLRINT    0x02
#define TX_ACTIVE       0x200

/* a transmit descriptor: buffer, flags and count, next */
#define RING            0x08100000ULL
#define DESC(n)         (RING + (n) * 16)
#define BUFFER          0x08110000
#define DESC_EOX        0x80000000
#define DESC_EOP        0x40000000
#define DESC_XIE        0x20000000
#define DESC_TXD        0x00008000

#define INDY_ARGS       "-machine indy,graphics=off "

static void test_ids(void)
{
    QTestState *qts = qtest_init(INDY_ARGS);

    /* the MC's revision and the EISA bit */
    g_assert_cmphex(qtest_readl(qts, MC_SYSID), ==, 0x13);
    g_assert_cmphex(qtest_readb(qts, IOC_SYS_ID), ==, SYS_ID_INDY);
    qtest_quit(qts);
}

static void test_power_button(void)
{
    QTestState *qts = qtest_init(INDY_ARGS);
    uint8_t panel;

    g_assert_cmphex(qtest_readb(qts, IOC_PANEL), ==, PANEL_IDLE | PANEL_POWER);
    g_assert_cmphex(qtest_readb(qts, IOC_L1_STAT) & L1_PANEL, ==, 0);

    qtest_qmp_assert_success(qts, "{ 'execute': 'system_powerdown' }");
    qtest_qmp_eventwait(qts, "POWERDOWN");
    panel = qtest_readb(qts, IOC_PANEL);
    g_assert_cmphex(panel, ==, (PANEL_IDLE | PANEL_POWER) & ~PANEL_POWER_INT);
    g_assert_cmphex(qtest_readb(qts, IOC_L1_STAT) & L1_PANEL, ==, L1_PANEL);

    /* a one in the interrupt's bit clears it */
    qtest_writeb(qts, IOC_PANEL, PANEL_POWER | PANEL_POWER_INT);
    g_assert_cmphex(qtest_readb(qts, IOC_L1_STAT) & L1_PANEL, ==, 0);

    /* the power supply goes off: QEMU ends */
    qtest_writeb(qts, IOC_PANEL, 0);
    qtest_qmp_eventwait(qts, "SHUTDOWN");
    qtest_quit(qts);
}

/* One packet at the end of the chain */
static void tx_queue(QTestState *qts, int n)
{
    qtest_writel(qts, DESC(n), BUFFER);
    qtest_writel(qts, DESC(n) + 4, DESC_EOX | DESC_EOP | DESC_XIE | 60);
    qtest_writel(qts, DESC(n) + 8, DESC(n + 1));
    if (n) {
        qtest_writel(qts, DESC(n - 1) + 4,
                     qtest_readl(qts, DESC(n - 1) + 4) & ~DESC_EOX);
    }
}

static void tx_start(QTestState *qts, int n)
{
    qtest_writel(qts, ENET_TX_NBDP, DESC(n));
    qtest_writel(qts, ENET_TX_CTRL, TX_ACTIVE);
}

static bool tx_sent(QTestState *qts, int n)
{
    return qtest_readl(qts, DESC(n) + 4) & DESC_TXD;
}

static bool tx_active(QTestState *qts)
{
    return qtest_readl(qts, ENET_TX_CTRL) & TX_ACTIVE;
}

/*
 * IRIX 5.3 looks if the channel runs right after it queued a packet, and
 * hangs if that packet is out already.
 */
static void test_enet_tx_end(void)
{
    QTestState *qts = qtest_init(INDY_ARGS "-m 64");

    qtest_writel(qts, MC_MEMCFG0, 0x2f200000);  /* 64 MB at 0x08000000 */
    qtest_writel(qts, DESC(0), 0x12345678);
    g_assert_cmphex(qtest_readl(qts, DESC(0)), ==, 0x12345678);

    /* both are out before the driver looks: the end is news once */
    tx_queue(qts, 0);
    tx_queue(qts, 1);
    tx_start(qts, 0);
    g_assert_true(tx_active(qts));
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_true(tx_sent(qts, 0));
    g_assert_true(tx_sent(qts, 1));
    g_assert_true(tx_active(qts));
    g_assert_false(tx_active(qts));

    /* the channel stopped before the next was queued: start it */
    tx_queue(qts, 2);
    tx_start(qts, 2);
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_true(tx_sent(qts, 2));
    tx_queue(qts, 3);
    g_assert_false(tx_active(qts));
    g_assert_false(tx_sent(qts, 3));

    /* the interrupt says that it is at the end */
    tx_start(qts, 3);
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_true(tx_sent(qts, 3));
    qtest_writel(qts, ENET_RESET, RESET_CLRINT);
    g_assert_false(tx_active(qts));

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/indy/ids", test_ids);
    qtest_add_func("/indy/power-button", test_power_button);
    qtest_add_func("/indy/enet-tx-end", test_enet_tx_end);
    return g_test_run();
}
