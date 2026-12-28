/*
 * QTest: integer instructions that use the FPU's state trap with it off
 *
 * With PSTATE.PEF or FPRS.FEF clear, a MOVcc on a floating-point condition
 * code reads %fsr, and ALIGNADDRESS, ALIGNADDRESS_LITTLE and BMASK write
 * %gsr: they raise fp_disabled (UltraSPARC Architecture 2005, chapter 7).
 * An OS that saves and loads the FPU state lazily depends on it: Linux
 * turns the FPU off after a context switch and loads %fsr and %gsr in its
 * fp_disabled handler. Without the trap the program goes on with another
 * program's condition codes, or loses its alignment offset.
 *
 * Each instruction runs with the FPU off, once by each bit, and with
 * stale values in %fsr and %gsr. The fp_disabled handler loads the right
 * ones, turns the FPU on and retries. MOVcc on %icc and the edge and array
 * instructions use no FPU state and must not trap.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

#define CODE_PA         0x10000ULL
#define TBA_PA          0x20000ULL      /* 32K aligned */
#define VEC_PA(tt)      (TBA_PA + ((tt) << 5))
#define LOG_PA          0x30000ULL      /* count, then one %tpc per trap */
#define RES_OFF         0x400           /* rd and %gsr of each run */
#define FSR_OFF         0x800           /* stale, right */
#define GSR_OFF         0x810           /* stale, right */
#define DONE_OFF        0x820

#define TT_FP_DISABLED  0x20

enum { G0, G1, G2, G3, G4, G5 };

/* privileged registers */
enum { PR_TPC = 0, PR_TSTATE = 2, PR_TBA = 5, PR_PSTATE = 6, PR_TL = 7 };

/* state registers */
#define ASR_FPRS        6
#define ASR_GSR         19

#define PSTATE_PRIV     0x04
#define PSTATE_PEF      0x10
#define TSTATE_PEF      0x1000
#define FPRS_FEF        4

/* the same relation in all four %fcc fields */
#define FSR_FCC(v)      ((uint64_t)(v) << 10 | (uint64_t)(v) << 32 | \
                         (uint64_t)(v) << 34 | (uint64_t)(v) << 36)
#define FCC_L           1
#define FCC_G           2

#define GSR_STALE       0ULL
#define GSR_RIGHT       0x1234567800000078ULL

#define NOP             0x01000000u
#define RETRY           ((2u << 30) | (1 << 25) | (0x3e << 19))
#define BA_SELF         ((8u << 25) | (2 << 22))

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

#define mov_imm(imm, rd)        arith_imm(0x02, G0, imm, rd)
#define add_imm(rs1, imm, rd)   arith_imm(0x00, rs1, imm, rd)
#define add_reg(rs1, rs2, rd)   arith_reg(0x00, rs1, rs2, rd)
#define or_reg(rs1, rs2, rd)    arith_reg(0x02, rs1, rs2, rd)
#define sll_imm(rs1, cnt, rd)   arith_imm(0x25, rs1, cnt, rd)
#define wrpr_imm(imm, pr)       arith_imm(0x32, G0, imm, pr)
#define wrpr_reg(rs1, pr)       arith_imm(0x32, rs1, 0, pr)
#define rdpr(pr, rd)            arith_reg(0x2a, pr, 0, rd)
#define wr_imm(imm, asr)        arith_imm(0x30, G0, imm, asr)
#define wr_reg(rs1, asr)        arith_reg(0x30, rs1, G0, asr)
#define rd_asr(asr, rd)         arith_reg(0x28, asr, 0, rd)

static uint32_t mem_imm(int op3, int rd, int rs1, int imm)
{
    return (3u << 30) | (rd << 25) | (op3 << 19) | (rs1 << 14) | (1 << 13) |
           (imm & 0x1fff);
}

#define ldx_imm(rd, rs1, imm)   mem_imm(0x0b, rd, rs1, imm)
#define stx_imm(rd, rs1, imm)   mem_imm(0x0e, rd, rs1, imm)
#define ldxfsr_imm(rs1, imm)    mem_imm(0x21, 1, rs1, imm)

/* mov<cond> %fcc<n> or (cc 4) %icc, 1, %g4 */
#define MOVCC(cond, cc)         ((2u << 30) | (G4 << 25) | (0x2c << 19) | \
                                 (((cc) >> 2) << 18) | ((cond) << 14) | \
                                 (1 << 13) | (((cc) & 3) << 11) | 1)
#define FCOND_G                 6
#define COND_A                  8

/* a VIS instruction on %g2 and %g3, result in %g4 */
#define VIS(opf)                ((2u << 30) | (G4 << 25) | (0x36 << 19) | \
                                 (G2 << 14) | ((opf) << 5) | G3)
#define RS1                     0x1001
#define RS2                     2

typedef struct Insn {
    const char *name;
    uint32_t insn;
    bool traps;
    uint64_t rd, gsr;       /* %gsr counts only after a trap */
} Insn;

static const Insn vis1[] = {
    { "movg %fcc0", MOVCC(FCOND_G, 0), true, 1, GSR_RIGHT },
    { "movg %fcc1", MOVCC(FCOND_G, 1), true, 1, GSR_RIGHT },
    { "movg %fcc2", MOVCC(FCOND_G, 2), true, 1, GSR_RIGHT },
    { "movg %fcc3", MOVCC(FCOND_G, 3), true, 1, GSR_RIGHT },
    { "alignaddr", VIS(0x18), true, 0x1000, GSR_RIGHT | 3 },
    { "alignaddrl", VIS(0x1a), true, 0x1000, GSR_RIGHT | 5 },
    { "mova %icc", MOVCC(COND_A, 4), false, 1, GSR_STALE },
    { "edge8", VIS(0x00), false, 0x7f, GSR_STALE },
    { "array8", VIS(0x10), false, 2, GSR_STALE },
};

static const Insn vis2[] = {
    { "bmask", VIS(0x19), true, 0x1003, 0x0000100300000078ULL },
};

typedef struct Prog {
    uint32_t w[512];
    int n;
} Prog;

static int emit(Prog *p, uint32_t insn)
{
    g_assert_cmpint(p->n, <, ARRAY_SIZE(p->w));
    p->w[p->n] = insn;
    return p->n++;
}

static void load(QTestState *qts, uint64_t pa, const Prog *p)
{
    for (int i = 0; i < p->n; i++) {
        qtest_writel(qts, pa + 4 * i, p->w[i]);
    }
}

/* Run each instruction with FPRS.FEF clear, then with PSTATE.PEF clear */
static void write_program(QTestState *qts, const Insn *t, int n, uint64_t *tpc)
{
    Prog p = { .n = 0 };

    /* out of the reset's alternate globals first */
    emit(&p, wrpr_imm(PSTATE_PRIV | PSTATE_PEF, PR_PSTATE));
    emit(&p, wrpr_imm(0, PR_TL));
    emit(&p, sethi(TBA_PA, G1));
    emit(&p, wrpr_reg(G1, PR_TBA));
    emit(&p, sethi(LOG_PA, G1));

    for (int i = 0; i < 2 * n; i++) {
        emit(&p, wrpr_imm(PSTATE_PRIV | PSTATE_PEF, PR_PSTATE));
        emit(&p, wr_imm(FPRS_FEF, ASR_FPRS));
        emit(&p, ldxfsr_imm(G1, FSR_OFF));
        emit(&p, ldx_imm(G5, G1, GSR_OFF));
        emit(&p, wr_reg(G5, ASR_GSR));
        emit(&p, sethi(RS1, G2));
        emit(&p, add_imm(G2, RS1 & 0x3ff, G2));
        emit(&p, mov_imm(RS2, G3));
        emit(&p, mov_imm(0, G4));
        emit(&p, i & 1 ? wrpr_imm(PSTATE_PRIV, PR_PSTATE)
                       : wr_imm(0, ASR_FPRS));
        tpc[i] = CODE_PA + 4 * emit(&p, t[i / 2].insn);
        emit(&p, wrpr_imm(PSTATE_PRIV | PSTATE_PEF, PR_PSTATE));
        emit(&p, wr_imm(FPRS_FEF, ASR_FPRS));
        emit(&p, rd_asr(ASR_GSR, G5));
        emit(&p, stx_imm(G4, G1, RES_OFF + 16 * i));
        emit(&p, stx_imm(G5, G1, RES_OFF + 16 * i + 8));
    }
    emit(&p, mov_imm(1, G4));
    emit(&p, stx_imm(G4, G1, DONE_OFF));
    emit(&p, BA_SELF);
    emit(&p, NOP);
    load(qts, CODE_PA, &p);
}

/* Log %tpc, load the right %fsr and %gsr, turn the FPU on both ways, retry */
static void write_handler(QTestState *qts)
{
    Prog p = { .n = 0 };

    emit(&p, sethi(LOG_PA, G1));
    emit(&p, ldx_imm(G2, G1, 0));
    emit(&p, add_imm(G2, 1, G2));
    emit(&p, stx_imm(G2, G1, 0));
    emit(&p, sll_imm(G2, 3, G2));
    emit(&p, add_reg(G1, G2, G2));
    emit(&p, rdpr(PR_TPC, G3));
    emit(&p, stx_imm(G3, G2, 0));
    emit(&p, wr_imm(FPRS_FEF, ASR_FPRS));
    emit(&p, ldxfsr_imm(G1, FSR_OFF + 8));
    emit(&p, ldx_imm(G2, G1, GSR_OFF + 8));
    emit(&p, wr_reg(G2, ASR_GSR));
    emit(&p, rdpr(PR_TSTATE, G2));
    emit(&p, sethi(TSTATE_PEF, G3));
    emit(&p, or_reg(G2, G3, G2));
    emit(&p, wrpr_reg(G2, PR_TSTATE));
    emit(&p, RETRY);
    load(qts, VEC_PA(TT_FP_DISABLED), &p);
}

/* PROM: at the power-on reset vector (+ 0x20), jump to the program */
static char *write_prom(void)
{
    uint32_t be[16] = { 0 };
    char *path = NULL;
    int fd;

    be[8] = cpu_to_be32(sethi(CODE_PA, G1));
    be[9] = cpu_to_be32(arith_imm(0x38, G1, 0, G0));    /* jmpl %g1 */
    be[10] = cpu_to_be32(NOP);
    fd = g_file_open_tmp("sun4u-fpdisabled-XXXXXX.bin", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

static void run(const char *extra, const Insn *t, int n)
{
    g_autofree char *prom = write_prom();
    QTestState *qts = qtest_initf("-machine sun4u -accel tcg -nodefaults "
                                  "-bios %s -S %s", prom, extra);
    uint64_t tpc[32], traps = 0;

    g_assert_cmpint(2 * n, <=, ARRAY_SIZE(tpc));
    write_program(qts, t, n, tpc);
    write_handler(qts);
    qtest_writeq(qts, LOG_PA + FSR_OFF, FSR_FCC(FCC_L));
    qtest_writeq(qts, LOG_PA + FSR_OFF + 8, FSR_FCC(FCC_G));
    qtest_writeq(qts, LOG_PA + GSR_OFF, GSR_STALE);
    qtest_writeq(qts, LOG_PA + GSR_OFF + 8, GSR_RIGHT);
    qtest_qmp_assert_success(qts, "{'execute': 'cont'}");
    for (int i = 0; i < 500 && !qtest_readq(qts, LOG_PA + DONE_OFF); i++) {
        g_usleep(10 * 1000);
    }
    g_assert_cmphex(qtest_readq(qts, LOG_PA + DONE_OFF), ==, 1);

    for (int i = 0; i < 2 * n; i++) {
        const Insn *in = &t[i / 2];
        uint64_t rd = qtest_readq(qts, LOG_PA + RES_OFF + 16 * i);
        uint64_t gsr = qtest_readq(qts, LOG_PA + RES_OFF + 16 * i + 8);
        bool trapped = traps < qtest_readq(qts, LOG_PA) &&
                       qtest_readq(qts, LOG_PA + 8 + 8 * traps) == tpc[i];

        g_test_message("%s, %s clear: %s, rd 0x%" PRIx64 " gsr 0x%" PRIx64,
                       in->name, i & 1 ? "PSTATE.PEF" : "FPRS.FEF",
                       trapped ? "fp_disabled" : "no trap", rd, gsr);
        traps += trapped;
        if (trapped != in->traps || rd != in->rd || gsr != in->gsr) {
            g_test_fail();
        }
    }
    g_assert_cmpuint(qtest_readq(qts, LOG_PA), ==, traps);
    qtest_quit(qts);
    unlink(prom);
}

static void test_vis1(void)
{
    run("", vis1, ARRAY_SIZE(vis1));
}

static void test_vis2(void)
{
    run("-cpu Sun-UltraSparc-III", vis2, ARRAY_SIZE(vis2));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_accel("tcg")) {
        qtest_add_func("/sun4u/fp-disabled/movfcc-alignaddr", test_vis1);
        qtest_add_func("/sun4u/fp-disabled/bmask", test_vis2);
    }
    return g_test_run();
}
