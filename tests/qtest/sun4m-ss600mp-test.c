/*
 * QTest: the SPARCserver 600MP's VMEbus interface registers and lebuffer
 *
 * SunOS 4.1.2's kernel sets up the 600MP's VMEbus interface at physical
 * 0xf.df01_0000 (control, AFSR, AFAR) through the MMU bypass ASI before
 * its banner. The control register keeps its four enable bits (31-28),
 * which the boot PROM writes and reads back; its implementation number,
 * the fault registers and the rest of the page read 0.
 *
 * The 600MP's lance works in a 128 KB buffer memory of its own below its
 * registers (the "lebuffer" node, SBus slot f offset 0x40000), not through
 * a DMA engine: its 24-bit addresses are offsets in that buffer, and it
 * interrupts by itself. The test initializes the lance from an init
 * block in the buffer, lets it send a frame from a descriptor there and
 * checks that it hands the descriptor back and raises its interrupt.
 * The SS-10 has neither.
 *
 * The lance's register address port keeps bits 1-0 on the 600MP, as on
 * the Am7990, whose boot PROM writes a walking one to it; the SS-10 keeps
 * the PCnet core's bits 6-0.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define VME_REGS        0xfdf010000ULL
#define VME_CR_MASK     0xf0000000      /* I/O cache, slave, loopback, reset */
#define LEBUFFER        0xef0040000ULL
#define LEBUFFER_SIZE   0x20000
#define LE_RDP          0xef0060000ULL
#define LE_RAP          0xef0060002ULL
#define SS10_LE_RAP     0xef0c00002ULL
/* the system interrupt pending register of the slavio interrupt controller */
#define INTCTL_PENDING  0xff1410000ULL
#define IRQ_LE          (1u << 16)

#define CSR0_INIT       0x0001
#define CSR0_STRT       0x0002
#define CSR0_TDMD       0x0008
#define CSR0_INEA       0x0040
#define CSR0_IDON       0x0100
#define CSR0_TINT       0x0200

#define TMD1_OWN        0x8000
#define TMD1_STP        0x0200
#define TMD1_ENP        0x0100

/* "info mtree" has a line "<range> (<prio>, <kind>): <name>" */
static bool has_region(const char *mtree, const char *line)
{
    g_auto(GStrv) lines = g_strsplit(mtree, "\n", -1);
    int i;

    for (i = 0; lines[i]; i++) {
        if (!strcmp(g_strstrip(lines[i]), line)) {
            return true;
        }
    }
    return false;
}

static void csr_write(QTestState *qts, int csr, uint16_t val)
{
    qtest_writew(qts, LE_RAP, csr);
    qtest_writew(qts, LE_RDP, val);
}

static uint16_t csr_read(QTestState *qts, int csr)
{
    qtest_writew(qts, LE_RAP, csr);
    return qtest_readw(qts, LE_RDP);
}

static void test_vme_regs(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");

    uint32_t bit;

    g_assert_true(has_region(mtree, "0000000fdf010000-0000000fdf010fff "
                             "(prio 0, i/o): sun-vme"));
    g_assert_cmphex(qtest_readl(qts, VME_REGS), ==, 0);
    /* as the PROM does it: a walking one, then all ones */
    for (bit = 1; bit; bit <<= 1) {
        qtest_writel(qts, VME_REGS, bit);
        g_assert_cmphex(qtest_readl(qts, VME_REGS), ==, bit & VME_CR_MASK);
    }
    qtest_writel(qts, VME_REGS, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, VME_REGS), ==, VME_CR_MASK);
    g_assert_cmphex(qtest_readl(qts, VME_REGS + 4), ==, 0);
    g_assert_cmphex(qtest_readl(qts, VME_REGS + 8), ==, 0);
    g_assert_cmphex(qtest_readl(qts, VME_REGS + 0x10), ==, 0);
    /* what SunOS 4.1.2 writes, the slave enable bit */
    qtest_writel(qts, VME_REGS, 0x40000000);
    g_assert_cmphex(qtest_readl(qts, VME_REGS), ==, 0x40000000);
    qtest_qmp_assert_success(qts, "{ 'execute': 'system_reset' }");
    qtest_qmp_eventwait(qts, "RESET");
    g_assert_cmphex(qtest_readl(qts, VME_REGS), ==, 0);
    qtest_quit(qts);
}

static void test_lebuffer_memory(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");

    /* the lance's own address space, and the CPU's view of it in slot f */
    g_assert_true(has_region(mtree, "address-space: lebuffer"));
    g_assert_true(has_region(mtree, "0000000ef0040000-0000000ef005ffff "
                             "(prio 0, ram): alias lebuffer-alias @lebuffer "
                             "0000000000000000-000000000001ffff"));
    qtest_writel(qts, LEBUFFER, 0x12345678);
    qtest_writel(qts, LEBUFFER + LEBUFFER_SIZE - 4, 0x9abcdef0);
    g_assert_cmphex(qtest_readl(qts, LEBUFFER), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, LEBUFFER + LEBUFFER_SIZE - 4), ==,
                    0x9abcdef0);
    qtest_quit(qts);
}

static void test_lance_in_lebuffer(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    int i;

    /* the init block at 0x100: mode, padr, ladrf, rdra/rlen, tdra/tlen */
    qtest_writew(qts, LEBUFFER + 0x100, 0x0000);
    qtest_writew(qts, LEBUFFER + 0x102, 0x5254);
    qtest_writew(qts, LEBUFFER + 0x104, 0x0012);
    qtest_writew(qts, LEBUFFER + 0x106, 0x3456);
    for (i = 0; i < 4; i++) {
        qtest_writew(qts, LEBUFFER + 0x108 + 2 * i, 0);
    }
    qtest_writew(qts, LEBUFFER + 0x110, 0x0300);   /* one receive descriptor */
    qtest_writew(qts, LEBUFFER + 0x112, 0x0000);
    qtest_writew(qts, LEBUFFER + 0x114, 0x0200);   /* one transmit descriptor */
    qtest_writew(qts, LEBUFFER + 0x116, 0x0000);

    /* the transmit descriptor: a 64-byte frame at 0x400 */
    qtest_writew(qts, LEBUFFER + 0x200, 0x0400);
    qtest_writew(qts, LEBUFFER + 0x202, TMD1_OWN | TMD1_STP | TMD1_ENP);
    qtest_writew(qts, LEBUFFER + 0x204, 0xf000 | (-64 & 0x0fff));
    qtest_writew(qts, LEBUFFER + 0x206, 0);
    for (i = 0; i < 64; i += 4) {
        qtest_writel(qts, LEBUFFER + 0x400 + i, 0xffffffff);
    }

    csr_write(qts, 0, 0x0004);                     /* stop */
    csr_write(qts, 1, 0x0100);                     /* the init block's address */
    csr_write(qts, 2, 0x0000);
    csr_write(qts, 0, CSR0_INIT);
    g_assert_cmphex(csr_read(qts, 0) & CSR0_IDON, ==, CSR0_IDON);
    /*
     * (The station address is in CSR12-14 of the PCnet core, which the
     * Am7990's two-bit address port doesn't reach: the transmit below
     * shows that the lance took the init block from the buffer.)
     */

    /* clear IDON, start, send */
    csr_write(qts, 0, CSR0_IDON);
    g_assert_cmphex(qtest_readl(qts, INTCTL_PENDING) & IRQ_LE, ==, 0);
    csr_write(qts, 0, CSR0_INEA | CSR0_STRT | CSR0_TDMD);
    for (i = 0; i < 100 && (qtest_readw(qts, LEBUFFER + 0x202) & TMD1_OWN); i++) {
        qtest_clock_step(qts, 1000000);
    }
    /* the lance gave the descriptor back, in the buffer, and interrupts */
    g_assert_cmphex(qtest_readw(qts, LEBUFFER + 0x202) & TMD1_OWN, ==, 0);
    g_assert_cmphex(csr_read(qts, 0) & CSR0_TINT, ==, CSR0_TINT);
    g_assert_cmphex(qtest_readl(qts, INTCTL_PENDING) & IRQ_LE, ==, IRQ_LE);
    qtest_quit(qts);
}

static void test_lance_rap(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    uint32_t bit;

    /* as the PROM does it: a walking one, then all ones */
    for (bit = 1; bit <= 0x8000; bit <<= 1) {
        qtest_writew(qts, LE_RAP, bit);
        g_assert_cmphex(qtest_readw(qts, LE_RAP), ==, bit & 3);
    }
    qtest_writew(qts, LE_RAP, 0xffff);
    g_assert_cmphex(qtest_readw(qts, LE_RAP), ==, 3);
    /* CSR1 (the init block address) through RAP 5 */
    csr_write(qts, 5, 0x1234);
    g_assert_cmphex(csr_read(qts, 1), ==, 0x1234);
    qtest_quit(qts);

    qts = qtest_init("-machine SS-10 -m 64");
    qtest_writew(qts, SS10_LE_RAP, 0xffff);
    g_assert_cmphex(qtest_readw(qts, SS10_LE_RAP), ==, 0x7f);
    qtest_quit(qts);
}

static void test_ss10_unchanged(void)
{
    QTestState *qts = qtest_init("-machine SS-10 -m 64");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");

    g_assert_null(strstr(mtree, "sun-vme"));
    g_assert_null(strstr(mtree, "lebuffer"));
    /* the ledma is still there, below the espdma */
    g_assert_nonnull(strstr(mtree, "ledma-mmio"));
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4m-ss600mp/vme-regs", test_vme_regs);
    qtest_add_func("sun4m-ss600mp/lebuffer-memory", test_lebuffer_memory);
    qtest_add_func("sun4m-ss600mp/lance-in-lebuffer", test_lance_in_lebuffer);
    qtest_add_func("sun4m-ss600mp/lance-rap", test_lance_rap);
    qtest_add_func("sun4m-ss600mp/ss10-unchanged", test_ss10_unchanged);

    return g_test_run();
}
