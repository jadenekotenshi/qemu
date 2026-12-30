/*
 * QTest: the Sun mouse on the sun4u's 16550 (sun-keyboard=on)
 *
 * The Sun mouse sends its 5-byte packets at 1200 baud, 8N1. At that rate
 * the UART receives them as they were sent. At another rate it receives
 * what a real 16550 would: other characters, and breaks (LSR's BI with a
 * NUL) where it sees nothing but 0 in a character. Solaris's ms module
 * opens the mouse at 9600 baud and finds the mouse's rate from the breaks:
 * with clean bytes at any rate it took the mouse for a 9600 baud one and
 * threw away its first 48 packets after each open.
 *
 * The mouse's 16550 is at I/O 0x2e8 on the ebus's bus (bus 1, behind the
 * simba bridge at 00:01.1). Nothing runs on the CPU, so the test opens
 * the bridge's I/O window over it, as OpenBIOS would.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "hw/pci/pci_regs.h"

#define PCI_CONFIG      0x1fe01000000ULL    /* PCI configuration space */
#define PCI_IO          0x1fe02000000ULL    /* PCI I/O space */
#define DEVFN_SIMBA_A   0x09                /* 00:01.1 */

#define MS_UART         (PCI_IO + 0x2e8)
#define UART_RBR        0
#define UART_DLL        0
#define UART_DLM        1
#define UART_IER        1
#define UART_IIR        2
#define UART_FCR        2
#define UART_LCR        3
#define UART_MCR        4
#define UART_LSR        5

#define LCR_8N1         0x03
#define LCR_DLAB        0x80
#define MCR_DTR_RTS     0x03
#define LSR_DR          0x01
#define LSR_BI          0x10
#define IER_RDI_RLSI    0x05
#define IIR_NO_INT      0x01
#define FCR_FIFO_TRIG1  0x01
#define FCR_FIFO_TRIG8  0x81

#define UART_BASE_BAUD  115200
#define MS_START        0x87    /* start of a packet, no button down */
#define BREAK           (-1)

static void cfg_writeb(QTestState *qts, int bus, int devfn, int reg,
                       uint8_t val)
{
    qtest_writeb(qts, PCI_CONFIG + (bus << 16) + (devfn << 8) + reg, val);
}

static void uart_baud(QTestState *qts, int baud)
{
    int div = UART_BASE_BAUD / baud;

    qtest_writeb(qts, MS_UART + UART_LCR, LCR_DLAB | LCR_8N1);
    qtest_writeb(qts, MS_UART + UART_DLL, div & 0xff);
    qtest_writeb(qts, MS_UART + UART_DLM, div >> 8);
    qtest_writeb(qts, MS_UART + UART_LCR, LCR_8N1);
}

static QTestState *start(void)
{
    /* OpenBIOS: with Sun's OpenBoot the machine has the Ultra 5's ebus */
    QTestState *qts = qtest_init("-machine sun4u,sun-keyboard=on "
                                 "-bios openbios-sparc64 "
                                 "-nodefaults -display none");

    /* Bus 1 behind 00:01.1, its I/O window over 0x0000-0x0fff */
    cfg_writeb(qts, 0, DEVFN_SIMBA_A, PCI_SECONDARY_BUS, 1);
    cfg_writeb(qts, 0, DEVFN_SIMBA_A, PCI_SUBORDINATE_BUS, 1);
    cfg_writeb(qts, 0, DEVFN_SIMBA_A, PCI_IO_BASE, 0);
    cfg_writeb(qts, 0, DEVFN_SIMBA_A, PCI_IO_LIMIT, 0);

    /* The guest opens the port: DTR and RTS */
    qtest_writeb(qts, MS_UART + UART_MCR, MCR_DTR_RTS);
    return qts;
}

static void move(QTestState *qts, int dx)
{
    qtest_qmp_assert_success(qts,
        "{ 'execute': 'input-send-event', 'arguments': { 'events': ["
        "  { 'type': 'rel', 'data': { 'axis': 'x', 'value': %d } } ] } }",
        dx);
}

/* What the UART receives of one packet: characters, BREAK for a break */
static int receive(QTestState *qts, int *got, int max)
{
    int n = 0, idle = 0;

    while (n < max && idle < 50) {
        uint8_t lsr = qtest_readb(qts, MS_UART + UART_LSR);

        if (lsr & LSR_BI) {
            g_assert_true(lsr & LSR_DR);
            g_assert_cmphex(qtest_readb(qts, MS_UART + UART_RBR), ==, 0);
            got[n++] = BREAK;
        } else if (lsr & LSR_DR) {
            got[n++] = qtest_readb(qts, MS_UART + UART_RBR);
        } else {
            /* a break comes when the characters before it are through */
            qtest_clock_step(qts, 1000 * 1000);
            idle++;
            continue;
        }
        idle = 0;
    }
    return n;
}

static void check(QTestState *qts, int baud, int dx, const int *want, int len)
{
    int got[32], n, i;

    uart_baud(qts, baud);
    move(qts, dx);
    n = receive(qts, got, ARRAY_SIZE(got));
    g_assert_cmpint(n, ==, len);
    for (i = 0; i < n; i++) {
        g_assert_cmpint(got[i], ==, want[i]);
    }
}

static void test_rates(void)
{
    QTestState *qts = start();
    static const int at_1200[] = { MS_START, 1, 0, 0, 0 };
    static const int left_1200[] = { MS_START, 0xfc, 0, 0xff, 0 };
    /* 0x87 0x01 0x00 0x00 0x00 sampled at 9600 and 4800 baud */
    static const int at_9600[] = { 0x80, BREAK, 0x80, BREAK, BREAK, BREAK,
                                   BREAK };
    static const int at_4800[] = { 0xf8, BREAK, 0x78, BREAK, BREAK, BREAK,
                                   BREAK };

    check(qts, 1200, 1, at_1200, ARRAY_SIZE(at_1200));
    check(qts, 9600, 1, at_9600, ARRAY_SIZE(at_9600));
    check(qts, 4800, 1, at_4800, ARRAY_SIZE(at_4800));
    /* back at the mouse's rate: nothing left over, the motion arrives */
    check(qts, 1200, -5, left_1200, ARRAY_SIZE(left_1200));

    qtest_quit(qts);
}

/*
 * A movement is split over the two pairs of a packet, none of it is lost,
 * and neither part looks like the start of a packet to NetBSD (0x80 to 0x8f,
 * 0xc0 to 0xcf). See the same case of sun4m-escc-test.
 */
static void test_pairs(void)
{
    QTestState *qts = start();
    int dx, got[32], n, i;

    uart_baud(qts, 1200);
    for (dx = -130; dx <= 130; dx++) {
        int sum = 0;

        move(qts, dx);
        n = receive(qts, got, ARRAY_SIZE(got));
        g_assert_cmpint(n % 5, ==, 0);
        for (i = 0; i < n; i += 5) {
            int x1 = (int8_t)got[i + 1], x2 = (int8_t)got[i + 3];

            g_assert_cmphex(got[i], ==, MS_START);
            g_assert_cmphex(got[i + 2] | got[i + 4], ==, 0);
            g_assert_cmphex(x1 & 0xb0, !=, 0x80);
            g_assert_cmphex(x2 & 0xb0, !=, 0x80);
            g_assert_cmpint(x1 * x2, >=, 0);
            g_assert_cmpint(abs(x2), >=, abs(x1) / 2 - 1);
            g_assert_cmpint(abs(x2), <=, abs(x1));
            sum += x1 + x2;
        }
        g_assert_cmpint(sum, ==, dx);
    }
    qtest_quit(qts);
}

/*
 * Linux's sunsu and suncore, as they take the mouse: the port opens at
 * 4800 baud and steps through 9600, 1200 and 2400 at a break, but not at
 * one less than 8 characters after the last step, and from a step on
 * takes nothing until a 0x87 (suncore_mouse_baud_detection()). The
 * interrupt handler reads the LSR once, and then the FIFO with that LSR's
 * break bit for each character (receive_kbd_ms_chars()). The FIFO is off
 * at 4800 baud; from the first step on it interrupts at 1 character below
 * 2400 baud, else at 8 (sunsu_change_speed()).
 */
typedef struct LinuxMouse {
    int baud;
    bool got_break;
    int ctr;
    int got[512];
    int n;
} LinuxMouse;

static void linux_baud(QTestState *qts, LinuxMouse *lm, int baud)
{
    lm->baud = baud;
    uart_baud(qts, baud);
    /* In two steps, as sunsu_change_speed() */
    qtest_writeb(qts, MS_UART + UART_FCR, FCR_FIFO_TRIG1);
    qtest_writeb(qts, MS_UART + UART_FCR,
                 baud < 2400 ? FCR_FIFO_TRIG1 : FCR_FIFO_TRIG8);
}

static void linux_rx(QTestState *qts, LinuxMouse *lm, uint8_t ch, bool brk)
{
    static const int next[][2] = { { 1200, 2400 }, { 2400, 4800 },
                                   { 4800, 9600 }, { 9600, 1200 } };
    int i;

    if (brk) {
        if (lm->got_break && lm->ctr < 8) {
            return;
        }
        lm->ctr = 0;
        lm->got_break = true;
        for (i = 0; i < ARRAY_SIZE(next); i++) {
            if (next[i][0] == lm->baud) {
                linux_baud(qts, lm, next[i][1]);
                break;
            }
        }
        return;
    }
    if (lm->got_break) {
        lm->ctr++;
        if (ch == MS_START) {
            lm->got_break = false;
        }
        return;
    }
    g_assert_cmpint(lm->n, <, ARRAY_SIZE(lm->got));
    lm->got[lm->n++] = ch;
}

/* Run Linux's interrupt handler for @ns nanoseconds, each 0.1 ms */
static void linux_run(QTestState *qts, LinuxMouse *lm, int64_t ns)
{
    for (; ns > 0; ns -= 100 * 1000) {
        uint8_t lsr;
        bool brk;

        qtest_clock_step(qts, 100 * 1000);
        if (qtest_readb(qts, MS_UART + UART_IIR) & IIR_NO_INT) {
            continue;
        }
        lsr = qtest_readb(qts, MS_UART + UART_LSR);
        if (!(lsr & (LSR_DR | LSR_BI))) {
            continue;
        }
        brk = lsr & LSR_BI;
        do {
            uint8_t ch = qtest_readb(qts, MS_UART + UART_RBR);

            linux_rx(qts, lm, ch, brk);
            /*
             * On a real line a break comes when Linux has long read the
             * characters before it, and the next character a character
             * time after it: the FIFO holds the break's NUL alone, and no
             * break comes while Linux reads.
             */
            g_assert_true(!brk || ch == 0);
            lsr = qtest_readb(qts, MS_UART + UART_LSR);
            g_assert_true(!brk || !(lsr & LSR_DR));
            g_assert_false(lsr & LSR_BI);
        } while (lsr & LSR_DR);
    }
}

/*
 * Linux finds the mouse's rate from what it receives at 4800 and 9600
 * baud, and then gets the packets whole. The characters after a break
 * come a character time after it, as on a real line, not in the FIFO
 * with the break's NUL: Linux took them for breaks too, never counted
 * the 8 characters it waits for, and stayed at 9600 baud.
 */
static void test_linux(void)
{
    QTestState *qts = start();
    LinuxMouse lm = { 0 };
    int i, dx = 2;

    qtest_writeb(qts, MS_UART + UART_IER, IER_RDI_RLSI);
    linux_baud(qts, &lm, 4800);
    /*
     * sunsu_startup() then turns the FIFO off: it is on again at the first
     * change of rate, which empties it
     */
    qtest_writeb(qts, MS_UART + UART_FCR, 0);
    /* A user's first moves: Linux searches the rate, and loses them */
    for (i = 0; i < 12 && (lm.baud != 1200 || lm.got_break); i++) {
        move(qts, dx);
        dx = -dx;
        linux_run(qts, &lm, 60 * 1000 * 1000);
    }
    g_test_message("Linux has the rate after %d packets", i);
    g_assert_cmpint(lm.baud, ==, 1200);
    g_assert_false(lm.got_break);

    /* From now on each packet arrives as it was sent */
    for (i = 0; i < 3; i++) {
        lm.n = 0;
        move(qts, dx);
        linux_run(qts, &lm, 60 * 1000 * 1000);
        g_assert_cmpint(lm.n, ==, 5);
        g_assert_cmphex(lm.got[0], ==, MS_START);
        g_assert_cmphex(lm.got[1], ==, dx & 0xff);
        g_assert_cmphex(lm.got[2], ==, 0);
        g_assert_cmphex(lm.got[3], ==, 0);
        g_assert_cmphex(lm.got[4], ==, 0);
        dx = -dx;
    }
    qtest_quit(qts);
}

/*
 * A packet that ends in a break is through when the guest has taken the
 * break: the next one comes at the rate the guest set at the break, here
 * 1200 baud, also when the mouse moved before.
 */
static void test_break_then_packet(void)
{
    QTestState *qts = start();
    static const int at_9600[] = { 0x80, BREAK, BREAK, BREAK, BREAK, BREAK,
                                   BREAK };
    int got[32], n = 0, i, idle;
    uint8_t lsr;

    /* 0x87 0x02 0x00 0x00 0x00 at 9600 baud: 0x80, then only breaks */
    uart_baud(qts, 9600);
    move(qts, 2);
    for (idle = 0; n < ARRAY_SIZE(at_9600) - 1 && idle < 50; idle++) {
        lsr = qtest_readb(qts, MS_UART + UART_LSR);
        if (lsr & (LSR_BI | LSR_DR)) {
            got[n++] = lsr & LSR_BI ? BREAK
                                    : qtest_readb(qts, MS_UART + UART_RBR);
            if (got[n - 1] == BREAK) {
                g_assert_cmphex(qtest_readb(qts, MS_UART + UART_RBR), ==, 0);
            }
            idle = 0;
        } else {
            qtest_clock_step(qts, 1000 * 1000);
        }
    }
    /* The last break: the mouse moves, then the guest sets 1200 baud */
    while (!(qtest_readb(qts, MS_UART + UART_LSR) & LSR_BI)) {
        qtest_clock_step(qts, 1000 * 1000);
        g_assert_cmpint(++idle, <, 100);
    }
    got[n++] = BREAK;
    for (i = 0; i < n; i++) {
        g_assert_cmpint(got[i], ==, at_9600[i]);
    }
    move(qts, 5);
    uart_baud(qts, 1200);
    g_assert_cmphex(qtest_readb(qts, MS_UART + UART_RBR), ==, 0);

    n = receive(qts, got, ARRAY_SIZE(got));
    g_assert_cmpint(n, ==, 5);
    g_assert_cmphex(got[0], ==, MS_START);
    g_assert_cmphex(got[1], ==, 4);
    g_assert_cmphex(got[2], ==, 0);
    g_assert_cmphex(got[3], ==, 1);

    qtest_quit(qts);
}

/*
 * A guest that resets its FIFO with characters of the mouse in it (Linux's
 * sunsu turns the FIFO on at its first change of rate) never reads them:
 * after 32 character times the mouse goes on, and from then on a break
 * comes when the guest has read what came before it, not 32 character
 * times later each.
 */
static void test_fifo_reset(void)
{
    QTestState *qts = start();
    int i, breaks = 0;

    uart_baud(qts, 9600);
    qtest_writeb(qts, MS_UART + UART_FCR, FCR_FIFO_TRIG8);
    /* 0x87 0x02 0x00 0x00 0x00 at 9600 baud: 0x80 and six breaks */
    move(qts, 2);
    qtest_clock_step(qts, 100 * 1000);
    g_assert_cmphex(qtest_readb(qts, MS_UART + UART_LSR) & LSR_DR, ==,
                    LSR_DR);
    /* The guest resets the FIFO: the 0x80 is gone */
    qtest_writeb(qts, MS_UART + UART_FCR, FCR_FIFO_TRIG8 | 0x02);
    g_assert_cmphex(qtest_readb(qts, MS_UART + UART_LSR) & LSR_DR, ==, 0);

    /* The first break comes after 32 character times, the rest at once */
    for (i = 0; i < 3000 && breaks < 6; i++) {
        uint8_t lsr = qtest_readb(qts, MS_UART + UART_LSR);

        if (lsr & LSR_BI) {
            g_assert_cmphex(qtest_readb(qts, MS_UART + UART_RBR), ==, 0);
            breaks++;
        }
        qtest_clock_step(qts, 100 * 1000);
    }
    g_assert_cmpint(breaks, ==, 6);
    /* In 0.1 ms steps: 32 character times of 1.04 ms, then about 2 a break */
    g_assert_cmpint(i, <, 800);

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/sun4u/sunmouse/rates", test_rates);
    qtest_add_func("/sun4u/sunmouse/pairs", test_pairs);
    qtest_add_func("/sun4u/sunmouse/linux", test_linux);
    qtest_add_func("/sun4u/sunmouse/break-then-packet",
                   test_break_then_packet);
    qtest_add_func("/sun4u/sunmouse/fifo-reset", test_fifo_reset);

    return g_test_run();
}
