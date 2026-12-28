/*
 * QTest: system_powerdown presses the power button on sun4u
 *
 * An Ultra 5/10's power button raises the sabre's power fail ino (0x25),
 * the interrupt of the ebus "power" node; Solaris's power driver (and
 * Linux's) then shut the system down. sun4u had nothing for
 * system_powerdown, so Proxmox's qm shutdown was ignored. The press is an
 * edge: it is kept until the CPU takes it, also while another vector is on
 * its way or before the guest has enabled the ino.
 *
 * The sabre's requests go to the test instead of the CPU.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define SABRE_CONFIG    0x1fe00000000ULL    /* sabre registers (big-endian) */
#define IMR_ENABLED     0x80000000

/* ino 0x25: power fail, the power button */
#define INO_POWER       0x25
#define OBIO_IMR_POWER  (SABRE_CONFIG + 0x1000 + 0x5 * 8 + 4)
#define OBIO_CLR_POWER  (SABRE_CONFIG + 0x1800 + 0x5 * 8 + 4)
/* ino 0x20: the IDE controller */
#define INO_HDD         0x20
#define OBIO_IMR_HDD    (SABRE_CONFIG + 0x1004)
#define OBIO_CLR_HDD    (SABRE_CONFIG + 0x1804)

static const char *find_sabre(QTestState *qts)
{
    static char path[64];
    int i;

    for (i = 0; i < 64; i++) {
        QDict *rsp;
        bool found;

        snprintf(path, sizeof(path), "/machine/unattached/device[%d]", i);
        rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': "
                        "{ 'path': %s, 'property': 'type' } }", path);
        found = qdict_haskey(rsp, "return") &&
                !strcmp(qdict_get_str(rsp, "return"), "sabre");
        qobject_unref(rsp);
        if (found) {
            return path;
        }
    }
    g_assert_not_reached();
}

static const char *sabre;

static QTestState *setup(bool enable)
{
    QTestState *qts = qtest_init("-machine sun4u -nodefaults");

    sabre = find_sabre(qts);
    qtest_irq_intercept_out_named(qts, sabre, "ivec-irq");
    qtest_writel(qts, OBIO_IMR_HDD, IMR_ENABLED);
    if (enable) {
        /* What the power driver sets up */
        qtest_writel(qts, OBIO_IMR_POWER, IMR_ENABLED);
    }
    return qts;
}

static void powerdown(QTestState *qts)
{
    qtest_qmp_assert_success(qts, "{ 'execute': 'system_powerdown' }");
}

static bool requested(QTestState *qts, int ino)
{
    return qtest_get_irq(qts, ino);
}

/* The CPU tells the sabre that the guest took the vector on its way */
static void taken(QTestState *qts)
{
    qtest_set_irq_in(qts, sabre, "ivec-taken", 0, 1);
    qtest_set_irq_in(qts, sabre, "ivec-taken", 0, 0);
}

/* A press makes a request; once taken and cleared, the next press another */
static void test_press(void)
{
    QTestState *qts = setup(true);

    g_assert_false(requested(qts, INO_POWER));
    powerdown(qts);
    g_assert_true(requested(qts, INO_POWER));

    /* The guest takes it and clears it: nothing more until a new press */
    taken(qts);
    qtest_writel(qts, OBIO_CLR_POWER, 0);
    g_assert_false(requested(qts, INO_POWER));

    powerdown(qts);
    g_assert_true(requested(qts, INO_POWER));
    qtest_quit(qts);
}

/* A press while another vector is on its way goes after that one */
static void test_press_waits(void)
{
    QTestState *qts = setup(true);

    qtest_set_irq_in(qts, sabre, "pbm-irq", INO_HDD, 1);
    g_assert_true(requested(qts, INO_HDD));

    powerdown(qts);
    g_assert_false(requested(qts, INO_POWER));

    /* The IDE interrupt handled: the press is sent */
    qtest_set_irq_in(qts, sabre, "pbm-irq", INO_HDD, 0);
    qtest_writel(qts, OBIO_CLR_HDD, 0);
    g_assert_false(requested(qts, INO_HDD));
    g_assert_true(requested(qts, INO_POWER));
    qtest_quit(qts);
}

/* A press before the guest enabled the ino is sent once it does */
static void test_press_before_enable(void)
{
    QTestState *qts = setup(false);

    powerdown(qts);
    g_assert_false(requested(qts, INO_POWER));
    qtest_writel(qts, OBIO_IMR_POWER, IMR_ENABLED);
    g_assert_true(requested(qts, INO_POWER));
    qtest_quit(qts);
}

/* A system reset forgets a press the guest never took */
static void test_reset_forgets_press(void)
{
    QTestState *qts = setup(false);

    powerdown(qts);
    qtest_system_reset(qts);
    qtest_writel(qts, OBIO_IMR_POWER, IMR_ENABLED);
    g_assert_false(requested(qts, INO_POWER));
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4u-powerdown/press", test_press);
    qtest_add_func("sun4u-powerdown/press-waits", test_press_waits);
    qtest_add_func("sun4u-powerdown/press-before-enable",
                   test_press_before_enable);
    qtest_add_func("sun4u-powerdown/reset-forgets-press",
                   test_reset_forgets_press);

    return g_test_run();
}
