/*
 * QTest: the interrupt number a sun4u interrupt vector carries
 *
 * The Sabre sends each ino's vector with the interrupt number (INR) of its
 * mapping register: the interrupt group (IGN, bits 10:6) and the ino. It is
 * the Sabre's own (IGN 0x1f) and read-only, but for the two graphics inos
 * (0x32, 0x33), which stand in for the card in the UPA64S slot: there the
 * guest writes it. Solaris 8 gives the Creator3D's retrace interrupt the
 * card's UPA port id, 0x1e: it writes 0x800007b3 to the mapping register at
 * 0x1098 and registers its handler for vector 0x7b3. Solaris 2.6 and 7 write
 * 0x80000781.
 * The CPU got (0x1f << 6) | ino, 0x7f3, for every vector, so Solaris 8
 * found no handler ("invalid vector intr: number 0x7f3, pil 0x0") and Xsun
 * on its ffb driver waited for the retrace for good. Solaris 9 writes the
 * Sabre's own group (0x7f3).
 *
 * A boot PROM polls the CPU's interrupt receive register with interrupts
 * off and stores the first data word of each vector (the mondo) and a
 * count in RAM, then clears BUSY, which the Sabre sees as the vector
 * taken. The test writes the mapping registers and raises the Sabre's
 * input lines.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"

#define SABRE_CONFIG    0x1fe00000000ULL    /* sabre registers (big-endian) */
#define IMR_ENABLED     0x80000000
#define IMR(ino)        (SABRE_CONFIG + 0x1000 + ((ino) - 0x20) * 8 + 4)
#define INO_GFX         0x33                /* the UPA64S graphics ino */
#define INO_SERIAL      0x2b                /* the serial controller's */

/* RAM: the last vector's data word 0 and the vectors seen */
#define RAM_MONDO       0x800ULL
#define RAM_COUNT       0x808ULL
#define PROM_WORDS      0x100
#define RESET           (0x20 / 4)      /* power-on reset: prom + 0x20 */
#define SECONDS         10

/* Runs from power-on reset: RED state, MMU off, PSTATE.IE clear */
static const uint32_t code[] = {
    0xa0102000,     /*        mov   0, %l0               vectors seen */
    0xc2d80920,     /* wait:  ldxa  [%g0] 0x49, %g1      ASI_INTR_RECEIVE */
    0x80886020,     /*        andcc %g1, 0x20, %g0       BUSY */
    0x02bffffe,     /*        be    wait */
    0x01000000,     /*         nop */
    0x84102040,     /*        mov   0x40, %g2 */
    0xc6d88fe0,     /*        ldxa  [%g2] 0x7f, %g3      ASI_INTR_R data 0 */
    0xc6702800,     /*        stx   %g3, [%g0 + 0x800] */
    0xa0042001,     /*        inc   %l0 */
    0xe0702808,     /*        stx   %l0, [%g0 + 0x808] */
    0xc0f00920,     /*        stxa  %g0, [%g0] 0x49      BUSY off: taken */
    0x10bffff6,     /*        ba    wait */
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
    fd = g_file_open_tmp("sun4u-ivec-inr-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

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

typedef struct Run {
    QTestState *qts;
    char *prom;
    const char *sabre;
} Run;

static void run_start(Run *r)
{
    r->prom = write_prom();
    r->qts = qtest_initf("-machine sun4u -accel tcg -nodefaults -bios %s",
                         r->prom);
    r->sabre = find_sabre(r->qts);
}

static void run_end(Run *r)
{
    qtest_quit(r->qts);
    unlink(r->prom);
    g_free(r->prom);
}

/* Raise the ino's line and wait for the PROM to see the vector */
static uint64_t vector(Run *r, int ino)
{
    uint64_t seen = qtest_readq(r->qts, RAM_COUNT);
    gint64 end = g_get_monotonic_time() + SECONDS * G_TIME_SPAN_SECOND;

    qtest_set_irq_in(r->qts, r->sabre, "pbm-irq", ino, 1);
    while (qtest_readq(r->qts, RAM_COUNT) == seen) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(1000);
    }
    qtest_set_irq_in(r->qts, r->sabre, "pbm-irq", ino, 0);
    return qtest_readq(r->qts, RAM_MONDO);
}

/*
 * Solaris 8: the graphics ino mapped to the card's UPA port id (IGN 0x1e).
 * The register reads it back and the vector carries it.
 */
static void test_gfx_card_ign(void)
{
    Run r;

    run_start(&r);
    qtest_writel(r.qts, IMR(INO_GFX), IMR_ENABLED | (0x1e << 6) | INO_GFX);
    g_assert_cmphex(vector(&r, INO_GFX), ==, 0x7b3);
    /* the next one too: the IGN stays */
    g_assert_cmphex(vector(&r, INO_GFX), ==, 0x7b3);
    g_assert_cmphex(qtest_readl(r.qts, IMR(INO_GFX)), ==,
                    IMR_ENABLED | 0x7b3);
    run_end(&r);
}

/* Solaris 9: the Sabre's own group */
static void test_gfx_sabre_ign(void)
{
    Run r;

    run_start(&r);
    g_assert_cmphex(qtest_readl(r.qts, IMR(INO_GFX)), ==, 0x7f3);
    qtest_writel(r.qts, IMR(INO_GFX), IMR_ENABLED | (0x1f << 6) | INO_GFX);
    g_assert_cmphex(vector(&r, INO_GFX), ==, 0x7f3);
    run_end(&r);
}

/*
 * Solaris 2.6 and 7: the card's UPA port id and its own interrupt number, 1.
 * Only the graphics inos have that: the number of the other OBIO inos is the
 * Sabre's whatever the guest writes.
 */
static void test_inr_only_gfx(void)
{
    Run r;

    run_start(&r);
    qtest_writel(r.qts, IMR(INO_GFX), IMR_ENABLED | (0x1e << 6) | 1);
    g_assert_cmphex(qtest_readl(r.qts, IMR(INO_GFX)), ==,
                    IMR_ENABLED | 0x781);
    g_assert_cmphex(vector(&r, INO_GFX), ==, 0x781);

    qtest_writel(r.qts, IMR(INO_SERIAL), IMR_ENABLED | (0x1e << 6) | 0x2b);
    g_assert_cmphex(qtest_readl(r.qts, IMR(INO_SERIAL)), ==,
                    IMR_ENABLED | 0x7eb);
    g_assert_cmphex(vector(&r, INO_SERIAL), ==, 0x7eb);
    run_end(&r);
}

/* A reset gives the graphics inos the Sabre's group again */
static void test_gfx_reset(void)
{
    Run r;

    run_start(&r);
    qtest_writel(r.qts, IMR(INO_GFX), IMR_ENABLED | (0x1e << 6) | INO_GFX);
    qtest_system_reset(r.qts);
    g_assert_cmphex(qtest_readl(r.qts, IMR(INO_GFX)), ==, 0x7f3);
    run_end(&r);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        qtest_add_func("sun4u-ivec-inr/gfx-card-ign", test_gfx_card_ign);
        qtest_add_func("sun4u-ivec-inr/gfx-sabre-ign", test_gfx_sabre_ign);
        qtest_add_func("sun4u-ivec-inr/inr-only-gfx", test_inr_only_gfx);
        qtest_add_func("sun4u-ivec-inr/gfx-reset", test_gfx_reset);
    }

    return g_test_run();
}
