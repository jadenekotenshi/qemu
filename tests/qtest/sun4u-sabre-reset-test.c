/*
 * QTest: the sabre's PCI control/status registers after a reset on sun4u
 *
 * The sabre kept its PCI control/status registers across a system reset,
 * with what the guest had last written there. Solaris writes its error
 * bits back to clear them; after a reboot (the firmware resets the
 * machine) the next boot read them as set and warned "pcipsy0: SERR
 * asserted on pci bus". A reset must leave them as a power-on does.
 *
 * A reset after the power-on one also drops the code translated for the
 * system before (a TB flush): the firmware clears the RAM after a reset,
 * and with the old translations still there each store to a page full of
 * them took long enough that the clear ran for minutes after a
 * Linux guest had run for a while.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define SABRE_CONFIG    0x1fe00000000ULL    /* sabre registers (big-endian) */
#define PCI_CONTROL     (SABRE_CONFIG + 0x2000)
#define PCI_CONTROL_END (SABRE_CONFIG + 0x2030)

static void test_pci_control_reset(void)
{
    QTestState *qts = qtest_init("-machine sun4u -nodefaults");
    uint64_t addr;

    /* As at power-on */
    for (addr = PCI_CONTROL; addr < PCI_CONTROL_END; addr += 4) {
        g_assert_cmphex(qtest_readl(qts, addr), ==, 0);
    }

    /*
     * What a guest writes: error bits and its own settings. The error bits
     * are write-one-to-clear: SERR and SBH_ERR (bits 34 and 35) and the
     * PCI AFSR at 0x2010 stay 0.
     */
    for (addr = PCI_CONTROL; addr < PCI_CONTROL_END; addr += 4) {
        uint32_t expect = 0xffffffff;

        if (addr == PCI_CONTROL) {
            expect = 0xfffffff3;
        } else if (addr == PCI_CONTROL + 0x10 || addr == PCI_CONTROL + 0x14) {
            expect = 0;
        }
        qtest_writel(qts, addr, 0xffffffff);
        g_assert_cmphex(qtest_readl(qts, addr), ==, expect);
    }

    qtest_system_reset(qts);

    for (addr = PCI_CONTROL; addr < PCI_CONTROL_END; addr += 4) {
        g_assert_cmphex(qtest_readl(qts, addr), ==, 0);
    }

    qtest_quit(qts);
}

/* The "TB flush count" of "info jit" */
static uint64_t tb_flushes(QTestState *qts)
{
    g_autofree char *jit = qtest_hmp(qts, "info jit");
    const char *p = strstr(jit, "TB flush count");

    g_assert_nonnull(p);
    return g_ascii_strtoull(p + strlen("TB flush count"), NULL, 10);
}

static void test_reset_tb_flush(void)
{
    QTestState *qts = qtest_init("-machine sun4u -accel tcg -nodefaults");
    gint64 end;
    uint64_t n0, n;

    /* The firmware runs and translates code; the power-on reset flushes nothing */
    g_usleep(300 * 1000);
    n0 = tb_flushes(qts);

    qtest_system_reset(qts);

    /* The flush is queued for the CPU, done before it runs again */
    end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    while ((n = tb_flushes(qts)) == n0 && g_get_monotonic_time() < end) {
        g_usleep(10 * 1000);
    }
    g_assert_cmpuint(n, ==, n0 + 1);

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/sun4u/sabre/pci-control-reset", test_pci_control_reset);
    if (qtest_has_accel("tcg")) {
        qtest_add_func("/sun4u/reset/tb-flush", test_reset_tb_flush);
    }
    return g_test_run();
}
