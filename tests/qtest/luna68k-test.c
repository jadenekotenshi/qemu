/*
 * QTest: the boards of the OMRON LUNA-68K, without their ROMs and with the
 * test in the place of the 68030
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define CMC_SHARED_RAM  0x20200000ULL
#define CMC_REQUEST     0x30000810ULL
#define BOARD_ID        0x30000ba0ULL
#define SHARED_RAM      0x20280000ULL
#define ROM_ETHERNET    0x4001ffd8ULL
#define LEDS            0x78000000ULL
#define LED_RUN_OFF     0x01000000

/* HD63450 number 0, channel 2 */
#define DMA             0x30000980ULL
#define DMA_CSR         (DMA + 0x00)
#define DMA_OCR         (DMA + 0x05)
#define DMA_SCR         (DMA + 0x06)
#define DMA_CCR         (DMA + 0x07)
#define DMA_MTC         (DMA + 0x0a)
#define DMA_MAR         (DMA + 0x0c)
#define DMA_DIRECTION   0x30000b80ULL
#define CSR_COC         0x80
#define OCR_TO_MEMORY   0x80
#define OCR_EXTERNAL    0x02
#define SCR_UP          0x04
#define CCR_START       0x80
#define TO_MEMORY       0x0008

/* MB89352, in the odd bytes */
#define SPC(n)          (0x30000d01ULL + 2 * (n))
#define SPC_BDID        SPC(0)
#define SPC_SCTL        SPC(1)
#define SPC_SCMD        SPC(2)
#define SPC_INTS        SPC(4)
#define SPC_PSNS        SPC(5)
#define SPC_SSTS        SPC(6)
#define SPC_PCTL        SPC(8)
#define SPC_DREG        SPC(10)
#define SPC_TEMP        SPC(11)
#define SPC_TC(n)       SPC(12 + (n))
#define CMD_SELECT      0x20
#define CMD_TRANSFER    0x80
#define CMD_RESET_ACK   0xc0
#define SCMD_PROGRAM    0x04
#define INTS_TIMEOUT    0x04
#define INTS_SERVICE    0x08
#define INTS_COMPLETE   0x10
#define INTS_DISCONNECTED 0x20
#define SSTS_EMPTY      0x01
#define PSNS_REQ        0x80
#define PHASE_DATA_IN   1
#define PHASE_COMMAND   2
#define PHASE_STATUS    3
#define PHASE_MESSAGE_IN 7
#define CHECK_CONDITION 2
#define OWN_ID          7
#define DISK_ID         6

#define FRAME_BUFFER    0xe0000000ULL
#define GPU_COMMAND     0xe1e00000ULL
#define GPU_SHARED_RAM  0xe1f00000ULL
#define WRITE_PLANES    0x01020000

#define BUFFER          0x10000

/* A register of 32 bits answers to each size, at each address */
static void test_registers(void)
{
    QTestState *qts = qtest_init("-machine luna68k");

    g_assert_cmphex(qtest_readl(qts, BOARD_ID), ==, 0x400000);
    g_assert_cmphex(qtest_readw(qts, BOARD_ID), ==, 0x40);
    g_assert_cmphex(qtest_readw(qts, BOARD_ID + 2), ==, 0);
    g_assert_cmphex(qtest_readb(qts, BOARD_ID + 1), ==, 0x40);

    qtest_writel(qts, SHARED_RAM + 0x1000, 0x12345678);
    g_assert_cmphex(qtest_readw(qts, SHARED_RAM + 0x1002), ==, 0x5678);
    qtest_writel(qts, GPU_SHARED_RAM + 0x1000, 0x9abcdef0);
    g_assert_cmphex(qtest_readb(qts, GPU_SHARED_RAM + 0x1001), ==, 0xbc);
    qtest_quit(qts);
}

/* The RAM that the Ethernet board shares, and the address in the boot ROM */
static void test_ethernet(void)
{
    QTestState *qts = qtest_init("-machine luna68k "
                                 "-nic user,model=lance,"
                                 "mac=02:00:01:68:ab:cd");
    char text[7] = "", digits[13] = "";
    uint16_t sum = 0;

    qtest_writel(qts, CMC_SHARED_RAM + 0x3fffc, 0x12345678);
    g_assert_cmphex(qtest_readw(qts, CMC_SHARED_RAM + 0x3fffe), ==, 0x5678);
    g_assert_cmphex(qtest_readb(qts, CMC_SHARED_RAM + 0x3fffd), ==, 0x34);
    qtest_writew(qts, CMC_SHARED_RAM, 0x4001);
    qtest_writew(qts, CMC_REQUEST, 1);
    g_assert_cmphex(qtest_readw(qts, CMC_SHARED_RAM), ==, 0x4001);

    qtest_memread(qts, ROM_ETHERNET, text, 6);
    g_assert_cmpstr(text, ==, "ENADDR");
    qtest_memread(qts, ROM_ETHERNET + 8, digits, 12);
    g_assert_cmpstr(digits, ==, "02000168ABCD");
    for (int i = 0; i < 26; i += 2) {
        sum ^= qtest_readw(qts, ROM_ETHERNET + i);
    }
    g_assert_cmphex(sum, ==, 0);
    qtest_quit(qts);
}

static void test_frame_buffer(void)
{
    QTestState *qts = qtest_init("-machine luna68k");

    qtest_writel(qts, GPU_COMMAND, WRITE_PLANES | 0xff);
    qtest_writel(qts, FRAME_BUFFER + 2048, 0x01020304);
    g_assert_cmphex(qtest_readb(qts, FRAME_BUFFER + 2048 + 2), ==, 3);
    g_assert_cmphex(qtest_readl(qts, FRAME_BUFFER), ==, 0);
    qtest_writel(qts, GPU_COMMAND, WRITE_PLANES | 0x0f);
    qtest_writeb(qts, FRAME_BUFFER + 2048, 0xfe);
    g_assert_cmphex(qtest_readl(qts, FRAME_BUFFER + 2048), ==, 0x0e020304);
    qtest_quit(qts);
}

static void spc_count(QTestState *qts, uint32_t count)
{
    for (int i = 0; i < 3; i++) {
        qtest_writeb(qts, SPC_TC(i), count >> (16 - 8 * i));
    }
}

/*
 * Read a register until (value & mask) == want, for 10 seconds or more: the
 * disk's block layer works in real time, and slowly on a busy host.
 */
static uint8_t spc_poll(QTestState *qts, uint32_t reg, uint8_t mask,
                        uint8_t want)
{
    uint8_t val = qtest_readb(qts, reg);

    for (int i = 0; i < 10000 && (val & mask) != want; i++) {
        g_usleep(1000);
        val = qtest_readb(qts, reg);
    }
    return val;
}

static void spc_wait(QTestState *qts, uint8_t bit)
{
    uint8_t ints = spc_poll(qts, SPC_INTS, bit, bit);

    g_assert_cmphex(ints & bit, ==, bit);
    qtest_writeb(qts, SPC_INTS, bit);
}

static void spc_select(QTestState *qts, int id)
{
    qtest_writeb(qts, SPC_SCTL, 0);
    qtest_writeb(qts, SPC_BDID, OWN_ID);
    qtest_writeb(qts, SPC_PCTL, 0);
    qtest_writeb(qts, SPC_TEMP, 1 << OWN_ID | 1 << id);
    spc_count(qts, 0x010004);
    qtest_writeb(qts, SPC_SCMD, CMD_SELECT);
}

static void spc_phase(QTestState *qts, uint8_t phase)
{
    uint8_t lines = spc_poll(qts, SPC_PSNS, PSNS_REQ, PSNS_REQ);

    g_assert_cmphex(lines & (PSNS_REQ | 7), ==, PSNS_REQ | phase);
    qtest_writeb(qts, SPC_PCTL, phase);
}

static void spc_send_command(QTestState *qts, const uint8_t *cdb, int len)
{
    spc_phase(qts, PHASE_COMMAND);
    spc_count(qts, len);
    qtest_writeb(qts, SPC_SCMD, CMD_TRANSFER | SCMD_PROGRAM);
    for (int i = 0; i < len; i++) {
        qtest_writeb(qts, SPC_DREG, cdb[i]);
    }
    spc_wait(qts, INTS_COMPLETE);
}

static uint8_t spc_get(QTestState *qts, uint8_t phase)
{
    uint8_t val;

    spc_phase(qts, phase);
    spc_count(qts, 1);
    qtest_writeb(qts, SPC_SCMD, CMD_TRANSFER | SCMD_PROGRAM);
    spc_poll(qts, SPC_SSTS, SSTS_EMPTY, 0);
    val = qtest_readb(qts, SPC_DREG);
    spc_wait(qts, INTS_COMPLETE);
    return val;
}

/* Read two blocks: by DMA to memory, as UniOS does */
static void test_scsi(void)
{
    static const uint8_t read_6[] = { 0x08, 0, 0, 0, 2, 0 };
    g_autofree char *path = NULL;
    g_autofree char *args = NULL;
    uint8_t block[1024], got[1024 + 4];
    QTestState *qts;
    int fd = g_file_open_tmp("luna68k-test-XXXXXX", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    for (int i = 0; i < sizeof(block); i++) {
        block[i] = i * 7 + (i >> 8);
    }
    g_assert_cmpint(write(fd, block, sizeof(block)), ==, sizeof(block));
    g_assert_cmpint(ftruncate(fd, 1024 * 1024), ==, 0);
    close(fd);

    args = g_strdup_printf("-machine luna68k -drive if=scsi,bus=0,unit=%d,"
                           "file=%s,format=raw", DISK_ID, path);
    qts = qtest_init(args);

    spc_select(qts, 5);
    qtest_clock_step(qts, 300 * 1000 * 1000);
    spc_wait(qts, INTS_TIMEOUT);

    /* the first command after the reset gets a "unit attention" */
    for (int i = 0; i < 2; i++) {
        spc_select(qts, DISK_ID);
        spc_wait(qts, INTS_COMPLETE);
        spc_send_command(qts, read_6, sizeof(read_6));
        if (i == 0) {
            g_assert_cmphex(spc_get(qts, PHASE_STATUS), ==, CHECK_CONDITION);
            g_assert_cmphex(spc_get(qts, PHASE_MESSAGE_IN), ==, 0);
            /* the chip holds ACK after a message, for the host to look */
            qtest_writeb(qts, SPC_SCMD, CMD_RESET_ACK);
            spc_wait(qts, INTS_DISCONNECTED);
        }
    }

    /* a transfer of no bytes finds the phase */
    spc_phase(qts, PHASE_DATA_IN);
    qtest_writeb(qts, SPC_PCTL, PHASE_STATUS);
    spc_count(qts, 0);
    qtest_writeb(qts, SPC_SCMD, CMD_TRANSFER);
    spc_wait(qts, INTS_SERVICE);

    /* addresses and counts of the DMA controller are in longwords */
    qtest_writel(qts, BUFFER + sizeof(block), 0xa5a5a5a5);
    qtest_writew(qts, DMA_DIRECTION, TO_MEMORY);
    qtest_writeb(qts, DMA_CSR, 0xff);
    qtest_writeb(qts, DMA_OCR, OCR_TO_MEMORY | OCR_EXTERNAL);
    qtest_writeb(qts, DMA_SCR, SCR_UP);
    qtest_writew(qts, DMA_MTC, sizeof(block) / 4);
    qtest_writel(qts, DMA_MAR, BUFFER / 4);
    qtest_writeb(qts, DMA_CCR, CCR_START);
    qtest_writeb(qts, SPC_PCTL, PHASE_DATA_IN);
    spc_count(qts, sizeof(block));
    qtest_writeb(qts, SPC_SCMD, CMD_TRANSFER);
    spc_wait(qts, INTS_COMPLETE);
    spc_phase(qts, PHASE_STATUS);

    g_assert_cmphex(qtest_readb(qts, DMA_CSR) & CSR_COC, ==, CSR_COC);
    qtest_memread(qts, BUFFER, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(block), block, sizeof(block));
    g_assert_cmphex(got[sizeof(block)], ==, 0xa5);
    qtest_quit(qts);
    unlink(path);
}

/* The RUN LED goes off */
static void test_power_off(void)
{
    QTestState *qts = qtest_init("-machine luna68k -no-shutdown");

    qtest_writel(qts, LEDS, 0);
    qtest_writel(qts, LEDS, LED_RUN_OFF);
    qtest_qmp_eventwait(qts, "SHUTDOWN");
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/luna68k/registers", test_registers);
    qtest_add_func("/luna68k/ethernet", test_ethernet);
    qtest_add_func("/luna68k/frame-buffer", test_frame_buffer);
    qtest_add_func("/luna68k/scsi", test_scsi);
    qtest_add_func("/luna68k/power-off", test_power_off);
    return g_test_run();
}
