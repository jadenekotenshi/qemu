/*
 * QTest: the chips of the SGI Indy (IP24)
 *
 * The IDs that the PROM and IRIX look at, and the power button.  Nothing runs
 * on the CPU: the test drives the registers itself.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define MC_SYSID        0x1fa0001cULL

#define HPC3            0x1fb80000ULL
#define IOC             (HPC3 + 0x59800)
#define IOC_PANEL       (IOC + 0x53)
#define IOC_SYS_ID      (IOC + 0x5b)
#define IOC_L1_STAT     (IOC + 0x8b)

#define SYS_ID_INDY     0x26
#define PANEL_POWER     0x01
#define PANEL_POWER_INT 0x02
#define PANEL_IDLE      0xf2
#define L1_PANEL        0x02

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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/indy/ids", test_ids);
    qtest_add_func("/indy/power-button", test_power_button);
    return g_test_run();
}
