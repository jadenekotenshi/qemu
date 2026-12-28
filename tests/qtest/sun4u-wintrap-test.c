/*
 * QTest: register window traps on sun4u
 *
 * save, restore, return and flushw raise the spill and fill traps from
 * their helpers. The translator stores pc and npc before it calls them,
 * and the helpers raise the trap without unwinding the TB (pve-qemu
 * wsh/0450), so the stored npc must be right wherever the instruction
 * sits: after a plain instruction, in the delay slot of a conditional
 * branch taken and not taken, in the delay slot of a jmpl (a dynamic
 * npc), and as return.
 *
 * The PROM jumps to a program in RAM with the MMU off. It sets TL 0, a
 * trap table and the window registers so that each window instruction
 * traps once. The spill_0_normal and fill_0_normal handlers log %tt,
 * %tpc, %tnpc and %cwp, then saved or restored and retry. The test
 * checks the log and the values the instructions wrote once retried.
 * The second case runs the same program under -icount, where the
 * helpers still unwind.
 *
 * Copyright (c) 2026 Hans Christian Winther-Sorensen
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

#define CODE_PA         0x10000ULL
#define TBA_PA          0x20000ULL      /* 32K aligned */
#define SPILL0_PA       (TBA_PA + (0x80 << 5))
#define FILL0_PA        (TBA_PA + (0xc0 << 5))
#define LOG_PA          0x30000ULL      /* count, then 32-byte entries */
#define RES_OFF         0x800           /* results, from LOG_PA */
#define RES_PA          (LOG_PA + RES_OFF)
#define DONE_OFF        (RES_OFF + 0x100)

enum { G0, G1, G2, G3, G4, G5, G6, G7 };
#define L0 16
#define L1 17
#define L2 18

/* privileged registers */
enum { PR_TPC = 0, PR_TNPC = 1, PR_TT = 3, PR_TBA = 5, PR_PSTATE = 6,
       PR_TL = 7, PR_CWP = 9, PR_CANSAVE = 10, PR_CANRESTORE = 11,
       PR_CLEANWIN = 12, PR_OTHERWIN = 13, PR_WSTATE = 14 };

#define NOP             0x01000000u

static uint32_t sethi(uint32_t v, int rd)
{
    return (rd << 25) | (4 << 22) | (v >> 10);
}

static uint32_t arith_imm(int op3, int rs1, int imm, int rd)
{
    return (2u << 30) | (rd << 25) | (op3 << 19) | (rs1 << 14) | (1 << 13) |
           (imm & 0x1fff);
}

static uint32_t arith_reg(int op3, int rs1, int rs2, int rd)
{
    return (2u << 30) | (rd << 25) | (op3 << 19) | (rs1 << 14) | rs2;
}

#define or_imm(rs1, imm, rd)    arith_imm(0x02, rs1, imm, rd)
#define mov_imm(imm, rd)        or_imm(G0, imm, rd)
#define add_imm(rs1, imm, rd)   arith_imm(0x00, rs1, imm, rd)
#define add_reg(rs1, rs2, rd)   arith_reg(0x00, rs1, rs2, rd)
#define subcc_imm(rs1, imm)     arith_imm(0x14, rs1, imm, G0)
#define jmpl_imm(rs1, imm, rd)  arith_imm(0x38, rs1, imm, rd)
#define return_imm(rs1, imm)    arith_imm(0x39, rs1, imm, 0)
#define save_imm(rs1, imm, rd)  arith_imm(0x3c, rs1, imm, rd)
#define restore_imm(rs1, imm, rd) arith_imm(0x3d, rs1, imm, rd)
#define wrpr_imm(imm, pr)       arith_imm(0x32, G0, imm, pr)
#define wrpr_reg(rs1, pr)       arith_imm(0x32, rs1, 0, pr)
#define rdpr(pr, rd)            ((2u << 30) | ((rd) << 25) | (0x2a << 19) | \
                                 ((pr) << 14))
#define SAVED                   ((2u << 30) | (0 << 25) | (0x31 << 19))
#define RESTORED                ((2u << 30) | (1 << 25) | (0x31 << 19))
#define RETRY                   ((2u << 30) | (1 << 25) | (0x3e << 19))
#define FLUSHW                  ((2u << 30) | (0x2b << 19))

static uint32_t sllx_imm(int rs1, int cnt, int rd)
{
    return (2u << 30) | (rd << 25) | (0x25 << 19) | (rs1 << 14) | (1 << 13) |
           (1 << 12) | cnt;
}

static uint32_t mem_imm(int op3, int rd, int rs1, int imm)
{
    return (3u << 30) | (rd << 25) | (op3 << 19) | (rs1 << 14) | (1 << 13) |
           (imm & 0x1fff);
}

#define ldx_imm(rd, rs1, imm)   mem_imm(0x0b, rd, rs1, imm)
#define stx_imm(rd, rs1, imm)   mem_imm(0x0e, rd, rs1, imm)

/* Bicc cond from word index from to word index to */
static uint32_t bicc_to(int cond, int from, int to)
{
    return (cond << 25) | (2 << 22) | ((to - from) & 0x3fffff);
}

#define COND_A  8
#define COND_E  1

typedef struct Prog {
    uint32_t w[256];
    int n;
} Prog;

static int emit(Prog *p, uint32_t insn)
{
    g_assert_cmpint(p->n, <, ARRAY_SIZE(p->w));
    p->w[p->n] = insn;
    return p->n++;
}

static uint64_t pa_of(int idx)
{
    return CODE_PA + 4 * idx;
}

/* What the log must hold: one entry per trap */
typedef struct Expect {
    uint64_t tt, tpc, tnpc;
} Expect;

typedef struct Built {
    Expect exp[16];
    int nexp;
    struct {
        int off;
        uint64_t val;
    } res[8];
    int nres;
} Built;

static void expect(Built *b, uint64_t tt, uint64_t tpc, uint64_t tnpc)
{
    b->exp[b->nexp++] = (Expect){ tt, tpc, tnpc };
}

static void result(Built *b, int off, uint64_t val)
{
    b->res[b->nres].off = off;
    b->res[b->nres++].val = val;
}

/* Set %cansave and %canrestore (otherwin 0, cleanwin 7) */
static void windows(Prog *p, int cansave, int canrestore)
{
    emit(p, wrpr_imm(cansave, PR_CANSAVE));
    emit(p, wrpr_imm(canrestore, PR_CANRESTORE));
}

/* Store rd to the result at RES_OFF + off; %g1 holds LOG_PA */
static void store_res(Prog *p, int rd, int off)
{
    emit(p, stx_imm(rd, G1, RES_OFF + off));
}

static void write_program(QTestState *qts, Built *b)
{
    Prog p = { .n = 0 };
    int i, br, tgt, s;

    /* TL 0, the trap table, privileged without AG, RED or IE */
    emit(&p, wrpr_imm(0, PR_TL));
    emit(&p, sethi(TBA_PA, G1));
    emit(&p, wrpr_reg(G1, PR_TBA));
    emit(&p, wrpr_imm(4, PR_PSTATE));
    emit(&p, wrpr_imm(0, PR_WSTATE));
    emit(&p, wrpr_imm(0, PR_OTHERWIN));
    emit(&p, wrpr_imm(7, PR_CLEANWIN));
    emit(&p, wrpr_imm(0, PR_CWP));
    emit(&p, sethi(LOG_PA, G1));

    /* 1: a save after a plain instruction */
    windows(&p, 0, 6);
    s = emit(&p, save_imm(G0, 5, L0));
    expect(b, 0x80, pa_of(s), pa_of(s + 1));
    store_res(&p, L0, 0x00);
    result(b, 0x00, 5);

    /* 2: a save in the delay slot of a taken be */
    windows(&p, 0, 6);
    emit(&p, mov_imm(1, G2));
    emit(&p, subcc_imm(G2, 1));
    br = emit(&p, 0);
    s = emit(&p, save_imm(G0, 7, L1));
    emit(&p, mov_imm(0x77, L1));            /* skipped */
    tgt = emit(&p, NOP);
    p.w[br] = bicc_to(COND_E, br, tgt);
    expect(b, 0x80, pa_of(s), pa_of(tgt));
    store_res(&p, L1, 0x08);
    result(b, 0x08, 7);

    /* 3: a save in the delay slot of a be not taken */
    windows(&p, 0, 6);
    emit(&p, subcc_imm(G2, 2));
    br = emit(&p, 0);
    s = emit(&p, save_imm(G0, 9, L2));
    store_res(&p, L2, 0x10);
    emit(&p, mov_imm(0x99, L2));
    tgt = emit(&p, NOP);
    p.w[br] = bicc_to(COND_E, br, tgt);
    expect(b, 0x80, pa_of(s), pa_of(s + 1));
    result(b, 0x10, 9);

    /* 4: a restore in the delay slot of a jmpl (ret; restore) */
    windows(&p, 6, 0);
    i = emit(&p, sethi(CODE_PA, G5));
    emit(&p, 0);                            /* or %g5, target, %g5 */
    emit(&p, jmpl_imm(G5, 0, G0));
    s = emit(&p, restore_imm(G0, 11, G3));
    emit(&p, mov_imm(0x55, G3));            /* skipped */
    tgt = emit(&p, NOP);
    p.w[i + 1] = or_imm(G5, (int)(pa_of(tgt) & 0x3ff), G5);
    g_assert_cmphex(pa_of(tgt) & ~0x3ffULL, ==, CODE_PA);
    expect(b, 0xc0, pa_of(s), pa_of(tgt));
    store_res(&p, G3, 0x18);
    result(b, 0x18, 11);

    /* 5: flushw with two windows to spill: two traps, both at flushw */
    windows(&p, 4, 2);
    s = emit(&p, FLUSHW);
    expect(b, 0x80, pa_of(s), pa_of(s + 1));
    expect(b, 0x80, pa_of(s), pa_of(s + 1));
    emit(&p, rdpr(PR_CANSAVE, G3));
    store_res(&p, G3, 0x20);
    result(b, 0x20, 6);

    /* 6: return with nothing to restore */
    windows(&p, 6, 0);
    i = emit(&p, sethi(CODE_PA, G5));
    emit(&p, 0);
    s = emit(&p, return_imm(G5, 0));
    emit(&p, mov_imm(13, G3));              /* the delay slot */
    emit(&p, mov_imm(0x33, G3));            /* skipped */
    tgt = emit(&p, NOP);
    p.w[i + 1] = or_imm(G5, (int)(pa_of(tgt) & 0x3ff), G5);
    expect(b, 0xc0, pa_of(s), pa_of(s + 1));
    store_res(&p, G3, 0x28);
    result(b, 0x28, 13);

    /* done */
    emit(&p, mov_imm(1, G4));
    emit(&p, stx_imm(G4, G1, DONE_OFF));
    i = emit(&p, 0);
    p.w[i] = bicc_to(COND_A, i, i);
    emit(&p, NOP);

    for (i = 0; i < p.n; i++) {
        qtest_writel(qts, CODE_PA + 4 * i, p.w[i]);
    }
}

/* spill_0_normal and fill_0_normal: log the trap, then saved/restored, retry */
static void write_handler(QTestState *qts, uint64_t pa, bool spill)
{
    const uint32_t h[] = {
        sethi(LOG_PA, G1),
        ldx_imm(G2, G1, 0),
        sllx_imm(G2, 5, G3),
        add_reg(G1, G3, G3),
        rdpr(PR_TT, G4),
        stx_imm(G4, G3, 32),
        rdpr(PR_TPC, G4),
        stx_imm(G4, G3, 40),
        rdpr(PR_TNPC, G4),
        stx_imm(G4, G3, 48),
        rdpr(PR_CWP, G4),
        stx_imm(G4, G3, 56),
        add_imm(G2, 1, G2),
        stx_imm(G2, G1, 0),
        spill ? SAVED : RESTORED,
        RETRY,
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(h); i++) {
        qtest_writel(qts, pa + 4 * i, h[i]);
    }
}

/* PROM: at the power-on reset vector (+ 0x20), jump to the program */
static char *write_prom(void)
{
    uint32_t be[16] = { 0 };
    char *path = NULL;
    int fd;

    be[8] = cpu_to_be32(sethi(CODE_PA, G1));
    be[9] = cpu_to_be32(jmpl_imm(G1, 0, G0));
    be[10] = cpu_to_be32(NOP);
    fd = g_file_open_tmp("sun4u-wintrap-XXXXXX.bin", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

static void run(const char *extra)
{
    g_autofree char *prom = write_prom();
    QTestState *qts = qtest_initf("-machine sun4u -accel tcg -nodefaults "
                                  "-bios %s -S %s", prom, extra);
    Built b = { .nexp = 0 };
    uint64_t n;
    int i;

    write_program(qts, &b);
    write_handler(qts, SPILL0_PA, true);
    write_handler(qts, FILL0_PA, false);
    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");
    for (i = 0; i < 500 && !qtest_readq(qts, LOG_PA + DONE_OFF); i++) {
        g_usleep(10 * 1000);
    }
    n = MIN(qtest_readq(qts, LOG_PA), 16);
    for (i = 0; i < (int)n; i++) {
        uint64_t e = LOG_PA + 32 + 32 * i;

        g_test_message("trap %d: tt 0x%" PRIx64 " tpc 0x%" PRIx64
                       " tnpc 0x%" PRIx64 " cwp %" PRIu64, i,
                       qtest_readq(qts, e), qtest_readq(qts, e + 8),
                       qtest_readq(qts, e + 16), qtest_readq(qts, e + 24));
    }
    g_assert_cmphex(qtest_readq(qts, LOG_PA + DONE_OFF), ==, 1);
    g_assert_cmpuint(qtest_readq(qts, LOG_PA), ==, b.nexp);
    for (i = 0; i < b.nexp; i++) {
        uint64_t e = LOG_PA + 32 + 32 * i;

        g_assert_cmphex(qtest_readq(qts, e), ==, b.exp[i].tt);
        g_assert_cmphex(qtest_readq(qts, e + 8), ==, b.exp[i].tpc);
        g_assert_cmphex(qtest_readq(qts, e + 16), ==, b.exp[i].tnpc);
    }
    for (i = 0; i < b.nres; i++) {
        g_assert_cmphex(qtest_readq(qts, RES_PA + b.res[i].off), ==,
                        b.res[i].val);
    }
    qtest_quit(qts);
    unlink(prom);
}

static void test_wintrap(void)
{
    run("");
}

static void test_wintrap_icount(void)
{
    run("-icount shift=0");
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        qtest_add_func("/sun4u/wintrap/npc", test_wintrap);
        qtest_add_func("/sun4u/wintrap/npc-icount", test_wintrap_icount);
    }
    return g_test_run();
}
