/*
 * QTest: SuperSPARC diagnostic registers and RAMs on sun4m
 *
 * Sun's SPARCserver 600MP boot PROM tests the SuperSPARC's store buffer
 * diagnostic registers (ASI 0x30 tags, 0x31 data, 0x32 control), the
 * MXCC stream data registers (ASI 2, 0x01c00000) and the I- and D-cache
 * tag and data RAMs (ASI 0x0c-0x0f) by writing them and reading them
 * back, and loops in its power-on self test on the first mismatch.
 *
 * Each case builds a small boot PROM that writes values through those
 * ASIs, reads them back and stores what it read in RAM at RESULTS, then
 * sets DONE. The migration case writes, sets DONE to 1, waits for GO on
 * the destination, then reads back and sets DONE to 2.
 *
 * The stream cases: Solaris 2.x, booted by that PROM, zeroes and copies
 * pages with the MXCC's stream registers and then polls the stream
 * destination register until RDY (bit 63) is set. Both stream registers
 * read back as the address last written with RDY set.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"

/*
 * Markers and results (physical). With the MMU off a data access to the
 * page the code is fetched from (page 0, through boot mode from the PROM)
 * would take over its TLB entry, so they stay out of it.
 */
#define DONE            0x1800u
#define GO              0x1804u
#define RESULTS         0x2000u
#define PROM_WORDS      0x400
#define CODE            0x100       /* word index of the code */
#define NOP             0x01000000

/* registers */
#define G1  1
#define G2  2
#define G4  4
#define O0  8
#define O1  9
#define O2  10

enum { ST64, LD64, ST32, LD32, WAIT };

typedef struct {
    int op;
    int asi;
    uint32_t addr;
    uint64_t val;
} Op;

typedef struct {
    uint32_t w[PROM_WORDS];
    int n;
    int slot;
} Prom;

static void emit(Prom *p, uint32_t insn)
{
    g_assert_cmpint(CODE + p->n, <, PROM_WORDS);
    p->w[CODE + p->n++] = cpu_to_be32(insn);
}

static void emit_set(Prom *p, int rd, uint32_t v)
{
    emit(p, 0x01000000 | (rd << 25) | (v >> 10));          /* sethi */
    emit(p, 0x80102000 | (rd << 25) | (rd << 14) | (v & 0x3ff)); /* or */
}

/* ld/st alternate, [%o0] asi, register form */
static void emit_asi(Prom *p, int op3, int rd, int asi)
{
    emit(p, 0xc0000000 | (rd << 25) | (op3 << 19) | (O0 << 14) | (asi << 5));
}

/* ld/st [%rs1 + simm13] */
static void emit_mem(Prom *p, int op3, int rd, int rs1, int simm)
{
    emit(p, 0xc0000000 | (rd << 25) | (op3 << 19) | (rs1 << 14) |
         (1 << 13) | (simm & 0x1fff));
}

static void emit_marker(Prom *p, int v)
{
    emit(p, 0x80102000 | (G1 << 25) | v);       /* mov v, %g1 */
    emit_mem(p, 0x04, G1, O2, 0);               /* st %g1, [DONE] */
}

static char *write_prom(const Op *ops, int nops)
{
    Prom p = { .n = 0 };
    char *path = NULL;
    int fd, i;

    p.w[0] = cpu_to_be32(0x10800000 | CODE);    /* reset: b CODE */
    p.w[1] = cpu_to_be32(NOP);
    emit_set(&p, O1, RESULTS);
    emit_set(&p, O2, DONE);
    for (i = 0; i < nops; i++) {
        const Op *o = &ops[i];

        switch (o->op) {
        case ST64:
            emit_set(&p, O0, o->addr);
            emit_set(&p, G2, o->val >> 32);
            emit_set(&p, G2 + 1, (uint32_t)o->val);
            emit_asi(&p, 0x17, G2, o->asi);     /* stda %g2, [%o0] asi */
            break;
        case ST32:
            emit_set(&p, O0, o->addr);
            emit_set(&p, G2, (uint32_t)o->val);
            emit_asi(&p, 0x14, G2, o->asi);     /* sta %g2, [%o0] asi */
            break;
        case LD64:
            emit_set(&p, O0, o->addr);
            emit_asi(&p, 0x13, G4, o->asi);     /* ldda [%o0] asi, %g4 */
            emit_mem(&p, 0x07, G4, O1, 8 * p.slot++);   /* std */
            break;
        case LD32:
            emit_set(&p, O0, o->addr);
            emit_asi(&p, 0x10, G4, o->asi);     /* lda [%o0] asi, %g4 */
            emit(&p, 0x80100000 | ((G4 + 1) << 25)); /* mov %g0, %g5 */
            emit_mem(&p, 0x07, G4, O1, 8 * p.slot++);   /* std */
            break;
        case WAIT:
            emit_marker(&p, 1);
            emit_mem(&p, 0x00, G1, O2, GO - DONE);  /* 1: ld [GO], %g1 */
            emit(&p, 0x80a06000 | (G1 << 14));  /* cmp %g1, 0 */
            emit(&p, 0x02bffffe);               /* be 1b */
            emit(&p, NOP);
            break;
        }
    }
    emit_marker(&p, 2);
    emit(&p, 0x10800000);                       /* b . */
    emit(&p, NOP);

    fd = g_file_open_tmp("sun4m-viking-diag-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, p.w, sizeof(p.w)), ==, sizeof(p.w));
    close(fd);
    return path;
}

static void wait_done(QTestState *qts, uint32_t v)
{
    gint64 end = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;

    while (qtest_readl(qts, DONE) != v) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(1000);
    }
}

static uint64_t result(QTestState *qts, int slot)
{
    return qtest_readq(qts, RESULTS + 8 * slot);
}

#define PAT     0x0123456789abcdefULL
#define ONES    0xffffffffffffffffULL

/*
 * The writes and the read-backs; reads[] are their expected values with
 * the features on, in the order of the LD ops.
 */
static const Op diag_writes[] = {
    /* store buffer: tag 3 all ones, tag 0 a pattern, data 5, control */
    { ST64, 0x30, 0x18, ONES },
    { ST64, 0x30, 0x00, PAT },
    { ST64, 0x31, 0x28, PAT },
    { ST64, 0x31, 0x30, ONES },
    { ST32, 0x32, 0x00, 0xff },
    { ST32, 0x31, 0x2c, 0x5a5a5a5a },               /* low word of data 5 */
    /* MXCC stream data register 2 */
    { ST64, 0x02, 0x01c00010, PAT },
    /* I-cache: way 4 set 63 ptag, way 0 set 1 stag, way 2 set 5 dword 7 */
    { ST64, 0x0c, 0x90000fc0, ONES },
    { ST64, 0x0c, 0x40000040, ONES },
    { ST64, 0x0d, 0x08000000 | (5 << 6) | (7 << 3), PAT },
    { ST64, 0x0d, 0x08000000 | (5 << 6) | (6 << 3), ONES },
    { ST64, 0x0d, 0x14000000, PAT },                /* way 5: no entry */
    /* D-cache: way 3 set 127 ptag, way 0 set 1 stag, way 3 set 127 dword 3 */
    { ST64, 0x0e, 0x8c000fe0, ONES },
    { ST64, 0x0e, 0x40000020, ONES },
    { ST64, 0x0f, 0x0c000000 | (127 << 5) | (3 << 3), PAT },
    { ST64, 0x0f, 0x0c000000 | (126 << 5) | (3 << 3), ONES },
};

static const Op diag_reads[] = {
    { LD64, 0x30, 0x18 },
    { LD64, 0x30, 0x00 },
    { LD64, 0x31, 0x28 },
    { LD64, 0x31, 0x30 },
    { LD32, 0x32, 0x00 },
    { LD32, 0x30, 0x04 },                           /* low word of tag 0 */
    { LD64, 0x02, 0x01c00010 },
    { LD64, 0x02, 0x01c00030 },                     /* the same register */
    { LD64, 0x0c, 0x90000fc0 },
    { LD64, 0x0c, 0x40000040 },
    { LD64, 0x0d, 0x08000000 | (5 << 6) | (7 << 3) },
    { LD64, 0x0d, 0x08000000 | (5 << 6) | (6 << 3) },
    { LD64, 0x0d, 0x14000000 },
    { LD64, 0x0e, 0x8c000fe0 },
    { LD64, 0x0e, 0x40000020 },
    { LD64, 0x0f, 0x0c000000 | (127 << 5) | (3 << 3) },
    { LD64, 0x0f, 0x0c000000 | (126 << 5) | (3 << 3) },
    { LD64, 0x0c, 0x00000040 },                     /* no tag selected */
};

static const uint64_t expect_on[] = {
    0x000007ffffffffffULL,
    PAT & 0x000007ffffffffffULL,
    0x0123456700000000ULL | 0x5a5a5a5a,
    ONES,
    0x3f00000000ULL,                    /* lda: the word, then %g5 = 0 */
    (PAT & 0xffffffff) << 32,
    PAT,
    PAT,
    0x0300000000ffffffULL,
    0x1f1e,
    PAT,
    ONES,
    0,
    0x0101010000ffffffULL,
    0xf0e,
    PAT,
    ONES,
    0,
};

typedef struct {
    const char *name;
    const char *machine;
    const char *cpu;
    bool sbuf;          /* the store buffer registers read back */
    bool mxcc;          /* the MXCC stream data registers read back */
    bool cache;         /* the cache RAMs read back */
} TestCase;

static bool slot_on(const TestCase *t, int i)
{
    int asi = diag_reads[i].asi;

    if (asi >= 0x30) {
        return t->sbuf;
    } else if (asi == 0x02) {
        return t->mxcc;
    }
    return t->cache;
}

static void run_case(const TestCase *t, QTestState *qts)
{
    int i;

    for (i = 0; i < ARRAY_SIZE(diag_reads); i++) {
        uint64_t want = slot_on(t, i) ? expect_on[i] : 0;

        if (result(qts, i) != want) {
            g_error("%s: read %d (asi %#x addr %#x): %#" PRIx64
                    ", expected %#" PRIx64, t->name, i, diag_reads[i].asi,
                    diag_reads[i].addr, result(qts, i), want);
        }
    }
}

static Op *build_ops(bool wait, int *n)
{
    int nw = ARRAY_SIZE(diag_writes), nr = ARRAY_SIZE(diag_reads);
    Op *ops = g_new0(Op, nw + nr + 1);
    int k = 0, i;

    for (i = 0; i < nw; i++) {
        ops[k++] = diag_writes[i];
    }
    if (wait) {
        ops[k++] = (Op) { .op = WAIT };
    }
    for (i = 0; i < nr; i++) {
        ops[k++] = diag_reads[i];
    }
    *n = k;
    return ops;
}

static void test_diag(const void *data)
{
    const TestCase *t = data;
    int n;
    g_autofree Op *ops = build_ops(false, &n);
    g_autofree char *prom = write_prom(ops, n);
    QTestState *qts = qtest_initf("-machine %s%s%s -accel tcg -m 64 -bios %s",
                                  t->machine, t->cpu ? " -cpu " : "",
                                  t->cpu ? t->cpu : "", prom);

    wait_done(qts, 2);
    run_case(t, qts);
    qtest_quit(qts);
    unlink(prom);
}

static void migrate_to_file(QTestState *qts, const char *uri)
{
    QDict *rsp;
    const char *status;
    int i;

    qtest_qmp_assert_success(qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    for (i = 0; i < 3000; i++) {
        rsp = qtest_qmp_assert_success_ref(qts,
                                           "{'execute': 'query-migrate'}");
        status = qdict_haskey(rsp, "status") ? qdict_get_str(rsp, "status")
                                             : "";
        if (!strcmp(status, "completed")) {
            qobject_unref(rsp);
            return;
        }
        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

/* The destination resumes before the QMP client connects: poll */
static void wait_running(QTestState *qts)
{
    QDict *rsp;
    bool running;
    int i;

    for (i = 0; i < 1000; i++) {
        rsp = qtest_qmp_assert_success_ref(qts,
                                           "{'execute': 'query-status'}");
        running = !strcmp(qdict_get_str(rsp, "status"), "running");
        qobject_unref(rsp);
        if (running) {
            return;
        }
        g_usleep(10 * 1000);
    }
    g_error("destination not running 10 s after -incoming");
}

/*
 * The values written on the source must read back on the destination:
 * the store buffer and cache RAMs travel in their vmstate subsections.
 */
static void test_migrate(void)
{
    static const TestCase t = { "ss600mp/migrate", "SS-600MP", NULL,
                                true, true, true };
    int n, fd;
    g_autofree Op *ops = build_ops(true, &n);
    g_autofree char *prom = write_prom(ops, n);
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    QTestState *src, *dst;

    fd = g_file_open_tmp("sun4m-viking-diag-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    src = qtest_initf("-machine SS-600MP -accel tcg -m 64 -bios %s", prom);
    wait_done(src, 1);
    migrate_to_file(src, uri);
    qtest_quit(src);

    dst = qtest_initf("-machine SS-600MP -accel tcg -m 64 -bios %s "
                      "-incoming %s", prom, uri);
    wait_running(dst);
    qtest_writel(dst, GO, 1);
    wait_done(dst, 2);
    run_case(&t, dst);
    qtest_quit(dst);
    unlink(path);
    unlink(prom);
}

/* A stream block moved to and from physical memory here */
#define STREAM_PA       0x3000u
#define STREAM_RDY      0x8000000000000000ULL

static const Op stream_ops[] = {
    { ST64, 0x02, 0x01c00000, PAT },
    { ST64, 0x02, 0x01c00008, ONES },
    { ST64, 0x02, 0x01c00010, ~PAT },
    { ST64, 0x02, 0x01c00018, 0x5a5a5a5a5a5a5a5aULL },
    { ST64, 0x02, 0x01c00200, STREAM_PA },          /* stream destination */
    { LD64, 0x02, 0x01c00200 },
    { ST64, 0x02, 0x01c00000, 0 },
    { ST64, 0x02, 0x01c00100, STREAM_PA },          /* stream source */
    { LD64, 0x02, 0x01c00100 },
    { LD64, 0x02, 0x01c00008 },                     /* data 1 read back */
};

typedef struct {
    const char *name;
    const char *machine;
} StreamCase;

static void test_stream(const void *data)
{
    const StreamCase *t = data;
    g_autofree char *prom = write_prom(stream_ops, ARRAY_SIZE(stream_ops));
    QTestState *qts = qtest_initf("-machine %s -accel tcg -m 64 -bios %s",
                                  t->machine, prom);
    uint64_t want = STREAM_RDY | STREAM_PA;

    wait_done(qts, 2);
    /* the block went to memory and came back */
    g_assert_cmphex(qtest_readq(qts, STREAM_PA), ==, PAT);
    g_assert_cmphex(qtest_readq(qts, STREAM_PA + 8), ==, ONES);
    g_assert_cmphex(qtest_readq(qts, STREAM_PA + 16), ==, ~PAT);
    g_assert_cmphex(result(qts, 2), ==, ONES);
    /* destination, then source */
    g_assert_cmphex(result(qts, 0), ==, want);
    g_assert_cmphex(result(qts, 1), ==, want);
    qtest_quit(qts);
    unlink(prom);
}

int main(int argc, char **argv)
{
    static const StreamCase stream_cases[] = {
        { "ss600mp", "SS-600MP" },
        { "ss10", "SS-10" },
        { "ss20", "SS-20" },
    };
    static const TestCase cases[] = {
        { "ss600mp", "SS-600MP", NULL, true, true, true },
        { "ss10", "SS-10", NULL, true, true, true },
        { "ss20-no-mxcc", "SS-20", "TI-SuperSparc-50", true, false, true },
        { "ss10/sbuf-diag-off", "SS-10", "TI-SuperSparc-II,-sbuf-diag",
          false, true, true },
        { "ss10/cache-diag-off", "SS-10", "TI-SuperSparc-II,-cache-diag",
          true, true, false },
        { "ss5/microsparc", "SS-5", NULL, false, false, false },
    };
    int i;

    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        for (i = 0; i < ARRAY_SIZE(cases); i++) {
            g_autofree char *name =
                g_strdup_printf("sun4m-viking-diag/%s", cases[i].name);
            qtest_add_data_func(name, &cases[i], test_diag);
        }
        qtest_add_func("sun4m-viking-diag/ss600mp/migrate", test_migrate);
        for (i = 0; i < ARRAY_SIZE(stream_cases); i++) {
            g_autofree char *name =
                g_strdup_printf("sun4m-viking-diag/stream/%s",
                                stream_cases[i].name);
            qtest_add_data_func(name, &stream_cases[i], test_stream);
        }
    }

    return g_test_run();
}
