/*
 * QTest: the WD33C93A SCSI controller without DMA
 *
 * An INQUIRY byte by byte with Select and Transfer, as a driver polls it, on
 * the machines that have the chip: the SGI Indy, where it goes on at once, and
 * the Acorn A540 with an AKA31 card, where the bus takes its time.  The chip
 * must not say that the command is done while the host has yet to read the last
 * byte, or that byte is lost.
 *
 * Nothing runs on the CPU: the test drives the registers itself.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define WD_CONTROL      0x01
#define WD_CDB1         0x03
#define WD_TARGET_LUN   0x0f
#define WD_CMD_PHASE    0x10
#define WD_TC_MSB       0x12
#define WD_TC_MID       0x13
#define WD_TC_LSB       0x14
#define WD_DEST_ID      0x15
#define WD_STATUS       0x17
#define WD_COMMAND      0x18
#define WD_DATA         0x19

#define CONTROL_EDI     0x08
#define AUX_DBR         0x01
#define AUX_INT         0x80
#define CMD_RESET       0x00
#define CMD_SAT_ATN     0x08
#define ST_SAT_OK       0x16
#define ST_SEL_TIMEOUT  0x42

#define DISK_ARGS       "-drive file=null-co://,file.read-zeroes=on," \
                        "format=raw,if=scsi,unit=1 " \
                        "-global scsi-hd.vendor=LEMU " \
                        "-global scsi-hd.product=WD33C93-TEST "

/* where the machine has the chip's two registers */
static uint64_t wd_base;
static char *machine_args;

static uint8_t wd_aux(QTestState *qts)
{
    return qtest_readb(qts, wd_base);
}

static uint8_t wd_read(QTestState *qts, uint8_t reg)
{
    qtest_writeb(qts, wd_base, reg);
    return qtest_readb(qts, wd_base + 4);
}

static void wd_write(QTestState *qts, uint8_t reg, uint8_t val)
{
    qtest_writeb(qts, wd_base, reg);
    qtest_writeb(qts, wd_base + 4, val);
}

/* Wait for any of the bits in the auxiliary status */
static uint8_t wd_wait(QTestState *qts, uint8_t bits)
{
    uint8_t aux;
    int i;

    for (i = 0; i < 10000; i++) {
        aux = wd_aux(qts);
        if (aux & bits) {
            return aux;
        }
        qtest_clock_step(qts, 100000);
    }
    g_assert_not_reached();
}

static void wd_select_and_transfer(QTestState *qts, uint8_t id,
                                   const uint8_t cdb[6], uint8_t len)
{
    int i;

    wd_write(qts, WD_COMMAND, CMD_RESET);
    wd_wait(qts, AUX_INT);
    g_assert_cmphex(wd_read(qts, WD_STATUS), ==, 0);

    wd_write(qts, WD_CONTROL, CONTROL_EDI);
    wd_write(qts, WD_DEST_ID, id);
    wd_write(qts, WD_TARGET_LUN, 0);
    wd_write(qts, WD_CMD_PHASE, 0);
    for (i = 0; i < 6; i++) {
        wd_write(qts, WD_CDB1 + i, cdb[i]);
    }
    wd_write(qts, WD_TC_MSB, 0);
    wd_write(qts, WD_TC_MID, 0);
    wd_write(qts, WD_TC_LSB, len);
    wd_write(qts, WD_COMMAND, CMD_SAT_ATN);
}

static void test_inquiry(void)
{
    static const uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
    QTestState *qts = qtest_init(machine_args);
    char buf[37] = "";
    int n = 0;

    wd_select_and_transfer(qts, 1, inquiry, 36);
    while (wd_wait(qts, AUX_DBR | AUX_INT) & AUX_DBR) {
        g_assert_cmpint(n, <, 36);
        /* a slow host: the chip has time to go too far */
        qtest_clock_step(qts, 1000000);
        g_assert_cmphex(wd_aux(qts) & AUX_INT, ==, 0);
        buf[n++] = wd_read(qts, WD_DATA);
    }
    g_assert_cmpint(n, ==, 36);

    /* the interrupt is there until the status is read */
    g_assert_cmphex(wd_read(qts, WD_TARGET_LUN), ==, 0);
    g_assert_cmphex(wd_read(qts, WD_CMD_PHASE), ==, 0x60);
    g_assert_cmphex(wd_aux(qts) & AUX_INT, ==, AUX_INT);
    g_assert_cmphex(wd_read(qts, WD_STATUS), ==, ST_SAT_OK);
    g_assert_cmphex(wd_aux(qts) & AUX_INT, ==, 0);

    g_assert_cmpint(buf[0], ==, 0);
    buf[32] = 0;
    g_assert_cmpstr(buf + 8, ==, "LEMU    WD33C93-TEST    ");
    qtest_quit(qts);
}

static void test_no_target(void)
{
    static const uint8_t test_unit_ready[6];
    QTestState *qts = qtest_init(machine_args);

    wd_select_and_transfer(qts, 5, test_unit_ready, 0);
    wd_wait(qts, AUX_INT);
    g_assert_cmphex(wd_read(qts, WD_STATUS), ==, ST_SEL_TIMEOUT);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_autofree char *rom = NULL;
    int ret;

    g_test_init(&argc, &argv, NULL);

    if (!strcmp(qtest_get_arch(), "arm")) {
        int fd = g_file_open_tmp("aka31-rom-XXXXXX", &rom, NULL);

        g_assert_cmpint(fd, >=, 0);
        g_assert_cmpint(ftruncate(fd, 65536), ==, 0);
        close(fd);
        wd_base = 0x03002000;
        machine_args = g_strdup_printf("-machine a540,scsi-rom=%s -m 8M "
                                       DISK_ARGS, rom);
    } else {
        wd_base = 0x1fbc0003;
        machine_args = g_strdup("-machine indy,graphics=off " DISK_ARGS);
    }
    qtest_add_func("/wd33c93/inquiry", test_inquiry);
    qtest_add_func("/wd33c93/no-target", test_no_target);
    ret = g_test_run();

    if (rom) {
        unlink(rom);
    }
    g_free(machine_args);
    return ret;
}
