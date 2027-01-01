/*
 * QTest: the Sun Ultra 2 machine's own devices
 *
 * Nothing runs on the CPU: the test drives the registers of the SYSIO
 * bridge, the system controller and the FAS366 itself. Only the test of
 * the interrupt vectors runs a small PROM of its own.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qemu/units.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"

#define SYSIO           0x1fe00000000ULL
#define IOMMU_CTRL      (SYSIO + 0x2400)
#define IOMMU_TSB       (SYSIO + 0x2408)
#define STRBUF_FSYNC    (SYSIO + 0x2810)
#define SCSI_IMAP       (SYSIO + 0x3000)
#define TIMER0_IMAP     (SYSIO + 0x3060)
#define GFX_IMAP        (SYSIO + 0x3090)
#define TIMER0_ICLR     (SYSIO + 0x3860)
#define TIMER0_COUNT    (SYSIO + 0x3c00)
#define TIMER0_LIMIT    (SYSIO + 0x3c08)
#define OBIO_INT_DIAG   (SYSIO + 0x4808)
#define ZS_STATE_SHIFT  10

#define IMAP_VALID      0x80000000U
#define TIMER_IEN       0x80000000U
#define TIMER_RELOAD    0x40000000U

#define UPA_PORT(n)     (0x1c000000000ULL + (n) * 0x200000000ULL)
#define SBUS(slot, off) (0x1ff00000000ULL + (slot) * 0x10000000ULL + (off))
#define ZS_CTRL_A       SBUS(0xf, 0x1100004)
#define FAS_DMA         SBUS(0xe, 0x8800000)
#define FAS_REG(r)      (SBUS(0xe, 0x8810000) + (r) * 4)
#define BPP_CSR         SBUS(0xe, 0xc800000)
#define NVRAM           SBUS(0xf, 0x1200000)
#define SC_INDEX        SBUS(0xf, 0x1300000)
#define SC_DATA         SBUS(0xf, 0x1300004)
#define PLL             SBUS(0xf, 0x1304000)

#define FFB             0x1fc00000000ULL
#define FFB_FBC(r)      (FFB + 0x600000 + (r))
#define FFB_DFB8R(x, y) (FFB + 0x1000000 + (y) * 2048 + (x))
#define FFB_DFB24(x, y) (FFB + 0x2000000 + (y) * 8192 + (x) * 4)

#define CG6_FBC(r)      SBUS(2, 0x700000 + (r))
#define CG6_RAM(x, y)   SBUS(2, 0x800000 + (y) * 1152 + (x))

#define LED             SBUS(0xf, 0x1a00000)
#define AUXIO           SBUS(0xf, 0x1900000)
#define FD(r)           (SBUS(0xf, 0x1400000) + (r))
#define FD_SRA          0
#define FD_DOR          2
#define FD_MSR          4       /* the rate and reset register in writes */
#define FD_DATA         5
#define FD_SIZE         (2880 * 512)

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
/* RR1 of ttya: OpenBoot waits for "all sent" when a guest restarts */
static void test_zs_all_sent(void)
{
    QTestState *qts = start("");

    qtest_writeb(qts, ZS_CTRL_A, 1);
    g_assert_cmphex(qtest_readb(qts, ZS_CTRL_A), ==, 0x07);
    qtest_system_reset(qts);
    qtest_writeb(qts, ZS_CTRL_A, 1);
    g_assert_cmphex(qtest_readb(qts, ZS_CTRL_A), ==, 0x07);
    qtest_quit(qts);
}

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
    /* status and message are one word of the FIFO, also when half read */
    g_assert_cmpint(qtest_readb(qts, FAS_REG(FAS_FLAGS)), ==, 1);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_STAT2)), ==, 0);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_FIFO)), ==, 0);
    g_assert_cmpint(qtest_readb(qts, FAS_REG(FAS_FLAGS)), ==, 1);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_FIFO)), ==, 0);
    qtest_writeb(qts, FAS_REG(FAS_CMD), CMD_MSGACC);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_INTR)), ==, 0x20);
    qtest_quit(qts);
}

/* the CPU writes the command to the FIFO, a pad byte after each byte */
static void test_fas366_fifo(void)
{
    static const uint8_t cmd[] = { 0x80, 0x12, 0, 0, 0, 36, 0 };
    QTestState *qts = start("-blockdev null-co,node-name=d0,size=1048576,"
                            "read-zeroes=on -device scsi-hd,drive=d0,"
                            "scsi-id=9");

    qtest_writeb(qts, FAS_REG(FAS_STAT), 9);
    for (int i = 0; i < sizeof(cmd); i++) {
        qtest_writeb(qts, FAS_REG(FAS_FIFO), cmd[i]);
        qtest_writeb(qts, FAS_REG(FAS_FIFO), 0xff);
    }
    qtest_writeb(qts, FAS_REG(FAS_CMD), CMD_SELATN);
    fas_wait_irq(qts);
    /* data in: the INQUIRY was understood */
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_STAT)) & 7, ==, 1);
    g_assert_cmphex(qtest_readb(qts, FAS_REG(FAS_INTR)), ==, 0x18);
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

/* the serial chip is quiet until WR9 has the master interrupt enable */
static void test_zs_master_ie(void)
{
    QTestState *qts = start("");

    qtest_writeb(qts, ZS_CTRL_A, 9);
    qtest_writeb(qts, ZS_CTRL_A, 0xc0);
    qtest_writeb(qts, ZS_CTRL_A, 5);
    qtest_writeb(qts, ZS_CTRL_A, 0x68);
    qtest_writeb(qts, ZS_CTRL_A, 1);
    qtest_writeb(qts, ZS_CTRL_A, 0x02);
    qtest_writeb(qts, ZS_CTRL_A + 2, 'a');
    g_assert_cmphex(qtest_readq(qts, OBIO_INT_DIAG) >> ZS_STATE_SHIFT & 3, ==, 0);
    qtest_writeb(qts, ZS_CTRL_A, 9);
    qtest_writeb(qts, ZS_CTRL_A, 0x08);
    g_assert_cmphex(qtest_readq(qts, OBIO_INT_DIAG) >> ZS_STATE_SHIFT & 3, ==, 1);
    qtest_quit(qts);
}

/* OpenBoot looks for the CPUs at their UPA ports, and chooses with the LED */
/*
 * A CPU keeps the vectors sent to it while it still holds one: a sender
 * must not get a NACK just because the other CPU is slow, as OpenBSD can
 * miss it. The PROM sends the CPU's own port more vectors than it can hold,
 * without taking any, and then takes them all.
 */
#define IVEC_HELD       17              /* the receive register and the queue */
#define IVEC_SENT       (IVEC_HELD + 1)
#define IVEC_RAM        0x800
#define IVEC_DONE       0x7f8
#define PROM_SIZE       (1 * MiB)

#define G(n)            (n)
#define O(n)            (8 + (n))
#define OP3(op3, rd, rs1)       ((3U << 30) | ((rd) << 25) | ((op3) << 19) | \
                                 ((rs1) << 14))
#define LDXA(rs1, asi, rd)      (OP3(0x1b, rd, rs1) | ((asi) << 5))
#define STXA(rd, rs1, asi)      (OP3(0x1e, rd, rs1) | ((asi) << 5))
#define STX(rd, rs1, imm)       (OP3(0x0e, rd, rs1) | (1 << 13) | (imm))
#define ADD(rs1, imm, rd)       ((2U << 30) | ((rd) << 25) | ((rs1) << 14) | \
                                 (1 << 13) | (imm))
#define CMP(rs1, imm)           (ADD(rs1, imm, 0) | (0x14 << 19))
#define BICC(cond, disp)        (((cond) << 25) | (2 << 22) | \
                                 ((disp) & 0x3fffff))
#define NOP                     0x01000000

static void test_ivec_queue(void)
{
    static const uint32_t code[] = {
        ADD(G(0), 0x40, G(1)),
        ADD(G(0), 0x50, G(2)),
        ADD(G(0), 0x60, G(3)),
        ADD(G(0), 0x70, G(4)),
        ADD(G(0), IVEC_RAM, O(1)),
        ADD(G(0), 1, O(2)),
        /* send: the number of the vector as its data, note the status */
        STXA(O(2), G(1), 0x77),
        STXA(O(2), G(2), 0x77),
        STXA(O(2), G(3), 0x77),
        STXA(G(0), G(4), 0x77),
        LDXA(G(0), 0x48, O(3)),
        STX(O(3), O(1), 0),
        ADD(O(1), 8, O(1)),
        ADD(O(2), 1, O(2)),
        CMP(O(2), IVEC_SENT + 1),
        BICC(9, -9),
        NOP,
        /* take: note the receive status and the last data word */
        ADD(G(0), 1, O(2)),
        LDXA(G(0), 0x49, O(3)),
        STX(O(3), O(1), 0),
        LDXA(G(3), 0x7f, O(3)),
        STX(O(3), O(1), 8),
        STXA(G(0), G(0), 0x49),
        ADD(O(1), 16, O(1)),
        ADD(O(2), 1, O(2)),
        CMP(O(2), IVEC_SENT + 1),
        BICC(9, -8),
        NOP,
        STX(O(2), G(0), IVEC_DONE),
        BICC(8, 0),
        NOP,
    };
    g_autofree uint8_t *prom = g_malloc0(PROM_SIZE);
    g_autofree char *path = NULL;
    uint64_t addr = IVEC_RAM;
    QTestState *qts;
    int fd;

    memcpy(prom, "OBMD", 4);
    for (int i = 0; i < ARRAY_SIZE(code); i++) {
        stl_be_p(prom + 0x20 + i * 4, code[i]);
    }
    fd = g_file_open_tmp("ultra2-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, prom, PROM_SIZE), ==, PROM_SIZE);
    close(fd);

    qts = qtest_initf("-M ultra2 -accel tcg -nographic -serial null -bios %s",
                      path);
    for (int i = 0; i < 1000 && !qtest_readq(qts, IVEC_DONE); i++) {
        g_usleep(10000);
    }
    g_assert_cmphex(qtest_readq(qts, IVEC_DONE), ==, IVEC_SENT + 1);

    for (int i = 1; i <= IVEC_SENT; i++, addr += 8) {
        /* NACK only for the one that does not fit */
        g_assert_cmphex(qtest_readq(qts, addr), ==, i > IVEC_HELD ? 2 : 0);
    }
    for (int i = 1; i <= IVEC_SENT; i++, addr += 16) {
        g_assert_cmphex(qtest_readq(qts, addr), ==, i > IVEC_HELD ? 0 : 0x20);
        if (i <= IVEC_HELD) {
            g_assert_cmphex(qtest_readq(qts, addr + 8), ==, i);
        }
    }
    qtest_quit(qts);
    unlink(path);
}

/*
 * Idle CPUs of a Solaris with more than one CPU (target/sparc/
 * solaris_idle_mp.c). One CPU runs a loop laid out as idle() of Solaris 7 to
 * 9, or of 10. It calls "disp_getwork", which finds nothing and counts the
 * round, or "swtch" when disp_nrunnable is not 0, which takes the work and
 * counts that. The other one, once told to, queues work about every
 * millisecond at %pil 15, lowers %pil, waits until it is taken, and counts
 * the times that took less than 3 ms.
 */
#define IDLE_CPU        0x800
#define IDLE_FLAGS      0x08
#define IDLE_NRUNNABLE  0xb4
#define IDLE_DISP       0xe0            /* 10: the pointer to the disp_t */
#define IDLE_DISP_NR    0x24            /* and disp_nrunnable in that */
#define IDLE_ROUNDS     0x100
#define IDLE_TAKEN      0x108
#define IDLE_FIRST      0x110
#define IDLE_GO         0x118
#define IDLE_FAST       0x120
#define IDLE_SPINS      50000           /* more in 500 ms: not halted */

#define I5              29
#define L0              16
#define L1              17
#define LDUW(rs1, imm, rd)      (OP3(0x00, rd, rs1) | (1 << 13) | (imm))
#define LDUH(rs1, imm, rd)      (OP3(0x02, rd, rs1) | (1 << 13) | (imm))
#define STW(rd, rs1, imm)       (OP3(0x04, rd, rs1) | (1 << 13) | (imm))
#define LDX(rs1, imm, rd)       (OP3(0x0b, rd, rs1) | (1 << 13) | (imm))
#define LDSTUB(rs1, imm, rd)    (OP3(0x0d, rd, rs1) | (1 << 13) | (imm))
#define BTST(imm, rs1)          (ADD(rs1, imm, 0) | (0x11 << 19))
#define MOV(rs2, rd)            ((2U << 30) | ((rd) << 25) | (0x02 << 19) | \
                                 (rs2))
#define BPICC(cond, a, disp)    (((a) << 29) | ((cond) << 25) | (1 << 22) | \
                                 ((disp) & 0x7ffff))
#define CALL(from, to)          ((1U << 30) | (((to) - (from)) & 0x3fffffff))
#define RETL                    0x81c3e008
#define WRPR_PIL(n)             (0x91902000 | (n))
#define RD_TICK(rd)             (0x81410000 | ((rd) << 25))

enum { IDLE_LOOP = 24, IDLE_FUNC = 64, IDLE_QUEUE = 96, IDLE_WORDS = 128 };
enum { IDLE_GETWORK = IDLE_FUNC, IDLE_SWTCH = IDLE_FUNC + 8,
       IDLE_RET = IDLE_FUNC + 16 };

static QTestState *idle_start(bool sol10, const char *options, char **path)
{
    static const uint32_t start[] = {
        ADD(G(0), IDLE_CPU, I5),
        0x8f902000,                     /* wrpr 0, %tl */
        WRPR_PIL(0),
        0x8d902016,                     /* wrpr PEF | PRIV | IE, %pstate */
        ADD(I5, IDLE_NRUNNABLE - IDLE_DISP_NR, G(1)),
        STX(G(1), I5, IDLE_DISP),
        LDSTUB(I5, IDLE_FIRST, O(0)),
        CMP(O(0), 0),
        BICC(9, IDLE_QUEUE - 8),
        NOP,
        BICC(8, IDLE_LOOP - 10),
        LDUH(I5, IDLE_FLAGS, G(2)),
    };
    static const uint32_t sol9_loop[] = {
        BTST(4, G(2)),
        BPICC(9, 1, -1),
        LDUH(I5, IDLE_FLAGS, G(2)),
        LDUW(I5, IDLE_NRUNNABLE, G(2)),
        CMP(G(2), 0),
        BPICC(1, 1, 8),
        LDUH(I5, IDLE_FLAGS, G(2)),
        CALL(IDLE_LOOP + 7, IDLE_RET),          /* unset_idle_cpu */
        NOP,
        CALL(IDLE_LOOP + 9, IDLE_SWTCH),
        NOP,
        BICC(8, -11),
        LDUH(I5, IDLE_FLAGS, G(2)),
        BTST(0x20, G(2)),
        BPICC(9, 1, -14),
        LDUH(I5, IDLE_FLAGS, G(2)),
        CALL(IDLE_LOOP + 16, IDLE_GETWORK),     /* the CPU halts here */
        MOV(I5, O(0)),
        BICC(8, -18),
        LDUH(I5, IDLE_FLAGS, G(2)),
    };
    static const uint32_t sol10_loop[] = {
        LDUH(I5, IDLE_FLAGS, O(3)),
        BTST(4, O(3)),
        BPICC(1, 0, 7),
        NOP, NOP, NOP, NOP, NOP, NOP,           /* the call of idle_cpu */
        LDX(I5, IDLE_DISP, L0),
        LDUW(L0, IDLE_DISP_NR, O(7)),
        CMP(O(7), 0),
        BPICC(1, 0, 8),
        NOP,
        CALL(IDLE_LOOP + 14, IDLE_RET),         /* unset_idle_cpu */
        NOP,
        CALL(IDLE_LOOP + 16, IDLE_SWTCH),
        NOP,
        BICC(8, -18),
        NOP,
        LDUH(I5, IDLE_FLAGS, L1),
        BTST(0x20, L1),
        BPICC(9, 0, -22),
        NOP,
        CALL(IDLE_LOOP + 24, IDLE_GETWORK),     /* the CPU halts here */
        MOV(I5, O(0)),
        BICC(8, -26),
        NOP,
    };
    static const uint32_t getwork[] = {
        LDX(I5, IDLE_ROUNDS, O(1)),
        ADD(O(1), 1, O(1)),
        STX(O(1), I5, IDLE_ROUNDS),
        RETL,
        ADD(G(0), 0, O(0)),
    };
    static const uint32_t swtch[] = {
        LDX(I5, IDLE_TAKEN, O(1)),
        ADD(O(1), 1, O(1)),
        STX(O(1), I5, IDLE_TAKEN),
        RETL,
        STW(G(0), I5, IDLE_NRUNNABLE),
    };
    static const uint32_t ret[] = { RETL, NOP };
    static const uint32_t queue[] = {
        LDUW(I5, IDLE_GO, O(1)),
        CMP(O(1), 0),
        BICC(1, -2),
        NOP,
        /* a millisecond, so that the other CPU halts */
        RD_TICK(O(2)),
        0x17000120,                     /* sethi %hi(0x48000), %o3 */
        0x9402800b,                     /* add %o2, %o3, %o2 */
        RD_TICK(O(3)),
        0x80a2c00a,                     /* cmp %o3, %o2 */
        BPICC(3, 0, -2) | 1 << 21,      /* bl %xcc */
        NOP,
        WRPR_PIL(15),
        ADD(G(0), 1, O(4)),
        RD_TICK(O(5)),
        STW(O(4), I5, IDLE_NRUNNABLE),
        WRPR_PIL(0),
        LDUW(I5, IDLE_NRUNNABLE, O(4)),
        CMP(O(4), 0),
        BICC(9, -2),
        NOP,
        RD_TICK(O(3)),
        0x9622c00d,                     /* sub %o3, %o5, %o3 */
        0x19000370,                     /* sethi %hi(0xdc000), %o4 */
        0x80a2c00c,                     /* cmp %o3, %o4 */
        BPICC(11, 0, -24) | 1 << 21,    /* bge %xcc */
        NOP,
        LDX(I5, IDLE_FAST, O(3)),
        ADD(O(3), 1, O(3)),
        BICC(8, -28),
        STX(O(3), I5, IDLE_FAST),
    };
    const struct {
        int at;
        const uint32_t *code;
        int words;
    } parts[] = {
        { 0, start, ARRAY_SIZE(start) },
        { IDLE_LOOP, sol10 ? sol10_loop : sol9_loop,
          sol10 ? ARRAY_SIZE(sol10_loop) : ARRAY_SIZE(sol9_loop) },
        { IDLE_GETWORK, getwork, ARRAY_SIZE(getwork) },
        { IDLE_SWTCH, swtch, ARRAY_SIZE(swtch) },
        { IDLE_RET, ret, ARRAY_SIZE(ret) },
        { IDLE_QUEUE, queue, ARRAY_SIZE(queue) },
    };
    g_autofree uint8_t *prom = g_malloc0(PROM_SIZE);
    QTestState *qts;
    int fd;

    memcpy(prom, "OBMD", 4);
    for (int i = 0; i < ARRAY_SIZE(parts); i++) {
        for (int j = 0; j < parts[i].words; j++) {
            stl_be_p(prom + 0x20 + (parts[i].at + j) * 4, parts[i].code[j]);
        }
    }
    fd = g_file_open_tmp("ultra2-prom-XXXXXX", path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, prom, PROM_SIZE), ==, PROM_SIZE);
    close(fd);

    qts = qtest_initf("-M ultra2%s -accel tcg -smp 2 -nographic -serial null "
                      "-bios %s", options, *path);
    for (int i = 0; i < 1000; i++) {
        if (qtest_readq(qts, IDLE_CPU + IDLE_ROUNDS)) {
            break;
        }
        g_usleep(10000);
    }
    g_usleep(300 * 1000);
    return qts;
}

static uint64_t idle_count(QTestState *qts, unsigned counter)
{
    uint64_t before = qtest_readq(qts, IDLE_CPU + counter);

    g_usleep(500 * 1000);
    before = qtest_readq(qts, IDLE_CPU + counter) - before;
    g_test_message("%" PRIu64 " rounds in 500 ms", before);
    return before;
}

/*
 * The idle CPU halts, and only a timer wakes it, 100 times a second at most.
 * The CPU that queues work wakes it long before that: without this, work
 * queued a millisecond after the halt waits for 9 ms.
 */
static void test_idle_mp(const void *sol10)
{
    g_autofree char *path = NULL;
    QTestState *qts = idle_start(sol10 != NULL, "", &path);
    uint64_t n = 0, fast = 0;

    /*
     * One round each time, or on a busy host up to 100 us of them, against
     * millions without the halt
     */
    for (int i = 0; i < 10; i++) {
        n = idle_count(qts, IDLE_ROUNDS);
        if (n < IDLE_SPINS) {
            break;
        }
    }
    g_assert_cmpuint(n, >, 0);
    g_assert_cmpuint(n, <, IDLE_SPINS);

    qtest_writel(qts, IDLE_CPU + IDLE_GO, 1);
    /* a busy host may take more than one try */
    for (int i = 0; i < 20; i++) {
        uint64_t n0 = qtest_readq(qts, IDLE_CPU + IDLE_TAKEN);
        uint64_t fast0 = qtest_readq(qts, IDLE_CPU + IDLE_FAST);

        g_usleep(500 * 1000);
        n = qtest_readq(qts, IDLE_CPU + IDLE_TAKEN) - n0;
        fast = qtest_readq(qts, IDLE_CPU + IDLE_FAST) - fast0;
        g_test_message("work taken %" PRIu64 " times, %" PRIu64 " fast", n,
                       fast);
        if (n > 20 && fast * 2 > n) {
            break;
        }
    }
    g_assert_cmpuint(n, >, 20);
    g_assert_cmpuint(fast * 2, >, n);
    qtest_quit(qts);
    unlink(path);
}

static void test_idle_mp_off(void)
{
    g_autofree char *path = NULL;
    QTestState *qts = idle_start(false, ",idle-halt=off", &path);

    g_assert_cmpuint(idle_count(qts, IDLE_ROUNDS), >, IDLE_SPINS);
    qtest_quit(qts);
    unlink(path);
}

static void test_two_cpus(void)
{
    QTestState *qts = qtest_init("-M ultra2 -nographic -serial null -smp 2");

    g_assert_cmphex(qtest_readq(qts, UPA_PORT(0)) >> 56, ==, 0xfc);
    g_assert_cmphex(qtest_readq(qts, UPA_PORT(1)) >> 56, ==, 0xfc);
    qtest_writeb(qts, LED, 0xff);
    g_assert_cmphex(qtest_readb(qts, LED), ==, 0xff);
    qtest_writeb(qts, LED, 0);
    g_assert_cmphex(qtest_readb(qts, LED), ==, 0);
    qtest_quit(qts);
}

static void ffb_fbc(QTestState *qts, unsigned reg, uint32_t val)
{
    qtest_writel(qts, FFB_FBC(reg), val);
}

static uint32_t ffb_red(QTestState *qts, unsigned x, unsigned y)
{
    return qtest_readl(qts, FFB_DFB24(x, y)) & 0xff;
}

/* Fill as Solaris' X server does: X1 and Y1 are the first ones outside */
static void ffb_fill(QTestState *qts, unsigned x, unsigned y, unsigned x1,
                     unsigned y1, uint32_t colour)
{
    ffb_fbc(qts, 0x208, colour);
    ffb_fbc(qts, 0x300, 9);
    ffb_fbc(qts, 0x060, 2);
    ffb_fbc(qts, 0x068, y);
    ffb_fbc(qts, 0x06c, x);
    ffb_fbc(qts, 0x070, y1 - (y & ~3));
    ffb_fbc(qts, 0x064, x1 - (x & ~7));
}

static void test_creator(void)
{
    QTestState *qts = qtest_init("-M ultra2,creator=on");

    /* the planes of buffer A, one colour, no clip */
    ffb_fbc(qts, 0x200, 0x0080180f);
    ffb_fbc(qts, 0x254, 0x201c7057);
    ffb_fbc(qts, 0x258, 0x00000083);
    ffb_fbc(qts, 0x290, 0xffffffff);

    ffb_fill(qts, 0, 0, 64, 64, 1);
    ffb_fill(qts, 13, 7, 21, 9, 2);
    g_assert_cmphex(ffb_red(qts, 13, 7), ==, 2);
    g_assert_cmphex(ffb_red(qts, 20, 8), ==, 2);
    g_assert_cmphex(ffb_red(qts, 12, 7), ==, 1);
    g_assert_cmphex(ffb_red(qts, 21, 8), ==, 1);
    g_assert_cmphex(ffb_red(qts, 20, 9), ==, 1);

    /* a clip rectangle, and another one added to it */
    ffb_fbc(qts, 0x220, 0x00100010);
    ffb_fbc(qts, 0x224, 0x00130013);
    ffb_fbc(qts, 0x2a0, 0x00200020);
    ffb_fbc(qts, 0x2a4, 0x00230023);
    for (unsigned r = 0x2a8; r < 0x2c0; r += 8) {
        ffb_fbc(qts, r, 0x00010001);
        ffb_fbc(qts, r + 4, 0);
    }
    ffb_fbc(qts, 0x200, 0x000c2000);
    ffb_fill(qts, 0, 0, 64, 64, 3);
    g_assert_cmphex(ffb_red(qts, 0x10, 0x13), ==, 3);
    g_assert_cmphex(ffb_red(qts, 0x23, 0x20), ==, 3);
    g_assert_cmphex(ffb_red(qts, 0x14, 0x13), ==, 1);
    g_assert_cmphex(ffb_red(qts, 0x1f, 0x20), ==, 1);
    ffb_fbc(qts, 0x200, 0x00041000);

    /* the diamond of a CDE toggle: the last vertex has registers of its own */
    ffb_fbc(qts, 0x208, 4);
    ffb_fbc(qts, 0x300, 7);
    ffb_fbc(qts, 0x060, 40);
    ffb_fbc(qts, 0x064, 47);
    ffb_fbc(qts, 0x070, 47);
    ffb_fbc(qts, 0x074, 54);
    ffb_fbc(qts, 0x060, 54);
    ffb_fbc(qts, 0x064, 47);
    ffb_fbc(qts, 0x050, 47);
    ffb_fbc(qts, 0x054, 40);
    g_assert_cmphex(ffb_red(qts, 47, 41), ==, 4);
    g_assert_cmphex(ffb_red(qts, 40, 47), ==, 4);
    g_assert_cmphex(ffb_red(qts, 53, 47), ==, 4);
    g_assert_cmphex(ffb_red(qts, 54, 47), ==, 1);
    g_assert_cmphex(ffb_red(qts, 47, 54), ==, 1);
    g_assert_cmphex(ffb_red(qts, 41, 41), ==, 1);

    qtest_quit(qts);
}

/*
 * Solaris gives a process that maps the card registers of its own, all 0. What
 * it writes for them must not turn off buffer A, or SunPC's window stays black.
 */
static void test_creator_new_context(void)
{
    QTestState *qts = qtest_init("-M ultra2,creator=on");

    ffb_fbc(qts, 0x254, 0x201c7557);
    qtest_writeb(qts, FFB_DFB8R(5, 6), 0x11);
    ffb_fbc(qts, 0x254, 0x00000000);
    ffb_fbc(qts, 0x254, 0x80000000);
    ffb_fbc(qts, 0x254, 0x00000000);
    g_assert_cmphex(ffb_red(qts, 5, 6), ==, 0x11);
    qtest_writeb(qts, FFB_DFB8R(5, 6), 0x22);
    g_assert_cmphex(ffb_red(qts, 5, 6), ==, 0x22);
    qtest_quit(qts);
}

/* A polyline has its start only once: each line goes on from the last end */
static void test_creator_polyline(void)
{
    QTestState *qts = qtest_init("-M ultra2,creator=on");

    ffb_fbc(qts, 0x200, 0x0080180f);
    ffb_fbc(qts, 0x254, 0x201c7057);
    ffb_fbc(qts, 0x258, 0x00000083);
    ffb_fbc(qts, 0x290, 0xffffffff);
    ffb_fill(qts, 0, 0, 64, 64, 1);

    /* a box, as Java draws the edge of a button */
    ffb_fbc(qts, 0x208, 2);
    ffb_fbc(qts, 0x300, 3);
    ffb_fbc(qts, 0x060, 10);
    ffb_fbc(qts, 0x064, 10);
    ffb_fbc(qts, 0x070, 10);
    ffb_fbc(qts, 0x074, 30);
    ffb_fbc(qts, 0x070, 30);
    ffb_fbc(qts, 0x074, 30);
    ffb_fbc(qts, 0x070, 30);
    ffb_fbc(qts, 0x074, 10);
    ffb_fbc(qts, 0x070, 10);
    ffb_fbc(qts, 0x074, 10);
    g_assert_cmphex(ffb_red(qts, 20, 10), ==, 2);
    g_assert_cmphex(ffb_red(qts, 30, 20), ==, 2);
    g_assert_cmphex(ffb_red(qts, 20, 30), ==, 2);
    g_assert_cmphex(ffb_red(qts, 10, 20), ==, 2);
    g_assert_cmphex(ffb_red(qts, 20, 20), ==, 1);

    qtest_quit(qts);
}

/* The planes of a group are off, all on, or as the plane mask has them */
static void test_creator_plane_enables(void)
{
    QTestState *qts = qtest_init("-M ultra2,creator=on");

    ffb_fbc(qts, 0x200, 0x0080180f);
    ffb_fbc(qts, 0x258, 0x00000083);
    ffb_fbc(qts, 0x290, 0xffffff0f);
    ffb_fbc(qts, 0x254, 0x201c706a);
    ffb_fill(qts, 0, 0, 8, 8, 0x11);
    g_assert_cmphex(ffb_red(qts, 4, 4), ==, 0x11);
    ffb_fbc(qts, 0x254, 0x201c707f);
    ffb_fill(qts, 0, 0, 8, 8, 0x22);
    g_assert_cmphex(ffb_red(qts, 4, 4), ==, 0x12);
    ffb_fbc(qts, 0x254, 0x201c7055);
    ffb_fill(qts, 0, 0, 8, 8, 0x33);
    g_assert_cmphex(ffb_red(qts, 4, 4), ==, 0x12);

    qtest_quit(qts);
}

static void cg6_fbc(QTestState *qts, unsigned reg, uint32_t val)
{
    qtest_writel(qts, CG6_FBC(reg), val);
}

/* A shape is drawn by a read, once for every clip rectangle */
/*
 * The vertical retrace interrupt: the X servers of Solaris 2.6 and 7 wait for
 * it without a limit when they load the window ID table.
 */
static void test_creator_retrace(void)
{
    QTestState *qts = qtest_init("-M ultra2,creator=on");
    const uint64_t ucsr = FFB_FBC(0x900);

    /* Solaris 2.6 sets the low half of the mapping register by itself */
    qtest_writel(qts, GFX_IMAP + 4, 0x80000785);
    g_assert_cmphex(qtest_readq(qts, GFX_IMAP), ==, 0x80000785);
    g_assert_cmphex(qtest_readl(qts, GFX_IMAP + 4), ==, 0x80000785);
    g_assert_cmphex(qtest_readl(qts, GFX_IMAP), ==, 0);

    qtest_clock_step(qts, 20 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, ucsr) & 0xf, ==, 0);

    /* on, and pending after the next retrace: 76 of them a second */
    qtest_writel(qts, ucsr, qtest_readl(qts, ucsr) | 8);
    g_assert_cmphex(qtest_readl(qts, ucsr) & 0xf, ==, 8);
    qtest_clock_step(qts, 14 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, ucsr) & 0xf, ==, 0xc);

    /* the handler turns it off, and no more come */
    qtest_writel(qts, ucsr, 5);
    g_assert_cmphex(qtest_readl(qts, ucsr) & 0xf, ==, 0);
    qtest_clock_step(qts, 14 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, ucsr) & 0xf, ==, 0);
    qtest_quit(qts);
}

/*
 * SBus cards: each has its FCode PROM at the start of its slot, which says
 * where it is, and a chip of its own. The second -nic takes the first free
 * slot. Two cards once stopped QEMU, as their PROMs had the same name.
 */
static void test_sbus_hme(void)
{
    QTestState *qts = qtest_init("-M ultra2 -nographic -serial null "
                                 "-nic user -nic user "
                                 "-device sun-hme-sbus,slot=3");
    static const int slots[] = { 0, 3 };

    for (int i = 0; i < ARRAY_SIZE(slots); i++) {
        uint8_t fcode[512];
        uint32_t len = qtest_readl(qts, SBUS(slots[i], 4));
        uint16_t sum = 0;

        g_assert_cmphex(qtest_readb(qts, SBUS(slots[i], 0)), ==, 0xf1);
        g_assert_cmpuint(len, <=, sizeof(fcode));
        qtest_memread(qts, SBUS(slots[i], 0), fcode, len);
        for (int j = 8; j < len; j++) {
            sum += fcode[j];
        }
        g_assert_cmphex(sum, ==, lduw_be_p(fcode + 2));
        g_assert_nonnull(memmem(fcode, len, "SUNW,hme", 8));

        /* the interrupt mask of the chip */
        qtest_writel(qts, SBUS(slots[i], 0x10104), 0x1230 + i);
    }
    g_assert_cmphex(qtest_readl(qts, SBUS(0, 0x10104)), ==, 0x1230);
    g_assert_cmphex(qtest_readl(qts, SBUS(3, 0x10104)), ==, 0x1231);

    qtest_quit(qts);
}

/* the FCode PROM of a card: a valid checksum, and the names of its nodes */
static void check_fcode(QTestState *qts, int slot, const char *const *names)
{
    uint32_t len = qtest_readl(qts, SBUS(slot, 4));
    uint16_t sum = 0;
    uint8_t fcode[4096];

    g_assert_cmphex(qtest_readb(qts, SBUS(slot, 0)), ==, 0xf1);
    g_assert_cmpuint(len, <=, sizeof(fcode));
    qtest_memread(qts, SBUS(slot, 0), fcode, len);
    for (int i = 8; i < len; i++) {
        sum += fcode[i];
    }
    g_assert_cmphex(sum, ==, lduw_be_p(fcode + 2));
    for (; *names; names++) {
        g_assert_nonnull(memmem(fcode, len, *names, strlen(*names)));
    }
}

#define GEM_PCS(a)      SBUS(2, 0x209000 + (a))

/* the cards find free slots by themselves, and each has its own registers */
static void test_sbus_cards(void)
{
    static const char *const qfe[] = { "SUNW,qfe", NULL };
    static const char *const swift[] = { "SUNW,fas", "SUNW,hme", NULL };
    static const char *const gem[] = { "SUNW,sbus-gem", NULL };
    static const char *const le[] = { "lebuffer", "le", NULL };
    static const char *const qe[] = { "qec", "ranges", "channel#",
                                       "decode-unit", "encode-unit", NULL };
    static const char *const isp[] = { "SUNW,isp", NULL };
    QTestState *qts = qtest_init("-M ultra2 -nographic -serial null "
                                 "-device sun-qfe-sbus -device sun-swift-sbus "
                                 "-device sun-gem-sbus -device sun-le-sbus");

    check_fcode(qts, 0, qfe);
    check_fcode(qts, 1, swift);
    check_fcode(qts, 2, gem);
    check_fcode(qts, 3, le);
    for (int i = 0; i < 4; i++) {
        qtest_writel(qts, SBUS(0, 0x8c00104 + i * 0x10000), 0x1230 + i);
    }
    for (int i = 0; i < 4; i++) {
        g_assert_cmphex(qtest_readl(qts, SBUS(0, 0x8c00104 + i * 0x10000)),
                        ==, 0x1230 + i);
    }
    /* the GEM's link comes up with an interrupt, which reading it clears */
    g_assert_cmphex(qtest_readl(qts, GEM_PCS(0x04)) & 4, ==, 0);
    qtest_writel(qts, GEM_PCS(0x10), 1);
    g_assert_cmphex(qtest_readl(qts, GEM_PCS(0x04)) & 4, ==, 4);
    g_assert_cmphex(qtest_readl(qts, GEM_PCS(0x18)), ==, 4);
    g_assert_cmphex(qtest_readl(qts, GEM_PCS(0x18)), ==, 0);
    /* the family of the FAS366 */
    g_assert_cmphex(qtest_readb(qts, SBUS(1, 0x8810000) + FAS_ID * 4) >> 3,
                    ==, 0x0a);
    qtest_quit(qts);

    qts = qtest_init("-M ultra2 -nographic -serial null "
                     "-device sun-qe-sbus,slot=2 -device sun-isp-sbus");
    check_fcode(qts, 0, isp);
    check_fcode(qts, 2, qe);
    qtest_quit(qts);
}

#define LE_BUF(a)       SBUS(0, 0x40000 + (a))
#define LE_RDP          SBUS(0, 0x60000)
#define LE_RAP          SBUS(0, 0x60002)

/* the Lance sends a packet out of its buffer, and gets one into it */
/*
 * The USB card: what looks like the configuration space of a PCI card, for
 * Solaris' driver, then an OHCI. The PROM tells OpenBoot about a USB mouse.
 */
static void test_sbus_ohci(void)
{
    static const char *const names[] = { "usb", "pciclass,0c0310", NULL };
    static const char *const alias[] = {
        "devalias mouse /sbus@1f,0/usb@2,10000/mouse@3", NULL };
    uint8_t fcode[1024];
    QTestState *qts = qtest_init("-M ultra2 -vga none -nodefaults "
        "-device sun-ohci-sbus,id=a,slot=0 "
        "-device sun-ohci-sbus,id=b,slot=2 -device usb-kbd,bus=b.0,port=1 "
        "-device usb-mouse,bus=b.0,port=3 -blockdev null-co,node-name=n "
        "-device usb-storage,bus=b.0,port=2,drive=n,id=st");
    QDict *rsp;

    check_fcode(qts, 0, names);
    check_fcode(qts, 2, names);
    check_fcode(qts, 2, alias);
    qtest_memread(qts, SBUS(0, 0), fcode, sizeof(fcode));
    g_assert_null(memmem(fcode, sizeof(fcode), "devalias", 8));

    /* with SCSI-3 Solaris' driver for USB disks panics */
    rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': { 'path': "
        "'/machine/peripheral/st/st.0/legacy[0]', 'property': "
        "'scsi_version' } }");
    g_assert_cmpint(qdict_get_int(rsp, "return"), ==, 2);
    qobject_unref(rsp);

    /* both are little-endian: the class code, the revision and the ports */
    g_assert_cmphex(qtest_readl(qts, SBUS(2, 0x10008)), ==, 0x0110030c);
    g_assert_cmphex(qtest_readl(qts, SBUS(2, 0x20000)), ==, 0x10000000);
    g_assert_cmphex(qtest_readb(qts, SBUS(2, 0x20048)), ==, 4);
    /* a low speed device is connected to port 3, and nothing to port 4 */
    g_assert_cmphex(bswap32(qtest_readl(qts, SBUS(2, 0x2005c))) & 1, ==, 1);
    g_assert_cmphex(bswap32(qtest_readl(qts, SBUS(2, 0x20060))) & 1, ==, 0);
    /* the command register keeps what is written, the vendor does not */
    qtest_writew(qts, SBUS(2, 0x10004), 0x0600);
    g_assert_cmphex(qtest_readw(qts, SBUS(2, 0x10004)), ==, 0x0600);
    qtest_writew(qts, SBUS(2, 0x10000), 0);
    g_assert_cmphex(qtest_readw(qts, SBUS(2, 0x10000)), ==, 0x3412);
    qtest_quit(qts);
}

static void test_sbus_ehci(void)
{
    static const char *const names[] = {
        "usb", "pciclass,0c0320", "pciclass,0c0310", NULL };
    static const char *const fast[] = {
        "devalias mouse /sbus@1f,0/usb@1,30000/mouse@2", NULL };
    static const char *const slow[] = {
        "devalias mouse /sbus@1f,0/usb@2,10000/mouse@1", NULL };
    QTestState *qts = qtest_init("-M ultra2 -vga none -nodefaults "
        "-device sun-ehci-sbus,id=a,slot=1 -device usb-mouse,bus=a.0,port=2 "
        "-device sun-ehci-sbus,id=b,slot=2 "
        "-device usb-mouse,bus=b.0,port=1,usb_version=1");

    check_fcode(qts, 1, names);
    check_fcode(qts, 1, fast);
    /* a slow mouse is the OHCI's */
    check_fcode(qts, 2, slow);

    /* Sun's driver gives up if memory access is not enabled */
    g_assert_cmphex(qtest_readl(qts, SBUS(1, 0x30008)), ==, 0x0120030c);
    g_assert_cmphex(qtest_readw(qts, SBUS(1, 0x30004)), ==, 0x0600);
    g_assert_cmphex(qtest_readl(qts, SBUS(1, 0x10008)), ==, 0x0110030c);

    /* operational registers at 0x20, version 1.0, one OHCI for four ports */
    g_assert_cmphex(qtest_readl(qts, SBUS(1, 0x40000)), ==, 0x20000001);
    g_assert_cmphex(bswap32(qtest_readl(qts, SBUS(1, 0x40004))) & 0xff0f, ==,
                    0x1404);

    /* until the driver sets the configure flag the OHCI has all ports */
    g_assert_cmphex(bswap32(qtest_readl(qts, SBUS(1, 0x40068))) & 0x2001, ==,
                    0x2000);
    qtest_writel(qts, SBUS(1, 0x40060), bswap32(1));
    g_assert_cmphex(bswap32(qtest_readl(qts, SBUS(1, 0x40068))) & 0x2001, ==,
                    0x0001);
    qtest_quit(qts);
}

static void test_sbus_le(void)
{
    QTestState *qts = qtest_init("-M ultra2 -nographic -serial null "
        "-netdev hubport,id=a,hubid=1 -netdev hubport,id=b,hubid=1 "
        "-device sun-le-sbus,netdev=a -device sun-le-sbus,netdev=b");
    uint64_t slot1 = SBUS(1, 0) - SBUS(0, 0);
    uint8_t pkt[64], got[64];

    for (int i = 0; i < sizeof(pkt); i++) {
        pkt[i] = i < 6 ? 0xff : i;
    }
    for (int n = 0; n < 2; n++) {
        uint64_t base = n * slot1;

        /* init block: the mode, the address, the filter, rings of one */
        qtest_memset(qts, base + LE_BUF(0), 0, 0x100);
        qtest_writew(qts, base + LE_BUF(0x10), 0x40);   /* receive ring */
        qtest_writew(qts, base + LE_BUF(0x14), 0x48);   /* transmit ring */
        qtest_writew(qts, base + LE_BUF(0x40), 0x1000);
        qtest_writew(qts, base + LE_BUF(0x42), 0x8000); /* the chip's */
        qtest_writew(qts, base + LE_BUF(0x44), 0xf000 | (0x1000 - 1600));
        qtest_writew(qts, base + LE_BUF(0x48), 0x2000);
        qtest_writew(qts, base + LE_BUF(0x4c), 0xf000 | (0x1000 - 64));
        qtest_memwrite(qts, base + LE_BUF(0x2000), pkt, sizeof(pkt));
        qtest_writew(qts, base + LE_RAP, 0);
        qtest_writew(qts, base + LE_RDP, 4);            /* stop */
        qtest_writew(qts, base + LE_RAP, 3);
        qtest_writew(qts, base + LE_RDP, 7);
        qtest_writew(qts, base + LE_RAP, 1);
        qtest_writew(qts, base + LE_RDP, 0);
        qtest_writew(qts, base + LE_RAP, 2);
        qtest_writew(qts, base + LE_RDP, 0);
        qtest_writew(qts, base + LE_RAP, 0);
        qtest_writew(qts, base + LE_RDP, 1);            /* init */
        qtest_writew(qts, base + LE_RDP, 2);            /* start */
    }
    qtest_writew(qts, LE_BUF(0x4a), 0x8300);
    qtest_writew(qts, LE_RDP, 8);                       /* transmit */
    qtest_clock_step(qts, 10 * 1000 * 1000);

    g_assert_cmphex(qtest_readw(qts, LE_BUF(0x4a)) & 0xc000, ==, 0);
    g_assert_cmphex(qtest_readw(qts, slot1 + LE_BUF(0x42)) & 0xc000, ==, 0);
    qtest_memread(qts, slot1 + LE_BUF(0x1000), got, sizeof(got));
    g_assert_cmpmem(got, 60, pkt, 60);
    qtest_quit(qts);
}

#define QE_GLOBAL(r)    SBUS(0, 0x20000 + (r) * 4)
#define QE_REG(n, r)    SBUS(0, 0x80000 + (n) * 0x10000 + (r) * 4)
#define QE_MACE(n, r)   SBUS(0, 0x88000 + (n) * 0x10000 + (r))
#define QE_OWN          0x80000000U

/* a packet from channel 0 to channel 3 of the QuadEthernet */
static void test_sbus_qe(void)
{
    QTestState *qts = qtest_init("-M ultra2 -nographic -serial null "
        "-netdev hubport,id=a,hubid=1 -netdev hubport,id=b,hubid=1 "
        "-device sun-qe-sbus,netdev0=a,netdev3=b");
    static const uint8_t mac[6] = { 0x08, 0, 0x20, 1, 2, 3 };
    uint8_t pkt[100], got[100];

    map_dvma(qts);
    qtest_writel(qts, QE_GLOBAL(0), 1);
    g_assert_cmphex(qtest_readl(qts, QE_GLOBAL(0)), ==, 0x40000000);

    for (int i = 0; i < sizeof(pkt); i++) {
        pkt[i] = i < 6 ? mac[i] : i;
    }
    qtest_memwrite(qts, DATABUF, pkt, sizeof(pkt));
    /* the last descriptor of the ring, to see it wrap */
    qtest_writel(qts, CMDBUF + 0x7f8, QE_OWN | 0x60000000 | sizeof(pkt));
    qtest_writel(qts, CMDBUF + 0x7fc, DVMA_DATA);
    qtest_writel(qts, CMDBUF, 0);
    qtest_writel(qts, CMDBUF + 0x800, 0);
    qtest_writel(qts, CMDBUF + 0x804, DVMA_DATA + 0x800);

    qtest_writel(qts, QE_REG(0, 3), DVMA_CMD + 0x7f8);
    qtest_writeb(qts, QE_MACE(0, 0x0d), 2);
    qtest_writel(qts, QE_REG(3, 2), DVMA_CMD + 0x800);
    qtest_writeb(qts, QE_MACE(3, 0x12), 0x84);
    for (int i = 0; i < 6; i++) {
        qtest_writeb(qts, QE_MACE(3, 0x15), mac[i]);
    }
    qtest_writeb(qts, QE_MACE(3, 0x0d), 1);

    qtest_writel(qts, QE_REG(0, 0), 1);
    g_assert_cmphex(qtest_readl(qts, CMDBUF + 0x7f8) & QE_OWN, ==, 0);
    g_assert_cmphex(qtest_readl(qts, QE_REG(0, 3)), ==, DVMA_CMD);
    g_assert_cmphex(qtest_readl(qts, QE_GLOBAL(1)), ==, 0x0008);

    /* no descriptor was free: the packet waits for one */
    g_assert_cmphex(qtest_readl(qts, QE_REG(3, 1)), ==, 0);
    qtest_writel(qts, CMDBUF + 0x800, QE_OWN | 2048);
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, QE_GLOBAL(1)), ==, 0x4008);
    g_assert_cmphex(qtest_readl(qts, CMDBUF + 0x800), ==, sizeof(pkt) + 4);
    qtest_memread(qts, DATABUF + 0x800, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), pkt, sizeof(pkt));

    /* reading a channel's status clears it */
    g_assert_cmphex(qtest_readl(qts, QE_REG(0, 1)), ==, 0x00200000);
    g_assert_cmphex(qtest_readl(qts, QE_REG(3, 1)), ==, 0x00000020);
    g_assert_cmphex(qtest_readl(qts, QE_GLOBAL(1)), ==, 0);
    qtest_quit(qts);
}

#define ISP(r)          SBUS(0, 0x10000 + (r))
#define ISP_ISR         ISP(0x00a)
#define ISP_SEMA        ISP(0x00c)
#define ISP_MBOX(n)     ISP(0x080 + (n) * 2)
#define ISP_HCCR        ISP(0x440)

static void isp_mbox(QTestState *qts, const uint16_t *in, unsigned n)
{
    for (int i = 0; i < n; i++) {
        qtest_writew(qts, ISP_MBOX(i), in[i]);
    }
    qtest_writew(qts, ISP_HCCR, 0x5000);
    g_assert_cmphex(qtest_readw(qts, ISP_ISR) & 4, ==, 4);
    g_assert_cmphex(qtest_readw(qts, ISP_SEMA) & 1, ==, 1);
    g_assert_cmphex(qtest_readw(qts, ISP_MBOX(0)), ==, 0x4000);
    qtest_writew(qts, ISP_HCCR, 0x7000);
    qtest_writew(qts, ISP_SEMA, 0);
    g_assert_cmphex(qtest_readw(qts, ISP_ISR) & 4, ==, 0);
}

/* two commands of the fast/wide SCSI card through its rings */
static void test_sbus_isp(void)
{
    QTestState *qts = qtest_init("-M ultra2 -nographic -serial null "
        "-device sun-isp-sbus,id=fw "
        "-blockdev null-co,node-name=d0,size=1048576,read-zeroes=on "
        "-device scsi-hd,bus=fw.0,scsi-id=10,drive=d0,vendor=LEMU");
    const uint16_t req[] = { 0x10, 8, DVMA_CMD >> 16, DVMA_CMD & 0xffff, 0 };
    const uint16_t rsp[] = { 0x11, 8, DVMA_CMD >> 16,
                             (DVMA_CMD & 0xffff) + 0x400, 0, 0 };
    char vendor[5] = { 0 };
    int i;

    map_dvma(qts);
    qtest_writew(qts, ISP(0x008), 6);
    isp_mbox(qts, req, ARRAY_SIZE(req));
    isp_mbox(qts, rsp, ARRAY_SIZE(rsp));

    qtest_memset(qts, CMDBUF, 0, 0x800);
    for (i = 0; i < 2; i++) {
        uint64_t e = CMDBUF + i * 64;

        qtest_writew(qts, e, 0x0101);
        qtest_writeb(qts, e + 3, 0x5a);                 /* the driver's */
        qtest_writel(qts, e + 4, 0x1234 + i);
        qtest_writeb(qts, e + 8, i ? 11 : 10);          /* nobody is at 11 */
        qtest_writew(qts, e + 10, 6);
        qtest_writew(qts, e + 12, 0x20);
        qtest_writew(qts, e + 16, 10);
        qtest_writew(qts, e + 18, 1);
        qtest_writeb(qts, e + 20, 0x12);
        qtest_writeb(qts, e + 24, 36);
        qtest_writel(qts, e + 32, DVMA_DATA);
        qtest_writel(qts, e + 36, 36);
    }
    qtest_writew(qts, ISP_MBOX(4), 2);
    for (i = 0; i < 1000 && qtest_readw(qts, ISP_MBOX(5)) != 2; i++) {
        qtest_clock_step(qts, 1000 * 1000);
    }
    g_assert_cmpint(i, <, 1000);
    g_assert_cmphex(qtest_readw(qts, ISP_ISR) & 4, ==, 4);

    for (i = 0; i < 2; i++) {
        uint64_t e = CMDBUF + 0x400 + i * 64;
        bool found = qtest_readl(qts, e + 4) == 0x1234;

        g_assert_cmphex(qtest_readb(qts, e + 1), ==, 3);
        g_assert_cmphex(qtest_readb(qts, e + 3), ==, 0x5a);
        g_assert_cmphex(qtest_readw(qts, e + 10), ==, found ? 0 : 1);
    }
    qtest_memread(qts, DATABUF + 8, vendor, 4);
    g_assert_cmpstr(vendor, ==, "LEMU");

    /* the interrupt goes when the driver has seen both */
    qtest_writew(qts, ISP_HCCR, 0x7000);
    g_assert_cmphex(qtest_readw(qts, ISP_ISR) & 4, ==, 0);
    qtest_quit(qts);
}

#define SPC_CREG(r)     SBUS(0, 0x10000 + (r))
#define SPC_SREG(r)     SBUS(0, 0x20000 + (r))
#define SPC_CTL         SPC_CREG(0x00)
#define SPC_HSK         SPC_CREG(0x04)
#define SPC_FAULT       SPC_CREG(0x08)
#define SPC_ADDR        SPC_CREG(0x20)
#define SPC_CYCLE       SPC_CREG(0x24)
#define SPC_WDATA       SPC_CREG(0x28)
#define SPC_RDATA       SPC_CREG(0x38)

/* the 5x86 runs by itself: wait for the cycle that it needs help with */
static void sunpc_fault(QTestState *qts, uint32_t flag, uint32_t type,
                        uint32_t addr)
{
    int i;

    for (i = 0; i < 5000; i++) {
        if (qtest_readl(qts, SPC_HSK) & 0x80000000) {
            break;
        }
        g_usleep(1000);
    }
    g_assert_cmpint(i, <, 5000);
    g_assert_cmphex(qtest_readl(qts, SPC_FAULT), ==, flag);
    g_assert_cmphex(qtest_readl(qts, SPC_CYCLE), ==, type);
    g_assert_cmphex(qtest_readl(qts, SPC_ADDR), ==, addr);
}

static void sunpc_wait_byte(QTestState *qts, uint64_t addr, uint8_t val)
{
    for (int i = 0; i < 5000 && qtest_readb(qts, addr) != val; i++) {
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readb(qts, addr), ==, val);
}

/* The SunPC card: a program for its 5x86, with the Sun's side done here */
static void test_sbus_sunpc(void)
{
    static const char *const names[] = { "SUNW,SunPC", NULL };
    static const uint8_t code[] = {
        0x31, 0xc0,                     /* xor ax, ax */
        0x8e, 0xd0, 0x8e, 0xd8,         /* mov ss, ax; mov ds, ax */
        0xbc, 0x00, 0x08,               /* mov sp, 0x800 */
        0xba, 0x79, 0x03, 0xec,         /* mov dx, 0x379; in al, dx */
        0xfe, 0xc0, 0xa2, 0x00, 0x09,   /* inc al; mov [0x900], al */
        0xa2, 0x00, 0x50,               /* mov [0x5000], al */
        0xba, 0x7a, 0x03,               /* mov dx, 0x37a */
        0xb8, 0x78, 0x56, 0xef,         /* mov ax, 0x5678; out dx, ax */
        0xdb, 0xe3,                     /* fninit */
        0xd9, 0x2e, 0x0a, 0x09,         /* fldcw [0x90a] */
        0xd9, 0xe8, 0xd9, 0xee,         /* fld1; fldz */
        0xde, 0xf9, 0xfb, 0x9b,         /* fdivp; sti; fwait */
        0xc6, 0x06, 0x04, 0x09, 0x56,   /* mov byte [0x904], 0x56 */
        0xdb, 0x2e, 0x10, 0x09,         /* fld tbyte [0x910], a denormal */
        0xd9, 0xfe, 0xdd, 0x3e, 0x1a, 0x09, /* fsin; fnstsw [0x91a] */
        0x9b, 0xc6, 0x06, 0x05, 0x09, 0x57, /* fwait; mov byte [0x905], 0x57 */
        0xf4, 0xeb, 0xfd,               /* hlt; jmp to the hlt */
    };
    static const uint8_t fpu_handler[] = {
        0xe6, 0xf0, 0x9b,               /* out 0xf0, al; fwait */
        0xdb, 0xe2, 0xcf,               /* fnclex; iret */
    };
    static const uint8_t handler[] = {
        0xc6, 0x06, 0x02, 0x09, 0x34,   /* mov byte [0x902], 0x34 */
        0xcf,                           /* iret */
    };
    static const uint32_t boot[] = { 0x001000ea, 0, 0, 0 };
    QTestState *qts = qtest_init("-M ultra2 -nographic -serial null "
                                 "-device sun-sunpc-sbus");

    check_fcode(qts, 0, names);
    map_dvma(qts);
    /* the PC's memory: only its first 8 KB are there */
    qtest_memset(qts, CMDBUF, 0, 0x2000);
    qtest_memwrite(qts, CMDBUF + 0x1000, code, sizeof(code));
    qtest_memwrite(qts, CMDBUF + 0x1100, handler, sizeof(handler));
    qtest_memwrite(qts, CMDBUF + 0x1200, fpu_handler, sizeof(fpu_handler));
    qtest_writew(qts, CMDBUF + 0x90a, 0x7b03);          /* unmask #Z */
    qtest_writel(qts, CMDBUF + 0x910, 0x12345678);
    qtest_writel(qts, CMDBUF + 0x55 * 4, 0x00110000);   /* 0000:1100 */
    qtest_writel(qts, CMDBUF + 0x75 * 4, 0x00120000);   /* 0000:1200 */
    qtest_writel(qts, SPC_SREG(0x00), 0xfff00000);
    qtest_writel(qts, SPC_SREG(0x04), DVMA_CMD);

    /* it asks for the code at its reset vector, a jump to 0000:1000 */
    qtest_writel(qts, SPC_CTL, 0x0a000000);
    for (int i = 0; i < ARRAY_SIZE(boot); i++) {
        sunpc_fault(qts, 0x02000000, 0xf8000000, 0xfffffff0 + i * 4);
        qtest_writel(qts, SPC_RDATA, boot[i]);
        if (i == 3) {
            qtest_writel(qts, SPC_CTL, 0x2a002000);     /* A20 off */
        }
        qtest_writel(qts, SPC_HSK, 0x40000000);
    }

    /* a port is read, and one written; the bytes are where the 5x86 has them */
    sunpc_fault(qts, 0x00010000, 0x24000000, 0x379);
    qtest_writel(qts, SPC_RDATA, 0x00004100);
    qtest_writel(qts, SPC_HSK, 0x40000000);
    /* a page that the IOMMU does not have is for the Sun to do */
    sunpc_fault(qts, 0x02000000, 0x1e000000, 0x5000);
    g_assert_cmphex(qtest_readl(qts, SPC_WDATA), ==, 0x42);
    qtest_writel(qts, SPC_HSK, 0x40000000);
    sunpc_fault(qts, 0x00010000, 0xc6000000, 0x37a);
    g_assert_cmphex(qtest_readl(qts, SPC_WDATA), ==, 0x56780000);
    g_assert_cmphex(qtest_readb(qts, CMDBUF + 0x900), ==, 0x42);
    qtest_writel(qts, SPC_HSK, 0x40000000);

    /* a floating point error is signalled until interrupt 13 is requested */
    for (int i = 0; i < 5000; i++) {
        if (qtest_readl(qts, SPC_HSK) & 0x04000000) {
            break;
        }
        g_usleep(1000);
    }
    g_assert_cmphex(qtest_readl(qts, SPC_HSK) & 0x04000000, ==, 0x04000000);
    g_assert_cmphex(qtest_readb(qts, CMDBUF + 0x904), ==, 0);
    qtest_writel(qts, SPC_SREG(0x48), 0x04007508);
    g_assert_cmphex(qtest_readl(qts, SPC_HSK) & 0x04000000, ==, 0);
    qtest_writel(qts, SPC_SREG(0x40), 0);
    qtest_writel(qts, SPC_CTL, 0x2a000000 | 0x75 << 17);
    qtest_writel(qts, SPC_HSK, 0x00040000);
    sunpc_fault(qts, 0x00010000, 0x16000000, 0xf0);
    g_assert_cmphex(qtest_readl(qts, SPC_HSK) & 0x04000000, ==, 0);
    qtest_writel(qts, SPC_HSK, 0x40000000);
    sunpc_wait_byte(qts, CMDBUF + 0x904, 0x56);
    g_assert_cmphex(qtest_readl(qts, SPC_HSK) & 0x04000000, ==, 0);
    sunpc_wait_byte(qts, CMDBUF + 0x905, 0x57);
    g_assert_cmphex(qtest_readb(qts, CMDBUF + 0x91a) & 0x3, ==, 0x2);

    /* an interrupt with a vector gets it out of its halt */
    qtest_writel(qts, SPC_CTL, 0x2a000000 | 0x55 << 17);
    qtest_writel(qts, SPC_HSK, 0x00040000);
    sunpc_wait_byte(qts, CMDBUF + 0x902, 0x34);

    /* so does one through the card's interrupt controller, unless masked */
    qtest_writeb(qts, CMDBUF + 0x902, 0);
    qtest_writel(qts, CMDBUF + 0x59 * 4, 0x00110000);
    qtest_writel(qts, SPC_CREG(0x40), 0x08000000);
    qtest_writel(qts, SPC_SREG(0x3c), 0x02000000);
    qtest_writel(qts, SPC_SREG(0x48), 0x02000058);
    g_usleep(20000);
    g_assert_cmphex(qtest_readb(qts, CMDBUF + 0x902), ==, 0);
    g_assert_cmphex(qtest_readl(qts, SPC_SREG(0x48)) >> 24, ==, 2);
    qtest_writel(qts, SPC_SREG(0x3c), 0);
    sunpc_wait_byte(qts, CMDBUF + 0x902, 0x34);
    g_assert_cmphex(qtest_readl(qts, SPC_SREG(0x48)) >> 24, ==, 0);

    /* the Sun can hold it, and a reset of the machine stops it */
    qtest_writel(qts, SPC_CTL, 0x3a000000);
    g_assert_cmphex(qtest_readl(qts, SPC_CYCLE) & 0x80, ==, 0x80);
    qtest_system_reset(qts);
    g_assert_cmphex(qtest_readl(qts, SPC_CTL), ==, 0);
    qtest_quit(qts);
}

/* A Creator and two cg6 cards: each has its own video RAM */
static void test_cg6_cards(void)
{
    QTestState *qts = qtest_init("-M ultra2,creator=on -device sun-cg6,slot=1 "
                                 "-device sun-cg6,slot=3,width=1280");

    for (int slot = 1; slot <= 3; slot += 2) {
        g_assert_cmphex(qtest_readb(qts, SBUS(slot, 0)), ==, 0xf1);
        qtest_writeb(qts, SBUS(slot, 0x800000), 0x40 + slot);
    }
    qtest_writel(qts, FFB_DFB24(0, 0), 0x123456);
    g_assert_cmphex(qtest_readb(qts, SBUS(1, 0x800000)), ==, 0x41);
    g_assert_cmphex(qtest_readb(qts, SBUS(3, 0x800000)), ==, 0x43);

    qtest_quit(qts);
}

static void test_cg6(void)
{
    QTestState *qts = qtest_init("-M ultra2 -vga cg6");

    cg6_fbc(qts, 0x004, 0x00220000);
    cg6_fbc(qts, 0x100, 5);
    cg6_fbc(qts, 0x108, 0xea80ff00);
    cg6_fbc(qts, 0x10c, ~0);
    cg6_fbc(qts, 0x110, ~0);

    cg6_fbc(qts, 0x904, 10);
    cg6_fbc(qts, 0x900, 10);
    cg6_fbc(qts, 0x904, 20);
    cg6_fbc(qts, 0x900, 20);
    for (int y = 10; y < 20; y += 6) {
        cg6_fbc(qts, 0x0e0, 0);
        cg6_fbc(qts, 0x0e4, y);
        cg6_fbc(qts, 0x0f0, 1151);
        cg6_fbc(qts, 0x0f4, y + 1);
        g_assert_cmphex(qtest_readb(qts, CG6_RAM(12, y)), ==, 0);
        qtest_readl(qts, CG6_FBC(0x014));
        g_assert_cmphex(qtest_readb(qts, CG6_RAM(12, y)), ==, 5);
        g_assert_cmphex(qtest_readb(qts, CG6_RAM(12, y + 2)), ==, 0);
    }

    /* loaded, but never drawn */
    cg6_fbc(qts, 0x0e4, 0);
    cg6_fbc(qts, 0x0f4, 899);
    cg6_fbc(qts, 0x844, 30);
    cg6_fbc(qts, 0x840, 10);
    cg6_fbc(qts, 0x844, 30);
    cg6_fbc(qts, 0x840, 20);
    cg6_fbc(qts, 0x100, 6);
    g_assert_cmphex(qtest_readb(qts, CG6_RAM(15, 30)), ==, 0);

    /* a point and an X are a span */
    cg6_fbc(qts, 0x108, 0xe980ff00);
    cg6_fbc(qts, 0x804, 40);
    cg6_fbc(qts, 0x800, 10);
    cg6_fbc(qts, 0x900, 13);
    qtest_readl(qts, CG6_FBC(0x014));
    g_assert_cmphex(qtest_readb(qts, CG6_RAM(10, 40)), ==, 6);
    g_assert_cmphex(qtest_readb(qts, CG6_RAM(13, 40)), ==, 6);
    g_assert_cmphex(qtest_readb(qts, CG6_RAM(14, 40)), ==, 0);
    g_assert_cmphex(qtest_readb(qts, CG6_RAM(10, 39)), ==, 0);
    g_assert_cmphex(qtest_readb(qts, CG6_RAM(15, 30)), ==, 0);

    qtest_quit(qts);
}

static void fd_cmd(QTestState *qts, const uint8_t *cmd, unsigned len)
{
    for (unsigned i = 0; i < len; i++) {
        g_assert_cmphex(qtest_readb(qts, FD(FD_MSR)) & 0xc0, ==, 0x80);
        qtest_writeb(qts, FD(FD_DATA), cmd[i]);
    }
}

static void fd_result(QTestState *qts, uint8_t *res, unsigned len)
{
    for (unsigned i = 0; i < len; i++) {
        /* the result phase, not the data of a transfer (NDMA) */
        g_assert_cmphex(qtest_readb(qts, FD(FD_MSR)) & 0xf0, ==, 0xd0);
        res[i] = qtest_readb(qts, FD(FD_DATA));
    }
    g_assert_cmphex(qtest_readb(qts, FD(FD_MSR)) & 0xf0, ==, 0x80);
}

static bool fd_inserted(QTestState *qts)
{
    QDict *rsp = qtest_qmp(qts, "{'execute': 'query-block'}");
    QListEntry *e;
    bool found = false, inserted = false;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(rsp, "return"), e) {
        QDict *d = qobject_to(QDict, qlist_entry_obj(e));

        if (g_str_equal(qdict_get_str(d, "device"), "floppy0")) {
            found = true;
            inserted = qdict_haskey(d, "inserted");
        }
    }
    g_assert_true(found);
    qobject_unref(rsp);
    return inserted;
}

static void test_floppy(void)
{
    static const uint8_t specify[] = { 0x03, 0xc2, 0x33 };
    static const uint8_t configure[] = { 0x13, 0x00, 0x58, 0x00 };
    static const uint8_t dumpreg[] = { 0x0e };
    static const uint8_t seek[] = { 0x0f, 0x01, 0x02 };
    static const uint8_t sensei[] = { 0x08 };
    static const uint8_t rd[] = { 0xe6, 0, 0, 0, 3, 2, 18, 0x1b, 0xff };
    static const uint8_t wr[] = { 0xc5, 0, 0, 0, 5, 2, 18, 0x1b, 0xff };
    g_autofree char *path = NULL;
    g_autofree uint8_t *img = g_malloc(FD_SIZE);
    uint8_t res[10], sector[1024];
    QTestState *qts;
    int fd = g_file_open_tmp("ultra2-fd-XXXXXX", &path, NULL);

    /* bytes that would be an error if they were taken for a status */
    memset(img, 0xc5, FD_SIZE);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, img, FD_SIZE), ==, FD_SIZE);

    qts = qtest_initf("-M ultra2 -drive file=%s,if=floppy,format=raw", path);

    /* the interrupt comes some time after a reset, for Solaris 2.6 */
    qtest_writeb(qts, FD(FD_DOR), 0x04);
    qtest_writeb(qts, FD(FD_MSR), 0x80);
    g_assert_cmphex(qtest_readb(qts, FD(FD_SRA)) & 0x80, ==, 0);
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_cmphex(qtest_readb(qts, FD(FD_SRA)) & 0x80, ==, 0x80);
    qtest_writeb(qts, FD(FD_MSR), 0);

    /* OpenBoot reads back what it wrote */
    fd_cmd(qts, specify, sizeof(specify));
    fd_cmd(qts, configure, sizeof(configure));
    fd_cmd(qts, dumpreg, sizeof(dumpreg));
    fd_result(qts, res, 10);
    g_assert_cmphex(res[4], ==, 0xc2);
    g_assert_cmphex(res[5], ==, 0x33);
    g_assert_cmphex(res[8], ==, 0x58);

    /* one sector, then TC. The DMA bit is on, but there is no DMA */
    qtest_writeb(qts, FD(FD_DOR), 0x1c);
    fd_cmd(qts, rd, sizeof(rd));
    for (int i = 0; i < 512; i++) {
        g_assert_cmphex(qtest_readb(qts, FD(FD_DATA)), ==, 0xc5);
    }
    qtest_writeb(qts, AUXIO, 2);
    qtest_writeb(qts, AUXIO, 0);
    fd_result(qts, res, 7);
    g_assert_cmphex(res[0] & 0xc0, ==, 0);
    g_assert_cmphex(res[5], ==, 4);

    /* OpenBoot takes one sector, and waits for the overrun */
    fd_cmd(qts, rd, sizeof(rd));
    for (int i = 0; i < 512; i++) {
        g_assert_cmphex(qtest_readb(qts, FD(FD_MSR)) & 0xf0, ==, 0xf0);
        qtest_readb(qts, FD(FD_DATA));
    }
    g_assert_cmphex(qtest_readb(qts, FD(FD_MSR)) & 0xf0, ==, 0xf0);
    qtest_clock_step(qts, 50 * 1000 * 1000);
    fd_result(qts, res, 7);
    g_assert_cmphex(res[0] & 0xc0, ==, 0x40);
    g_assert_cmphex(res[1], ==, 0x10);

    /* OpenBoot's unit is 1, but the DOR has the drive: a seek to track 2 */
    fd_cmd(qts, seek, sizeof(seek));
    fd_cmd(qts, sensei, sizeof(sensei));
    fd_result(qts, res, 2);
    g_assert_cmphex(res[0], ==, 0x21);
    g_assert_cmphex(res[1], ==, 2);

    /* TC in a sector that is written: the rest of it is zeros */
    fd_cmd(qts, wr, sizeof(wr));
    for (int i = 0; i < 100; i++) {
        qtest_writeb(qts, FD(FD_DATA), 0x11);
    }
    qtest_writeb(qts, AUXIO, 2);
    qtest_writeb(qts, AUXIO, 0);
    fd_result(qts, res, 7);
    g_assert_cmphex(res[0] & 0xc0, ==, 0);
    g_assert_cmphex(res[5], ==, 6);

    /* the motor line of drive 3 ejects the disk, and QEMU lets go of it */
    g_assert_true(fd_inserted(qts));
    qtest_writeb(qts, FD(FD_DOR), 0x14);
    g_assert_true(fd_inserted(qts));
    qtest_writeb(qts, FD(FD_DOR), 0x94);
    qtest_writeb(qts, FD(FD_DOR), 0x14);
    g_assert_false(fd_inserted(qts));
    qtest_quit(qts);

    g_assert_cmpint(pread(fd, sector, 1024, 4 * 512), ==, 1024);
    g_assert_cmphex(sector[99], ==, 0x11);
    g_assert_cmphex(sector[100], ==, 0);
    g_assert_cmphex(sector[511], ==, 0);
    g_assert_cmphex(sector[512], ==, 0xc5);
    close(fd);
    unlink(path);
}

/* the arrow of Solaris: plane 1 is the mask, and color 0 is never set */
/* What is on the screen: a PPM file, the pixels of which are at its end */
static char *ffb_screen(QTestState *qts, gsize *len)
{
    g_autofree char *path = NULL;
    char *ppm;
    int fd = g_file_open_tmp("ultra2-screen-XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    qtest_qmp_assert_success(qts, "{'execute': 'screendump',"
                             " 'arguments': {'filename': %s}}", path);
    g_assert_true(g_file_get_contents(path, &ppm, len, NULL));
    g_assert_cmpint(*len, >, 1280 * 1024 * 3);
    unlink(path);
    return ppm;
}

/* The color of the first pixel of line Y, as 0xrrggbb */
static uint32_t ffb_shown(QTestState *qts, unsigned y)
{
    gsize len;
    g_autofree char *ppm = ffb_screen(qts, &len);
    uint8_t *p = (uint8_t *)ppm + len - (1024 - y) * 1280 * 3;

    return p[0] << 16 | p[1] << 8 | p[2];
}

static void ffb_dac(QTestState *qts, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, FFB + 0x400000, reg);
    qtest_writel(qts, FFB + 0x400004, val);
}

static void ffb_wid(QTestState *qts, unsigned y, unsigned y1, uint32_t wid)
{
    ffb_fbc(qts, 0x200, 0x0080180c);
    ffb_fbc(qts, 0x254, 0x403cb0d5);
    ffb_fbc(qts, 0x258, 0x00008300);
    ffb_fbc(qts, 0x35c, 0xff);
    ffb_fill(qts, 0, y, 64, y1, wid << 24);
}

static void ffb_color(QTestState *qts, unsigned y, unsigned y1, uint32_t color)
{
    ffb_fbc(qts, 0x200, 0x0080180f);
    ffb_fbc(qts, 0x254, 0x201c707f);
    ffb_fbc(qts, 0x258, 0x00000083);
    ffb_fbc(qts, 0x290, 0xffffffff);
    ffb_fill(qts, 0, y, 64, y1, color);
}

/*
 * A 24-bit window moves over an 8-bit one: the window IDs come first. Until
 * the colors do, the old pixels must not show as if they were 24-bit ones.
 */
static void test_creator_wid_first(void)
{
    QTestState *qts = qtest_init("-M ultra2,creator=on");

    ffb_dac(qts, 0x6000, 1);            /* video on */
    ffb_dac(qts, 0x1001, 0x320);        /* 8 bits of window ID */
    ffb_dac(qts, 0x3200, 0x4000);       /* 0: 24-bit */
    ffb_dac(qts, 0x3201, 0x1100);       /* 1: red is an index */
    ffb_dac(qts, 0x3150, 2);
    ffb_dac(qts, 0x2007, 0x332211);
    ffb_wid(qts, 0, 64, 1);
    ffb_color(qts, 0, 64, 0xffff07);
    g_assert_cmphex(ffb_shown(qts, 0), ==, 0x112233);

    ffb_wid(qts, 0, 64, 0);
    g_assert_cmphex(ffb_shown(qts, 0), ==, 0x112233);
    /* nor half of the old picture and half of the new one */
    ffb_color(qts, 0, 32, 0x665544);
    g_assert_cmphex(ffb_shown(qts, 0), ==, 0x112233);
    ffb_color(qts, 32, 64, 0x665544);
    g_assert_cmphex(ffb_shown(qts, 0), ==, 0x445566);
    g_assert_cmphex(ffb_shown(qts, 32), ==, 0x445566);

    /* a picture that is complete shows, even if the next one has begun */
    ffb_color(qts, 0, 64, 0xffff07);
    ffb_wid(qts, 0, 64, 1);
    g_assert_cmphex(ffb_shown(qts, 0), ==, 0x07ffff);
    /* if no colors come, that was all */
    qtest_clock_step(qts, 100 * 1000 * 1000);
    g_assert_cmphex(ffb_shown(qts, 0), ==, 0x112233);
    qtest_quit(qts);
}

static void test_creator_cursor(void)
{
    QTestState *qts = qtest_init("-M ultra2,creator=on");
    g_autofree char *ppm = NULL;
    const uint64_t dac = FFB + 0x400000;
    gsize len;

    qtest_writel(qts, dac, 0x6000);             /* video on */
    qtest_writel(qts, dac + 4, 1);
    qtest_writel(qts, dac + 8, 0);              /* the shape */
    qtest_writel(qts, dac + 0xc, 0x40000000);
    qtest_writel(qts, dac + 8, 0x80);           /* the mask */
    qtest_writel(qts, dac + 0xc, 0xc0000000);
    qtest_writel(qts, dac + 8, 0x100);
    qtest_writel(qts, dac + 0xc, 0);
    qtest_writel(qts, dac + 8, 0x102);
    qtest_writel(qts, dac + 0xc, 0x332211);
    qtest_writel(qts, dac + 0xc, 0x665544);
    qtest_writel(qts, dac + 0xc, 0);            /* at 0, 0 */

    ppm = ffb_screen(qts, &len);
    g_assert_cmpmem(ppm + len - 1280 * 1024 * 3, 6,
                    "\x11\x22\x33\x44\x55\x66", 6);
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
    qtest_add_func("/ultra2/fas366/fifo", test_fas366_fifo);
    qtest_add_func("/ultra2/fas366/dma-error", test_fas366_dma_error);
    qtest_add_func("/ultra2/zs-all-sent", test_zs_all_sent);
    qtest_add_func("/ultra2/zs-master-ie", test_zs_master_ie);
    qtest_add_func("/ultra2/two-cpus", test_two_cpus);
    if (qtest_has_accel("tcg")) {
        qtest_add_func("/ultra2/ivec-queue", test_ivec_queue);
    }
    qtest_add_func("/ultra2/creator", test_creator);
    qtest_add_func("/ultra2/creator-new-context", test_creator_new_context);
    qtest_add_func("/ultra2/creator-polyline", test_creator_polyline);
    qtest_add_func("/ultra2/creator-plane-enables", test_creator_plane_enables);
    qtest_add_func("/ultra2/creator-retrace", test_creator_retrace);
    qtest_add_func("/ultra2/creator-cursor", test_creator_cursor);
    qtest_add_func("/ultra2/creator-wid-first", test_creator_wid_first);
    qtest_add_func("/ultra2/cg6", test_cg6);
    qtest_add_func("/ultra2/cg6-cards", test_cg6_cards);
    qtest_add_func("/ultra2/sbus-hme", test_sbus_hme);
    qtest_add_func("/ultra2/sbus-cards", test_sbus_cards);
    qtest_add_func("/ultra2/sbus-ohci", test_sbus_ohci);
    qtest_add_func("/ultra2/sbus-ehci", test_sbus_ehci);
    qtest_add_func("/ultra2/sbus-le", test_sbus_le);
    qtest_add_func("/ultra2/sbus-qe", test_sbus_qe);
    qtest_add_func("/ultra2/sbus-isp", test_sbus_isp);
    qtest_add_func("/ultra2/sbus-sunpc", test_sbus_sunpc);
    qtest_add_func("/ultra2/floppy", test_floppy);
    qtest_add_data_func("/ultra2/idle-mp/solaris9", NULL, test_idle_mp);
    qtest_add_data_func("/ultra2/idle-mp/solaris10", "10", test_idle_mp);
    qtest_add_func("/ultra2/idle-mp/off", test_idle_mp_off);

    return g_test_run();
}
