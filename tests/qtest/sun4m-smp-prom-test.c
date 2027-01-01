/*
 * QTest: starting several CPUs with a Sun boot PROM on the SS-10 and SS-20
 *
 * With any firmware but OpenBIOS all CPUs start from reset, as the PROMs
 * want it, but the others wait until the first CPU has cleared their bits
 * in the IOMMU's arbiter enable register and set them again. The PROM here
 * reads its MBus module ID from the arbitration enable register and stores
 * it in RAM. The first CPU then waits a while, notes what the others have
 * stored so far (nothing), stops them and, when the test says so, lets them
 * go. In the end each CPU counts in RAM, to show that it runs.
 *
 * Each module's MXCC registers are in its own MBus space, and the port
 * register there has the module ID.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"

#define RAM_ID(cpu)     (0x1000ULL + 4 * (cpu))
#define RAM_EARLY       0x1010ULL
#define RAM_DONE        0x1014ULL
#define RAM_STOPPED     0x1018ULL
#define RAM_GO          0x101cULL
#define RAM_COUNT(cpu)  (0x1020ULL + 4 * (cpu))

#define MXCC_BASE       0xff8c00000ULL
#define MXCC_MODULE     0x1000000ULL
#define MXCC_PORT       0xf04

static char *write_prom(void)
{
    static const uint32_t code[] = {
        0x31000004,             /*      sethi %hi(0x1000), %i0 */
        0x03380008,             /*      sethi %hi(0xe0002000), %g1 */
        0xc48045e0,             /*      lda   [%g1] 0x2f, %g2 */
        0x8408a00f,             /*      and   %g2, 0xf, %g2 */
        0x8608a003,             /*      and   %g2, 3, %g3 */
        0x8928e002,             /*      sll   %g3, 2, %g4 */
        0xc4260004,             /*      st    %g2, [%i0 + %g4] */
        0x8090c000,             /*      tst   %g3 */
        0x12800014,             /*      bne   stop */
        0x0b000400,             /*       sethi %hi(0x100000), %g5 */
        0x8aa16001,             /* 1:   deccc %g5 */
        0x12bfffff,             /*      bne   1b */
        0x01000000,             /*       nop */
        0xc4062004,             /*      ld    [%i0 + 4], %g2 */
        0xc4262010,             /*      st    %g2, [%i0 + 0x10] */
        0x03380004,             /*      sethi %hi(0xe0001000), %g1 */
        0x82106008,             /*      or    %g1, 8, %g1 */
        0x84102001,             /*      mov   1, %g2 */
        0xc4a045e0,             /*      sta   %g2, [%g1] 0x2f */
        0xc4262018,             /*      st    %g2, [%i0 + 0x18] */
        0xc406201c,             /* 2:   ld    [%i0 + 0x1c], %g2 */
        0x80908000,             /*      tst   %g2 */
        0x02bffffe,             /*      be    2b */
        0x8410200f,             /*       mov  0xf, %g2 */
        0xc4a045e0,             /*      sta   %g2, [%g1] 0x2f */
        0x84102001,             /*      mov   1, %g2 */
        0xc4262014,             /*      st    %g2, [%i0 + 0x14] */
        0x01000000,             /*      nop */
        0x8c060004,             /* stop: add  %i0, %g4, %g6 */
        0xc401a020,             /* 1:   ld    [%g6 + 0x20], %g2 */
        0x8400a001,             /*      inc   %g2 */
        0x10bffffe,             /*      b     1b */
        0xc421a020,             /*       st   %g2, [%g6 + 0x20] */
    };
    uint32_t be[ARRAY_SIZE(code)];
    char *path = NULL;
    int fd, i;

    for (i = 0; i < ARRAY_SIZE(code); i++) {
        be[i] = cpu_to_be32(code[i]);
    }
    fd = g_file_open_tmp("sun4m-smp-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

static void wait_for(QTestState *qts, uint64_t addr, uint32_t value)
{
    gint64 end = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;

    while (qtest_readl(qts, addr) != value) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(1000);
    }
}

static void check_start(QTestState *qts, unsigned int cpus)
{
    unsigned int i;

    qtest_writel(qts, RAM_GO, 1);
    wait_for(qts, RAM_DONE, 1);
    for (i = 0; i < cpus; i++) {
        wait_for(qts, RAM_ID(i), 8 + i);
    }
    g_assert_cmphex(qtest_readl(qts, RAM_EARLY), ==, 0);
}

static void test_start(const void *machine)
{
    g_autofree char *prom = write_prom();
    unsigned int cpus;

    for (cpus = 1; cpus <= 4; cpus++) {
        QTestState *qts = qtest_initf("-machine %s -smp %u -accel tcg "
                                      "-bios %s", (const char *)machine,
                                      cpus, prom);
        unsigned int i;

        check_start(qts, cpus);
        /* and once more after a reset */
        qtest_qmp_assert_success(qts, "{ 'execute': 'stop' }");
        for (i = 0; i < 8; i++) {
            qtest_writel(qts, RAM_ID(i), 0);
        }
        qtest_qmp_assert_success(qts, "{ 'execute': 'system_reset' }");
        qtest_qmp_assert_success(qts, "{ 'execute': 'cont' }");
        check_start(qts, cpus);
        qtest_quit(qts);
    }
    unlink(prom);
}

static void check_running(QTestState *qts, unsigned int cpus)
{
    unsigned int i;

    for (i = 0; i < cpus; i++) {
        uint32_t count = qtest_readl(qts, RAM_COUNT(i));
        gint64 end = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;

        while (qtest_readl(qts, RAM_COUNT(i)) == count) {
            g_assert_cmpint(g_get_monotonic_time(), <, end);
            g_usleep(1000);
        }
    }
}

/*
 * A load takes over which CPUs the arbiter has stopped, here all but the
 * first, and that they don't wait for the PROM any more as after a reset.
 */
static void test_migrate(const void *machine)
{
    g_autofree char *prom = write_prom();
    g_autofree char *args = g_strdup_printf("-machine %s -smp 4 -accel tcg "
                                            "-bios %s",
                                            (const char *)machine, prom);
    g_autofree char *state = NULL;
    g_autofree char *uri = NULL;
    QTestState *from = qtest_init(args), *to;
    bool done = false;
    int fd;

    fd = g_file_open_tmp("sun4m-smp-state-XXXXXX", &state, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", state);

    wait_for(from, RAM_STOPPED, 1);
    qtest_qmp_assert_success(from, "{ 'execute': 'migrate',"
                             " 'arguments': { 'uri': %s } }", uri);
    while (!done) {
        QDict *rsp = qtest_qmp_assert_success_ref(from,
                                         "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(rsp, "status");

        done = status && !strcmp(status, "completed");
        g_assert_false(status && !strcmp(status, "failed"));
        qobject_unref(rsp);
        g_usleep(10000);
    }
    qtest_quit(from);

    to = qtest_initf("%s -incoming defer", args);
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming',"
                             " 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(to, "RESUME");
    check_start(to, 4);
    check_running(to, 4);
    qtest_quit(to);
    unlink(state);
    unlink(prom);
}

static void test_mxcc(const void *machine)
{
    QTestState *qts = qtest_initf("-machine %s -smp 3", (const char *)machine);
    uint32_t port = qtest_readl(qts, MXCC_BASE + MXCC_PORT);
    int i;

    g_assert_cmphex(port >> 24, ==, 8);
    for (i = 1; i < 3; i++) {
        g_assert_cmphex(qtest_readl(qts, MXCC_BASE + i * MXCC_MODULE +
                                         MXCC_PORT), ==,
                        port + (i << 24));
    }
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_data_func("/sun4m-smp-prom/SS-10/start", "SS-10", test_start);
    qtest_add_data_func("/sun4m-smp-prom/SS-20/start", "SS-20", test_start);
    qtest_add_data_func("/sun4m-smp-prom/SS-20/migrate", "SS-20",
                        test_migrate);
    qtest_add_data_func("/sun4m-smp-prom/SS-20/mxcc", "SS-20", test_mxcc);
    return g_test_run();
}
