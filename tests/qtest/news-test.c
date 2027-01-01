/*
 * QTest: the board and the chips of the Sony NEWS NWS-3260
 *
 * The ID ROM, the interval timer, the power and reset port, the SCSI
 * controller with its DMA, the mouse, and the screen's memory. Nothing runs
 * on the CPU: the test drives the registers itself and needs no ROM.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define POWER_PORT      0x1fc40007ULL
#define POWER_OFF       0x00
#define POWER_ON        0x01
#define POWER_RESET     0x03

#define INTEN0          0x1fc80000ULL
#define INTST0          0x1fc80002ULL
#define INTCLR0         0x1fc80004ULL
#define ITIMER          0x1fc80006ULL
#define INT0_TIMER      0x10
#define INTST1          0x1fc80003ULL
#define INTCLR1         0x1fc80005ULL
#define INT1_DMA        0x10

#define DIP_SWITCHES    0x1fe40000ULL

#define IDROM           0x1fe80000ULL
#define IDROM_MODEL     0x30

#define SCSI            0x1fe00100ULL
#define SCSI_CMD        (SCSI + 0)      /* write; a read is the status */
#define SCSI_FIFO       (SCSI + 1)
#define SCSI_INT1       (SCSI + 2)      /* a read clears the bits */
#define SCSI_INT2       (SCSI + 3)
#define SCSI_LINES      (SCSI + 4)
#define SCSI_ID         (SCSI + 6)
#define SCSI_INTEN2     (SCSI + 0xb)
#define CMD_SELECT      0x41
#define CMD_TRANSFER    0xc0
#define INT1_TIMEOUT    0x10
#define INT2_FNC        0x80
#define LINES_PHASE     0x38
#define PHASE_COMMAND   0x10
#define PHASE_STATUS    0x18
#define LINES_REQ       0x04
#define OWN_ID          7

#define MOUSE_DATA      0x1fd00004ULL
#define MOUSE_STATUS    0x1fd00005ULL
#define MOUSE_IEN       0x1fd00007ULL
#define MOUSE_READY     0x02
#define MOUSE_BYTE_NS   (1000 * 1000 * 1000 / 120)

#define VRAM            0x10200000ULL
#define VRAM_MIRROR     0x90200000ULL

#define NEWS_ARGS       "-machine nws3260 "

/* The ID ROM gives four bits a byte */
static uint8_t idrom_byte(QTestState *qts, unsigned addr)
{
    return (qtest_readb(qts, IDROM + 2 * addr) & 0x0f) << 4 |
           (qtest_readb(qts, IDROM + 2 * addr + 1) & 0x0f);
}

static void test_idrom(void)
{
    /* QEMU's prefix becomes Sony's */
    QTestState *qts = qtest_init(NEWS_ARGS
                                 "-nic user,mac=52:54:00:12:34:56");
    static const uint8_t mac[] = { 0x08, 0x00, 0x46, 0x12, 0x34, 0x56 };
    char model[16];
    uint32_t sum = 0;
    int i;

    for (i = 0; i < sizeof(mac); i++) {
        g_assert_cmphex(idrom_byte(qts, 8 + i), ==, mac[i]);
    }
    for (i = 0; i < sizeof(model); i++) {
        model[i] = idrom_byte(qts, IDROM_MODEL + i);
    }
    g_assert_cmpstr(model, ==, "NWS-3260");
    for (i = 0; i < 128; i++) {
        sum += (uint32_t)idrom_byte(qts, i) << (24 - 8 * (i & 3));
    }
    g_assert_cmphex(sum, ==, 0);
    qtest_quit(qts);
}

static bool timer_ticks(QTestState *qts)
{
    qtest_writeb(qts, INTCLR0, INT0_TIMER);
    g_assert_cmphex(qtest_readb(qts, INTST0) & INT0_TIMER, ==, 0);
    qtest_clock_step(qts, 11 * 1000 * 1000);
    return qtest_readb(qts, INTST0) & INT0_TIMER;
}

/* 7 is what NEWS-OS writes for 100 Hz; 0xff stops the timer */
static void test_timer(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS);

    g_assert_false(timer_ticks(qts));
    qtest_writeb(qts, ITIMER, 7);
    g_assert_true(timer_ticks(qts));
    g_assert_true(timer_ticks(qts));
    qtest_writeb(qts, ITIMER, 0xff);
    g_assert_false(timer_ticks(qts));
    qtest_quit(qts);
}

/* The reset of the I/O bus stops the timer; memory keeps its contents */
static void test_io_reset(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS);

    qtest_writel(qts, 0x1000, 0x12345678);
    qtest_writeb(qts, INTEN0, 0xfc);
    qtest_writeb(qts, ITIMER, 7);
    qtest_writeb(qts, POWER_PORT, POWER_ON);
    g_assert_true(timer_ticks(qts));
    qtest_writeb(qts, POWER_PORT, POWER_RESET);
    g_assert_cmphex(qtest_readb(qts, INTEN0), ==, 0);
    g_assert_false(timer_ticks(qts));
    g_assert_cmphex(qtest_readl(qts, 0x1000), ==, 0x12345678);
    qtest_quit(qts);
}

/* Sony's ROM reads a byte; a wider read must not stop QEMU */
static void test_dip_switches(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS);

    g_assert_cmphex(qtest_readl(qts, DIP_SWITCHES) >> 24, ==,
                    qtest_readb(qts, DIP_SWITCHES));
    qtest_quit(qts);
}

/* register-write: a 32-bit CPU has 4-byte registers in this binary too */
static void test_register_write(void)
{
    QTestState *qts = qtest_init("-accel tcg -machine none -cpu 24Kf"
                                 " -S");
    static const char *const values[] = { "0x8000", "0x80008000" };
    int i;

    for (i = 0; i < ARRAY_SIZE(values); i++) {
        QDict *ret, *rsp = qtest_qmp(qts, "{'execute': 'register-write',"
                                     " 'arguments': {'register': 'r2',"
                                     " 'value': %s}}", values[i]);

        g_assert(qdict_haskey(rsp, "return"));
        ret = qdict_get_qdict(rsp, "return");
        g_assert_cmpstr(qdict_get_str(ret, "after"), ==, values[i]);
        qobject_unref(rsp);
    }
    qtest_quit(qts);
}

static void test_power_off(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS "-no-shutdown");
    QDict *event, *data;

    qtest_writeb(qts, POWER_PORT, POWER_OFF);
    event = qtest_qmp_eventwait_ref(qts, "SHUTDOWN");
    data = qdict_get_qdict(event, "data");
    g_assert_cmpstr(qdict_get_str(data, "reason"), ==, "guest-shutdown");
    qobject_unref(event);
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

    qtest_writeb(qts, SCSI_INTEN2, INT2_FNC);
    scsi_select(qts, 2);
    /* the DMA bit stays while the SCSI chip asks */
    g_assert_cmphex(qtest_readb(qts, INTST1) & INT1_DMA, ==, INT1_DMA);
    qtest_writeb(qts, INTCLR1, 0xff);
    g_assert_cmphex(qtest_readb(qts, INTST1) & INT1_DMA, ==, INT1_DMA);
    g_assert_cmphex(qtest_readb(qts, SCSI_INT2) & INT2_FNC, ==, INT2_FNC);
    qtest_readb(qts, SCSI_INT1);
    qtest_writeb(qts, INTCLR1, 0xff);
    g_assert_cmphex(qtest_readb(qts, INTST1) & INT1_DMA, ==, 0);
    /* without a count, a command moves one byte */
    for (i = 0; i < 6; i++) {
        scsi_phase(qts, PHASE_COMMAND);
        qtest_writeb(qts, SCSI_FIFO, 0);
        qtest_writeb(qts, SCSI_CMD, CMD_TRANSFER);
    }
    scsi_phase(qts, PHASE_STATUS);
    qtest_quit(qts);
}

/* The CPU and X use the screen's memory at different addresses */
static void test_vram(void)
{
    QTestState *qts = qtest_init(NEWS_ARGS);

    qtest_writel(qts, VRAM + 0x100, 0xdeadbeef);
    g_assert_cmphex(qtest_readl(qts, VRAM_MIRROR + 0x100), ==, 0xdeadbeef);
    qtest_quit(qts);
}

/* The next byte of the mouse; the one after it must take its time */
static uint8_t mouse_byte(QTestState *qts)
{
    uint8_t val;

    g_assert_cmphex(qtest_readb(qts, MOUSE_STATUS), ==, MOUSE_READY);
    val = qtest_readb(qts, MOUSE_DATA);
    qtest_clock_step(qts, MOUSE_BYTE_NS - 1000);
    g_assert_cmphex(qtest_readb(qts, MOUSE_STATUS), ==, 0);
    qtest_clock_step(qts, 1000);
    return val;
}

/* A click and a move: the bytes come at 1200 baud, never two at once */
static void test_mouse(void)
{
    static const uint8_t bytes[] = {
        0x81, 0, 0,             /* left button down */
        0x89, 0x7b, 0x03,       /* five to the left, three down */
        0x80, 0, 0,             /* button up */
    };
    static const char *const events[] = {
        "{'type': 'btn', 'data': {'down': true, 'button': 'left'}}",
        "{'type': 'rel', 'data': {'axis': 'x', 'value': -5}},"
        "{'type': 'rel', 'data': {'axis': 'y', 'value': 3}}",
        "{'type': 'btn', 'data': {'down': false, 'button': 'left'}}",
    };
    QTestState *qts = qtest_init(NEWS_ARGS);
    int i, j;

    qtest_writeb(qts, MOUSE_IEN, 1);
    for (i = 0; i < ARRAY_SIZE(events); i++) {
        g_autofree char *cmd =
            g_strdup_printf("{'execute': 'input-send-event',"
                            " 'arguments': {'events': [%s]}}", events[i]);
        QDict *rsp = qtest_qmp(qts, cmd, NULL);

        g_assert(qdict_haskey(rsp, "return"));
        qobject_unref(rsp);
        for (j = 0; j < 3; j++) {
            g_assert_cmphex(mouse_byte(qts), ==, bytes[i * 3 + j]);
        }
        g_assert_cmphex(qtest_readb(qts, MOUSE_STATUS), ==, 0);
    }
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/news/idrom", test_idrom);
    qtest_add_func("/news/timer", test_timer);
    qtest_add_func("/news/io-reset", test_io_reset);
    qtest_add_func("/news/dip-switches", test_dip_switches);
    if (qtest_has_accel("tcg")) {
        qtest_add_func("/news/register-write", test_register_write);
    }
    qtest_add_func("/news/power-off", test_power_off);
    qtest_add_func("/news/scsi", test_scsi);
    qtest_add_func("/news/mouse", test_mouse);
    qtest_add_func("/news/vram", test_vram);
    return g_test_run();
}
