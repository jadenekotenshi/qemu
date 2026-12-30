/*
 * QTest: the D-MMU's context registers on sun4u
 *
 * QEMU keeps one set of softmmu TLB entries for the primary context and
 * one for the secondary context, apart from those for context 0, and
 * flushes a set when the guest writes a context other than the one its
 * entries were made for. A boot PROM maps the same virtual address to a
 * different physical page in each of a few contexts (locked D-TLB
 * entries, the D-MMU on), then switches contexts and loads from that
 * address, through the primary context, the secondary context and as if
 * user (at TL 0 and, as a window spill handler does, at TL 1). Each load
 * must see the page of the context in the register at that moment: a
 * flush left out, or a translation kept for another context, shows as
 * the value of another page.
 *
 * Across a migration the record of which context the entries were made
 * for is not sent: the destination starts with empty TLBs and must flush
 * at the first write of a context, even a write of the context that the
 * source had before. The PROM sets a nonzero secondary context, waits
 * while the machine is saved to a file and loaded by another QEMU, then
 * loads through that context and switches to context 0.
 *
 * An explicit primary or secondary ASI names that context at any trap
 * level; only the implicit ASI is the nucleus at TL > 0. Linux 2.4's TLB
 * miss handlers load the virtually mapped page table with ASI_S (and
 * ASI_P) at TL 1: the PROM loads through ASI_P and ASI_S at TL 1, with a
 * nonzero context and with context 0, and through the implicit ASI.
 *
 * Replacing a D-TLB entry (ASI_DTLB_DATA_ACCESS) must flush the softmmu
 * translations made from it in every index, those of context 0 too: the
 * PROM loads through context 0 at TL 0 (the context 0 indexes), points
 * context 0's entry at another page and loads again.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"

/* RAM, written by the PROM with physical stores */
#define RAM_TRAP        0x818ULL        /* trap type + 1 (+ 0x200 at TL>0) */
#define RAM_DONE        0x820ULL
#define RAM_READY       0x828ULL        /* waiting for RAM_GO */
#define RAM_GO          0x830ULL
#define RAM_RES         0x1000ULL       /* one doubleword per load */

/*
 * The virtual address, and the page each context maps it to: context c
 * maps VA to PAGE(c), which holds VALUE(c)
 */
#define VA              0x40000000
#define PAGE(c)         (0x100000 * ((c) + 1))
#define VALUE(c)        (0x100 + (c))

/* PROM: reset at + 0x20, code at + 0x400, loads at FUNC, trap tables */
#define PROM_BASE_HI    0x1fff0000      /* << 12 = 0x1fff0000000 */
#define CODE            (0x400 / 4)
#define FUNC            (CODE + 0x300)
#define TBA             (0x8000 / 4)
#define PROM_WORDS      (TBA + 0x400 * 8)

#define NOP             0x01000000

/* Registers */
#define G0  0
#define G1  1
#define G2  2
#define G3  3
#define G4  4
#define G5  5
#define O0  8
#define L0  16
#define L1  17

/* ASIs */
#define ASI_AIUP        0x10
#define ASI_PHYS        0x14            /* ASI_PHYS_USE_EC */
#define ASI_LSU         0x45
#define ASI_DMMU        0x58
#define ASI_DTLB_IN     0x5c
#define ASI_DTLB_ACCESS 0x5d
#define ASI_P           0x80
#define ASI_S           0x81

/* ASI_DMMU registers */
#define DMMU_PCTX       0x08
#define DMMU_SCTX       0x10
#define DMMU_TAG_ACCESS 0x30

/* TTE: valid, locked, writable; P (privileged) clear for the AIUP loads */
#define TTE_V_HI        1               /* << 63 */
#define TTE_L_W         0x42

static uint32_t sethi(uint32_t v, int rd)
{
    return (rd << 25) | (4 << 22) | (v >> 10);
}

static uint32_t arith_imm(int op3, int rs1, int imm, int rd)
{
    return (2u << 30) | (rd << 25) | (op3 << 19) | (rs1 << 14) | (1 << 13) |
           (imm & 0x1fff);
}

#define or_imm(rs1, imm, rd)    arith_imm(0x02, rs1, imm, rd)
#define add_imm(rs1, imm, rd)   arith_imm(0x00, rs1, imm, rd)
#define mov_imm(imm, rd)        or_imm(G0, imm, rd)

static uint32_t or_reg(int rs1, int rs2, int rd)
{
    return (2u << 30) | (rd << 25) | (0x02 << 19) | (rs1 << 14) | rs2;
}

static uint32_t sllx(int rs1, int cnt, int rd)
{
    return (2u << 30) | (rd << 25) | (0x25 << 19) | (rs1 << 14) | (1 << 13) |
           (1 << 12) | cnt;
}

/* wrpr %g0, imm, %pr */
static uint32_t wrpr_imm(int pr, int imm)
{
    return (2u << 30) | (pr << 25) | (0x32 << 19) | (1 << 13) | imm;
}

#define PR_PSTATE       6
#define PR_TL           7

/* ld/st with an ASI, [rs1 + %g0] */
static uint32_t mem_asi(int op3, int rd, int rs1, int asi)
{
    return (3u << 30) | (rd << 25) | (op3 << 19) | (rs1 << 14) | (asi << 5);
}

#define ldxa(rs1, asi, rd)      mem_asi(0x1b, rd, rs1, asi)
#define stxa(rd, rs1, asi)      mem_asi(0x1e, rd, rs1, asi)

/* ldx [rs1], rd */
static uint32_t ldx(int rs1, int rd)
{
    return (3u << 30) | (rd << 25) | (0x0b << 19) | (rs1 << 14) | (1 << 13);
}

static uint32_t call_to(int from, int to)
{
    return 0x40000000 | ((to - from) & 0x3fffffff);
}

/* brz rs1, from word index from to to */
static uint32_t brz_to(int rs1, int from, int to)
{
    int d = to - from;

    return (1 << 25) | (3 << 22) | (((d >> 14) & 3) << 20) | (rs1 << 14) |
           (d & 0x3fff);
}

static uint32_t ba_to(int from, int to)
{
    return (8 << 25) | (2 << 22) | ((to - from) & 0x3fffff);
}

#define RETL            0x81c3e008

/* The load functions at FUNC: %o0 = [VA] */
/* LOAD_P is the implicit ASI (the nucleus at TL 1), LOAD_PA ASI_P */
enum { LOAD_P, LOAD_S, LOAD_AIUP, LOAD_PA };

/*
 * One step of the PROM: at trap level tl, write ctx to the context
 * register reg (none if reg is 0), then load VA with load and store the
 * value at the next RAM_RES doubleword. WAIT: store 1 at RAM_READY and
 * wait for the test to store a nonzero value at RAM_GO. REPLACE: write
 * D-TLB entry e (ASI_DTLB_DATA_ACCESS), mapping VA in context c to
 * PAGE(p).
 */
typedef struct Step {
    int tl;
    int reg;
    int ctx;
    int load;
    int expect;         /* the context whose page the load must see */
} Step;

#define WAIT            { -1, 0, 0, 0, 0 }
#define IS_WAIT(s)      ((s)->tl == -1)
#define REPLACE(e, c, p) { -2, (e), (c), (p), 0 }
#define IS_REPLACE(s)   ((s)->tl == -2)

/* Pages with a value, mapped or not: PAGE(0) to PAGE(NPAGES - 1) */
#define NPAGES          8

static int load_func(int load)
{
    return FUNC + 2 * load;
}

static char *write_prom(const Step *steps, int nsteps, const int *ctxs,
                        int nctxs)
{
    uint32_t *be = g_new0(uint32_t, PROM_WORDS);
    char *path = NULL;
    int fd, i, n = CODE;

    /* Power-on reset at + 0x20: ba CODE */
    be[8] = ba_to(8, CODE);
    be[9] = NOP;

    /* %tba; PSTATE PEF|PRIV (not RED, no interrupts); TL 0 */
    be[n++] = sethi(PROM_BASE_HI, G1);
    be[n++] = sllx(G1, 12, G1);
    be[n++] = sethi(TBA * 4, G2);
    be[n++] = or_reg(G1, G2, G2);
    be[n++] = 0x8b90a000;                       /* wrpr %g2, %tba */
    be[n++] = wrpr_imm(PR_PSTATE, 0x14);
    be[n++] = wrpr_imm(PR_TL, 0);

    /* Each page holds its value */
    for (i = 0; i < NPAGES; i++) {
        be[n++] = mov_imm(VALUE(i), G1);
        be[n++] = sethi(PAGE(i), G2);
        be[n++] = stxa(G1, G2, ASI_PHYS);
    }

    /* Each context's D-TLB entry (entry i, in order) maps VA to its page */
    be[n++] = sethi(VA, L0);
    for (i = 0; i < nctxs; i++) {
        int c = ctxs[i];

        be[n++] = sethi(PAGE(c), G2);
        be[n++] = or_imm(L0, c, G1);            /* tag: VA | context */
        be[n++] = mov_imm(DMMU_TAG_ACCESS, G3);
        be[n++] = stxa(G1, G3, ASI_DMMU);
        be[n++] = mov_imm(TTE_V_HI, G3);
        be[n++] = sllx(G3, 63, G3);
        be[n++] = or_reg(G3, G2, G3);           /* PA */
        be[n++] = or_imm(G3, TTE_L_W, G3);
        be[n++] = stxa(G3, G0, ASI_DTLB_IN);
    }
    /* The D-MMU on; the I-MMU stays off (the PROM runs at its PA) */
    be[n++] = mov_imm(8, G3);
    be[n++] = stxa(G3, G0, ASI_LSU);
    be[n++] = sethi(RAM_RES, L1);

    for (i = 0; i < nsteps; i++) {
        const Step *s = &steps[i];

        if (IS_WAIT(s)) {
            int top;

            be[n++] = mov_imm(1, G1);
            be[n++] = mov_imm(RAM_READY, G2);
            be[n++] = stxa(G1, G2, ASI_PHYS);
            be[n++] = mov_imm(RAM_GO, G4);
            top = n;
            be[n++] = ldxa(G4, ASI_PHYS, G5);
            be[n] = brz_to(G5, n, top); n++;
            be[n++] = NOP;
            continue;
        }
        if (IS_REPLACE(s)) {
            g_assert_cmpint(s->load, <, NPAGES);
            be[n++] = or_imm(L0, s->ctx, G1);   /* tag: VA | context */
            be[n++] = mov_imm(DMMU_TAG_ACCESS, G3);
            be[n++] = stxa(G1, G3, ASI_DMMU);
            be[n++] = mov_imm(TTE_V_HI, G3);
            be[n++] = sllx(G3, 63, G3);
            be[n++] = sethi(PAGE(s->load), G2);
            be[n++] = or_reg(G3, G2, G3);
            be[n++] = or_imm(G3, TTE_L_W, G3);
            be[n++] = mov_imm(s->reg << 3, G2);
            be[n++] = stxa(G3, G2, ASI_DTLB_ACCESS);
            continue;
        }
        be[n++] = wrpr_imm(PR_TL, s->tl);
        if (s->reg) {
            be[n++] = mov_imm(s->ctx, G1);
            be[n++] = mov_imm(s->reg, G2);
            be[n++] = stxa(G1, G2, ASI_DMMU);
        }
        be[n] = call_to(n, load_func(s->load)); n++;
        be[n++] = NOP;
        be[n++] = stxa(O0, L1, ASI_PHYS);
        be[n++] = add_imm(L1, 8, L1);
    }
    be[n++] = wrpr_imm(PR_TL, 0);
    be[n++] = mov_imm(1, G1);
    be[n++] = mov_imm(RAM_DONE, G2);
    be[n++] = stxa(G1, G2, ASI_PHYS);
    be[n++] = 0x10800000;                       /* b . */
    be[n++] = NOP;
    g_assert_cmpint(n, <=, FUNC);

    /* The loads, each retl with the load in its delay slot */
    be[load_func(LOAD_P)] = RETL;
    be[load_func(LOAD_P) + 1] = ldx(L0, O0);
    be[load_func(LOAD_S)] = RETL;
    be[load_func(LOAD_S) + 1] = ldxa(L0, ASI_S, O0);
    be[load_func(LOAD_AIUP)] = RETL;
    be[load_func(LOAD_AIUP) + 1] = ldxa(L0, ASI_AIUP, O0);
    be[load_func(LOAD_PA)] = RETL;
    be[load_func(LOAD_PA) + 1] = ldxa(L0, ASI_P, O0);

    /*
     * Trap tables at TL 0 and TL>0: store the trap type + 1 (+ 0x200 at
     * TL>0) at RAM_TRAP and stop
     */
    for (i = 0; i < 0x400; i++) {
        be[TBA + 8 * i] = mov_imm(i + 1, G2);
        be[TBA + 8 * i + 1] = mov_imm(RAM_TRAP, G3);
        be[TBA + 8 * i + 2] = stxa(G2, G3, ASI_PHYS);
        be[TBA + 8 * i + 3] = 0x10800000;       /* b . */
        be[TBA + 8 * i + 4] = NOP;
    }

    for (i = 0; i < PROM_WORDS; i++) {
        be[i] = cpu_to_be32(be[i]);
    }
    fd = g_file_open_tmp("sun4u-mmu-context-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, PROM_WORDS * 4), ==, PROM_WORDS * 4);
    close(fd);
    g_free(be);
    return path;
}

/* Waits up to 10 s for a nonzero doubleword at addr; fails on a trap */
static void wait_for(QTestState *qts, uint64_t addr)
{
    int i;

    for (i = 0; i < 10000; i++) {
        g_assert_cmphex(qtest_readq(qts, RAM_TRAP), ==, 0);
        if (qtest_readq(qts, addr)) {
            return;
        }
        g_usleep(1000);
    }
    g_error("the PROM did not get to 0x%" PRIx64 " in 10 s", addr);
}

/* The values of the loads against the pages they must have seen */
static void check_loads(QTestState *qts, const Step *steps, int nsteps)
{
    int i, r = 0;

    for (i = 0; i < nsteps; i++) {
        uint64_t val;

        if (IS_WAIT(&steps[i]) || IS_REPLACE(&steps[i])) {
            continue;
        }
        val = qtest_readq(qts, RAM_RES + 8 * r++);
        if (val != VALUE(steps[i].expect)) {
            g_test_message("step %d: tl %d, %s context %d, load %d: page of "
                           "context %d, expected %d", i, steps[i].tl,
                           steps[i].reg == DMMU_SCTX ? "secondary" :
                           steps[i].reg == DMMU_PCTX ? "primary" : "no",
                           steps[i].ctx, steps[i].load,
                           (int)val - 0x100, steps[i].expect);
        }
        g_assert_cmphex(val, ==, VALUE(steps[i].expect));
    }
}

static const int ctxs[] = { 0, 1, 2, 5 };

/*
 * Context switches through the primary and the secondary context
 * register, to and from context 0, writes of the context already there,
 * and as-if-user loads at TL 0 and TL 1 (where the softmmu index is the
 * nucleus one either way, and only the TB's flags tell context 0 apart)
 */
static void test_switch(void)
{
    static const Step steps[] = {
        { 0, DMMU_PCTX, 1, LOAD_P, 1 },
        { 0, DMMU_PCTX, 2, LOAD_P, 2 },
        { 0, DMMU_PCTX, 0, LOAD_P, 0 },
        { 0, DMMU_PCTX, 2, LOAD_P, 2 },
        { 0, DMMU_PCTX, 1, LOAD_P, 1 },
        { 0, DMMU_PCTX, 1, LOAD_P, 1 },
        { 0, DMMU_PCTX, 0, LOAD_P, 0 },
        { 0, DMMU_PCTX, 5, LOAD_P, 5 },
        { 0, DMMU_SCTX, 1, LOAD_S, 1 },
        { 0, DMMU_SCTX, 2, LOAD_S, 2 },
        { 0, DMMU_SCTX, 0, LOAD_S, 0 },
        { 0, DMMU_SCTX, 2, LOAD_S, 2 },
        { 0, DMMU_SCTX, 5, LOAD_S, 5 },
        { 0, DMMU_SCTX, 5, LOAD_S, 5 },
        { 0, 0, 0, LOAD_P, 5 },             /* primary still 5 */
        { 0, DMMU_PCTX, 0, LOAD_AIUP, 0 },
        { 0, DMMU_PCTX, 2, LOAD_AIUP, 2 },
        { 0, DMMU_PCTX, 0, LOAD_AIUP, 0 },
        { 1, DMMU_PCTX, 0, LOAD_AIUP, 0 },
        { 1, DMMU_PCTX, 2, LOAD_AIUP, 2 },
        { 1, DMMU_PCTX, 0, LOAD_AIUP, 0 },
        { 1, DMMU_PCTX, 1, LOAD_AIUP, 1 },
        { 0, 0, 0, LOAD_P, 1 },
        { 0, 0, 0, LOAD_S, 5 },
    };
    g_autofree char *prom = write_prom(steps, ARRAY_SIZE(steps), ctxs,
                                       ARRAY_SIZE(ctxs));
    QTestState *qts = qtest_initf("-machine sun4u -accel tcg -nodefaults "
                                  "-bios %s", prom);

    wait_for(qts, RAM_DONE);
    check_loads(qts, steps, ARRAY_SIZE(steps));
    qtest_quit(qts);
    unlink(prom);
}

/*
 * Context 0's entry (D-TLB entry 0) replaced while the primary context is
 * 0: the loads before it leave translations of VA in the context 0
 * indexes (the kernel's at TL 0, the as-if-user one), and the loads after
 * it must see the new page. Then the same for context 2's entry (entry
 * 2), whose translations are in the indexes of a nonzero context.
 */
static void test_replace(void)
{
    static const Step steps[] = {
        { 0, DMMU_PCTX, 0, LOAD_P, 0 },
        { 0, 0, 0, LOAD_AIUP, 0 },
        REPLACE(0, 0, 3),
        { 0, 0, 0, LOAD_P, 3 },
        { 0, 0, 0, LOAD_AIUP, 3 },
        { 1, 0, 0, LOAD_AIUP, 3 },
        REPLACE(0, 0, 4),
        { 0, 0, 0, LOAD_P, 4 },
        { 0, DMMU_PCTX, 2, LOAD_P, 2 },
        { 0, 0, 0, LOAD_AIUP, 2 },
        REPLACE(2, 2, 6),
        { 0, 0, 0, LOAD_P, 6 },
        { 0, 0, 0, LOAD_AIUP, 6 },
        { 0, DMMU_PCTX, 0, LOAD_P, 4 },
    };
    g_autofree char *prom = write_prom(steps, ARRAY_SIZE(steps), ctxs,
                                       ARRAY_SIZE(ctxs));
    QTestState *qts = qtest_initf("-machine sun4u -accel tcg -nodefaults "
                                  "-bios %s", prom);

    wait_for(qts, RAM_DONE);
    check_loads(qts, steps, ARRAY_SIZE(steps));
    qtest_quit(qts);
    unlink(prom);
}

/*
 * Loads through ASI_P and ASI_S at TL 1 see the primary and the secondary
 * context, not the nucleus; the implicit ASI at TL 1 sees context 0
 */
static void test_tl1_asi(void)
{
    static const Step steps[] = {
        { 0, DMMU_PCTX, 2, LOAD_P, 2 },
        { 1, 0, 0, LOAD_PA, 2 },
        { 1, 0, 0, LOAD_P, 0 },
        { 1, DMMU_SCTX, 5, LOAD_S, 5 },
        { 1, 0, 0, LOAD_PA, 2 },
        { 1, DMMU_PCTX, 1, LOAD_PA, 1 },
        { 1, DMMU_SCTX, 0, LOAD_S, 0 },
        { 1, DMMU_PCTX, 0, LOAD_PA, 0 },
        { 1, DMMU_SCTX, 2, LOAD_S, 2 },
        { 1, DMMU_PCTX, 5, LOAD_PA, 5 },
        { 1, 0, 0, LOAD_P, 0 },
        { 0, 0, 0, LOAD_P, 5 },
        { 0, 0, 0, LOAD_S, 2 },
    };
    g_autofree char *prom = write_prom(steps, ARRAY_SIZE(steps), ctxs,
                                       ARRAY_SIZE(ctxs));
    QTestState *qts = qtest_initf("-machine sun4u -accel tcg -nodefaults "
                                  "-bios %s", prom);

    wait_for(qts, RAM_DONE);
    check_loads(qts, steps, ARRAY_SIZE(steps));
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

/*
 * The destination loads the file and resumes before our QMP client has
 * connected, so its RESUME event is lost: poll the status instead.
 */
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
 * Secondary context 5 and primary context 5 on the source, then a
 * migration. On the destination the first loads go through context 5
 * (no context write: the registers came with the machine), then a write
 * of secondary context 0 must flush them (as context 0 is what a CPU
 * that never wrote a context would remember), and so must the writes
 * after it.
 */
static void test_migration(void)
{
    static const Step steps[] = {
        { 0, DMMU_SCTX, 5, LOAD_S, 5 },
        { 0, DMMU_PCTX, 5, LOAD_P, 5 },
        WAIT,
        { 0, 0, 0, LOAD_S, 5 },
        { 0, 0, 0, LOAD_P, 5 },
        { 0, DMMU_SCTX, 0, LOAD_S, 0 },
        { 0, DMMU_PCTX, 2, LOAD_P, 2 },
        { 0, DMMU_SCTX, 5, LOAD_S, 5 },
        { 0, DMMU_SCTX, 2, LOAD_S, 2 },
    };
    g_autofree char *prom = write_prom(steps, ARRAY_SIZE(steps), ctxs,
                                       ARRAY_SIZE(ctxs));
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    QTestState *src, *dst;
    int fd;

    src = qtest_initf("-machine sun4u -accel tcg -nodefaults -bios %s", prom);
    wait_for(src, RAM_READY);

    fd = g_file_open_tmp("sun4u-mmu-context-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    migrate_to_file(src, uri);
    qtest_quit(src);

    dst = qtest_initf("-machine sun4u -accel tcg -nodefaults -bios %s "
                      "-incoming %s", prom, uri);
    wait_running(dst);
    unlink(path);
    g_assert_cmphex(qtest_readq(dst, RAM_DONE), ==, 0);
    qtest_writeq(dst, RAM_GO, 1);
    wait_for(dst, RAM_DONE);
    check_loads(dst, steps, ARRAY_SIZE(steps));
    qtest_quit(dst);
    unlink(prom);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        qtest_add_func("sun4u-mmu-context/switch", test_switch);
        qtest_add_func("sun4u-mmu-context/migration", test_migration);
        qtest_add_func("sun4u-mmu-context/replace", test_replace);
        qtest_add_func("sun4u-mmu-context/tl1-asi", test_tl1_asi);
    }
    return g_test_run();
}
