/*
 * QTest: the on-board SBus devices of sun4m machines without a model
 *
 * The SPARCstation LX has a cgsix in SBus slot 3, the DBRI in slot 2 and
 * a parallel port (bpp) in slot 4, all on the board; its boot PROM
 * carries their FCode and probes them on every boot. They are
 * unimplemented devices (reads 0, writes ignored) at a low priority, so
 * that a frame buffer that -vga puts in slot 2 keeps its addresses.
 *
 * The DBRI (LX, SS-10, SS-20) has its own FCode PROM at offset 0x1000 of
 * its slot (the SS-10's DBRI: slot f offset 0x8000000, the PROM at its
 * start), which the Sun boot PROMs load: an FCode program that gives
 * the node its name, its registers at offset 0x10000 of the slot and its
 * interrupt at SBus level 5. The test checks its header, checksum, length
 * and program, and that the rest of the window reads 0.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

#define DBRI_PROM_SIZE  0x80

typedef struct {
    const char *machine;
    uint64_t dbri_prom;
} DbriCase;

static const DbriCase lx = { "LX", 0x50001000ULL };
static const DbriCase ss20 = { "SS-20", 0xee0001000ULL };
static const DbriCase ss10 = { "SS-10", 0xef8000000ULL };

/* "info mtree" has a line "<range> (<prio>, <kind>): <name>" */
static bool has_region(const char *mtree, const char *range, const char *prio,
                       const char *name)
{
    g_autofree char *want = g_strdup_printf("%s (%s): %s", range, prio, name);
    g_auto(GStrv) lines = g_strsplit(mtree, "\n", -1);
    int i;

    for (i = 0; lines[i]; i++) {
        if (!strcmp(g_strstrip(lines[i]), want)) {
            return true;
        }
    }
    return false;
}

static void check_line(const char *mtree, const char *range, const char *name)
{
    g_assert_true(has_region(mtree, range, "prio -1000, i/o", name));
}

static void test_lx_regions(void)
{
    QTestState *qts = qtest_init("-machine LX -m 64");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");

    check_line(mtree, "0000000060000000-0000000060ffffff", "sun-cgsix");
    check_line(mtree, "0000000050010000-00000000500100ff", "sun-DBRI");
    check_line(mtree, "0000000050001000-000000005000107f", "sun-DBRI.prom");
    g_assert_true(has_region(mtree, "000000007c800000-000000007c80001f",
                             "prio 0, i/o", "sun-bpp"));
    /* the TCX that -M LX has by default stays in slot 2, above them */
    g_assert_true(has_region(mtree, "0000000050000000-000000005000ffff",
                             "prio 0, rom", "tcx.prom"));
    g_assert_cmphex(qtest_readl(qts, 0x60301818ULL), ==, 0);
    qtest_quit(qts);
}

static void test_ss5_no_lx_devices(void)
{
    QTestState *qts = qtest_init("-machine SS-5 -m 64");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");

    g_assert_null(strstr(mtree, "sun-cgsix"));
    g_assert_null(strstr(mtree, "sun-DBRI"));
    /* the SS-5 PROM advertises a bpp at slot 5, which is now backed */
    g_assert_nonnull(strstr(mtree, "sun-bpp"));
    qtest_quit(qts);
}

static void test_ss10_bpp(void)
{
    QTestState *qts = qtest_init("-machine SS-10 -m 64");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");

    /* slot f at 0x4800000, where the SS-10 PROM puts its SUNW,bpp node */
    g_assert_true(has_region(mtree, "0000000ef4800000-0000000ef480001f",
                             "prio 0, i/o", "sun-bpp"));
    /* the L64854's device ID in the CSR, which NetBSD's bpp reads at attach */
    g_assert_cmphex(qtest_readl(qts, 0xef4800000ULL) & 0xf0000000, ==,
                    0xa0000000);
    qtest_quit(qts);
}

static void test_dbri_fcode(const void *data)
{
    const DbriCase *c = data;
    QTestState *qts = qtest_initf("-machine %s -m 64 -vga none", c->machine);
    uint8_t prom[DBRI_PROM_SIZE];
    uint32_t len, sum = 0, i;
    /*
     * " SUNW,DBRIe" encode-string " name" property
     * my-address 10000 + my-space 100 reg   39 0 intr   5 interrupts   end0
     */
    static const uint8_t fcode[] = {
        0x12, 0x0a, 'S', 'U', 'N', 'W', ',', 'D', 'B', 'R', 'I', 'e',
        0x01, 0x14, 0x12, 0x04, 'n', 'a', 'm', 'e', 0x01, 0x10,
        0x01, 0x02, 0x10, 0x00, 0x01, 0x00, 0x00, 0x1e,
        0x01, 0x03, 0x10, 0x00, 0x00, 0x01, 0x00, 0x01, 0x16,
        0x10, 0x00, 0x00, 0x00, 0x39, 0x01, 0x11, 0xa5, 0x01, 0x11, 0x01, 0x12,
        0x12, 0x04, 'i', 'n', 't', 'r', 0x01, 0x10,
        0x10, 0x00, 0x00, 0x00, 0x05, 0x01, 0x11,
        0x12, 0x0a, 'i', 'n', 't', 'e', 'r', 'r', 'u', 'p', 't', 's',
        0x01, 0x10,
        0x00,
    };

    for (i = 0; i < DBRI_PROM_SIZE; i++) {
        prom[i] = qtest_readb(qts, c->dbri_prom + i);
    }
    /* FCode header: start1, format, checksum, length */
    g_assert_cmphex(prom[0], ==, 0xf1);
    g_assert_cmphex(prom[1], ==, 0x08);
    len = (uint32_t)ldl_be_p(&prom[4]);
    g_assert_cmpuint(len, ==, 8 + sizeof(fcode));
    for (i = 8; i < len; i++) {
        sum += prom[i];
    }
    g_assert_cmphex(sum & 0xffff, ==, lduw_be_p(&prom[2]));
    g_assert_cmpmem(&prom[8], len - 8, fcode, sizeof(fcode));
    for (i = len; i < DBRI_PROM_SIZE; i++) {
        g_assert_cmphex(prom[i], ==, 0);
    }
    /* wider reads are big-endian */
    g_assert_cmphex(qtest_readl(qts, c->dbri_prom), ==,
                    (uint32_t)ldl_be_p(prom));
    qtest_quit(qts);
}

/*
 * The USB card's PROM: the path of the mouse is the SS-20's, and it changes
 * "burst-sizes" of the bus, which it has to look up for that.
 */
static void test_ss20_usb_card(const void *data)
{
    bool ehci = data != NULL;
    g_autofree char *alias = g_strdup_printf("devalias mouse /iommu@f,e0000000"
        "/sbus@f,e0001000/usb@1,%s/mouse@2", ehci ? "30000" : "10000");
    static const uint8_t burst[] = "\x12\x0b" "burst-sizes\x02\x1d";
    QTestState *qts = qtest_initf("-machine SS-20 -m 64 -vga none "
                                  "-display none -device %s,id=usb,slot=1 "
                                  "-device usb-mouse,bus=usb.0,port=2",
                                  ehci ? "sun-ehci-sbus" : "sun-ohci-sbus");
    uint32_t len = qtest_readl(qts, 0xe10000004ULL);
    uint8_t fcode[1024];

    g_assert_cmpuint(len, <=, sizeof(fcode));
    qtest_memread(qts, 0xe10000000ULL, fcode, len);
    g_assert_nonnull(memmem(fcode, len, alias, strlen(alias)));
    g_assert_nonnull(memmem(fcode, len, burst, sizeof(burst) - 1));
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4m-onboard-sbus/lx/regions", test_lx_regions);
    qtest_add_func("sun4m-onboard-sbus/ss5/no-lx-devices", test_ss5_no_lx_devices);
    qtest_add_func("sun4m-onboard-sbus/ss10/bpp", test_ss10_bpp);
    qtest_add_data_func("sun4m-onboard-sbus/lx/dbri-fcode", &lx,
                        test_dbri_fcode);
    qtest_add_data_func("sun4m-onboard-sbus/ss20/dbri-fcode", &ss20,
                        test_dbri_fcode);
    qtest_add_data_func("sun4m-onboard-sbus/ss10/dbri-fcode", &ss10,
                        test_dbri_fcode);
    qtest_add_data_func("sun4m-onboard-sbus/ss20/usb-card", NULL,
                        test_ss20_usb_card);
    qtest_add_data_func("sun4m-onboard-sbus/ss20/usb2-card", "ehci",
                        test_ss20_usb_card);

    return g_test_run();
}
