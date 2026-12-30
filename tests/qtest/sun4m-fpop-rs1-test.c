/*
 * QTest: one-operand FPops with rs1 set on sun4m
 *
 * The FPop1 instructions with one source operand (FMOVs, FNEGs, FSQRTd,
 * the conversions) don't use their rs1 field, and V7 and V8 chips execute
 * them whatever it holds. Plan 9 from Bell Labs' 2nd Edition assembler
 * leaves rs1 = rd there: fitod %f2, %f2 is 0x85a09902. QEMU 8.2 to 11.1
 * took these words only with rs1 0 and raised an illegal instruction trap
 * for any other rs1.
 *
 * A boot PROM enables the FPU, loads the operand into %f2 (and %f3) from
 * RAM, runs one FPop with rs2 %f2 and the case's rs1 and rd, and stores
 * %f<rd> (and %f<rd+1>) to RAM. It must get to the end without a trap,
 * with the right result.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"

/* RAM: the trap marker, the end marker, the operand and the result */
#define RAM_TRAP        0x1020ULL
#define RAM_DONE        0x1024ULL
#define RAM_OUT         0x1050ULL
#define PROM_WORDS      0x200
#define CODE            0x100           /* word index of the code */

/* FPop1: op 2, op3 0x34 */
#define FPOP1(rd, rs1, opf, rs2) \
    (0x81a00000u | ((rd) << 25) | ((rs1) << 14) | ((opf) << 5) | (rs2))

typedef struct FpopCase {
    const char *name;
    unsigned opf, rs1, rd;
    uint32_t in[2];             /* %f2, %f3 */
    uint32_t out[2];            /* %f<rd>, %f<rd+1> */
    unsigned words;             /* result words to check */
} FpopCase;

static const FpopCase cases[] = {
    /* Plan 9's fitod %f2, %f2 (0x85a09902): 7 -> 7.0 */
    { "fitod-rs1-2", 0xc8, 2, 2, { 7, 0 }, { 0x401c0000, 0 }, 2 },
    { "fitod-rs1-0", 0xc8, 0, 4, { 7, 0 }, { 0x401c0000, 0 }, 2 },
    { "fitos-rs1-31", 0xc4, 31, 5, { 0xfffffffd, 0 }, { 0xc0400000 }, 1 },
    { "fstod-rs1-3", 0xc9, 3, 6, { 0x3fc00000, 0 }, { 0x3ff80000, 0 }, 2 },
    { "fdtoi-rs1-30", 0xd2, 30, 5, { 0x40040000, 0 }, { 2 }, 1 },
    { "fmovs-rs1-17", 0x01, 17, 6, { 0x12345678, 0 }, { 0x12345678 }, 1 },
    { "fnegs-rs1-1", 0x05, 1, 4, { 0x3f800000, 0 }, { 0xbf800000 }, 1 },
    { "fsqrtd-rs1-9", 0x2a, 9, 4, { 0x40100000, 0 }, { 0x40000000, 0 }, 2 },
};

/*
 * The PROM: a trap table whose entries store their trap type at RAM_TRAP
 * and stop, and at 0x400 the test. It runs from reset: MMU off, so
 * instructions come from the PROM and data from RAM.
 */
static char *write_prom(const FpopCase *c)
{
    uint32_t code[] = {
        0x03000004,                 /* sethi %hi(0x1000), %g1 */
        0x82106fa0,                 /* or    %g1, 0xfa0, %g1 */
        0x81886000,                 /* wr    %g1, %psr     EF, PIL 15, S, ET */
        0x01000000,                 /* nop */
        0x01000000,                 /* nop */
        0x01000000,                 /* nop */
        0x03000004,                 /* sethi %hi(0x1000), %g1 */
        0x05000000 | (c->in[0] >> 10),      /* sethi %hi(in0), %g2 */
        0x8410a000 | (c->in[0] & 0x3ff),    /* or    %g2, %lo(in0), %g2 */
        0xc4206040,                 /* st    %g2, [%g1 + 0x40] */
        0x05000000 | (c->in[1] >> 10),      /* sethi %hi(in1), %g2 */
        0x8410a000 | (c->in[1] & 0x3ff),    /* or    %g2, %lo(in1), %g2 */
        0xc4206044,                 /* st    %g2, [%g1 + 0x44] */
        0xc5006040,                 /* ld    [%g1 + 0x40], %f2 */
        0xc7006044,                 /* ld    [%g1 + 0x44], %f3 */
        FPOP1(c->rd, c->rs1, c->opf, 2),
        0xc1206050 | (c->rd << 25),         /* st %f<rd>, [%g1 + 0x50] */
        0xc1206054 | ((c->rd + 1) << 25),   /* st %f<rd+1>, [%g1 + 0x54] */
        0x86102001,                 /* mov   1, %g3 */
        0xc6206024,                 /* st    %g3, [%g1 + 0x24]  done */
        0x10800000,                 /* b     . */
        0x01000000,                 /*  nop */
    };
    uint32_t be[PROM_WORDS] = { 0 };
    char *path = NULL;
    int fd, i;

    /* Reset (trap 0): b 0x400 */
    be[0] = cpu_to_be32(0x10800000 | CODE);
    be[1] = cpu_to_be32(0x01000000);
    /* Trap i: store i at RAM_TRAP and stop */
    for (i = 1; i < CODE / 4; i++) {
        be[4 * i] = cpu_to_be32(0x03000004);         /* sethi %hi(0x1000), %g1 */
        be[4 * i + 1] = cpu_to_be32(0x84102000 | i); /* mov   i, %g2 */
        be[4 * i + 2] = cpu_to_be32(0xc4206020);     /* st    %g2, [%g1 + 0x20] */
        be[4 * i + 3] = cpu_to_be32(0x10800000);     /* b     . */
    }
    for (i = 0; i < ARRAY_SIZE(code); i++) {
        be[CODE + i] = cpu_to_be32(code[i]);
    }
    fd = g_file_open_tmp("sun4m-fpop-rs1-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

static void test_fpop_rs1(const void *data)
{
    const FpopCase *c = data;
    g_autofree char *prom = write_prom(c);
    gint64 end = g_get_monotonic_time() + 30 * G_TIME_SPAN_SECOND;
    QTestState *qts = qtest_initf("-machine SS-5 -accel tcg -bios %s", prom);
    unsigned i;

    while (qtest_readl(qts, RAM_TRAP) == 0 &&
           qtest_readl(qts, RAM_DONE) == 0) {
        g_assert_cmpint(g_get_monotonic_time(), <, end);
        g_usleep(1000);
    }
    /* An illegal instruction would be trap type 2 */
    g_assert_cmphex(qtest_readl(qts, RAM_TRAP), ==, 0);
    g_assert_cmpuint(qtest_readl(qts, RAM_DONE), ==, 1);
    for (i = 0; i < c->words; i++) {
        g_assert_cmphex(qtest_readl(qts, RAM_OUT + 4 * i), ==, c->out[i]);
    }
    qtest_quit(qts);
    unlink(prom);
}

int main(int argc, char **argv)
{
    int i;

    g_test_init(&argc, &argv, NULL);

    /* The case from Plan 9's awk is that word exactly */
    g_assert_cmphex(FPOP1(2, 2, 0xc8, 2), ==, 0x85a09902);

    if (qtest_has_accel("tcg")) {
        for (i = 0; i < ARRAY_SIZE(cases); i++) {
            g_autofree char *name =
                g_strdup_printf("sun4m-fpop-rs1/%s", cases[i].name);
            qtest_add_data_func(name, &cases[i], test_fpop_rs1);
        }
    }

    return g_test_run();
}
