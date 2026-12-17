/*
 * QTest: the parts of the Ultra 5/10 board that Sun's OpenBoot leaves as
 * they are at reset, on sun4u
 *
 * With Sun's OpenBoot sun4u builds an Ultra 5/10. Two things on it are
 * there from power-on on the real board, and OpenBoot relies on them
 * without setting them up:
 *
 * - The ebus (the PCIO) answers in BAR0 at PCI memory 0xf0000000, the flash
 *   PROM. OpenBoot never writes or sizes that BAR and puts 0xf0000000 in
 *   the ebus' ranges. BAR0 read 0, and FreeBSD's ebus driver, which
 *   compares the two, didn't attach: no console after the kernel's own
 *   messages.
 * - The hme, the PCIO's second function (01.1 behind the simba at 00:01.1).
 *   OpenBoot's net alias names it, and FreeBSD's loader passes OpenBoot the
 *   -1 that finddevice returns without it, which stopped the loader with
 *   "Memory Address not Aligned". The board gets one without a netdev when
 *   no -net nic of the board's model is given; the IDPROM's MAC address
 *   still comes from the first NIC given.
 *
 * Neither changes with OpenBIOS, which sets up the BARs itself. A PROM
 * file that starts with OpenBoot's magic gives the Ultra 5/10 layout; the
 * CPU never runs it.
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "hw/pci/pci_regs.h"

#define PCI_CONFIG      0x1fe01000000ULL    /* PCI configuration space */
#define PCI_MEM         0x1ff00000000ULL    /* PCI memory space */
#define DEVFN_SIMBA_A   0x09                /* 00:01.1 */
#define BUS_A           1
#define DEVFN_EBUS      0x08                /* 01:01.0 */
#define DEVFN_HME       0x09                /* 01:01.1 */
#define EBUS_BAR0       0xf0000000
/*
 * OpenBoot's NVRAM is at the start of the ebus' BAR1, which it reaches at
 * PCI memory 0xf1000000 before it has set up PCI; the IDPROM is its end
 */
#define IDPROM          (PCI_MEM + 0xf1000000 + 0x1fd8)

static char *obp_file;

static uint64_t cfg_addr(int bus, int devfn, int reg)
{
    return PCI_CONFIG + (bus << 16) + (devfn << 8) + reg;
}

/* Byte accesses only: configuration space is little-endian */
static void cfg_write(QTestState *qts, int bus, int devfn, int reg,
                      uint32_t val, int len)
{
    int i;

    for (i = 0; i < len; i++) {
        qtest_writeb(qts, cfg_addr(bus, devfn, reg + i), val >> (8 * i));
    }
}

static uint32_t cfg_read(QTestState *qts, int bus, int devfn, int reg,
                         int len)
{
    uint32_t val = 0;
    int i;

    for (i = 0; i < len; i++) {
        val |= qtest_readb(qts, cfg_addr(bus, devfn, reg + i)) << (8 * i);
    }
    return val;
}

/* A PROM that the machine takes for Sun's OpenBoot (its magic, "OBMD") */
static const char *obp(void)
{
    static const char magic[64] = "OBMD";
    int fd;

    if (!obp_file) {
        fd = g_file_open_tmp("sun4u-obp-XXXXXX.bin", &obp_file, NULL);
        g_assert_cmpint(fd, >=, 0);
        g_assert_cmpint(write(fd, magic, sizeof(magic)), ==, sizeof(magic));
        close(fd);
    }
    return obp_file;
}

/* Bus 1 behind the simba at 00:01.1, as the firmware numbers it */
static void bus_a(QTestState *qts)
{
    cfg_write(qts, 0, DEVFN_SIMBA_A, PCI_SECONDARY_BUS, BUS_A, 1);
    cfg_write(qts, 0, DEVFN_SIMBA_A, PCI_SUBORDINATE_BUS, BUS_A, 1);
}

static uint32_t ebus_bar0(QTestState *qts)
{
    bus_a(qts);
    g_assert_cmphex(cfg_read(qts, BUS_A, DEVFN_EBUS, PCI_DEVICE_ID, 2), ==,
                    0x1000);
    return cfg_read(qts, BUS_A, DEVFN_EBUS, PCI_BASE_ADDRESS_0, 4);
}

/* BAR0 is at 0xf0000000 from reset, and the flash PROM is there */
static void test_ebus_bar0(void)
{
    QTestState *qts = qtest_initf("-machine sun4u -nodefaults -bios %s",
                                  obp());

    g_assert_cmphex(ebus_bar0(qts), ==, EBUS_BAR0);

    /*
     * The flash is in BAR0: moved to 16 MB, behind the bridge's window
     * there, with memory on, the PROM's first word is there. (At
     * 0xf0000000 the PROM itself is at the same address for the CPU.)
     */
    cfg_write(qts, BUS_A, DEVFN_EBUS, PCI_BASE_ADDRESS_0, 0x01000000, 4);
    g_assert_cmphex(cfg_read(qts, BUS_A, DEVFN_EBUS, PCI_BASE_ADDRESS_0, 4),
                    ==, 0x01000000);
    cfg_write(qts, 0, DEVFN_SIMBA_A, PCI_MEMORY_BASE, 0x0100, 2);
    cfg_write(qts, 0, DEVFN_SIMBA_A, PCI_MEMORY_LIMIT, 0x0100, 2);
    cfg_write(qts, 0, DEVFN_SIMBA_A, PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    cfg_write(qts, BUS_A, DEVFN_EBUS, PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
    g_assert_cmphex(qtest_readl(qts, PCI_MEM + 0x01000000), ==, 0x4f424d44);

    /* A system reset puts it back at 0xf0000000 */
    qtest_system_reset(qts);
    g_assert_cmphex(ebus_bar0(qts), ==, EBUS_BAR0);
    qtest_quit(qts);
}

/* OpenBIOS assigns BAR0 itself: 0 at reset, as before */
static void test_ebus_bar0_openbios(void)
{
    QTestState *qts = qtest_init("-machine sun4u -nodefaults "
                                 "-bios openbios-sparc64");

    g_assert_cmphex(ebus_bar0(qts), ==, 0);
    qtest_quit(qts);
}

/* The vendor and device of 01:01.1 with `args` and `bios` */
static uint32_t board_nic(const char *bios, const char *args)
{
    QTestState *qts = qtest_initf("-machine sun4u -nodefaults -bios %s %s",
                                  bios, args);
    uint32_t id;

    bus_a(qts);
    id = cfg_read(qts, BUS_A, DEVFN_HME, PCI_VENDOR_ID, 4);
    qtest_quit(qts);
    return id;
}

/* Under OpenBoot the board has its hme without any NIC given */
static void test_board_hme(void)
{
    g_assert_cmphex(board_nic(obp(), ""), ==, 0x1001108e);
    g_assert_cmphex(board_nic(obp(), "-device sunhme,bus=pciB,addr=1"), ==,
                    0x1001108e);
    /* OpenBIOS has no such board: nothing there, as before */
    g_assert_cmphex(board_nic("openbios-sparc64", ""), ==, 0xffffffff);
}

/* The IDPROM's MAC address under OpenBoot with `args` */
static void check_idprom(const char *args, const char *mac)
{
    QTestState *qts = qtest_initf("-machine sun4u -nodefaults -bios %s %s",
                                  obp(), args);
    uint8_t a[6];
    char got[18];
    int i;

    for (i = 0; i < 6; i++) {
        a[i] = qtest_readb(qts, IDPROM + 2 + i);
    }
    qtest_quit(qts);
    snprintf(got, sizeof(got), "%02x:%02x:%02x:%02x:%02x:%02x",
             a[0], a[1], a[2], a[3], a[4], a[5]);
    g_assert_cmpstr(got, ==, mac);
}

/* The board's hme without a netdev doesn't take the IDPROM's address */
static void test_idprom(void)
{
    check_idprom("", "52:54:00:12:34:56");
    check_idprom("-device sunhme,mac=bc:24:11:00:00:09,bus=pciB,addr=1",
                 "bc:24:11:00:00:09");
    check_idprom("-net nic,model=sunhme,macaddr=bc:24:11:00:00:0a "
                 "-device sunhme,mac=bc:24:11:00:00:0b,bus=pciB,addr=1",
                 "bc:24:11:00:00:0a");
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4u-ultra5/ebus-bar0", test_ebus_bar0);
    qtest_add_func("sun4u-ultra5/ebus-bar0-openbios", test_ebus_bar0_openbios);
    qtest_add_func("sun4u-ultra5/board-hme", test_board_hme);
    qtest_add_func("sun4u-ultra5/idprom", test_idprom);

    ret = g_test_run();
    if (obp_file) {
        unlink(obp_file);
        g_free(obp_file);
    }
    return ret;
}
