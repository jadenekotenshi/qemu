/*
 * QTest: turning the tick compare off drops the interrupt it latched
 *
 * A boot PROM arms %tick_cmpr 10 us ahead and, with interrupts off, waits
 * until %softint shows the tick's bit (TICK_INT), then writes %tick_cmpr
 * with INT_DIS set and reads %softint again. It then re-arms the compare
 * far ahead, posts TICK_INT itself with %set_softint and turns the
 * compare off once more.
 *
 * Sun's OpenBoot leaves its 10 ms clock running when it starts a kernel.
 * FreeBSD 12.4 raises %pil to 14 and stops the compare, but doesn't clear
 * a TICK_INT that came in between, and under TCG that window is half a
 * millisecond: OpenBoot's SUNW,set-trap-table later lowers %pil with the
 * kernel's trap table live and the stray interrupt ends in an error
 * state. The compare now drops the bit it latched when it is turned
 * off; a bit the guest posted itself stays.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

/* RAM: %softint at each step, and a flag for the end */
#define RAM_LATCHED     0x818ULL        /* before the first turn-off */
#define RAM_DROPPED     0x800ULL        /* after it */
#define RAM_POSTED      0x808ULL        /* posted, after the second */
#define RAM_DONE        0x810ULL
#define PROM_WORDS      0x100
#define RESET           (0x20 / 4)      /* power-on reset: prom + 0x20 */
#define SOFTINT_TIMER   1

/*
 * Runs from power-on reset: RED state, MMU off, PSTATE.IE clear, so the
 * tick's level 14 interrupt is never taken and its bit stays in %softint.
 */
static const uint32_t code[] = {
    0x83410000,     /*        rd    %tick, %g1 */
    0x820063e8,     /*        add   %g1, 1000, %g1  10 us on */
    0x83287001,     /*        sllx  %g1, 1, %g1 */
    0x83307001,     /*        srlx  %g1, 1, %g1     INT_DIS off */
    0xaf806000,     /*        wr    %g1, 0, %tick_cmpr */
    0x27004000,     /*        sethi %hi(0x1000000), %l3 */
    0x85458000,     /* spin:  rd    %softint, %g2 */
    0x8088a001,     /*        andcc %g2, 1, %g0     TICK_INT */
    0x12800005,     /*        bne   got */
    0x01000000,     /*         nop */
    0xa6a4e001,     /*        subcc %l3, 1, %l3 */
    0x12bffffb,     /*        bne   spin */
    0x01000000,     /*         nop */
    0xc4702818,     /* got:   stx   %g2, [%g0 + 0x818] */
    0x86102001,     /*        mov   1, %g3 */
    0x8728f03f,     /*        sllx  %g3, 63, %g3    INT_DIS */
    0xaf80e000,     /*        wr    %g3, 0, %tick_cmpr */
    0x85458000,     /*        rd    %softint, %g2 */
    0xc4702800,     /*        stx   %g2, [%g0 + 0x800] */
    0x0b100000,     /*        sethi %hi(0x40000000), %g5 */
    0xaf816000,     /*        wr    %g5, 0, %tick_cmpr  far ahead */
    0xa9802001,     /*        wr    %g0, 1, %set_softint */
    0xaf80e000,     /*        wr    %g3, 0, %tick_cmpr */
    0x85458000,     /*        rd    %softint, %g2 */
    0xc4702808,     /*        stx   %g2, [%g0 + 0x808] */
    0x88102001,     /*        mov   1, %g4 */
    0xc8702810,     /*        stx   %g4, [%g0 + 0x810] */
    0x10800000,     /* done:  ba    done */
    0x01000000,     /*         nop */
};

static char *write_prom(void)
{
    uint32_t be[PROM_WORDS];
    char *path = NULL;
    int fd, i;

    /* Anything else: b . */
    for (i = 0; i < PROM_WORDS; i++) {
        be[i] = cpu_to_be32(0x10800000);
    }
    for (i = 0; i < ARRAY_SIZE(code); i++) {
        be[RESET + i] = cpu_to_be32(code[i]);
    }
    fd = g_file_open_tmp("sun4u-tick-disable-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

static void test_disable(void)
{
    g_autofree char *prom = write_prom();
    gint64 end = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
    QTestState *qts = qtest_initf("-machine sun4u -accel tcg -nodefaults "
                                  "-bios %s", prom);
    uint64_t latched, dropped, posted;

    while (!qtest_readq(qts, RAM_DONE) && g_get_monotonic_time() < end) {
        g_usleep(10000);
    }
    g_assert_cmpuint(qtest_readq(qts, RAM_DONE), ==, 1);
    latched = qtest_readq(qts, RAM_LATCHED);
    dropped = qtest_readq(qts, RAM_DROPPED);
    posted = qtest_readq(qts, RAM_POSTED);
    qtest_quit(qts);
    unlink(prom);

    g_test_message("softint latched 0x%" PRIx64 ", after turning off 0x%"
                   PRIx64 ", posted and turned off 0x%" PRIx64,
                   latched, dropped, posted);
    /* The compare matched and latched TICK_INT */
    g_assert_cmpuint(latched & SOFTINT_TIMER, ==, SOFTINT_TIMER);
    /* Turning the compare off dropped it */
    g_assert_cmpuint(dropped & SOFTINT_TIMER, ==, 0);
    /* A TICK_INT the guest posted stays when the compare is turned off */
    g_assert_cmpuint(posted & SOFTINT_TIMER, ==, SOFTINT_TIMER);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        qtest_add_func("sun4u-tick-disable/latched", test_disable);
    }

    return g_test_run();
}
