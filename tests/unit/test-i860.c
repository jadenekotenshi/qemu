/*
 * Tests for the i860 interpreter of the NeXTdimension
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Small programs, assembled by the functions below, run in 64 kB of memory
 * at address 0; the trap vector at 0xffffff00 is in its last page. The
 * memory is on a big-endian 64-bit bus, as on the NeXTdimension: the
 * instruction at address 0 is in bytes 4 to 7.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "fpu/softfloat.h"
#include "hw/display/i860/i860.h"

#define MEM_SIZE    0x10000
#define DEVICE      0x80000000u

static uint8_t mem[MEM_SIZE] QEMU_ALIGNED(4096);
static uint8_t dirty[MEM_SIZE / I860_PAGE_SIZE];
static uint32_t device_addr, device_val;
static unsigned device_size;
static I860State cpu;
static uint32_t org;

static uint8_t *test_map(void *opaque, uint32_t addr, uint8_t **d)
{
    if (addr >= DEVICE && addr < 0xf0000000u) {
        return NULL;
    }
    addr %= MEM_SIZE;
    *d = &dirty[addr / I860_PAGE_SIZE];
    return mem + addr;
}

static uint32_t test_read(void *opaque, uint32_t addr, unsigned size)
{
    device_addr = addr;
    device_size = size;
    return 0x11223344u >> (32 - 8 * size);
}

static void test_write(void *opaque, uint32_t addr, uint32_t val,
                       unsigned size)
{
    device_addr = addr;
    device_size = size;
    device_val = val;
}

static uint8_t test_fetch8(void *opaque, uint32_t addr)
{
    return mem[addr % MEM_SIZE];
}

static const I860BusOps test_ops = {
    .map = test_map,
    .read = test_read,
    .write = test_write,
    .fetch8 = test_fetch8,
};

/* ---- a small assembler ---- */

static void put(uint32_t insn)
{
    stl_be_p(mem + (org ^ 4), insn);
    org += 4;
}

static uint32_t rrr(int op, int s1, int s2, int d)
{
    return ((uint32_t)op << 26) | (s2 << 21) | (d << 16) | (s1 << 11);
}

static uint32_t rri(int op, int imm, int s2, int d)
{
    return ((uint32_t)op << 26) | (s2 << 21) | (d << 16) | (imm & 0xffff);
}

/* 16-bit immediate in two pieces: st and the near branches */
static uint32_t split(int op, int imm, int s1, int s2)
{
    return ((uint32_t)op << 26) | (s2 << 21) | ((imm & 0xf800) << 5) |
           (s1 << 11) | (imm & 0x7ff);
}

static uint32_t far_branch(int op, uint32_t from, uint32_t to)
{
    return ((uint32_t)op << 26) | (((to - from - 4) >> 2) & 0x03ffffff);
}

static uint32_t near_branch(int op, uint32_t from, uint32_t to, int s1, int s2)
{
    return split(op, (int32_t)(to - from - 4) >> 2, s1, s2);
}

static uint32_t fop(int op, int flags, int s1, int s2, int d)
{
    return rrr(0x12, s1, s2, d) | flags | op;
}

#define NOP         0xa0000000u
#define FNOP        0xb0000000u
#define TRAP        rrr(0x11, 0, 0, 0)
#define SS          0x000
#define SD          0x080
#define DD          0x180
#define DUAL        0x200
#define PIPE        0x400
#define ADDS(i, s, d)   rri(0x25, i, s, d)
#define OR(i, s, d)     rri(0x39, i, s, d)
#define ORH(i, s, d)    rri(0x3b, i, s, d)
#define LDC(c, d)       rrr(0x0c, 0, c, d)
#define STC(s, c)       rrr(0x0e, s, c, 0)
#define LDL(i, b, d)    rri(0x05, (i) | 1, b, d)
#define STL(s, i, b)    split(0x07, (i) | 1, s, b)
#define FLDD(i, b, d)   rri(0x09, i, b, d)
#define FSTD(f, i, b)   rri(0x0b, i, b, f)
#define BRI(r)          rrr(0x10, r, 0, 0)

static void start(void)
{
    memset(mem, 0, sizeof(mem));
    memset(dirty, 0, sizeof(dirty));
    i860_init(&cpu, &test_ops, NULL);
    /* any trap ends the program: the handler waits there */
    org = 0xff00;
    put(far_branch(0x1a, 0xff00, 0xff00));
    put(NOP);
    cpu.pc = 0;
    org = 0;
}

static void run(void)
{
    cpu.spinning = false;
    for (int i = 0; i < 1000 && !cpu.spinning; i++) {
        i860_run(&cpu, 100);
    }
    g_assert_true(cpu.spinning);
}

static uint32_t psr(void)
{
    return cpu.cr[I860_CR_PSR];
}

static uint32_t f32(float f)
{
    uint32_t u;

    memcpy(&u, &f, 4);
    return u;
}

static void set_d(int n, double d)
{
    uint64_t u;

    memcpy(&u, &d, 8);
    cpu.f[n] = u;
    cpu.f[n + 1] = u >> 32;
}

static double get_d(int n)
{
    uint64_t u = ((uint64_t)cpu.f[n + 1] << 32) | cpu.f[n];
    double d;

    memcpy(&d, &u, 8);
    return d;
}

/* unsigned, unlike what ldl_be_p gives */
static uint32_t peek32(const void *p)
{
    return ldl_be_p(p);
}

/* ---- tests ---- */

static void test_reset(void)
{
    start();
    i860_reset(&cpu, false);
    g_assert_cmphex(cpu.pc, ==, 0xffffff00);
    g_assert_cmphex(psr(), ==, 0);
    g_assert_cmphex(cpu.cr[I860_CR_EPSR] & 0xff, ==, 1);
}

static void test_integer(void)
{
    static const struct {
        int op;
        uint32_t a, b, r;
        bool cc, of;
    } t[] = {
        /* r = a op b, a being src1 */
        { 0x20, 1, 2, 3, false, false },                     /* addu */
        { 0x20, 0xffffffff, 1, 0, true, true },
        { 0x22, 5, 3, 2, true, false },                      /* subu */
        { 0x22, 3, 5, 0xfffffffe, false, true },
        { 0x24, 0x7fffffff, 1, 0x80000000, false, true },    /* adds */
        { 0x24, 0xffffffff, 1, 0, false, false },
        { 0x24, 0xfffffffe, 1, 0xffffffff, true, false },
        { 0x24, 0x80000000, 0x7fffffff, 0xffffffff, false, false },
        { 0x26, 0x80000000, 1, 0x7fffffff, true, true },     /* subs */
        { 0x26, 5, 5, 0, false, false },
        { 0x30, 0xf0, 0x0f, 0, true, false },                /* and */
        { 0x34, 0xf0, 0xff, 0x0f, false, false },            /* andnot */
        { 0x38, 0xf0, 0x0f, 0xff, false, false },            /* or */
        { 0x3c, 0xff, 0xff, 0, true, false },                /* xor */
    };

    for (int i = 0; i < ARRAY_SIZE(t); i++) {
        start();
        cpu.r[4] = t[i].a;
        cpu.r[5] = t[i].b;
        put(rrr(t[i].op, 4, 5, 6));
        put(TRAP);
        run();
        g_assert_cmphex(cpu.r[6], ==, t[i].r);
        g_assert_cmpint(!!(psr() & I860_PSR_CC), ==, t[i].cc);
        g_assert_cmpint(!!(cpu.cr[I860_CR_EPSR] & I860_EPSR_OF), ==,
                        t[i].of);
    }

    /* shr sets the count of shrd; r0 stays 0 */
    start();
    cpu.r[4] = 0x12345678;
    cpu.r[5] = 0x9abcdef0;
    put(rri(0x2b, 8, 0, 0));        /* shr 8,r0,r0 */
    put(rrr(0x2c, 4, 5, 6));        /* shrd r4,r5,r6 */
    put(rri(0x2f, 4, 5, 7));        /* shra 4,r5,r7 */
    put(rri(0x29, 4, 5, 8));        /* shl 4,r5,r8 */
    put(ADDS(1, 0, 0));
    put(TRAP);
    run();
    g_assert_cmphex(cpu.r[6], ==, 0x789abcde);
    g_assert_cmphex(cpu.r[7], ==, 0xf9abcdef);
    g_assert_cmphex(cpu.r[8], ==, 0xabcdef00);
    g_assert_cmphex(cpu.r[0], ==, 0);
}

static void test_branches(void)
{
    /* bla: a loop of five, with the delay slot in each round */
    start();
    cpu.r[4] = -1;
    cpu.r[5] = 4;
    put(near_branch(0x2d, 0, 8, 4, 5));
    put(NOP);
    put(ADDS(1, 6, 6));
    put(near_branch(0x2d, 12, 8, 4, 5));
    put(ADDS(1, 7, 7));
    put(TRAP);
    run();
    g_assert_cmpint(cpu.r[6], ==, 5);
    g_assert_cmpint(cpu.r[7], ==, 5);

    /* call and return; bc.t not taken skips its delay slot */
    start();
    put(far_branch(0x1b, 0, 0x100));
    put(ADDS(1, 6, 6));
    put(OR(1, 0, 8));               /* clears CC */
    put(far_branch(0x1d, 12, 0x200));
    put(ADDS(1, 9, 9));
    put(TRAP);
    org = 0x100;
    put(BRI(1));
    put(ADDS(1, 7, 7));
    run();
    g_assert_cmphex(cpu.r[1], ==, 8);
    g_assert_cmpint(cpu.r[6], ==, 1);
    g_assert_cmpint(cpu.r[7], ==, 1);
    g_assert_cmpint(cpu.r[8], ==, 1);
    g_assert_cmpint(cpu.r[9], ==, 0);
}

static void test_memory(void)
{
    /* little-endian: address 0 is the low byte lane, at the far end */
    start();
    cpu.r[4] = 0x1000;
    cpu.r[5] = 0x80818283;
    put(STL(5, 0, 4));
    put(rri(0x01, 0, 4, 6));        /* ld.b 0(r4),r6 */
    put(rri(0x05, 2, 4, 7));        /* ld.s 2(r4),r7 */
    put(TRAP);
    run();
    g_assert_cmphex(peek32(mem + 0x1004), ==, 0x80818283);
    g_assert_cmphex(cpu.r[6], ==, 0xffffff83);
    g_assert_cmphex(cpu.r[7], ==, 0xffff8081);
    g_assert_cmpint(dirty[1], ==, 1);
    g_assert_cmpint(dirty[2], ==, 0);

    /* big-endian; a double is the same in both, and its even half is low */
    start();
    cpu.cr[I860_CR_EPSR] |= I860_EPSR_BE;
    cpu.r[4] = 0x1000;
    cpu.r[5] = 0x80818283;
    put(STL(5, 0, 4));
    put(rri(0x01, 0, 4, 6));
    put(rri(0x09, 1, 4, 8));        /* fld.d 0(r4)++,f8 */
    put(FSTD(8, 16, 4));
    put(TRAP);
    stl_be_p(mem + 0x1004, 0x01020304);
    run();
    g_assert_cmphex(peek32(mem + 0x1000), ==, 0x80818283);
    g_assert_cmphex(cpu.r[6], ==, 0xffffff80);
    g_assert_cmphex(cpu.f[9], ==, 0x80818283);
    g_assert_cmphex(cpu.f[8], ==, 0x01020304);
    g_assert_true(ldq_be_p(mem + 0x1010) == 0x8081828301020304ull);

    /* a device sees the address of the byte lanes */
    start();
    cpu.r[4] = DEVICE;
    cpu.r[5] = 0xaabbccdd;
    put(LDL(8, 4, 6));
    put(STL(5, 0, 4));
    put(TRAP);
    run();
    g_assert_cmphex(cpu.r[6], ==, 0x11223344);
    g_assert_cmphex(device_addr, ==, DEVICE + 4);
    g_assert_cmphex(device_val, ==, 0xaabbccdd);
    g_assert_cmpint(device_size, ==, 4);

    /* a misaligned load traps, and leaves its registers alone */
    start();
    cpu.r[4] = 0x1002;
    cpu.r[6] = 77;
    put(rri(0x09, 0 | 1, 4, 8));
    run();
    g_assert_cmphex(psr() & I860_PSR_TRAPS, ==, I860_PSR_DAT);
    g_assert_cmphex(cpu.r[4], ==, 0x1002);

    /* but autoincrement has happened: the trap handler takes it back */
    start();
    cpu.r[4] = 0x1002;
    cpu.f[6] = 77;
    put(rri(0x09, 8 | 3, 4, 6));    /* fld.l 8(r4)++,f6 */
    run();
    g_assert_cmphex(psr() & I860_PSR_TRAPS, ==, I860_PSR_DAT);
    g_assert_cmphex(cpu.r[4], ==, 0x100a);
    g_assert_cmpint(cpu.f[6], ==, 77);
}

static void test_pst(void)
{
    /* 16-bit pixels: PM bits 0 and 3, the outer two; then PM moves on */
    start();
    cpu.cr[I860_CR_PSR] = (0x29u << 24) | (1 << 22);
    cpu.r[4] = 0x1000;
    cpu.f[8] = 0x22221111;
    cpu.f[9] = 0x44443333;
    put(rri(0x0f, 0, 4, 8));
    put(TRAP);
    run();
    g_assert_true(ldq_be_p(mem + 0x1000) == 0x4444000000001111ull);
    g_assert_cmphex(psr() >> 24, ==, 0x02);
}

static void test_fp_scalar(void)
{
    start();
    cpu.f[8] = f32(1.5f);
    cpu.f[9] = f32(2.25f);
    set_d(10, 3.0);
    set_d(12, -7.75);
    put(fop(0x30, SS, 8, 9, 14));   /* fadd.ss */
    put(fop(0x20, SD, 8, 9, 16));   /* fmul.sd */
    put(fop(0x31, DD, 10, 12, 18)); /* fsub.dd */
    put(fop(0x3a, DD, 12, 0, 20));  /* ftrunc.dd */
    put(fop(0x32, DD, 12, 0, 22));  /* fix.dd */
    put(fop(0x40, 0, 20, 0, 5));    /* fxfr f20,r5 */
    put(fop(0x34, PIPE | DD, 10, 12, 0)); /* pfgt.dd */
    put(TRAP);
    run();
    g_assert_cmphex(cpu.f[14], ==, f32(3.75f));
    g_assert_cmpfloat(get_d(16), ==, 3.375);
    g_assert_cmpfloat(get_d(18), ==, 10.75);
    g_assert_cmpint((int32_t)cpu.r[5], ==, -7);
    g_assert_cmpint((int32_t)cpu.f[22], ==, -8);
    g_assert_true(psr() & I860_PSR_CC);
}

static void test_fp_pipelines(void)
{
    /* the adder has three stages */
    start();
    for (int i = 0; i < 4; i++) {
        cpu.f[8 + i] = f32(i + 1);
    }
    cpu.f[12] = f32(10);
    for (int i = 0; i < 4; i++) {
        put(fop(0x30, PIPE | SS, 8 + i, 12, 16 + i));
    }
    for (int i = 0; i < 3; i++) {
        put(fop(0x30, PIPE | SS, 0, 0, 20 + i));
    }
    put(TRAP);
    run();
    for (int i = 0; i < 4; i++) {
        g_assert_cmphex(cpu.f[19 + i], ==, f32(i + 11));
    }

    /* the multiplier has two for double sources, and FSR has MRP */
    start();
    set_d(8, 3);
    set_d(10, 5);
    put(fop(0x20, PIPE | DD, 8, 10, 0));
    put(fop(0x20, PIPE | DD, 10, 10, 0));
    put(LDC(I860_CR_FSR, 5));
    put(fop(0x20, PIPE | DD, 0, 0, 12));
    put(fop(0x20, PIPE | DD, 0, 0, 14));
    put(TRAP);
    run();
    g_assert_cmpfloat(get_d(12), ==, 15);
    g_assert_cmpfloat(get_d(14), ==, 25);
    g_assert_true(cpu.r[5] & I860_FSR_MRP);

    /* the load pipeline has three */
    start();
    cpu.r[4] = 0x1000;
    stq_be_p(mem + 0x1000, 0x1111111122222222ull);
    put(rri(0x19, 0, 4, 0));        /* pfld.d 0(r4),f0 */
    put(rri(0x19, 8, 4, 0));
    put(rri(0x19, 8, 4, 0));
    put(rri(0x19, 8, 4, 10));
    put(TRAP);
    run();
    g_assert_cmphex(cpu.f[10], ==, 0x22222222);
    g_assert_cmphex(cpu.f[11], ==, 0x11111111);
}

static void test_fp_dual_operation(void)
{
    /* m12apm (DPC 9): multiply src1 and src2, add the last two results */
    double sum = 0;

    start();
    for (int i = 0; i < 4; i++) {
        cpu.f[8 + i] = f32(i + 1);
        cpu.f[16 + i] = f32(i + 5);
        sum += (i + 1) * (i + 5);
    }
    for (int i = 0; i < 6; i++) {   /* zeros in both pipelines */
        put(fop(0x09, PIPE | SS, 0, 0, 0));
    }
    for (int i = 0; i < 4; i++) {
        put(fop(0x09, PIPE | SS, 8 + i, 16 + i, 0));
    }
    for (int i = 0; i < 3; i++) {
        put(fop(0x09, PIPE | SS, 0, 0, 0));
    }
    /* the partial sums are in the adder now; pull them out */
    for (int i = 0; i < 3; i++) {
        put(fop(0x30, PIPE | SS, 0, 0, 24 + i));
    }
    put(fop(0x30, SS, 24, 25, 24));
    put(fop(0x30, SS, 24, 26, 24));
    put(TRAP);
    run();
    g_assert_cmphex(cpu.f[24], ==, f32(sum));
}

static void test_graphics(void)
{
    /* faddp with 16-bit pixels gathers the top 6 bits of three adds */
    start();
    cpu.cr[I860_CR_PSR] = 1 << 22;
    cpu.f[8] = 0x0000fc00;
    cpu.f[10] = 0x00008400;
    cpu.f[12] = 0x00001000;
    put(fop(0x50, DD, 8, 0, 14));
    put(fop(0x50, DD, 10, 0, 14));
    put(fop(0x50, DD, 12, 0, 14));
    put(fop(0x5a, DD, 0, 0, 16));   /* form */
    put(TRAP);
    run();
    g_assert_cmphex(cpu.f[16], ==,
                    (0xfc00 >> 12) | (0x8400 >> 6) | 0x1000);
    g_assert_cmphex(cpu.merge, ==, 0);

    /* fzchks: the smaller distances, and where src2 is not the greater */
    start();
    cpu.f[8] = 0x00050005;
    cpu.f[9] = 0x00050005;
    cpu.f[10] = 0x00060005;
    cpu.f[11] = 0x00040009;
    put(fop(0x5f, DD, 8, 10, 12));
    put(TRAP);
    run();
    g_assert_cmphex(cpu.f[12], ==, 0x00050005);
    g_assert_cmphex(cpu.f[13], ==, 0x00040005);
    g_assert_cmphex(psr() >> 24, ==, 0x90);
}

static void test_dual_mode(void)
{
    /*
     * d.fnop at 0 starts it: the instruction at 4 is still alone, the pair
     * at 8 is the first. The pair at 0x10 has no D bit: the one at 0x18
     * is the last.
     */
    start();
    cpu.f[8] = f32(1);
    cpu.f[9] = f32(2);
    cpu.r[4] = 0x1000;
    stl_be_p(mem + 0x1004, f32(50));
    put(FNOP | DUAL);
    put(ADDS(1, 5, 5));
    put(fop(0x30, DUAL | SS, 8, 9, 10));    /* reads f8 before the load */
    put(rri(0x09, 2, 4, 8));                /* fld.l 0(r4),f8 */
    put(fop(0x30, SS, 8, 9, 11));           /* and here after it */
    put(ADDS(1, 5, 5));
    put(fop(0x30, SS, 11, 0, 11));
    put(rri(0x0b, 8 | 2, 4, 11));           /* stores f11 as it was */
    put(ADDS(1, 5, 5));
    put(ADDS(1, 5, 5));
    put(TRAP);
    run();
    g_assert_cmphex(cpu.f[10], ==, f32(3));
    g_assert_cmphex(cpu.f[11], ==, f32(52));
    g_assert_cmphex(peek32(mem + 0x100c), ==, f32(52));
    g_assert_cmpint(cpu.r[5], ==, 4);
    g_assert_cmphex(psr() & (I860_PSR_DIM | I860_PSR_DS), ==, 0);
    g_assert_cmphex(cpu.cr[I860_CR_FIR], ==, 0x28);

    /* a loop whose delay slot is a pair */
    start();
    cpu.r[4] = -1;
    cpu.r[5] = 3;
    cpu.f[8] = f32(1);
    put(FNOP | DUAL);
    put(near_branch(0x2d, 4, 0x10, 4, 5));
    put(FNOP | DUAL);
    put(NOP);
    put(fop(0x30, DUAL | SS, 9, 8, 9));     /* 0x10 */
    put(near_branch(0x2d, 0x14, 0x10, 4, 5));
    put(FNOP | DUAL);
    put(ADDS(1, 6, 6));
    put(FNOP);                              /* 0x20 */
    put(NOP);
    put(FNOP);
    put(ADDS(1, 6, 6));
    put(TRAP);
    run();
    g_assert_cmphex(cpu.f[9], ==, f32(4));
    g_assert_cmpint(cpu.r[6], ==, 5);
    g_assert_cmphex(cpu.cr[I860_CR_FIR], ==, 0x30);
}

static void test_traps(void)
{
    /*
     * A trap in the second pair, a fault; the handler makes the address
     * good and returns, and dual mode goes on where it was.
     */
    start();
    cpu.r[4] = 0x1001;
    cpu.f[8] = f32(1);
    cpu.cr[I860_CR_PSR] = I860_PSR_IM;
    put(FNOP | DUAL);
    put(NOP);
    put(fop(0x30, DUAL | SS, 8, 8, 8));
    put(NOP);
    put(fop(0x30, SS, 8, 8, 8));
    put(LDL(0, 4, 6));
    put(FNOP);
    put(ADDS(1, 7, 7));
    put(far_branch(0x1a, 0x20, 0x20));
    put(NOP);
    stl_be_p(mem + 0x1004, 1234);
    org = 0xff00;
    put(LDC(I860_CR_FIR, 20));
    put(LDC(I860_CR_PSR, 21));
    put(ADDS(-1, 4, 4));
    put(BRI(20));
    put(ADDS(1, 22, 22));
    run();
    g_assert_cmpint(cpu.r[22], ==, 1);
    g_assert_cmphex(cpu.r[20], ==, 0x10);
    g_assert_cmphex(cpu.r[21] & I860_PSR_TRAPS, ==, I860_PSR_DAT);
    g_assert_true(cpu.r[21] & I860_PSR_DIM);
    g_assert_false(cpu.r[21] & I860_PSR_DS);
    g_assert_false(cpu.r[21] & I860_PSR_IM);
    g_assert_true(cpu.r[21] & I860_PSR_PIM);
    g_assert_cmpint(cpu.r[6], ==, 1234);
    g_assert_cmpint(cpu.r[7], ==, 1);
    g_assert_cmphex(cpu.f[8], ==, f32(4));
    g_assert_cmphex(psr() & (I860_PSR_IM | I860_PSR_TRAPS), ==, I860_PSR_IM);
}

static void test_interrupt(void)
{
    /* EPSR shows the pin with interrupts masked, and no trap comes */
    start();
    put(LDC(I860_CR_EPSR, 5));
    put(far_branch(0x1a, 4, 0));
    put(NOP);
    run();
    g_assert_false(cpu.r[5] & I860_EPSR_INT);
    i860_set_irq(&cpu, true);
    i860_run(&cpu, 1000);
    g_assert_true(cpu.r[5] & I860_EPSR_INT);
    g_assert_cmpuint(cpu.pc, <, 0x10);

    cpu.cr[I860_CR_PSR] |= I860_PSR_IM;
    run();
    g_assert_cmphex(psr() & I860_PSR_TRAPS, ==, I860_PSR_IN);
    g_assert_cmpuint(cpu.pc, >=, 0xffffff00);
    i860_set_irq(&cpu, false);
}

/*
 * The directory is at 0x4000, a table for the first 4 MB at 0x5000 and one
 * for the last at 0x6000. Virtual 0x7000 is physical 0x1000. The tables
 * are little-endian with BE as well: words change places in pairs.
 */
static void check_paging(bool be)
{
    uint32_t x = be ? 0 : 4;

    start();
    if (be) {
        cpu.cr[I860_CR_EPSR] |= I860_EPSR_BE;
    }
    stl_be_p(mem + (0x4000 ^ 4), 0x5000 | 3);
    stl_be_p(mem + (0x4ffc ^ 4), 0x6000 | 3);
    stl_be_p(mem + (0x5000 ^ 4), 0x0000 | 0x43);
    stl_be_p(mem + (0x501c ^ 4), 0x1000 | 3);
    stl_be_p(mem + (0x6ffc ^ 4), 0xf000 | 0x43);
    stl_be_p(mem + (0x1000 ^ x), 99);
    cpu.r[4] = 0x7000;
    cpu.r[5] = 0x4000 | I860_DIRBASE_ATE;
    put(STC(5, I860_CR_DIRBASE));
    put(LDL(0, 4, 6));
    put(STL(6, 8, 4));              /* not dirty yet: a trap */
    run();
    g_assert_cmpint(cpu.r[6], ==, 99);
    g_assert_cmphex(psr() & I860_PSR_TRAPS, ==, I860_PSR_DAT);
    g_assert_cmphex(cpu.cr[I860_CR_FIR], ==, 8);
    /* the accessed bit is the processor's */
    g_assert_cmphex(peek32(mem + (0x501c ^ 4)), ==, 0x1023);
    g_assert_cmphex(peek32(mem + (0x1008 ^ x)), ==, 0);
}

static void test_paging(void)
{
    check_paging(false);
    check_paging(true);
}

static void test_cs8(void)
{
    /* one byte after the other, the low one first */
    start();
    i860_reset(&cpu, true);
    stl_le_p(mem + 0xff00, ADDS(5, 0, 6));
    stl_le_p(mem + 0xff04, far_branch(0x1a, 4, 4));
    stl_le_p(mem + 0xff08, NOP);
    run();
    g_assert_cmpint(cpu.r[6], ==, 5);

    /*
     * Leaving the mode: the jump after it still comes from the ROM, from
     * the cache, and what it jumps to is memory again.
     */
    start();
    i860_reset(&cpu, true);
    cpu.r[7] = 0x2000;
    stl_le_p(mem + 0xff00, STC(0, I860_CR_DIRBASE));
    stl_le_p(mem + 0xff04, BRI(7));
    stl_le_p(mem + 0xff08, ADDS(5, 0, 6));
    org = 0x2000;
    put(ADDS(1, 6, 6));
    put(far_branch(0x1a, 0x2004, 0x2004));
    put(NOP);
    run();
    g_assert_cmpint(cpu.r[6], ==, 6);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/i860/reset", test_reset);
    g_test_add_func("/i860/integer", test_integer);
    g_test_add_func("/i860/branches", test_branches);
    g_test_add_func("/i860/memory", test_memory);
    g_test_add_func("/i860/pst", test_pst);
    g_test_add_func("/i860/fp/scalar", test_fp_scalar);
    g_test_add_func("/i860/fp/pipelines", test_fp_pipelines);
    g_test_add_func("/i860/fp/dual-operation", test_fp_dual_operation);
    g_test_add_func("/i860/graphics", test_graphics);
    g_test_add_func("/i860/dual-mode", test_dual_mode);
    g_test_add_func("/i860/traps", test_traps);
    g_test_add_func("/i860/interrupt", test_interrupt);
    g_test_add_func("/i860/paging", test_paging);
    g_test_add_func("/i860/cs8", test_cs8);
    return g_test_run();
}
