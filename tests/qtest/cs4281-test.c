/*
 * QTest testcase for the Cirrus Logic CS4281: the start of the AmigaOS 4.1
 * cs4281.audio driver
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci.h"
#include "libqos/pci-pc.h"
#include "hw/pci/pci_regs.h"

#define BA0_SPMC        0x03ec
#define BA0_CLKCR1      0x0400

#define SPMC_RSTN       0x00000001
#define CLKCR1_DLLP     0x00000010
#define CLKCR1_SWCE     0x00000020
#define CLKCR1_DLLRDY   0x01000000
#define CLKCR1_CLKON    0x02000000

/*
 * The driver takes the AC-Link out of reset through the copy of SPMC in BA0
 * without writing CWPR first, then starts the clock and waits for it.
 */
static void test_clock_without_cwpr(void)
{
    QTestState *qts = qtest_init("-device cs4281,addr=04.0");
    QPCIBus *bus = qpci_new_pc(qts, NULL);
    QPCIDevice *dev = qpci_device_find(bus, QPCI_DEVFN(4, 0));
    QPCIBar ba0;

    g_assert(dev);
    ba0 = qpci_iomap(dev, 0, NULL);
    /* it has no I/O BAR, which qpci_device_enable() wants */
    qpci_config_writew(dev, PCI_COMMAND,
                       PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER);

    qpci_io_writel(dev, ba0, BA0_SPMC, 0);
    qpci_io_writel(dev, ba0, BA0_SPMC, SPMC_RSTN);
    g_assert_cmphex(qpci_io_readl(dev, ba0, BA0_SPMC), ==, SPMC_RSTN);
    qpci_io_writel(dev, ba0, BA0_CLKCR1, CLKCR1_DLLP | CLKCR1_SWCE);
    g_assert_cmphex(qpci_io_readl(dev, ba0, BA0_CLKCR1), ==,
                    CLKCR1_DLLRDY | CLKCR1_CLKON | CLKCR1_DLLP | CLKCR1_SWCE);

    g_free(dev);
    qpci_free_pc(bus);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/cs4281/clock-without-cwpr", test_clock_without_cwpr);
    return g_test_run();
}
