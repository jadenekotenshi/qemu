/*
 * QTest for the interrupts and the A20 line of the PS/2 controller
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest-single.h"

#define DATA        0x60
#define STATUS      0x64
#define PORT92      0x92
#define MOUSE_IRQ   12

#define STAT_OBF        0x01
#define STAT_MOUSE_OBF  0x20

#define MODE_KCC        0x40
#define MODE_MOUSE_INT  0x02

/* Turns the mouse's interrupt on and sends the mouse "enable reporting" */
static void start(const char *args)
{
    qtest_start(args);
    qtest_irq_intercept_in(global_qtest, "ioapic");
    outb(STATUS, 0x60);
    outb(DATA, MODE_KCC | MODE_MOUSE_INT);
    g_assert_false(get_irq(MOUSE_IRQ));
    outb(STATUS, 0xd4);
    outb(DATA, 0xf4);
}

static void read_ack(void)
{
    g_assert_cmphex(inb(DATA), ==, 0xfa);
    g_assert_false(get_irq(MOUSE_IRQ));
    g_assert_cmphex(inb(STATUS) & STAT_OBF, ==, 0);
}

static void test_default(void)
{
    start("-machine pc");
    g_assert_true(get_irq(MOUSE_IRQ));
    read_ack();
    qtest_end();
}

/* The interrupt comes once the status port has shown the byte */
static void test_hold_poll(void)
{
    start("-machine pc -global i8042.mouse-irq-hold=on");
    g_assert_false(get_irq(MOUSE_IRQ));
    g_assert_cmphex(inb(STATUS) & (STAT_OBF | STAT_MOUSE_OBF), ==,
                    STAT_OBF | STAT_MOUSE_OBF);
    g_assert_true(get_irq(MOUSE_IRQ));
    read_ack();
    qtest_end();
}

/* A guest that only waits for the interrupt still gets it */
static void test_hold_timeout(void)
{
    start("-machine pc -global i8042.mouse-irq-hold=on");
    clock_step(49 * 1000 * 1000);
    g_assert_false(get_irq(MOUSE_IRQ));
    clock_step(2 * 1000 * 1000);
    g_assert_true(get_irq(MOUSE_IRQ));
    read_ack();
    qtest_end();
}

/*
 * A guest that has polled will poll again, however long the host takes to run
 * it. The second reply comes 1 ms after the first was read, so that the poll
 * can come before it.
 */
static void start_polled(void)
{
    start("-machine pc -global i8042.mouse-irq-hold=on"
          " -global i8042.mouse-throttle=on");
    read_ack();
    outb(STATUS, 0xd4);
    outb(DATA, 0xf4);
    g_assert_cmphex(inb(STATUS) & STAT_OBF, ==, 0);
    clock_step(400 * 1000 * 1000);
    g_assert_false(get_irq(MOUSE_IRQ));
}

static void test_hold_polled(void)
{
    start_polled();
    g_assert_cmphex(inb(STATUS) & STAT_MOUSE_OBF, ==, STAT_MOUSE_OBF);
    g_assert_true(get_irq(MOUSE_IRQ));
    read_ack();
    qtest_end();
}

static void test_hold_polled_timeout(void)
{
    start_polled();
    clock_step(110 * 1000 * 1000);
    g_assert_true(get_irq(MOUSE_IRQ));
    read_ack();
    qtest_end();
}

/*
 * The PS/2 controller and port 92h drive one A20 line. Port 92h shows the
 * line, also when the PS/2 controller was the last to change it.
 */
static void test_a20(void)
{
    qtest_start("-machine pc");
    outb(PORT92, 0x02);
    g_assert_cmphex(inb(PORT92) & 0x02, ==, 0x02);
    outb(STATUS, 0xdd);
    g_assert_cmphex(inb(PORT92) & 0x02, ==, 0);
    outb(STATUS, 0xdf);
    g_assert_cmphex(inb(PORT92) & 0x02, ==, 0x02);
    outb(STATUS, 0xdd);
    outb(PORT92, 0x02);
    g_assert_cmphex(inb(PORT92) & 0x02, ==, 0x02);
    outb(PORT92, 0);
    g_assert_cmphex(inb(PORT92) & 0x02, ==, 0);
    qtest_end();
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/i8042/mouse-irq/default", test_default);
    qtest_add_func("/i8042/mouse-irq/hold/poll", test_hold_poll);
    qtest_add_func("/i8042/mouse-irq/hold/timeout", test_hold_timeout);
    qtest_add_func("/i8042/mouse-irq/hold/polled", test_hold_polled);
    qtest_add_func("/i8042/mouse-irq/hold/polled-timeout",
                   test_hold_polled_timeout);
    qtest_add_func("/i8042/a20", test_a20);
    return g_test_run();
}
