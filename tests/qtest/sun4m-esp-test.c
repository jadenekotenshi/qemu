/*
 * QTest: a CDB sent byte by byte after a message out phase on sun4m's ESP
 *
 * Linux 2.6's esp driver negotiates synchronous transfers: it selects
 * the target with Select with ATN and Stop (IDENTIFY only), sends an
 * extended SDTR message in the message out phase, and then puts the
 * CDB on the bus one byte at a time, a Transfer Information command
 * for each byte. The command must reach the target only when the whole
 * CDB is in, however many message bytes came before it.
 *
 * The ESP counted the IDENTIFY and message bytes as part of the CDB, so
 * here the first CDB byte alone made a "complete" 6-byte command: the
 * target got one byte, answered CHECK CONDITION (ILLEGAL REQUEST), and
 * Linux reset the bus and took the disk and CD-ROM offline.
 *
 * Nothing runs on the CPU: the test drives the ESP's registers itself,
 * without DMA, as the guest's driver does.
 *
 * With sysbus-esp's irq-latency-us the ESP's interrupt (STAT_INT and the
 * line) comes that long after the event: NeXTSTEP 3.3 and OPENSTEP 4.2
 * deadlock when a command ends in the instruction that started it, and
 * want 250 us. It is off by default. The irq-latency cases check that the
 * interrupt comes at once by default, and with 250 us that neither shows
 * until then, both do after it, the interrupt register has its bits at
 * once, and reading it or a reset before then cancels the interrupt. They
 * see the line in the ESP DMA's CSR, whose DMA_INTR bit follows it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

/* SPARCstation 5: the ESP's registers are 4 bytes apart */
#define ESP_BASE        0x78800000ULL
#define ESP_REG(r)      (ESP_BASE + (r) * 4)

/* The ESP DMA's CSR: DMA_INTR follows the ESP's interrupt line */
#define ESPDMA_CSR      0x78400000ULL
#define DMA_INTR        0x01

/* The latency the tests set, as NeXTSTEP needs it */
#define IRQ_LATENCY_ON  "-global sysbus-esp.irq-latency-us=250"
#define IRQ_LATENCY_NS  250000

#define ESP_FIFO        0x2
#define ESP_CMD         0x3
#define ESP_RSTAT       0x4
#define ESP_WBUSID      0x4
#define ESP_RINTR       0x5
#define ESP_RFLAGS      0x7

#define CMD_RESET       0x02
#define CMD_TI          0x10
#define CMD_ICCS        0x11
#define CMD_MSGACC      0x12
#define CMD_SELATNS     0x43

#define STAT_PHASE      0x07
#define STAT_CD         0x02
#define STAT_ST         0x03
#define STAT_MO         0x06
#define STAT_GE         0x40
#define STAT_INT        0x80

#define INTR_FC         0x08
#define INTR_BS         0x10
#define INTR_DC         0x20

static uint8_t esp_readb(QTestState *qts, int reg)
{
    return qtest_readb(qts, ESP_REG(reg));
}

static void esp_writeb(QTestState *qts, int reg, uint8_t val)
{
    qtest_writeb(qts, ESP_REG(reg), val);
}

/* The bus phase after a command, with no gross error */
static uint8_t esp_phase(QTestState *qts)
{
    uint8_t stat = esp_readb(qts, ESP_RSTAT);

    g_assert_cmphex(stat & STAT_GE, ==, 0);
    return stat & STAT_PHASE;
}

/*
 * Select target 0 with ATN and Stop, send an SDTR message, then TEST UNIT
 * READY one byte at a time; return the status byte
 */
static uint8_t tur_after_sdtr(QTestState *qts)
{
    /* SDTR: 100 ns, offset 15 */
    static const uint8_t sdtr[] = { 0x01, 0x03, 0x01, 0x19, 0x0f };
    static const uint8_t cdb[6] = { 0x00 };     /* TEST UNIT READY */
    uint8_t intr, status;
    int i;

    /* IDENTIFY (disconnects allowed, LUN 0), and stop in message out */
    esp_writeb(qts, ESP_FIFO, 0xc0);
    esp_writeb(qts, ESP_WBUSID, 0);
    esp_writeb(qts, ESP_CMD, CMD_SELATNS);
    g_assert_cmphex(esp_phase(qts), ==, STAT_MO);
    intr = esp_readb(qts, ESP_RINTR);
    g_assert_cmphex(intr & (INTR_BS | INTR_FC), ==, INTR_BS | INTR_FC);

    /* The SDTR message: the target goes on to the command phase */
    for (i = 0; i < ARRAY_SIZE(sdtr); i++) {
        esp_writeb(qts, ESP_FIFO, sdtr[i]);
    }
    esp_writeb(qts, ESP_CMD, CMD_TI);
    g_assert_cmphex(esp_phase(qts), ==, STAT_CD);
    intr = esp_readb(qts, ESP_RINTR);
    g_assert_cmphex(intr & INTR_BS, ==, INTR_BS);

    /* The CDB, one byte per Transfer Information */
    for (i = 0; i < ARRAY_SIZE(cdb); i++) {
        esp_writeb(qts, ESP_FIFO, cdb[i]);
        esp_writeb(qts, ESP_CMD, CMD_TI);
        if (i < ARRAY_SIZE(cdb) - 1) {
            /* Not the whole CDB yet: the target waits for more */
            g_assert_cmphex(esp_phase(qts), ==, STAT_CD);
        }
        esp_readb(qts, ESP_RINTR);
    }

    /* The whole CDB: the target ran it and has its status */
    g_assert_cmphex(esp_phase(qts), ==, STAT_ST);
    esp_writeb(qts, ESP_CMD, CMD_ICCS);
    intr = esp_readb(qts, ESP_RINTR);
    g_assert_cmphex(intr & INTR_FC, ==, INTR_FC);
    g_assert_cmpuint(esp_readb(qts, ESP_RFLAGS) & 0x1f, ==, 2);
    status = esp_readb(qts, ESP_FIFO);
    g_assert_cmphex(esp_readb(qts, ESP_FIFO), ==, 0x00);   /* COMMAND COMPLETE */

    /* Accept the message: the target goes to bus free */
    esp_writeb(qts, ESP_CMD, CMD_MSGACC);
    intr = esp_readb(qts, ESP_RINTR);
    g_assert_cmphex(intr & INTR_DC, ==, INTR_DC);

    return status;
}

/* The ESP's interrupt line, as the ESP DMA sees it */
static bool esp_irq_line(QTestState *qts)
{
    return qtest_readl(qts, ESPDMA_CSR) & DMA_INTR;
}

static QTestState *esp_irq_init(const char *extra)
{
    return qtest_initf("-machine SS-5 -nodefaults "
                       "-drive if=scsi,index=0,format=raw,file=null-co:// %s",
                       extra);
}

/* STAT_INT in the status register */
static uint8_t esp_stat_int(QTestState *qts)
{
    return esp_readb(qts, ESP_RSTAT) & STAT_INT;
}

/*
 * Select target 0 with ATN and Stop: the ESP finishes the selection in the
 * register write and goes to the message out phase at once
 */
static void esp_select(QTestState *qts)
{
    esp_writeb(qts, ESP_FIFO, 0xc0);
    esp_writeb(qts, ESP_WBUSID, 0);
    esp_writeb(qts, ESP_CMD, CMD_SELATNS);
    g_assert_cmphex(esp_readb(qts, ESP_RSTAT) & STAT_PHASE, ==, STAT_MO);
}

static void test_irq_latency(void)
{
    QTestState *qts = esp_irq_init(IRQ_LATENCY_ON);
    uint8_t intr;

    esp_select(qts);

    /* Neither in the same instruction, nor 1 ns before the latency is up */
    g_assert_cmphex(esp_stat_int(qts), ==, 0);
    g_assert_false(esp_irq_line(qts));
    qtest_clock_step(qts, IRQ_LATENCY_NS - 1);
    g_assert_cmphex(esp_stat_int(qts), ==, 0);
    g_assert_false(esp_irq_line(qts));

    /* Then STAT_INT and the line together */
    qtest_clock_step(qts, 1);
    g_assert_cmphex(esp_stat_int(qts), ==, STAT_INT);
    g_assert_true(esp_irq_line(qts));

    /* Reading the interrupt register lowers it, as before */
    intr = esp_readb(qts, ESP_RINTR);
    g_assert_cmphex(intr & (INTR_BS | INTR_FC), ==, INTR_BS | INTR_FC);
    g_assert_false(esp_irq_line(qts));
    g_assert_cmphex(esp_stat_int(qts), ==, 0);

    qtest_quit(qts);
}

static void test_irq_latency_cancel_lower(void)
{
    QTestState *qts = esp_irq_init(IRQ_LATENCY_ON);
    uint8_t intr;

    esp_select(qts);
    qtest_clock_step(qts, IRQ_LATENCY_NS / 2);

    /*
     * A driver that polls the interrupt register (OpenBIOS) has its bits at
     * once, and takes the interrupt with them
     */
    intr = esp_readb(qts, ESP_RINTR);
    g_assert_cmphex(intr & (INTR_BS | INTR_FC), ==, INTR_BS | INTR_FC);
    qtest_clock_step(qts, IRQ_LATENCY_NS * 2);
    g_assert_cmphex(esp_stat_int(qts), ==, 0);
    g_assert_false(esp_irq_line(qts));

    qtest_quit(qts);
}

static void test_irq_latency_cancel_reset(void)
{
    QTestState *qts = esp_irq_init(IRQ_LATENCY_ON);

    /* The chip's own reset command */
    esp_select(qts);
    esp_writeb(qts, ESP_CMD, CMD_RESET);
    qtest_clock_step(qts, IRQ_LATENCY_NS * 2);
    g_assert_false(esp_irq_line(qts));
    g_assert_cmphex(esp_stat_int(qts), ==, 0);

    /* A system reset */
    esp_select(qts);
    qtest_system_reset(qts);
    qtest_clock_step(qts, IRQ_LATENCY_NS * 2);
    g_assert_false(esp_irq_line(qts));
    g_assert_cmphex(esp_stat_int(qts), ==, 0);

    qtest_quit(qts);
}

static void test_irq_latency_default_off(void)
{
    QTestState *qts = esp_irq_init("");

    /* By default the interrupt comes in the same instruction, as before */
    esp_select(qts);
    g_assert_cmphex(esp_stat_int(qts), ==, STAT_INT);
    g_assert_true(esp_irq_line(qts));
    esp_readb(qts, ESP_RINTR);
    g_assert_false(esp_irq_line(qts));

    qtest_quit(qts);
}

static void test_cdb_after_sdtr(void)
{
    QTestState *qts = qtest_init("-machine SS-5 -nodefaults "
                                 "-drive if=scsi,index=0,format=raw,"
                                 "file=null-co://");

    /*
     * The first command after the reset gets CHECK CONDITION with the
     * unit attention; the second one GOOD. A CDB cut short would get
     * CHECK CONDITION (ILLEGAL REQUEST) every time.
     */
    g_assert_cmphex(tur_after_sdtr(qts), ==, 0x02);
    g_assert_cmphex(tur_after_sdtr(qts), ==, 0x00);

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4m-esp/cdb-after-sdtr", test_cdb_after_sdtr);
    qtest_add_func("sun4m-esp/irq-latency", test_irq_latency);
    qtest_add_func("sun4m-esp/irq-latency-cancel-lower",
                   test_irq_latency_cancel_lower);
    qtest_add_func("sun4m-esp/irq-latency-cancel-reset",
                   test_irq_latency_cancel_reset);
    qtest_add_func("sun4m-esp/irq-latency-default-off",
                   test_irq_latency_default_off);

    return g_test_run();
}
