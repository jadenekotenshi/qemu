/*
 * QTest for the Riebl VME Ethernet card of the Atari TT
 * (-M ataritt -nic user,model=atari-riebl)
 *
 * Does what NetBSD/atari's le_vme_match() does to find the card: the
 * card's RAM, the LANCE's address port, and CSR0, where STOP written
 * together with INIT must stop the chip, not start it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define VME_A24         0xfe000000
#define RIEBL_RDP       0x00
#define RIEBL_RAP       0x02

#define CSR0_INIT       0x0001
#define CSR0_STRT       0x0002
#define CSR0_STOP       0x0004
#define CSR0_IDON       0x0100

static void csr_write(QTestState *qts, uint32_t reg, int csr, uint16_t v)
{
    qtest_writew(qts, reg + RIEBL_RAP, csr);
    qtest_writew(qts, reg + RIEBL_RDP, v);
}

static uint16_t csr_read(QTestState *qts, uint32_t reg, int csr)
{
    qtest_writew(qts, reg + RIEBL_RAP, csr);
    return qtest_readw(qts, reg + RIEBL_RDP);
}

static void probe(const char *opt, uint32_t ram)
{
    QTestState *qts = qtest_initf("-M ataritt%s -display none "
                                  "-nic user,model=atari-riebl", opt);
    uint32_t reg = ram - 0x10;

    /* the RAM, the battery's magic number and Atari's Ethernet prefix */
    qtest_writew(qts, ram, 0xa5a5);
    g_assert_cmphex(qtest_readw(qts, ram), ==, 0xa5a5);
    g_assert_cmphex(qtest_readl(qts, ram + 0xee8a), ==, 0x09051990);
    g_assert_cmphex(qtest_readw(qts, ram + 0xee8e), ==, 0x0000);
    g_assert_cmphex(qtest_readb(qts, ram + 0xee90), ==, 0x36);

    /* the address port */
    qtest_writew(qts, reg + RIEBL_RAP, 1);
    g_assert_cmphex(qtest_readw(qts, reg + RIEBL_RAP), ==, 1);

    /* STOP wins over INIT and STRT */
    csr_write(qts, reg, 0, CSR0_INIT | CSR0_STOP);
    g_assert_cmphex(csr_read(qts, reg, 0), ==, CSR0_STOP);
    csr_write(qts, reg, 0, CSR0_STRT | CSR0_STOP);
    g_assert_cmphex(csr_read(qts, reg, 0), ==, CSR0_STOP);
    csr_write(qts, reg, 0, CSR0_STOP);
    g_assert_cmphex(csr_read(qts, reg, 0), ==, CSR0_STOP);

    /* INIT alone still starts it, and STOP then clears everything */
    csr_write(qts, reg, 1, 0x1000);
    csr_write(qts, reg, 2, 0);
    csr_write(qts, reg, 0, CSR0_INIT);
    g_assert_cmphex(csr_read(qts, reg, 0) & (CSR0_IDON | CSR0_INIT), ==,
                    CSR0_IDON | CSR0_INIT);
    csr_write(qts, reg, 0, CSR0_INIT | CSR0_STOP);
    g_assert_cmphex(csr_read(qts, reg, 0), ==, CSR0_STOP);
    qtest_quit(qts);
}

/* where NetBSD looks: the default */
static void test_netbsd(void)
{
    probe("", VME_A24 + 0x010000);
}

/* where Atari System V 1.1-06 looks */
static void test_asv(void)
{
    probe(",riebl-addr=0xc10000", VME_A24 + 0xc10000);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/ataritt-riebl/netbsd", test_netbsd);
    qtest_add_func("/ataritt-riebl/asv", test_asv);
    return g_test_run();
}
