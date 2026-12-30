/*
 * QTest: the board of the Sony NEWS NWS-1250, a 68030 laptop
 *
 * The ID PROM, the mirrors of the RAM and the SCSI controller, driven by the
 * test itself, and a small program in the place of the monitor ROM for what
 * needs the CPU: the timer, its interrupt and the speed of the delay loop.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"

#define IDROM           0xe1400000ULL
#define IDROM_MODEL     0x30

#define DIP_SWITCHES    0xe1680000ULL
#define SW1_NO_AUTOBOOT 0x10

#define ROM_LOW         0x00000000ULL
#define ROM_SIZE        (128 * 1024)
#define RAM_ON          0xe1040000ULL
#define RAM_MIRROR(n)   (0x40000000ULL * (n))

#define SCSI            0xe1900000ULL
#define SCSI_CMD        (SCSI + 0)      /* write; a read is the status */
#define SCSI_FIFO       (SCSI + 1)
#define SCSI_INT1       (SCSI + 2)      /* a read clears the bits */
#define SCSI_INT2       (SCSI + 3)
#define SCSI_LINES      (SCSI + 4)
#define SCSI_ID         (SCSI + 6)
#define CMD_SELECT      0x41
#define CMD_TRANSFER    0xc0
#define INT1_TIMEOUT    0x10
#define INT2_FNC        0x80
#define LINES_PHASE     0x38
#define PHASE_COMMAND   0x10
#define PHASE_STATUS    0x18
#define LINES_REQ       0x04
#define OWN_ID          7

#define NEWS_ARGS       "-machine nws1250 "

/* The ID PROM gives four bits a byte */
static uint8_t idrom_byte(QTestState *qts, unsigned addr)
{
    return (qtest_readb(qts, IDROM + 2 * addr) & 0x0f) << 4 |
           (qtest_readb(qts, IDROM + 2 * addr + 1) & 0x0f);
}

static void test_idrom(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS
                                 "-nic user,mac=08:00:46:12:34:56");
    static const uint8_t mac[] = { 0x08, 0x00, 0x46, 0x12, 0x34, 0x56 };
    char model[16];
    int i;

    for (i = 0; i < sizeof(mac); i++) {
        g_assert_cmphex(idrom_byte(qts, 8 + i), ==, mac[i]);
    }
    for (i = 0; i < sizeof(model); i++) {
        model[i] = idrom_byte(qts, IDROM_MODEL + i);
    }
    g_assert_cmpstr(model, ==, "NWS-1250");
    qtest_quit(qts);
}

/* After a reset the ROM lies over the RAM, until the first write to a port */
static void test_ram(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS);

    qtest_writel(qts, RAM_MIRROR(1) + 0x1000, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, ROM_LOW + 0x1000), ==, 0);
    qtest_writeb(qts, RAM_ON, 0);
    g_assert_cmphex(qtest_readl(qts, 0x1000), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, RAM_MIRROR(2) + 0x1000), ==, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, RAM_MIRROR(3) + 0x1000), ==, 0x12345678);
    qtest_quit(qts);
}

static void test_dip(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS);

    g_assert_cmphex(qtest_readb(qts, DIP_SWITCHES) & SW1_NO_AUTOBOOT, ==,
                    SW1_NO_AUTOBOOT);
    qtest_quit(qts);
    qts = qtest_init("-machine nws1250,autoboot=on");
    g_assert_cmphex(qtest_readb(qts, DIP_SWITCHES) & SW1_NO_AUTOBOOT, ==, 0);
    qtest_quit(qts);
}

static void scsi_select(QTestState *qts, int id)
{
    qtest_readb(qts, SCSI_INT1);
    qtest_readb(qts, SCSI_INT2);
    qtest_writeb(qts, SCSI_ID, id << 5 | OWN_ID);
    qtest_writeb(qts, SCSI_CMD, CMD_SELECT);
}

/* Wait until the target asks for a byte in this phase */
static void scsi_phase(QTestState *qts, uint8_t phase)
{
    int i;

    for (i = 0; i < 1000; i++) {
        uint8_t lines = qtest_readb(qts, SCSI_LINES);

        if ((lines & LINES_REQ) && (lines & LINES_PHASE) == phase) {
            return;
        }
        g_usleep(1000);
    }
    g_assert_not_reached();
}

/* No target there: a timeout. A disk there: it takes TEST UNIT READY */
static void test_scsi(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS
                                 "-blockdev driver=null-co,node-name=hd,size=1048576 "
                                 "-device scsi-hd,drive=hd,scsi-id=2");
    int i;

    scsi_select(qts, 5);
    qtest_clock_step(qts, 300 * 1000 * 1000);
    g_assert_cmphex(qtest_readb(qts, SCSI_INT1) & INT1_TIMEOUT, ==,
                    INT1_TIMEOUT);

    scsi_select(qts, 2);
    g_assert_cmphex(qtest_readb(qts, SCSI_INT2) & INT2_FNC, ==, INT2_FNC);
    /* without a count, a command moves one byte */
    for (i = 0; i < 6; i++) {
        scsi_phase(qts, PHASE_COMMAND);
        qtest_writeb(qts, SCSI_FIFO, 0);
        qtest_writeb(qts, SCSI_CMD, CMD_TRANSFER);
    }
    scsi_phase(qts, PHASE_STATUS);
    qtest_quit(qts);
}

/*
 * As NEWS-OS does at boot: a million rounds of the delay loop with the clock
 * at 100 Hz. The real CPU needs about 0.3 s for them. The program begins with
 * the btst of Sony's boot sectors, whose bit number has a high byte.
 */
#define PROG_MAIN       0x400
#define PROG_TICK       0x480
#define PROG_FAIL       0x500
#define PROG_TICKS      0x40001000ULL
#define PROG_RESULT     0x40001004ULL
#define PROG_GOOD       0x600d600d

static const uint16_t prog_main[] = {
    0x0800, 0x0400,                         /* btst #0x400,%d0 */
    0x7a00,                                 /* moveq #0,%d5 */
    0x33fc, 0x03d0, 0xe114, 0x0002,         /* movew #976,0xe1140002 */
    0x13fc, 0x0001, 0xe114, 0x0000,         /* moveb #1,0xe1140000 */
    0x46fc, 0x2500,                         /* movew #0x2500,%sr */
    0x2e3c, 0x000f, 0x4240,                 /* movel #1000000,%d7 */
    0x5387,                                 /* 1: subql #1,%d7 */
    0x6efc,                                 /* bgts 1b */
    0x46fc, 0x2700,                         /* movew #0x2700,%sr */
    0x23c5, 0x4000, 0x1000,                 /* movel %d5,0x40001000 */
    0x23fc, 0x600d, 0x600d, 0x4000, 0x1004, /* movel #0x600d600d,0x40001004 */
    0x60fe,                                 /* bras . */
};

static const uint16_t prog_tick[] = {
    0x5285,                                 /* addql #1,%d5 */
    0x13fc, 0x0001, 0xe114, 0x0001,         /* moveb #1,0xe1140001 */
    0x4e73,                                 /* rte */
};

static const uint16_t prog_fail[] = {
    0x23fc, 0xdead, 0xdead, 0x4000, 0x1004, /* movel #0xdeaddead,0x40001004 */
    0x60fe,                                 /* bras . */
};

static void prog_put(uint8_t *rom, unsigned addr, const uint16_t *code, int n)
{
    while (n--) {
        stw_be_p(rom + addr, *code++);
        addr += 2;
    }
}

static void test_delay_loop(void)
{
    g_autofree uint8_t *rom = g_malloc0(ROM_SIZE);
    g_autofree char *path = NULL;
    g_autoptr(GError) err = NULL;
    QTestState *qts;
    uint32_t result = 0;
    int fd, i;

    if (!qtest_has_accel("tcg")) {
        g_test_skip("needs TCG");
        return;
    }
    for (i = 2; i < 256; i++) {
        stl_be_p(rom + 4 * i, 0xe0000000 + PROG_FAIL);
    }
    stl_be_p(rom, 0x40010000);
    stl_be_p(rom + 4, 0xe0000000 + PROG_MAIN);
    stl_be_p(rom + 4 * (24 + 6), 0xe0000000 + PROG_TICK);
    prog_put(rom, PROG_MAIN, prog_main, ARRAY_SIZE(prog_main));
    prog_put(rom, PROG_TICK, prog_tick, ARRAY_SIZE(prog_tick));
    prog_put(rom, PROG_FAIL, prog_fail, ARRAY_SIZE(prog_fail));

    fd = g_file_open_tmp("news-68k-XXXXXX", &path, &err);
    g_assert_no_error(err);
    g_assert_cmpint(write(fd, rom, ROM_SIZE), ==, ROM_SIZE);
    close(fd);

    qts = qtest_initf(NEWS_ARGS "-accel tcg -bios %s", path);
    for (i = 0; i < 1000 && !result; i++) {
        g_usleep(10 * 1000);
        result = qtest_readl(qts, PROG_RESULT);
    }
    g_assert_cmphex(result, ==, PROG_GOOD);
    /* 32 ticks; a busy host may lose some */
    g_assert_cmpint(qtest_readl(qts, PROG_TICKS), >=, 8);
    g_assert_cmpint(qtest_readl(qts, PROG_TICKS), <=, 40);
    qtest_quit(qts);
    unlink(path);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/news-68k/idrom", test_idrom);
    qtest_add_func("/news-68k/ram", test_ram);
    qtest_add_func("/news-68k/dip", test_dip);
    qtest_add_func("/news-68k/scsi", test_scsi);
    qtest_add_func("/news-68k/delay-loop", test_delay_loop);
    return g_test_run();
}
