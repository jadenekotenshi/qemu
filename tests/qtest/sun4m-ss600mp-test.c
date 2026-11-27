/*
 * QTest: the SPARCserver 600MP's VMEbus interface registers and lebuffer
 *
 * SunOS 4.1.2's kernel sets up the 600MP's VMEbus interface at physical
 * 0xf.df01_0000 (control, AFSR, AFAR) through the MMU bypass ASI before
 * its banner. The control register keeps its four enable bits (31-28),
 * which the boot PROM writes and reads back; its implementation number,
 * the fault registers and the rest of the page read 0.
 * The I/O cache's tags (bits 31-20 of one per 32-byte line) and data,
 * 64 KB below, keep what the PROM writes.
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
 * In internal loopback the lance hands a frame back at the length it sent
 * it (no padding to 60 bytes), and takes a receive descriptor whatever
 * the reserved bits of its message count word hold, as the boot PROM's
 * loopback test wants.
 *
 * The 600MP's on-board SCSI DMA is the ESC gate array: device ID 4 in
 * bits 31-28 of its control register, a write keeps bits 0x00042b90, the
 * byte count register keeps 24 bits, an address write sets no
 * address-loaded bit, and an access other than a word fails and sets the
 * slave size error bit, which a read of the control register clears.
 * The SS-10's DMA2 reads ID 0xa and keeps more bits.
 *
 * The 600MP's ESP doesn't keep bit 5 of configuration register 2: the
 * boot PROM writes a walking one and all ones to it, each followed by a
 * write elsewhere, and wants the value back without that bit. SunOS's
 * esp driver tells the chips apart by bits 3-0 of that register and by
 * configuration register 3, which read back as before. The SS-10's ESP
 * keeps all eight bits.
 *
 * The ESP's registers are behind the ESC, which takes only byte accesses
 * there: a halfword, word or doubleword fails and sets the ESC's slave
 * size error bit, as for its own registers. The SS-10 maps the ESP
 * directly.
 *
 * The boot PROM's ESP DMA read test puts the ESP in chip test mode with
 * target mode forced and gives it Send Data with DMA, with the IOMMU
 * turned off: the ESC reads the bytes from physical memory, counts its
 * byte count down to zero and sets its transfer count zero bit; the ESP
 * puts the first byte on the bus and keeps the rest in its FIFO. The
 * SS-10's ESP takes the command as illegal.
 *
 * A SuperSPARC module with an MXCC answers in its MBus module space, 16 MB
 * at 0xf.f000_0000 + (module ID << 24): the boot PROM reads and writes
 * the MXCC control register of the module it runs on at 0xf.f8c0_0a04.
 * Each module has its own; a module without an MXCC and the SS-10 have
 * none there.
 *
 * The boot PROM's probe-scsi selects each target without ATN, so without
 * an IDENTIFY message, and asks each LUN with an INQUIRY that has the LUN
 * in its CDB: the target answers for that LUN, so a disk with only LUN 0
 * answers "no such LUN" for the others. The SS-10's ESP keeps the LUN of
 * the last IDENTIFY, as before.
 *
 * The boot PROM has an audio node (an AMD 79C30) at obio 0x500000, and
 * SunOS 4.1.2's audio driver writes its eight byte registers: they read 0
 * and ignore writes. The SS-10 has nothing there.
 *
 * With Sun's boot PROM (any firmware but OpenBIOS) a blank NVRAM gets the
 * PROM's configuration area: its checksum (the XOR of bytes 0x20-0x17ff
 * and 0xd2) right, diag-switch? and auto-boot? false, skip-vme-loopback?
 * true and the PROM's defaults, so it stops at "ok" instead of setting its
 * defaults with diag-switch? true and booting from the network. OpenBIOS,
 * the SS-20 with a Sun PROM and an NVRAM image that isn't blank keep
 * what they had.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define VME_REGS        0xfdf010000ULL
#define VME_CR_MASK     0xf0000000      /* I/O cache, slave, loopback, reset */
#define IOC_TAGS        0xfdf000000ULL  /* a tag per 32-byte line */
#define IOC_DATA        0xfdf008000ULL
#define IOC_TAG_MASK    0xfff00000
#define LEBUFFER        0xef0040000ULL
#define LEBUFFER_SIZE   0x20000
#define LE_RDP          0xef0060000ULL
#define LE_RAP          0xef0060002ULL
#define SS10_LE_RAP     0xef0c00002ULL
#define DMA_CSR         0xef0081000ULL
#define DMA_ADDR        0xef0081004ULL
#define DMA_COUNT       0xef0081008ULL
#define SS10_DMA_CSR    0xef0400000ULL
#define SS10_DMA_ADDR   0xef0400004ULL
#define SS10_DMA_COUNT  0xef0400008ULL
#define ESC_ID          0x40000000
#define ESC_CSR_MASK    0x00042b90
#define DMA_SLAVE_ERR   0x00000040
#define DMA_A_LOADED    0x04000000
#define ESP_REGS        0xef0080000ULL  /* behind the ESC, 4 bytes apart */
#define SS10_ESP_REGS   0xef0800000ULL
#define ESP_CFG1        0x8
#define ESP_CFG2        0xb
#define ESP_CFG3        0xc
#define ESP_CFG2_MASK   0xdf
#define ESP_TCLO        0x0
#define ESP_TCMID       0x1
#define ESP_FIFO        0x2
#define ESP_CMD         0x3
#define ESP_STAT        0x4
#define ESP_FLAGS       0x7
#define ESP_TEST        0xa
#define ESP_CFG1_CHTEST 0x08
#define ESP_TEST_TARGET 0x01
#define ESP_SNDDATA_DMA 0xa2
#define ESP_STAT_TC     0x10
#define ESP_STAT_INT    0x80
#define ESC_RESET       0x00000080
#define ESC_ENDVMA      0x00000200
#define ESC_TCZERO      0x00001000
#define ESP_WBUSID      0x4
#define ESP_RINTR       0x5
#define ESP_FLUSH       0x01
#define ESP_SELNATN     0x41
#define ESP_TI          0x10
#define ESP_ICCS        0x11
#define ESP_MSGACC      0x12
#define ESP_STAT_PHASE  0x07
#define ESP_STAT_DI     0x01
#define INQ_NO_LUN      0x7f            /* peripheral qualifier 3, type 0x1f */
/* module ID n's MBus space, and the MXCC's registers in it */
#define MXCC_MBUS(mid)  (0xff0000000ULL + ((uint64_t)(mid) << 24) + 0xc00000)
#define MXCC_CNTL       0xa04
#define MXCC_PORT       0xf04
#define MXCC_CE         0x04            /* E$ enable */
#define IOMMU_CTRL      0xfe0000000ULL
/* the system interrupt pending register of the slavio interrupt controller */
#define INTCTL_PENDING  0xff1410000ULL
#define IRQ_LE          (1u << 16)
#define NVRAM           0xff1200000ULL
#define CHRP_SYSTEM     0x70            /* OpenBIOS's first partition */
#define CFG_START       0x20            /* the PROM's checksummed bytes */
#define CFG_END         0x1800
#define CFG_SEED        0xd2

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

static void test_vme_ioc(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");
    uint32_t bit;

    g_assert_true(has_region(mtree, "0000000fdf000000-0000000fdf00ffff "
                             "(prio 0, i/o): sun-vme-ioc"));
    /* as the PROM does it: a walking one through a tag and a data word */
    for (bit = 1; bit; bit <<= 1) {
        qtest_writel(qts, IOC_TAGS, bit);
        g_assert_cmphex(qtest_readl(qts, IOC_TAGS), ==, bit & IOC_TAG_MASK);
        qtest_writel(qts, IOC_DATA, bit);
        g_assert_cmphex(qtest_readl(qts, IOC_DATA), ==, bit);
    }
    /* a tag per 32-byte line, a data word per word */
    qtest_writel(qts, IOC_TAGS, 0xa5a5a5a5);
    qtest_writel(qts, IOC_TAGS + 0x20, 0x5a5a5a5a);
    qtest_writel(qts, IOC_TAGS + 0x7fe0, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, IOC_TAGS), ==, 0xa5a00000);
    g_assert_cmphex(qtest_readl(qts, IOC_TAGS + 4), ==, 0xa5a00000);
    g_assert_cmphex(qtest_readl(qts, IOC_TAGS + 0x20), ==, 0x5a500000);
    g_assert_cmphex(qtest_readl(qts, IOC_TAGS + 0x7fe0), ==, IOC_TAG_MASK);
    qtest_writel(qts, IOC_DATA + 4, 0x5a5a5a5a);
    qtest_writel(qts, IOC_DATA + 0x7ffc, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, IOC_DATA), ==, 0x80000000);
    g_assert_cmphex(qtest_readl(qts, IOC_DATA + 4), ==, 0x5a5a5a5a);
    g_assert_cmphex(qtest_readl(qts, IOC_DATA + 0x7ffc), ==, 0x12345678);
    /* the VMEbus control register is still its own */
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

/*
 * As the boot PROM tests it (progress 0xc4): the lance in internal
 * loopback sends a 32-byte frame into a 40-byte receive buffer. The
 * receive descriptor's message count word holds what the PROM's memory
 * test left there; the Am7990 doesn't look at it, and writes the length
 * of the frame as sent plus its FCS, 36, without padding it.
 */
#define LB_INIT     0x0000      /* lance address 0x40000 */
#define LB_RMD      0x0020
#define LB_TMD      0x0030
#define LB_TXBUF    0x0100
#define LB_RXBUF    0x0200
#define LB_LEN      32
#define LB_RXLEN    40
#define MODE_LOOP   0x0004
#define MODE_INTL   0x0040
#define RMD1_OWN    0x8000
#define RMD1_ERR    0x4000
#define RMD1_STP    0x0200
#define RMD1_ENP    0x0100
#define CSR0_ERR    0x8000
#define CSR0_MISS   0x1000
#define CSR0_RINT   0x0400

static void test_lance_loopback(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    int i;

    for (i = 0; i < 0x400; i += 4) {
        qtest_writel(qts, LEBUFFER + i, 0xa5a5a5a5);
    }
    /* mode, station address, filter, one descriptor each */
    qtest_writew(qts, LEBUFFER + LB_INIT, MODE_INTL | MODE_LOOP);
    qtest_writew(qts, LEBUFFER + LB_INIT + 2, 0x0200);
    for (i = 4; i < 16; i += 2) {
        qtest_writew(qts, LEBUFFER + LB_INIT + i, 0);
    }
    qtest_writew(qts, LEBUFFER + LB_INIT + 16, LB_RMD);
    qtest_writew(qts, LEBUFFER + LB_INIT + 18, 0x0004);
    qtest_writew(qts, LEBUFFER + LB_INIT + 20, LB_TMD);
    qtest_writew(qts, LEBUFFER + LB_INIT + 22, 0x0004);
    /* the receive descriptor; its fourth word is left as it was */
    qtest_writew(qts, LEBUFFER + LB_RMD, LB_RXBUF);
    qtest_writew(qts, LEBUFFER + LB_RMD + 2, RMD1_OWN | 0x0004);
    qtest_writew(qts, LEBUFFER + LB_RMD + 4, 0xf000 | (-LB_RXLEN & 0x0fff));
    /* the transmit descriptor and a broadcast frame */
    qtest_writew(qts, LEBUFFER + LB_TMD, LB_TXBUF);
    qtest_writew(qts, LEBUFFER + LB_TMD + 2,
                 TMD1_OWN | TMD1_STP | TMD1_ENP | 0x0004);
    qtest_writew(qts, LEBUFFER + LB_TMD + 4, 0xf000 | (-LB_LEN & 0x0fff));
    qtest_writew(qts, LEBUFFER + LB_TMD + 6, 0);
    for (i = 0; i < LB_LEN; i++) {
        qtest_writeb(qts, LEBUFFER + LB_TXBUF + i, i < 6 ? 0xff : i);
    }

    csr_write(qts, 0, 0x0004);
    csr_write(qts, 1, 0x0000);
    csr_write(qts, 2, 0x0004);
    csr_write(qts, 3, 0x0001);
    csr_write(qts, 0, CSR0_INIT);
    g_assert_cmphex(csr_read(qts, 0) & CSR0_IDON, ==, CSR0_IDON);
    csr_write(qts, 0, CSR0_STRT);
    for (i = 0; i < 100 && (qtest_readw(qts, LEBUFFER + LB_RMD + 2) & RMD1_OWN);
         i++) {
        qtest_clock_step(qts, 1000000);
    }

    /* handed back without an error, the frame and its FCS, 36 bytes */
    g_assert_cmphex(qtest_readw(qts, LEBUFFER + LB_TMD + 2) & TMD1_OWN, ==, 0);
    g_assert_cmphex(csr_read(qts, 0) & (CSR0_ERR | CSR0_MISS | CSR0_RINT),
                    ==, CSR0_RINT);
    g_assert_cmphex(qtest_readw(qts, LEBUFFER + LB_RMD + 2), ==,
                    RMD1_STP | RMD1_ENP | 0x0004);
    g_assert_cmphex(qtest_readw(qts, LEBUFFER + LB_RMD + 6), ==, LB_LEN + 4);
    for (i = 0; i < LB_LEN; i++) {
        g_assert_cmphex(qtest_readb(qts, LEBUFFER + LB_RXBUF + i), ==,
                        i < 6 ? 0xff : i);
    }
    /* nothing written past the buffer */
    g_assert_cmphex(qtest_readl(qts, LEBUFFER + LB_RXBUF + LB_RXLEN), ==,
                    0xa5a5a5a5);
    qtest_quit(qts);
}

static void test_dma_csr(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    uint32_t bit;

    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID);
    /* as the PROM does it: a walking one, then all ones */
    for (bit = 1; bit; bit <<= 1) {
        qtest_writel(qts, DMA_CSR, bit);
        g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==,
                        ESC_ID | (bit & ESC_CSR_MASK));
    }
    qtest_writel(qts, DMA_CSR, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | ESC_CSR_MASK);
    /* SunOS's esp attach clears the reset and write bits */
    qtest_writel(qts, DMA_CSR, ESC_CSR_MASK & ~0x180);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==,
                    ESC_ID | (ESC_CSR_MASK & ~0x180));
    qtest_writel(qts, DMA_CSR, 0);
    qtest_quit(qts);
}

static void test_dma_count(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");

    /* the address keeps all 32 bits and sets no address-loaded bit */
    qtest_writel(qts, DMA_ADDR, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, DMA_ADDR), ==, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID);
    /* the byte count keeps 24 */
    qtest_writel(qts, DMA_COUNT, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, DMA_COUNT), ==, 0x00ffffff);
    qtest_writel(qts, DMA_COUNT, 0x01000000);
    g_assert_cmphex(qtest_readl(qts, DMA_COUNT), ==, 0);
    qtest_quit(qts);

    /* the SS-10's DMA2: all 32 bits, and the address-loaded bit */
    qts = qtest_init("-machine SS-10 -m 64");
    g_assert_cmphex(qtest_readl(qts, SS10_DMA_CSR), ==, 0xa0000000);
    qtest_writel(qts, SS10_DMA_CSR, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, SS10_DMA_CSR), ==, 0xa1fffff8);
    qtest_writel(qts, SS10_DMA_COUNT, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, SS10_DMA_COUNT), ==, 0xffffffff);
    qtest_writel(qts, SS10_DMA_ADDR, 0x1000);
    g_assert_cmphex(qtest_readl(qts, SS10_DMA_CSR) & DMA_A_LOADED, ==,
                    DMA_A_LOADED);
    qtest_quit(qts);
}

static void test_dma_size_error(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");

    /* a byte, a halfword, a doubleword: each sets the bit, a read clears */
    qtest_readb(qts, DMA_COUNT);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | DMA_SLAVE_ERR);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID);
    qtest_readw(qts, DMA_ADDR);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | DMA_SLAVE_ERR);
    qtest_readq(qts, DMA_CSR);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | DMA_SLAVE_ERR);
    /* stores too, and the store goes nowhere */
    qtest_writel(qts, DMA_COUNT, 0x1234);
    qtest_writeb(qts, DMA_COUNT, 0xff);
    g_assert_cmphex(qtest_readl(qts, DMA_COUNT), ==, 0x1234);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | DMA_SLAVE_ERR);
    /* a write of the control register keeps it; reads of others too */
    qtest_writew(qts, DMA_CSR, 0);
    qtest_writel(qts, DMA_CSR, 0x10);
    qtest_readl(qts, DMA_ADDR);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==,
                    ESC_ID | DMA_SLAVE_ERR | 0x10);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | 0x10);
    qtest_quit(qts);
}

static void test_esp_cfg2(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    uint32_t bit;

    /* as the PROM does it: a walking one, then all ones */
    for (bit = 1; bit <= 0x100; bit <<= 1) {
        uint8_t val = bit == 0x100 ? 0xff : bit;

        qtest_writeb(qts, ESP_REGS + ESP_CFG2 * 4, val);
        qtest_writel(qts, LEBUFFER, ~(uint32_t)val);
        g_assert_cmphex(qtest_readb(qts, ESP_REGS + ESP_CFG2 * 4), ==,
                        val & ESP_CFG2_MASK);
    }
    /* configuration register 1 keeps all eight */
    qtest_writeb(qts, ESP_REGS + ESP_CFG1 * 4, 0xff);
    g_assert_cmphex(qtest_readb(qts, ESP_REGS + ESP_CFG1 * 4), ==, 0xff);
    /* SunOS's esp attach: config 2 bits 3-0, then config 3 */
    qtest_writeb(qts, ESP_REGS + ESP_CFG2 * 4, 0);
    qtest_writeb(qts, ESP_REGS + ESP_CFG2 * 4, 0xa);
    g_assert_cmphex(qtest_readb(qts, ESP_REGS + ESP_CFG2 * 4) & 0xf, ==, 0xa);
    qtest_writeb(qts, ESP_REGS + ESP_CFG3 * 4, 0);
    qtest_writeb(qts, ESP_REGS + ESP_CFG3 * 4, 5);
    g_assert_cmphex(qtest_readb(qts, ESP_REGS + ESP_CFG3 * 4), ==, 5);
    qtest_quit(qts);

    /* the SS-10's ESP keeps bit 5 */
    qts = qtest_init("-machine SS-10 -m 64");
    qtest_writeb(qts, SS10_ESP_REGS + ESP_CFG2 * 4, 0xff);
    g_assert_cmphex(qtest_readb(qts, SS10_ESP_REGS + ESP_CFG2 * 4), ==, 0xff);
    qtest_quit(qts);
}

static void test_esp_size_error(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");

    g_assert_true(has_region(mtree,
                  "0000000ef0080000-0000000ef008003f (prio 0, i/o): esc-esp"));
    g_assert_null(strstr(mtree, "esp-regs"));
    /* bytes go to the ESP and leave the ESC alone */
    qtest_writeb(qts, ESP_REGS + ESP_CFG1 * 4, 0x47);
    g_assert_cmphex(qtest_readb(qts, ESP_REGS + ESP_CFG1 * 4), ==, 0x47);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID);
    /* as the PROM does it: halfword, word, doubleword loads */
    qtest_readw(qts, ESP_REGS + ESP_CFG1 * 4);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | DMA_SLAVE_ERR);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID);
    qtest_readl(qts, ESP_REGS + ESP_CFG2 * 4);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | DMA_SLAVE_ERR);
    qtest_readq(qts, ESP_REGS + ESP_CFG3 * 4);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | DMA_SLAVE_ERR);
    /* and stores, which go nowhere */
    qtest_writel(qts, ESP_REGS + ESP_CFG1 * 4, 0x12);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | DMA_SLAVE_ERR);
    qtest_writew(qts, ESP_REGS + ESP_CFG1 * 4, 0x12);
    qtest_writeq(qts, ESP_REGS + ESP_CFG1 * 4, 0x12);
    g_assert_cmphex(qtest_readb(qts, ESP_REGS + ESP_CFG1 * 4), ==, 0x47);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | DMA_SLAVE_ERR);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID);
    qtest_quit(qts);

    /* the SS-10 maps the ESP itself, and its DMA2 sets no such bit */
    qts = qtest_init("-machine SS-10 -m 64");
    g_free(mtree);
    mtree = qtest_hmp(qts, "info mtree");
    g_assert_nonnull(strstr(mtree, "esp-regs"));
    g_assert_null(strstr(mtree, "esc-esp"));
    qtest_writel(qts, SS10_ESP_REGS + ESP_CFG1 * 4, 0x12);
    g_assert_cmphex(qtest_readb(qts, SS10_ESP_REGS + ESP_CFG1 * 4), ==, 0x12);
    g_assert_cmphex(qtest_readl(qts, SS10_DMA_CSR) & DMA_SLAVE_ERR, ==, 0);
    qtest_quit(qts);
}

static void esp_writeb(QTestState *qts, uint64_t base, int reg, uint8_t val)
{
    qtest_writeb(qts, base + reg * 4, val);
}

static uint8_t esp_readb(QTestState *qts, uint64_t base, int reg)
{
    return qtest_readb(qts, base + reg * 4);
}

static void test_esp_dma_read(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    const uint32_t mem = 0x1003;        /* the PROM uses odd addresses too */
    uint32_t n, i;

    for (n = 1; n <= 16; n++) {
        /* as the PROM does it: bytes 1, 2, ... in physical memory */
        for (i = 0; i < 32; i++) {
            qtest_writeb(qts, mem + i, i + 1);
        }
        qtest_writel(qts, IOMMU_CTRL, 0);
        qtest_writel(qts, DMA_CSR, ESC_RESET);
        qtest_writel(qts, DMA_CSR, 0);
        esp_writeb(qts, ESP_REGS, ESP_CMD, 0);
        esp_writeb(qts, ESP_REGS, ESP_CFG1, ESP_CFG1_CHTEST);
        esp_writeb(qts, ESP_REGS, ESP_TEST, ESP_TEST_TARGET);
        esp_writeb(qts, ESP_REGS, ESP_TCLO, n);
        esp_writeb(qts, ESP_REGS, ESP_TCMID, 0);
        qtest_writel(qts, DMA_COUNT, n);
        qtest_writel(qts, DMA_ADDR, mem);
        g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID);
        esp_writeb(qts, ESP_REGS, ESP_CMD, ESP_SNDDATA_DMA);
        qtest_writel(qts, DMA_CSR, ESC_ENDVMA);

        /* the ESC's count ran out; the ESP's too, with no interrupt */
        g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==,
                        ESC_ID | ESC_TCZERO | ESC_ENDVMA);
        g_assert_cmphex(qtest_readl(qts, DMA_COUNT), ==, 0);
        g_assert_cmphex(qtest_readl(qts, DMA_ADDR), ==, mem + n);
        g_assert_cmphex(esp_readb(qts, ESP_REGS, ESP_STAT) &
                        (ESP_STAT_TC | ESP_STAT_INT), ==, ESP_STAT_TC);
        /* the first byte is on the bus, the FIFO has the others */
        g_assert_cmpuint(esp_readb(qts, ESP_REGS, ESP_FLAGS) & 0x1f, ==, n - 1);
        for (i = 2; i <= n; i++) {
            g_assert_cmphex(esp_readb(qts, ESP_REGS, ESP_FIFO), ==, i);
        }
        /* a write of the count clears the bit */
        qtest_writel(qts, DMA_COUNT, 1);
        g_assert_cmphex(qtest_readl(qts, DMA_CSR), ==, ESC_ID | ESC_ENDVMA);
    }
    /* so does a reset; and the FIFO is empty again */
    qtest_writel(qts, DMA_COUNT, 0);
    qtest_writel(qts, DMA_CSR, ESC_ENDVMA);
    esp_writeb(qts, ESP_REGS, ESP_CFG1, ESP_CFG1_CHTEST);
    esp_writeb(qts, ESP_REGS, ESP_TEST, ESP_TEST_TARGET);
    esp_writeb(qts, ESP_REGS, ESP_TCLO, 4);
    qtest_writel(qts, DMA_COUNT, 4);
    qtest_writel(qts, DMA_ADDR, mem);
    esp_writeb(qts, ESP_REGS, ESP_CMD, ESP_SNDDATA_DMA);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR) & ESC_TCZERO, ==, ESC_TCZERO);
    qtest_writel(qts, DMA_CSR, ESC_RESET);
    g_assert_cmphex(qtest_readl(qts, DMA_CSR) & ESC_TCZERO, ==, 0);
    g_assert_cmpuint(esp_readb(qts, ESP_REGS, ESP_FLAGS) & 0x1f, ==, 0);
    /* without chip test mode the command is illegal, as before */
    qtest_writel(qts, DMA_CSR, 0);
    esp_writeb(qts, ESP_REGS, ESP_TEST, ESP_TEST_TARGET);
    esp_writeb(qts, ESP_REGS, ESP_TCLO, 4);
    qtest_writel(qts, DMA_COUNT, 4);
    qtest_writel(qts, DMA_CSR, ESC_ENDVMA);
    esp_writeb(qts, ESP_REGS, ESP_CMD, ESP_SNDDATA_DMA);
    g_assert_cmphex(esp_readb(qts, ESP_REGS, ESP_STAT) & ESP_STAT_INT, ==,
                    ESP_STAT_INT);
    g_assert_cmpuint(qtest_readl(qts, DMA_COUNT), ==, 4);
    g_assert_cmpuint(esp_readb(qts, ESP_REGS, ESP_FLAGS) & 0x1f, ==, 0);
    qtest_quit(qts);

    /* the SS-10's ESP takes it as an illegal command and moves nothing */
    qts = qtest_init("-machine SS-10 -m 64");
    for (i = 0; i < 32; i++) {
        qtest_writeb(qts, mem + i, i + 1);
    }
    qtest_writel(qts, SS10_DMA_CSR, ESC_RESET);
    qtest_writel(qts, SS10_DMA_CSR, 0);
    esp_writeb(qts, SS10_ESP_REGS, ESP_CFG1, ESP_CFG1_CHTEST);
    esp_writeb(qts, SS10_ESP_REGS, ESP_TEST, ESP_TEST_TARGET);
    esp_writeb(qts, SS10_ESP_REGS, ESP_TCLO, 4);
    qtest_writel(qts, SS10_DMA_COUNT, 4);
    qtest_writel(qts, SS10_DMA_ADDR, mem);
    esp_writeb(qts, SS10_ESP_REGS, ESP_CMD, ESP_SNDDATA_DMA);
    qtest_writel(qts, SS10_DMA_CSR, ESC_ENDVMA);
    g_assert_cmphex(esp_readb(qts, SS10_ESP_REGS, ESP_STAT) & ESP_STAT_INT, ==,
                    ESP_STAT_INT);
    g_assert_cmpuint(esp_readb(qts, SS10_ESP_REGS, ESP_FLAGS) & 0x1f, ==, 0);
    g_assert_cmphex(qtest_readl(qts, SS10_DMA_CSR) & ESC_TCZERO, ==, 0);
    g_assert_cmphex(qtest_readl(qts, SS10_DMA_COUNT), ==, 4);
    g_assert_cmphex(qtest_readl(qts, SS10_DMA_ADDR), ==, mem);
    qtest_quit(qts);
}

static void test_mxcc_mbus(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64 -smp 2");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");
    uint32_t cntl8, cntl9;

    g_assert_true(has_region(mtree, "0000000ff8c00000-0000000ff8c00fff "
                             "(prio 0, i/o): mxcc-mbus"));
    g_assert_true(has_region(mtree, "0000000ff9c00000-0000000ff9c00fff "
                             "(prio 0, i/o): mxcc-mbus"));
    /* each module's port address register has its module ID */
    g_assert_cmphex(qtest_readl(qts, MXCC_MBUS(8) + MXCC_PORT) >> 24 & 0xf,
                    ==, 8);
    g_assert_cmphex(qtest_readl(qts, MXCC_MBUS(9) + MXCC_PORT) >> 24 & 0xf,
                    ==, 9);
    /* as the PROM does it: read the control register, set E$ enable */
    cntl8 = qtest_readl(qts, MXCC_MBUS(8) + MXCC_CNTL);
    cntl9 = qtest_readl(qts, MXCC_MBUS(9) + MXCC_CNTL);
    qtest_writel(qts, MXCC_MBUS(8) + MXCC_CNTL, cntl8 | MXCC_CE);
    g_assert_cmphex(qtest_readl(qts, MXCC_MBUS(8) + MXCC_CNTL), ==,
                    cntl8 | MXCC_CE);
    /* the low word of the doubleword at 0xa00, as through ASI 2 */
    g_assert_cmphex(qtest_readq(qts, MXCC_MBUS(8) + MXCC_CNTL - 4) &
                    0xffffffff, ==, cntl8 | MXCC_CE);
    /* module 9 has its own */
    g_assert_cmphex(qtest_readl(qts, MXCC_MBUS(9) + MXCC_CNTL), ==, cntl9);
    qtest_quit(qts);

    /* a SuperSPARC without an MXCC answers nothing there */
    qts = qtest_init("-machine SS-600MP -m 64 -cpu TI-SuperSparc-50");
    g_free(mtree);
    mtree = qtest_hmp(qts, "info mtree");
    g_assert_null(strstr(mtree, "mxcc-mbus"));
    qtest_quit(qts);

    /* nor does the SS-10's */
    qts = qtest_init("-machine SS-10 -m 64");
    g_free(mtree);
    mtree = qtest_hmp(qts, "info mtree");
    g_assert_null(strstr(mtree, "mxcc-mbus"));
    qtest_quit(qts);
}

/*
 * As probe-scsi asks: select the target without ATN, so without an
 * IDENTIFY message, with an INQUIRY for that LUN in the FIFO, by
 * programmed I/O; return the first byte of the answer
 */
static uint8_t inquiry_without_atn(QTestState *qts, uint64_t base,
                                   int target, int lun)
{
    const uint8_t cdb[6] = { 0x12, lun << 5, 0, 0, 5, 0 };
    uint8_t type;
    int i;

    esp_writeb(qts, base, ESP_CMD, ESP_FLUSH);
    for (i = 0; i < ARRAY_SIZE(cdb); i++) {
        esp_writeb(qts, base, ESP_FIFO, cdb[i]);
    }
    esp_writeb(qts, base, ESP_WBUSID, target);
    esp_writeb(qts, base, ESP_CMD, ESP_SELNATN);
    g_assert_cmphex(esp_readb(qts, base, ESP_STAT) & ESP_STAT_PHASE, ==,
                    ESP_STAT_DI);
    esp_readb(qts, base, ESP_RINTR);
    /* a byte at a time without DMA */
    esp_writeb(qts, base, ESP_CMD, ESP_TI);
    esp_readb(qts, base, ESP_RINTR);
    g_assert_cmpuint(esp_readb(qts, base, ESP_FLAGS) & 0x1f, ==, 1);
    type = esp_readb(qts, base, ESP_FIFO);
    for (i = 1; i < 5; i++) {
        g_assert_cmphex(esp_readb(qts, base, ESP_STAT) & ESP_STAT_PHASE, ==,
                        ESP_STAT_DI);
        esp_writeb(qts, base, ESP_CMD, ESP_TI);
        esp_readb(qts, base, ESP_RINTR);
        esp_readb(qts, base, ESP_FIFO);
    }
    /* status and COMMAND COMPLETE, then bus free */
    esp_writeb(qts, base, ESP_CMD, ESP_ICCS);
    esp_readb(qts, base, ESP_RINTR);
    g_assert_cmphex(esp_readb(qts, base, ESP_FIFO), ==, 0);    /* GOOD */
    g_assert_cmphex(esp_readb(qts, base, ESP_FIFO), ==, 0);
    esp_writeb(qts, base, ESP_CMD, ESP_MSGACC);
    esp_readb(qts, base, ESP_RINTR);
    return type;
}

static void test_esp_cdb_lun(void)
{
    const char *disk = "-nodefaults -m 64 "
                       "-drive if=scsi,unit=3,format=raw,file=null-co://";
    QTestState *qts = qtest_initf("-machine SS-600MP %s", disk);
    int lun;

    /* LUN 0 is the disk (direct access), LUNs 1-7 aren't there */
    g_assert_cmphex(inquiry_without_atn(qts, ESP_REGS, 3, 0), ==, 0);
    for (lun = 1; lun < 8; lun++) {
        g_assert_cmphex(inquiry_without_atn(qts, ESP_REGS, 3, lun), ==,
                        INQ_NO_LUN);
    }
    g_assert_cmphex(inquiry_without_atn(qts, ESP_REGS, 3, 0), ==, 0);
    qtest_quit(qts);

    /* the SS-10's ESP keeps LUN 0, the LUN of no IDENTIFY, as before */
    qts = qtest_initf("-machine SS-10 %s", disk);
    g_assert_cmphex(inquiry_without_atn(qts, SS10_ESP_REGS, 3, 1), ==, 0);
    qtest_quit(qts);
}

static void test_audio_regs(void)
{
    QTestState *qts = qtest_init("-machine SS-600MP -m 64");
    g_autofree char *mtree = qtest_hmp(qts, "info mtree");

    g_assert_true(has_region(mtree, "0000000ff1500000-0000000ff1500007 "
                             "(prio -1000, i/o): sun-audio"));
    /* the driver's first writes: an indirect register and its data */
    qtest_writeb(qts, 0xff1500000ULL, 0x21);
    qtest_writeb(qts, 0xff1500001ULL, 0x05);
    g_assert_cmphex(qtest_readb(qts, 0xff1500000ULL), ==, 0);
    qtest_quit(qts);

    qts = qtest_init("-machine SS-10 -m 64");
    g_free(mtree);
    mtree = qtest_hmp(qts, "info mtree");
    g_assert_null(strstr(mtree, "sun-audio"));
    qtest_quit(qts);
}

/* a firmware image that isn't OpenBIOS (nothing runs under qtest) */
static char *fake_prom(void)
{
    char *path;
    int fd = g_file_open_tmp("sun-prom-XXXXXX.bin", &path, NULL);
    uint8_t zeros[256] = { 0 };

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, zeros, sizeof(zeros)), ==, sizeof(zeros));
    close(fd);
    return path;
}

static void test_prom_nvram(void)
{
    g_autofree char *prom = fake_prom();
    g_autofree char *image = NULL;
    uint8_t cfg[CFG_END], sum = CFG_SEED, fill[8192];
    QTestState *qts;
    int i, fd;

    qts = qtest_initf("-machine SS-600MP -m 64 -bios %s", prom);
    qtest_memread(qts, NVRAM, cfg, sizeof(cfg));
    for (i = CFG_START; i < CFG_END; i++) {
        sum ^= cfg[i];
    }
    g_assert_cmphex(cfg[0], ==, sum);
    g_assert_cmphex(cfg[1], ==, 0x00);          /* diag-switch? false */
    g_assert_cmphex(cfg[4], ==, 0xff);          /* skip-vme-loopback? */
    g_assert_cmphex(cfg[0x5a8], ==, 0x00);      /* auto-boot? false */
    g_assert_cmpmem(&cfg[0x5a9], 7, "\x05" "f0123", 7); /* sbus-probe-list */
    g_assert_cmphex(cfg[0x5b3], ==, 7);         /* scsi-initiator-id */
    g_assert_cmpmem(&cfg[0x5bc], 14, "\x0c" "9600,8,n,1,-", 14); /* ttya */
    g_assert_cmpmem(&cfg[0x78b], 8, "\x06" "screen", 8); /* output-device */
    /* the IDPROM as before: format 1, the 600MP's machine type */
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x1fd8), ==, 0x01);
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x1fd9), ==, 0x71);
    qtest_quit(qts);

    /* OpenBIOS on the SS-600MP, and the SS-20 with a Sun PROM: OpenBIOS's */
    qts = qtest_init("-machine SS-600MP -m 64");
    g_assert_cmphex(qtest_readb(qts, NVRAM), ==, CHRP_SYSTEM);
    qtest_quit(qts);
    qts = qtest_initf("-machine SS-20 -m 64 -bios %s", prom);
    g_assert_cmphex(qtest_readb(qts, NVRAM), ==, CHRP_SYSTEM);
    qtest_quit(qts);

    /* an image the PROM has written is left alone, the IDPROM aside */
    fd = g_file_open_tmp("sun4m-nvram-XXXXXX.img", &image, NULL);
    g_assert_cmpint(fd, >=, 0);
    memset(fill, 0x5a, sizeof(fill));
    g_assert_cmpint(write(fd, fill, sizeof(fill)), ==, sizeof(fill));
    close(fd);
    qts = qtest_initf("-machine SS-600MP -m 64 -bios %s "
                      "-drive if=none,id=nvram0,format=raw,file=%s "
                      "-global sysbus-m48t08.drive=nvram0", prom, image);
    g_assert_cmphex(qtest_readb(qts, NVRAM), ==, 0x5a);
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x5a8), ==, 0x5a);
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x1fd9), ==, 0x71);
    qtest_quit(qts);

    unlink(image);
    unlink(prom);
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
    qtest_add_func("sun4m-ss600mp/vme-ioc", test_vme_ioc);
    qtest_add_func("sun4m-ss600mp/lebuffer-memory", test_lebuffer_memory);
    qtest_add_func("sun4m-ss600mp/lance-in-lebuffer", test_lance_in_lebuffer);
    qtest_add_func("sun4m-ss600mp/lance-rap", test_lance_rap);
    qtest_add_func("sun4m-ss600mp/lance-loopback", test_lance_loopback);
    qtest_add_func("sun4m-ss600mp/dma-csr", test_dma_csr);
    qtest_add_func("sun4m-ss600mp/dma-count", test_dma_count);
    qtest_add_func("sun4m-ss600mp/dma-size-error", test_dma_size_error);
    qtest_add_func("sun4m-ss600mp/esp-cfg2", test_esp_cfg2);
    qtest_add_func("sun4m-ss600mp/esp-size-error", test_esp_size_error);
    qtest_add_func("sun4m-ss600mp/esp-dma-read", test_esp_dma_read);
    qtest_add_func("sun4m-ss600mp/mxcc-mbus", test_mxcc_mbus);
    qtest_add_func("sun4m-ss600mp/esp-cdb-lun", test_esp_cdb_lun);
    qtest_add_func("sun4m-ss600mp/audio-regs", test_audio_regs);
    qtest_add_func("sun4m-ss600mp/prom-nvram", test_prom_nvram);
    qtest_add_func("sun4m-ss600mp/ss10-unchanged", test_ss10_unchanged);

    return g_test_run();
}
