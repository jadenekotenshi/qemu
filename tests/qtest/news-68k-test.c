/*
 * QTest: the boards of the Sony NEWS NWS-1250, a 68030 laptop, and NWS-1580,
 * a 68030 desktop
 *
 * The ID PROM, the mirrors of the RAM and the SCSI controller, driven by the
 * test itself, and a small program in the place of the monitor ROM for what
 * needs the CPU: the timer, its interrupt and the speed of the delay loop.
 * For the NWS-1580 also its colour frame buffer and the keyboard.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"
#include "qobject/qdict.h"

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
static uint8_t idrom_byte(QTestState *qts, uint64_t base, unsigned addr)
{
    return (qtest_readb(qts, base + 2 * addr) & 0x0f) << 4 |
           (qtest_readb(qts, base + 2 * addr + 1) & 0x0f);
}

static void test_idrom(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS
                                 "-nic user,mac=08:00:46:12:34:56");
    static const uint8_t mac[] = { 0x08, 0x00, 0x46, 0x12, 0x34, 0x56 };
    char model[16];
    int i;

    for (i = 0; i < sizeof(mac); i++) {
        g_assert_cmphex(idrom_byte(qts, IDROM, 8 + i), ==, mac[i]);
    }
    for (i = 0; i < sizeof(model); i++) {
        model[i] = idrom_byte(qts, IDROM, IDROM_MODEL + i);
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

/* ---- the NWS-1580 ------------------------------------------------------ */

#define NEWS1580_ARGS   "-machine nws1580 "

#define D_IDROM         0xe1c00000ULL
#define D_MODEL         0x4d
#define D_MODEL_PWS1560 0x4b
#define D_SWITCHES      0xe1c00100ULL
#define D_RAM_ON        0xe1200000ULL

/* a 5380 */
#define D_SCSI          0xe0cc0000ULL
#define SCSI_DATA       (D_SCSI + 0)
#define SCSI_ICR        (D_SCSI + 1)
#define ICR_ACK         0x10
#define ICR_BSY         0x08
#define ICR_SEL         0x04
#define ICR_DATA        0x01
#define SCSI_MODE       (D_SCSI + 2)
#define MODE_MON_BSY    0x04
#define SCSI_TCR        (D_SCSI + 3)
#define SCSI_CSB        (D_SCSI + 4)
#define CSB_BSY         0x40
#define CSB_REQ         0x20
#define CSB_PHASE       0x1c
#define CSB_COMMAND     0x08
#define CSB_STATUS      0x0c
#define CSB_MSG_IN      0x1c
#define SCSI_BSR        (D_SCSI + 5)
#define BSR_IRQ         0x10
#define BSR_BUSY_ERR    0x04
#define SCSI_RESET_IRQ  (D_SCSI + 7)

#define D_KBD           0xe0d00000ULL
#define KBD_DATA        (D_KBD + 0)
#define KBD_STATUS      (D_KBD + 1)
#define KBD_READY       0x80
#define KBD_IEN         (D_KBD + 2)
#define KBD_RESET       (D_KBD + 3)
#define KEY_SHIFT       0x36
#define KEY_A           0x29

#define POPC            0xf0fc0000ULL
#define POPC_COLOR      0xc0            /* in the status */
#define POPC_READ(n)    (POPC + 0x20000 + 2 * (n))
#define POPC_FUNC(n)    (POPC + 0x20010 + 2 * (n))
#define POPC_CMD        (POPC + 0x20030)
#define POPC_DATA       (POPC + 0x20050)
#define POPC_PLANES     (POPC + 0x20060)
#define POPC_DST(y)     (POPC + 0x28000 + 2 * (y))
#define POPC_SRC(y)     (POPC + 0x30000 + 2 * (y))
#define POPC_LIMIT(n)   (POPC + 0x38000 + 2 * (n))
#define POPC_SHIFT      0x2000
#define POPC_EXEC       0x4000
#define CMD_COPY        0x0f            /* to the right and down */
#define CMD_FILL        0xad
#define CMD_READ        0xcf
#define FUNC_SOURCE     0x0f

static void test_1580_board(void)
{
    QTestState *qts = qtest_init(NEWS1580_ARGS
                                 "-nic user,mac=08:00:46:12:34:56");
    static const uint8_t mac[] = { 0x08, 0x00, 0x46, 0x12, 0x34, 0x56 };
    int i;

    g_assert_cmphex(idrom_byte(qts, D_IDROM, 0), ==, D_MODEL);
    for (i = 0; i < sizeof(mac); i++) {
        g_assert_cmphex(idrom_byte(qts, D_IDROM, 8 + i), ==, mac[i]);
    }
    g_assert_cmphex(qtest_readb(qts, D_SWITCHES) & SW1_NO_AUTOBOOT, ==,
                    SW1_NO_AUTOBOOT);

    qtest_writel(qts, RAM_MIRROR(1) + 0x1000, 0x12345678);
    g_assert_cmphex(qtest_readl(qts, ROM_LOW + 0x1000), ==, 0);
    qtest_writeb(qts, D_RAM_ON, 0);
    g_assert_cmphex(qtest_readl(qts, 0x1000), ==, 0x12345678);
    qtest_quit(qts);

    /* Without a MAC address of the user's it gets one with Sony's prefix */
    qts = qtest_init(NEWS1580_ARGS "-machine model=pws1560");
    g_assert_cmphex(idrom_byte(qts, D_IDROM, 0), ==, D_MODEL_PWS1560);
    for (i = 0; i < 3; i++) {
        g_assert_cmphex(idrom_byte(qts, D_IDROM, 8 + i), ==, mac[i]);
    }
    qtest_quit(qts);
}

static bool scsi5380_select(QTestState *qts, int id)
{
    bool found;

    qtest_writeb(qts, SCSI_DATA, 1 << OWN_ID | 1 << id);
    qtest_writeb(qts, SCSI_ICR, ICR_BSY | ICR_SEL | ICR_DATA);
    qtest_writeb(qts, SCSI_ICR, ICR_SEL | ICR_DATA);
    found = qtest_readb(qts, SCSI_CSB) & CSB_BSY;
    qtest_writeb(qts, SCSI_ICR, 0);
    return found;
}

static void scsi5380_phase(QTestState *qts, uint8_t phase)
{
    int i;

    for (i = 0; i < 1000; i++) {
        uint8_t csb = qtest_readb(qts, SCSI_CSB);

        if ((csb & CSB_REQ) && (csb & CSB_PHASE) == phase) {
            qtest_writeb(qts, SCSI_TCR, phase >> 2);
            return;
        }
        g_usleep(1000);
    }
    g_assert_not_reached();
}

static uint8_t scsi5380_byte(QTestState *qts, uint8_t phase, uint8_t out)
{
    uint8_t drive = phase == CSB_COMMAND ? ICR_DATA : 0;
    uint8_t in;

    scsi5380_phase(qts, phase);
    qtest_writeb(qts, SCSI_DATA, out);
    in = qtest_readb(qts, SCSI_DATA);
    qtest_writeb(qts, SCSI_ICR, drive | ICR_ACK);
    qtest_writeb(qts, SCSI_ICR, 0);
    return in;
}

/*
 * The driver of NEWS-OS learns from the loss of BSY that a target is not
 * there: also when BSY was gone before it began to look.
 */
static void test_1580_scsi(void)
{
    QTestState *qts = qtest_init(NEWS1580_ARGS
                                 "-blockdev driver=null-co,node-name=hd,size=1048576 "
                                 "-device scsi-hd,drive=hd,scsi-id=2");
    int i;

    g_assert_false(scsi5380_select(qts, 5));
    g_assert_cmphex(qtest_readb(qts, SCSI_BSR) & BSR_IRQ, ==, 0);
    qtest_writeb(qts, SCSI_MODE, MODE_MON_BSY);
    g_assert_cmphex(qtest_readb(qts, SCSI_BSR) & (BSR_IRQ | BSR_BUSY_ERR), ==,
                    BSR_IRQ | BSR_BUSY_ERR);
    qtest_writeb(qts, SCSI_MODE, 0);
    qtest_readb(qts, SCSI_RESET_IRQ);
    g_assert_cmphex(qtest_readb(qts, SCSI_BSR) & (BSR_IRQ | BSR_BUSY_ERR), ==,
                    0);

    g_assert_true(scsi5380_select(qts, 2));
    qtest_writeb(qts, SCSI_MODE, MODE_MON_BSY);
    for (i = 0; i < 6; i++) {
        scsi5380_byte(qts, CSB_COMMAND, 0);     /* TEST UNIT READY */
    }
    scsi5380_byte(qts, CSB_STATUS, 0);
    g_assert_cmphex(qtest_readb(qts, SCSI_BSR) & BSR_BUSY_ERR, ==, 0);
    scsi5380_byte(qts, CSB_MSG_IN, 0);
    g_assert_cmphex(qtest_readb(qts, SCSI_CSB) & CSB_BSY, ==, 0);
    g_assert_cmphex(qtest_readb(qts, SCSI_BSR) & BSR_BUSY_ERR, ==,
                    BSR_BUSY_ERR);
    qtest_quit(qts);
}

/* The ROM resets the interface after each key: the next one must not go */
static void test_1580_keyboard(void)
{
    QTestState *qts = qtest_init(NEWS1580_ARGS);
    QDict *rsp;

    qtest_writeb(qts, KBD_IEN, 1);
    rsp = qtest_qmp(qts, "{'execute': 'input-send-event',"
                    " 'arguments': {'events': ["
                    " {'type': 'key', 'data': {'down': true,"
                    "  'key': {'type': 'qcode', 'data': 'shift'}}},"
                    " {'type': 'key', 'data': {'down': true,"
                    "  'key': {'type': 'qcode', 'data': 'a'}}}]}}");
    g_assert(qdict_haskey(rsp, "return"));
    qobject_unref(rsp);

    g_assert_cmphex(qtest_readb(qts, KBD_STATUS) & KBD_READY, ==, KBD_READY);
    g_assert_cmphex(qtest_readb(qts, KBD_DATA), ==, KEY_SHIFT);
    qtest_writeb(qts, KBD_RESET, 0xff);
    g_assert_cmphex(qtest_readb(qts, KBD_STATUS) & KBD_READY, ==, 0);
    qtest_clock_step(qts, 10 * 1000 * 1000);
    g_assert_cmphex(qtest_readb(qts, KBD_STATUS) & KBD_READY, ==, KBD_READY);
    g_assert_cmphex(qtest_readb(qts, KBD_DATA), ==, KEY_A);
    qtest_quit(qts);
}

/* Three words of a line of one plane; X is at a word */
static void popc_check(QTestState *qts, int plane, int x, int y,
                       const uint16_t *want)
{
    int i;

    qtest_writew(qts, POPC_CMD, CMD_READ);
    qtest_writew(qts, POPC_DST(0), x);
    qtest_writew(qts, POPC_SRC(y), x);
    qtest_writew(qts, POPC_LIMIT(0) + POPC_SHIFT + POPC_EXEC, x + 47);
    for (i = 0; i < 3; i++) {
        g_assert_cmphex(qtest_readw(qts, POPC_READ(plane)), ==, want[i]);
    }
}

/* Fill 34 x 3 pixels in planes 0 and 2, then copy them to another phase */
static void test_1580_popc(void)
{
    static const uint16_t none[3];
    static const uint16_t fill[] = { 0x1fff, 0xffff, 0xf800 };
    static const uint16_t copy[] = { 0x00ff, 0xffff, 0xffc0 };
    QTestState *qts = qtest_init(NEWS1580_ARGS);
    int i;

    qtest_writew(qts, POPC, 1);
    g_assert_cmphex(qtest_readw(qts, POPC) & POPC_COLOR, ==, POPC_COLOR);
    for (i = 0; i < 8; i++) {
        qtest_writew(qts, POPC_FUNC(i), FUNC_SOURCE);
    }
    qtest_writew(qts, POPC_PLANES, 0x05);
    qtest_writew(qts, POPC_CMD, CMD_FILL);
    qtest_writew(qts, POPC_DST(10), 0x23);
    qtest_writew(qts, POPC_LIMIT(2) + POPC_EXEC, 0x45);
    for (i = 0; i < 3; i++) {
        qtest_writew(qts, POPC_DATA, 0xffff);
    }
    qtest_writew(qts, POPC_PLANES, 0xff);
    popc_check(qts, 0, 0x20, 9, none);
    popc_check(qts, 0, 0x20, 10, fill);
    popc_check(qts, 1, 0x20, 10, none);
    popc_check(qts, 2, 0x20, 12, fill);
    popc_check(qts, 2, 0x20, 13, none);

    qtest_writew(qts, POPC_CMD, CMD_COPY);
    qtest_writew(qts, POPC_DST(100), 0x105);
    qtest_writew(qts, POPC_SRC(10), 0x20);
    qtest_writew(qts, POPC_LIMIT(2) + POPC_SHIFT + POPC_EXEC, 0x135);
    popc_check(qts, 0, 0x100, 100, copy);
    popc_check(qts, 1, 0x100, 100, none);
    popc_check(qts, 2, 0x100, 102, copy);
    popc_check(qts, 2, 0x100, 103, none);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/news-68k/idrom", test_idrom);
    qtest_add_func("/news-68k/ram", test_ram);
    qtest_add_func("/news-68k/dip", test_dip);
    qtest_add_func("/news-68k/scsi", test_scsi);
    qtest_add_func("/news-68k/delay-loop", test_delay_loop);
    qtest_add_func("/news-68k/nws1580/board", test_1580_board);
    qtest_add_func("/news-68k/nws1580/scsi", test_1580_scsi);
    qtest_add_func("/news-68k/nws1580/keyboard", test_1580_keyboard);
    qtest_add_func("/news-68k/nws1580/popc", test_1580_popc);
    return g_test_run();
}
