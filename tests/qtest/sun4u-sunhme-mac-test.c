/*
 * QTest: the MAC address registers of a sunhme after a reset, on sun4u
 *
 * OpenBIOS gives each sunhme's node its local-mac-address, which Solaris
 * and NetBSD use when local-mac-address? is true. It has no other source
 * for it than the card's own registers: with OpenBIOS the cards have no
 * expansion ROM, and the IDPROM has one address for the machine. So each
 * card's registers hold its own address after a reset, whatever a guest
 * had put there before it.
 *
 * Nothing runs on the CPU, so the test opens pciB's memory window and sets
 * the cards' BARs itself.
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "hw/pci/pci_regs.h"

#define PCI_CONFIG      0x1fe01000000ULL    /* PCI configuration space */
#define PCI_MEM         0x1ff00000000ULL    /* PCI memory space */
#define DEVFN_SIMBA_B   0x08                /* 00:01.0 */
#define BUS_B           2
#define DEVFN_SLOT(n)   ((n) << 3)          /* 02:0n.0 */
#define WINDOW          0x01000000          /* pciB's memory window */
#define HME_BAR(n)      (WINDOW + (n) * 0x8000)

/* The MAC address registers, little-endian: two bytes of the address each */
#define MAC_ADDR0       0x6320              /* bytes 0 and 1 */
#define MAC_ADDR1       0x631c
#define MAC_ADDR2       0x6318

#define CARDS "-device sunhme,mac=bc:24:11:00:00:0b,bus=pciB,addr=1 " \
              "-device sunhme,mac=52:54:00:aa:bb:cc,bus=pciB,addr=2"

static void cfg_write(QTestState *qts, int bus, int devfn, int reg,
                      uint32_t val, int len)
{
    int i;

    for (i = 0; i < len; i++) {
        qtest_writeb(qts, PCI_CONFIG + (bus << 16) + (devfn << 8) + reg + i,
                     val >> (8 * i));
    }
}

/* As the firmware does it, after each reset */
static void map_cards(QTestState *qts)
{
    int n;

    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_SECONDARY_BUS, BUS_B, 1);
    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_SUBORDINATE_BUS, BUS_B, 1);
    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_MEMORY_BASE, WINDOW >> 16, 2);
    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_MEMORY_LIMIT, WINDOW >> 16, 2);
    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    for (n = 1; n <= 2; n++) {
        cfg_write(qts, BUS_B, DEVFN_SLOT(n), PCI_BASE_ADDRESS_0, HME_BAR(n),
                  4);
        cfg_write(qts, BUS_B, DEVFN_SLOT(n), PCI_COMMAND, PCI_COMMAND_MEMORY,
                  2);
    }
}

static uint32_t hme_read(QTestState *qts, int n, uint32_t reg)
{
    return bswap32(qtest_readl(qts, PCI_MEM + HME_BAR(n) + reg));
}

static void hme_write(QTestState *qts, int n, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, PCI_MEM + HME_BAR(n) + reg, bswap32(val));
}

static void check_mac(QTestState *qts, int n, uint32_t a0, uint32_t a1,
                      uint32_t a2)
{
    g_assert_cmphex(hme_read(qts, n, MAC_ADDR0), ==, a0);
    g_assert_cmphex(hme_read(qts, n, MAC_ADDR1), ==, a1);
    g_assert_cmphex(hme_read(qts, n, MAC_ADDR2), ==, a2);
}

static void test_reset(void)
{
    QTestState *qts = qtest_init("-machine sun4u -nodefaults "
                                 "-bios openbios-sparc64 " CARDS);

    map_cards(qts);
    check_mac(qts, 1, 0xbc24, 0x1100, 0x000b);
    check_mac(qts, 2, 0x5254, 0x00aa, 0xbbcc);

    /* what the drivers did before: the first card's address in both */
    hme_write(qts, 2, MAC_ADDR0, 0xbc24);
    hme_write(qts, 2, MAC_ADDR1, 0x1100);
    hme_write(qts, 2, MAC_ADDR2, 0x000b);
    check_mac(qts, 2, 0xbc24, 0x1100, 0x000b);

    qtest_system_reset(qts);
    map_cards(qts);
    check_mac(qts, 1, 0xbc24, 0x1100, 0x000b);
    check_mac(qts, 2, 0x5254, 0x00aa, 0xbbcc);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4u-sunhme-mac/reset", test_reset);

    return g_test_run();
}
