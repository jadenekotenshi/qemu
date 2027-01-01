/*
 * QTest: the expansion ROM of a sunhme in a PCI slot of sun4u under Sun's
 * OpenBoot
 *
 * OpenBoot has a driver for the hme on the Ultra 5/10's board only. A
 * sunhme on pciB was a bare "ethernet" node to it, without an address:
 * Solaris had no driver for it, and NetBSD read 00:00:00:00:00:00. With
 * OpenBoot such a card has its FCode in an expansion ROM (QEMU,hme.bin),
 * and past the FCode the Vital Product Data with its own MAC address, in
 * the form that Sun's cards have them.
 *
 * The board's hme has no ROM, and with OpenBIOS no card has one: nothing
 * changes there. A state that was saved without the ROM loads into a
 * machine with it.
 *
 * A PROM file that starts with OpenBoot's magic gives the Ultra 5/10
 * layout; the CPU never runs it. The card's ROM file is made here too: a
 * PCI header and no FCode.
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "hw/pci/pci_regs.h"
#include "qobject/qdict.h"

#define PCI_CONFIG      0x1fe01000000ULL    /* PCI configuration space */
#define PCI_MEM         0x1ff00000000ULL    /* PCI memory space */
#define DEVFN_SIMBA_A   0x09                /* 00:01.1 */
#define DEVFN_SIMBA_B   0x08                /* 00:01.0 */
#define BUS_A           1
#define BUS_B           2
#define DEVFN_HME       0x09                /* 01:01.1 */
#define DEVFN_SLOT(n)   ((n) << 3)          /* 02:0n.0 */
#define ROM_ADDR        0x01000000
#define ROM_SIZE        0x10000
#define VPD_OFFSET      0x800
/* OpenBoot's NVRAM, at the start of the ebus' BAR1 */
#define NVRAM           (PCI_MEM + 0xf1000000)

static char *dir, *obp_file, *rom_file;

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

static uint32_t cfg_read(QTestState *qts, int bus, int devfn, int reg)
{
    uint32_t val = 0;
    int i;

    for (i = 0; i < 4; i++) {
        val |= qtest_readb(qts, cfg_addr(bus, devfn, reg + i)) << (8 * i);
    }
    return val;
}

static void make_files(void)
{
    static const char obp[64] = "OBMD";
    uint8_t rom[512] = { 0x55, 0xaa, 0x34, [0x18] = 0x1c };

    memcpy(rom + 0x1c, "PCIR\x8e\x10\x01\x10\0\0\x18\0\0\0\0\2\1\0\1\0\1\x80",
           22);
    dir = g_dir_make_tmp("sun4u-hme-XXXXXX", NULL);
    g_assert_nonnull(dir);
    obp_file = g_build_filename(dir, "obp.bin", NULL);
    rom_file = g_build_filename(dir, "QEMU,hme.bin", NULL);
    g_assert_true(g_file_set_contents(obp_file, obp, sizeof(obp), NULL));
    g_assert_true(g_file_set_contents(rom_file, (char *)rom, sizeof(rom),
                                      NULL));
}

/* The buses behind the simbas, with pciB's memory window over ROM_ADDR */
static void buses(QTestState *qts)
{
    int a = DEVFN_SIMBA_A, b = DEVFN_SIMBA_B;

    cfg_write(qts, 0, a, PCI_SECONDARY_BUS, BUS_A, 1);
    cfg_write(qts, 0, a, PCI_SUBORDINATE_BUS, BUS_A, 1);
    cfg_write(qts, 0, b, PCI_SECONDARY_BUS, BUS_B, 1);
    cfg_write(qts, 0, b, PCI_SUBORDINATE_BUS, BUS_B, 1);
    cfg_write(qts, 0, b, PCI_MEMORY_BASE, ROM_ADDR >> 16, 2);
    cfg_write(qts, 0, b, PCI_MEMORY_LIMIT, ROM_ADDR >> 16, 2);
    cfg_write(qts, 0, b, PCI_COMMAND, PCI_COMMAND_MEMORY, 2);
}

/* The size of the ROM that a device decodes, 0 without one */
static uint32_t rom_size(QTestState *qts, int bus, int devfn)
{
    uint32_t mask;

    g_assert_cmphex(cfg_read(qts, bus, devfn, PCI_VENDOR_ID), ==, 0x1001108e);
    cfg_write(qts, bus, devfn, PCI_ROM_ADDRESS, PCI_ROM_ADDRESS_MASK, 4);
    mask = cfg_read(qts, bus, devfn, PCI_ROM_ADDRESS);
    cfg_write(qts, bus, devfn, PCI_ROM_ADDRESS, 0, 4);
    return mask ? ~mask + 1 : 0;
}

/* The ROM of the card in `slot` has `mac` where the drivers look for it */
static void check_vpd(QTestState *qts, int slot, const uint8_t *mac)
{
    static const uint8_t head[] = { 0x90, 0x00, 0x09, 'N', 'A', 6 };
    int devfn = DEVFN_SLOT(slot), i;
    uint64_t rom = PCI_MEM + ROM_ADDR, pcir;

    g_assert_cmphex(rom_size(qts, BUS_B, devfn), ==, ROM_SIZE);
    cfg_write(qts, BUS_B, devfn, PCI_ROM_ADDRESS,
              ROM_ADDR | PCI_ROM_ADDRESS_ENABLE, 4);
    cfg_write(qts, BUS_B, devfn, PCI_COMMAND, PCI_COMMAND_MEMORY, 2);

    g_assert_cmphex(qtest_readb(qts, rom), ==, 0x55);
    g_assert_cmphex(qtest_readb(qts, rom + 1), ==, 0xaa);
    pcir = rom + qtest_readb(qts, rom + 0x18);
    g_assert_cmphex(qtest_readb(qts, pcir + 8), ==, VPD_OFFSET & 0xff);
    g_assert_cmphex(qtest_readb(qts, pcir + 9), ==, VPD_OFFSET >> 8);
    for (i = 0; i < sizeof(head); i++) {
        g_assert_cmphex(qtest_readb(qts, rom + VPD_OFFSET + i), ==, head[i]);
    }
    for (i = 0; i < 6; i++) {
        g_assert_cmphex(qtest_readb(qts, rom + VPD_OFFSET + 6 + i), ==,
                        mac[i]);
    }
    g_assert_cmphex(qtest_readb(qts, rom + VPD_OFFSET + 12), ==, 0x79);
    cfg_write(qts, BUS_B, devfn, PCI_ROM_ADDRESS, 0, 4);
}

static const uint8_t mac1[] = { 0xbc, 0x24, 0x11, 0x00, 0x00, 0x0b };
static const uint8_t mac2[] = { 0xbc, 0x24, 0x11, 0x00, 0x00, 0x0c };
#define CARDS "-device sunhme,mac=bc:24:11:00:00:0b,bus=pciB,addr=1%s " \
              "-device sunhme,mac=bc:24:11:00:00:0c,bus=pciB,addr=2%s"

/* Each card has its own address; the board's hme has no ROM */
static void test_cards(void)
{
    QTestState *qts = qtest_initf("-L %s -machine sun4u -nodefaults -bios %s "
                                  "-net nic,model=sunhme " CARDS,
                                  dir, obp_file, "", "");
    int i;

    for (i = 0; i < 2; i++) {
        buses(qts);
        check_vpd(qts, 1, mac1);
        check_vpd(qts, 2, mac2);
        g_assert_cmphex(rom_size(qts, BUS_A, DEVFN_HME), ==, 0);
        qtest_system_reset(qts);
    }
    qtest_quit(qts);

    /* the board's hme without a -net nic */
    qts = qtest_initf("-L %s -machine sun4u -nodefaults -bios %s", dir,
                      obp_file);
    buses(qts);
    g_assert_cmphex(rom_size(qts, BUS_A, DEVFN_HME), ==, 0);
    qtest_quit(qts);
}

/* With OpenBIOS nothing changes, and romfile= leaves the ROM out */
static void test_no_rom(void)
{
    QTestState *qts = qtest_initf("-L %s -machine sun4u -nodefaults "
                                  "-bios openbios-sparc64 " CARDS, dir, "",
                                  "");

    buses(qts);
    g_assert_cmphex(rom_size(qts, BUS_B, DEVFN_SLOT(1)), ==, 0);
    qtest_quit(qts);

    qts = qtest_initf("-L %s -machine sun4u -nodefaults -bios %s " CARDS,
                      dir, obp_file, ",romfile=", "");
    buses(qts);
    g_assert_cmphex(rom_size(qts, BUS_B, DEVFN_SLOT(1)), ==, 0);
    check_vpd(qts, 2, mac2);
    qtest_quit(qts);
}

/* A snapshot from before the ROM loads into a machine that has it */
static void test_old_state(void)
{
    g_autofree char *state = g_build_filename(dir, "state", NULL);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    QTestState *qts;

    qts = qtest_initf("-L %s -machine sun4u -nodefaults -bios %s " CARDS, dir,
                      obp_file, ",romfile=", ",romfile=");
    buses(qts);
    cfg_write(qts, BUS_B, DEVFN_SLOT(1), PCI_BASE_ADDRESS_0, 0x01008000, 4);
    qtest_qmp_assert_success(qts, "{ 'execute': 'migrate',"
                             " 'arguments': { 'uri': %s } }", uri);
    while (true) {
        QDict *rsp = qtest_qmp_assert_success_ref(qts,
                                         "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(rsp, "status");
        bool done = status && !strcmp(status, "completed");

        g_assert_false(status && !strcmp(status, "failed"));
        qobject_unref(rsp);
        if (done) {
            break;
        }
        g_usleep(10000);
    }
    qtest_quit(qts);

    qts = qtest_initf("-L %s -machine sun4u -nodefaults -bios %s "
                      "-incoming defer " CARDS, dir, obp_file, "", "");
    qtest_qmp_assert_success(qts, "{ 'execute': 'migrate-incoming',"
                             " 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(qts, "RESUME");
    g_assert_cmphex(cfg_read(qts, BUS_B, DEVFN_SLOT(1), PCI_BASE_ADDRESS_0),
                    ==, 0x01008000);
    g_assert_cmphex(cfg_read(qts, BUS_B, DEVFN_SLOT(1), PCI_ROM_ADDRESS), ==,
                    0);
    qtest_quit(qts);
    unlink(state);
}

static uint8_t nvram_sum(QTestState *qts)
{
    uint8_t sum = 0x17;
    int i;

    for (i = 0x10; i < 0x1fd8; i++) {
        sum ^= qtest_readb(qts, NVRAM + i);
    }
    return sum;
}

/* -prom-env sets local-mac-address?, which tells Solaris to use them */
static void test_local_mac(void)
{
    static const char *val[] = { "false", "true" };
    int i;

    for (i = 0; i < 2; i++) {
        QTestState *qts = qtest_initf("-machine sun4u -nodefaults -bios %s "
                                      "-prom-env local-mac-address?=%s",
                                      obp_file, val[i]);

        g_assert_cmphex(qtest_readb(qts, NVRAM + 0x2c9), ==, i ? 0xff : 0);
        g_assert_cmphex(qtest_readb(qts, NVRAM), ==, nvram_sum(qts));
        qtest_quit(qts);
    }
}

int main(int argc, char **argv)
{
    int ret;

    g_test_init(&argc, &argv, NULL);
    make_files();

    qtest_add_func("sun4u-hme-rom/cards", test_cards);
    qtest_add_func("sun4u-hme-rom/no-rom", test_no_rom);
    qtest_add_func("sun4u-hme-rom/old-state", test_old_state);
    qtest_add_func("sun4u-hme-rom/local-mac-address", test_local_mac);

    ret = g_test_run();
    unlink(obp_file);
    unlink(rom_file);
    rmdir(dir);
    g_free(obp_file);
    g_free(rom_file);
    g_free(dir);
    return ret;
}
