/*
 * QTest: the Sun Ultra 2 machine's own devices
 *
 * Nothing runs on the CPU: the test drives the registers of the SYSIO
 * bridge, the system controller and the FAS366 itself.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define SYSIO           0x1fe00000000ULL
#define IOMMU_CTRL      (SYSIO + 0x2400)
#define IOMMU_TSB       (SYSIO + 0x2408)
#define STRBUF_FSYNC    (SYSIO + 0x2810)
#define SCSI_IMAP       (SYSIO + 0x3000)
#define TIMER0_IMAP     (SYSIO + 0x3060)
#define TIMER0_ICLR     (SYSIO + 0x3860)
#define TIMER0_COUNT    (SYSIO + 0x3c00)
#define TIMER0_LIMIT    (SYSIO + 0x3c08)
#define OBIO_INT_DIAG   (SYSIO + 0x4808)

#define IMAP_VALID      0x80000000U
#define TIMER_IEN       0x80000000U
#define TIMER_RELOAD    0x40000000U

#define SBUS(slot, off) (0x1ff00000000ULL + (slot) * 0x10000000ULL + (off))
#define FAS_DMA         SBUS(0xe, 0x8800000)
#define FAS_REG(r)      (SBUS(0xe, 0x8810000) + (r) * 4)
#define BPP_CSR         SBUS(0xe, 0xc800000)
#define NVRAM           SBUS(0xf, 0x1200000)
#define SC_INDEX        SBUS(0xf, 0x1300000)
#define SC_DATA         SBUS(0xf, 0x1300004)
#define PLL             SBUS(0xf, 0x1304000)

#define SC_CTRL_POR     0x80000000U
#define SC_CTRL_B_POR   0x10000000U

#define DMA_INTPEND     0x00000001U
#define DMA_ERRPEND     0x00000002U
#define DMA_INTEN       0x00000010U
#define DMA_WRITE       0x00000100U
#define DMA_ENDVMA      0x00000200U
#define DMA_RESET       0x00000080U

#define FAS_TCLO        0x0
#define FAS_TCMID       0x1
#define FAS_FIFO        0x2
#define FAS_CMD         0x3
#define FAS_STAT        0x4
#define FAS_INTR        0x5
#define FAS_FLAGS       0x7
#define FAS_STAT2       0x9
#define FAS_ID          0xe

#define CMD_DMA         0x80
#define CMD_TI          0x10
#define CMD_ICCS        0x11
#define CMD_MSGACC      0x12
#define CMD_SELATN      0x42

/* where the test keeps things in the RAM, and the DVMA address it uses */
#define TSB             0x100000
#define CMDBUF          0x200000
#define DATABUF         0x202000
#define DVMA            0xff800000U
#define DVMA_CMD        (DVMA + (CMDBUF - 0x200000))
#define DVMA_DATA       (DVMA + (DATABUF - 0x200000))

static QTestState *start(const char *args)
{
    return qtest_initf("-machine ultra2 -nographic -serial null %s", args);
}

static uint32_t sc_control(QTestState *qts)
{
    qtest_writeb(qts, SC_INDEX, 0);
    return qtest_readl(qts, SC_DATA);
}

static void test_memory(void)
{
    QTestState *qts = start("-m 512");

    qtest_writeq(qts, 0x1ffffff8, 0x0123456789abcdefULL);
    g_assert_cmphex(qtest_readq(qts, 0x1ffffff8), ==, 0x0123456789abcdefULL);
    /* an empty group of DIMMs keeps nothing, and gives no error */
    qtest_writeq(qts, 0x20000000, 0x0123456789abcdefULL);
    g_assert_cmphex(qtest_readq(qts, 0x20000000), ==, 0);
    qtest_quit(qts);
}

/* Loading the clock synthesizer resets the machine, and SC_CONTROL says so */
static void test_reset_reason(void)
{
    QTestState *qts = start("");

    g_assert_cmphex(sc_control(qts), ==, SC_CTRL_POR);
    qtest_writeb(qts, PLL, 0);
    qtest_qmp_eventwait(qts, "RESET");
    g_assert_cmphex(sc_control(qts), ==, SC_CTRL_B_POR);
    qtest_system_reset(qts);
    g_assert_cmphex(sc_control(qts), ==, SC_CTRL_POR);
    qtest_quit(qts);
}

/* OpenBoot's variables: the defaults, and what -prom-env sets */
static void test_nvram(void)
{
    QTestState *qts = start("-prom-env auto-boot?=false "
                            "-prom-env boot-device=disk3");
    char dev[6] = { 0 };

    g_assert_cmphex(qtest_readb(qts, NVRAM + 1), ==, 0);    /* diag-switch? */
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x5d3), ==, 0);
    g_assert_cmpint(qtest_readb(qts, NVRAM + 0x2ca), ==, 5);
    for (int i = 0; i < 5; i++) {
        dev[i] = qtest_readb(qts, NVRAM + 0x2cb + i);
    }
    g_assert_cmpstr(dev, ==, "disk3");
    /* the IDPROM: format 1, sun4u */
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x1fd8), ==, 0x01);
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x1fd9), ==, 0x80);
    qtest_quit(qts);
}

/* OpenBoot makes hm-rev of this: 0x22, a FEPS that Solaris 10 takes */
static void test_feps_revision(void)
{
    QTestState *qts = start("");
    uint32_t csr = qtest_readl(qts, BPP_CSR);

    g_assert_cmphex(((csr >> 28) << 4) | ((csr >> 15) & 7), ==, 0x22);
    qtest_quit(qts);
}

/*
 * The flag that says a flush is done is 32 bits at any such address for
 * Solaris; its neighbours are other flags.
 */
static void test_strbuf_flush(void)
{
    QTestState *qts = start("");

    qtest_writeq(qts, STRBUF_FSYNC, 0x300014);
    g_assert_cmphex(qtest_readl(qts, 0x300014), !=, 0);
    g_assert_cmphex(qtest_readl(qts, 0x300010), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x300018), ==, 0);
    g_assert_cmphex(qtest_readl(qts, 0x300000), ==, 0);
    qtest_quit(qts);
}

static void test_timer(void)
{
    QTestState *qts = start("");

    qtest_writeq(qts, TIMER0_LIMIT, 0);
    qtest_writeq(qts, TIMER0_COUNT, 0);
    qtest_clock_step(qts, 5000 * 1000);
    g_assert_cmpint(qtest_readq(qts, TIMER0_COUNT), ==, 5000);

    /* a reload zeroes the count, and the count starts over at the limit */
    qtest_writeq(qts, TIMER0_LIMIT, TIMER_IEN | TIMER_RELOAD | 1000);
    g_assert_cmpint(qtest_readq(qts, TIMER0_COUNT), ==, 0);
    qtest_clock_step(qts, 999 * 1000);
    g_assert_cmpint(qtest_readq(qts, TIMER0_COUNT), ==, 999);
    qtest_quit(qts);
}

static void map_dvma(QTestState *qts)
{
    /* an 8 MB TSB: a page of commands, and a page of data */
    qtest_writeq(qts, TSB, 0x8000000000000002ULL | CMDBUF);
    qtest_writeq(qts, TSB + 8, 0x8000000000000002ULL | DATABUF);
    qtest_writeq(qts, IOMMU_TSB, TSB);
    qtest_writeq(qts, IOMMU_CTRL, 1);
}

static void fas_wait_irq(QTestState *qts)
{
    for (int i = 0; i < 1000; i++) {
        if (qtest_readl(qts, FAS_DMA) & DMA_INTPEND) {
            return;
        }
        qtest_clock_step(qts, 100000);
        g_usleep(1000);
    }
    g_assert_not_reached();
}

/*
 * As Sun's driver does: reset the DMA engine, which is still enabled from the
 * last transfer, then the count, the command, and the engine again.
 */
static void fas_dma_cmd(QTestState *qts, uint8_t cmd, uint32_t addr,
                        uint32_t len, bool to_memory)
{
    qtest_writel(qts, FAS_DMA, DMA_RESET);
    qtest_writel(qts, FAS_DMA, 0);
    qtest_writeb(qts, FAS_REG(FAS_TCLO), len);
    qtest_writeb(qts, FAS_REG(FAS_TCMID), len >> 8);
    qtest_writeb(qts, FAS_REG(FAS_ID), len >> 16);
    qtest_writeb(qts, FAS_REG(FAS_CMD), cmd | CMD_DMA);
    qtest_writel(qts, FAS_DMA + 8, len);
    qtest_writel(qts, FAS_DMA + 4, addr);
    qtest_writel(qts, FAS_DMA, DMA_INTEN | DMA_ENDVMA |
                               (to_memory ? DMA_WRITE : 0));
}

static void test_fas366_inquiry(void)
{
    static const uint8_t cmd[] = { 0x80, 0x12, 0, 0, 0, 36, 0 };
    /* target 9: only a wide controller has it */
    QTestState *qts = start("-blockdev null-co,node-name=d0,size=1048576,"
                            "read-zeroes=on -device scsi-hd,drive=d0,"
                            "scsi-id=9,vendor=LEMU");
    char vendor[5] = { 0 };

    map_dvma(qts);
    /* the family of the FAS366, which Linux looks for */
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_ID)) >> 3, ==, 0x0a);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_STAT2)), ==, 0x80);

    qtest_memwrite(qts, CMDBUF, cmd, sizeof(cmd));
    qtest_writeb(qts, FAS_REG(FAS_STAT), 9);
    fas_dma_cmd(qts, CMD_SELATN, DVMA_CMD, sizeof(cmd), false);
    fas_wait_irq(qts);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_STAT)) & 7, ==, 1);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_INTR)), ==, 0x18);

    fas_dma_cmd(qts, CMD_TI, DVMA_DATA, 36, true);
    fas_wait_irq(qts);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_STAT)) & 7, ==, 3);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_INTR)), ==, 0x10);
    qtest_memread(qts, DATABUF + 8, vendor, 4);
    g_assert_cmpstr(vendor, ==, "LEMU");
    g_assert_cmphex(qtest_readl(qts, FAS_DMA) & DMA_ERRPEND, ==, 0);
    g_assert_cmphex(qtest_readl(qts, FAS_DMA + 4), ==, DVMA_DATA + 36);

    /* the status and the message: two bytes, counted as such when narrow */
    qtest_writeb(qts, FAS_REG(FAS_CMD), CMD_ICCS);
    fas_wait_irq(qts);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_INTR)), ==, 0x08);
    g_assert_cmpint(qtest_readb(qts, FAS_REG(FAS_FLAGS)), ==, 2);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_STAT2)), ==, 0);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_FIFO)), ==, 0);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_FIFO)), ==, 0);
    qtest_writeb(qts, FAS_REG(FAS_CMD), CMD_MSGACC);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_INTR)), ==, 0x20);
    qtest_quit(qts);
}

/* DMA to a page the IOMMU doesn't map ends in an error, not in the RAM */
static void test_fas366_dma_error(void)
{
    QTestState *qts = start("");

    map_dvma(qts);
    qtest_writeb(qts, FAS_REG(FAS_STAT), 0);
    fas_dma_cmd(qts, CMD_SELATN, DVMA + 0x10000, 7, false);
    /* no such target: the selection fails without DMA */
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_INTR)), ==, 0x20);
    g_assert_cmphex(qtest_readl(qts, FAS_DMA) & DMA_ERRPEND, ==, 0);
    qtest_quit(qts);

    qts = start("-blockdev null-co,node-name=d0,size=1048576,read-zeroes=on "
                "-device scsi-hd,drive=d0,scsi-id=0");
    map_dvma(qts);
    qtest_writeb(qts, FAS_REG(FAS_STAT), 0);
    fas_dma_cmd(qts, CMD_SELATN, DVMA + 0x10000, 7, false);
    g_assert_cmphex(qtest_readl(qts, FAS_DMA) & DMA_ERRPEND, !=, 0);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/ultra2/memory", test_memory);
    qtest_add_func("/ultra2/reset-reason", test_reset_reason);
    qtest_add_func("/ultra2/nvram", test_nvram);
    qtest_add_func("/ultra2/feps-revision", test_feps_revision);
    qtest_add_func("/ultra2/sysio/strbuf-flush", test_strbuf_flush);
    qtest_add_func("/ultra2/sysio/timer", test_timer);
    qtest_add_func("/ultra2/fas366/inquiry", test_fas366_inquiry);
    qtest_add_func("/ultra2/fas366/dma-error", test_fas366_dma_error);

    return g_test_run();
}
