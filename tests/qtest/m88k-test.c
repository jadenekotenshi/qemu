/*
 * QTest: the MC88100 CPU and the board of the OMRON LUNA-88K
 *
 * A small program in the place of the monitor ROM tests the CPU: some of each
 * group of instructions, and what the exceptions leave in the control
 * registers. The GNU assembler of NetBSD/luna88k made the code.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest.h"

#define ROM             0x41000000
#define ROM_SIZE        0x1000
#define FUSE_ROM        0x43000000
#define CLOCK_ACK       0x63000000
#define INT_CTL         0x65000000
#define INT_MASK(level) (1u << (25 + (level)))
#define INT_LEVEL(val)  ((val) >> 29)
#define LEVEL_SOFT      1
#define LEVEL_CLOCK     6
#define SOFT_INT        0x69000000

/* Where the program writes */
#define PROG_LOG        0x1000
#define PROG_RESULTS    0x2000
#define PROG_DONE       0x2100
#define PROG_GOOD       0x600d

/* -------- the program -------- */

#define PROG_HANDLER    0x800
#define PROG_MAIN       0x900

/* Writes the vector, SXIP, SNIP, DMT0, DMA0 and EPSR to the log */
static const uint32_t prog_handler[] = {
    0x26b40000, /* 800 st       r21,r20,0 */
    0x82c04080, /* 804 ldcr     r22,cr4 */
    0x26d40004, /* 808 st       r22,r20,0x04 */
    0x82c040a0, /* 80c ldcr     r22,cr5 */
    0x26d40008, /* 810 st       r22,r20,0x08 */
    0x82c04100, /* 814 ldcr     r22,cr8 */
    0x26d4000c, /* 818 st       r22,r20,0x0c */
    0x82c04140, /* 81c ldcr     r22,cr10 */
    0x26d40010, /* 820 st       r22,r20,0x10 */
    0x82c04040, /* 824 ldcr     r22,cr2 */
    0x26d40014, /* 828 st       r22,r20,0x14 */
    0x62940018, /* 82c addu     r20,r20,0x18 */
    0xf400fc00, /* 830 rte */
};

static const uint32_t prog_main[] = {
    0x5c204100, /* 900 or.u     r1,r0,0x4100 */
    0x5821090c, /* 904 or       r1,r1,0x90c */
    0xf400c001, /* 908 jmp      r1 */
    0x24010000, /* 90c st       r0,r1,0 */
    0x5c204100, /* 910 or.u     r1,r0,0x4100 */
    0x800180e1, /* 914 stcr     r1,cr7 */
    0x5a801000, /* 918 or       r20,r0,0x1000 */
    0x59402000, /* 91c or       r10,r0,0x2000 */
    0x5c408000, /* 920 or.u     r2,r0,0x8000 */
    0x584203f0, /* 924 or       r2,r2,0x3f0 */
    0x80028022, /* 928 stcr     r2,cr1 */
    0xf000d8ff, /* 92c tb1      0,r0,0xff */
    0x5c401234, /* 930 or.u     r2,r0,0x1234 */
    0x58425678, /* 934 or       r2,r2,0x5678 */
    0x64600001, /* 938 subu     r3,r0,0x01 */
    0xf4826103, /* 93c addu.co  r4,r2,r3 */
    0xf4a06200, /* 940 addu.ci  r5,r0,r0 */
    0x248a0000, /* 944 st       r4,r10,0 */
    0x24aa0004, /* 948 st       r5,r10,0x04 */
    0xf0829104, /* 94c ext      r4,r2,8<4> */
    0x248a0008, /* 950 st       r4,r10,0x08 */
    0xf082a118, /* 954 mak      r4,r2,8<24> */
    0x248a000c, /* 958 st       r4,r10,0x0c */
    0xf482a805, /* 95c rot      r4,r2,r5 */
    0x248a0010, /* 960 st       r4,r10,0x10 */
    0xf480e802, /* 964 ff1      r4,r2 */
    0x248a0014, /* 968 st       r4,r10,0x14 */
    0xf4827c03, /* 96c cmp      r4,r2,r3 */
    0x248a0018, /* 970 st       r4,r10,0x18 */
    0xf4826c02, /* 974 mulu     r4,r2,r2 */
    0x248a001c, /* 978 st       r4,r10,0x1c */
    0x68820007, /* 97c divu     r4,r2,0x07 */
    0x248a0020, /* 980 st       r4,r10,0x20 */
    0x78830001, /* 984 divs     r4,r3,0x01 */
    0x248a0024, /* 988 st       r4,r10,0x24 */
    0xcc000025, /* 98c bsr.n    0xa20 */
    0x58c00001, /* 990 or       r6,r0,0x01 */
    0x24ca0028, /* 994 st       r6,r10,0x28 */
    0x244a0080, /* 998 st       r2,r10,0x80 */
    0x2c6a0081, /* 99c st.b     r3,r10,0x81 */
    0x280a0082, /* 9a0 st.h     r0,r10,0x82 */
    0x60ea0080, /* 9a4 addu     r7,r10,0x80 */
    0xf4470400, /* 9a8 xmem     r2,r7,r0 */
    0x244a002c, /* 9ac st       r2,r10,0x2c */
    0x148a0080, /* 9b0 ld       r4,r10,0x80 */
    0x248a0030, /* 9b4 st       r4,r10,0x30 */
    0x1c8a0083, /* 9b8 ld.b     r4,r10,0x83 */
    0x248a0034, /* 9bc st       r4,r10,0x34 */
    0x208a0088, /* 9c0 st.d     r4,r10,0x88 */
    0x118a0088, /* 9c4 ld.d     r12,r10,0x88 */
    0x25aa0038, /* 9c8 st       r13,r10,0x38 */
    0x14ea0082, /* 9cc ld       r7,r10,0x82 */
    0x5d007fff, /* 9d0 or.u     r8,r0,0x7fff */
    0x5908ffff, /* 9d4 or       r8,r8,0xffff */
    0xf4e87008, /* 9d8 add      r7,r8,r8 */
    0xf000d0c8, /* 9dc tb0      0,r0,0xc8 */
    0x5d008000, /* 9e0 or.u     r8,r0,0x8000 */
    0x08e80002, /* 9e4 ld.hu    r7,r8,0x02 */
    0xf000d8ff, /* 9e8 tb1      0,r0,0xff */
    0x5c403ff8, /* 9ec or.u     r2,r0,0x3ff8 */
    0x58600000, /* 9f0 or       r3,r0,0 */
    0x5c804000, /* 9f4 or.u     r4,r0,0x4000 */
    0x58a00000, /* 9f8 or       r5,r0,0 */
    0x84c202a4, /* 9fc fmul.ddd r6,r2,r4 */
    0x5d003e80, /* a00 or.u     r8,r0,0x3e80 */
    0x85262a08, /* a04 fadd.sds r9,r6,r8 */
    0x85604809, /* a08 int.s    r11,r9 */
    0x252a003c, /* a0c st       r9,r10,0x3c */
    0x256a0040, /* a10 st       r11,r10,0x40 */
    0x5840600d, /* a14 or       r2,r0,0x600d */
    0x244a0100, /* a18 st       r2,r10,0x100 */
    0xc0000000, /* a1c br       0xa1c */
    0xf4c66001, /* a20 addu     r6,r6,r1 */
    0xf400c401, /* a24 jmp.n    r1 */
    0x60c60001, /* a28 addu     r6,r6,0x01 */
};

static const uint32_t prog_results[] = {
    0x12345677,         /* addu.co, with a carry */
    0x00000001,         /* addu.ci */
    0x00000067,         /* ext */
    0x78000000,         /* mak */
    0x091a2b3c,         /* rot */
    0x0000001c,         /* ff1 */
    0x00000698,         /* cmp: ne gt ge ls lo */
    0x1df4d840,         /* mul */
    0x0299c335,         /* divu */
    0x0299c335,         /* div of a negative number: an exception */
    ROM + 0x994 + 2,    /* bsr.n and jmp.n, with their delay slots */
    0x12ff0000,         /* st.b, st.h, xmem */
    0x12345678,         /* what xmem wrote */
    0x00000078,         /* ld.b */
    0x00000001,         /* st.d, ld.d */
    0x40500000,         /* 1.5 * 2 + 0.25 */
    0x00000003,         /* int */
};

/* The instruction pointers have a "valid" bit */
#define AT(offset)      (ROM + (offset) + 2)
#define EPSR            0x900003f0      /* supervisor, carry */

static const struct {
    uint32_t vector, sxip, snip, dmt0, dma0;
} prog_log[] = {
    { 8, AT(0x984), AT(0x988) },                /* div */
    { 4, AT(0x9cc), AT(0x9d0) },                /* misaligned access */
    { 9, AT(0x9d8), AT(0x9dc) },                /* overflow */
    { 200, AT(0x9dc), AT(0x9e0) },              /* trap */
    /* data access: supervisor, to r7, the two low bytes, a read, valid */
    { 3, 0, AT(0x9e8), 0x438d, 0x80000000 },
};

static void put_handler(uint8_t *rom, int vector)
{
    uint32_t addr = vector * 8;

    /* br.n handler; or r21,r0,vector */
    stl_be_p(rom + addr,
             0xc4000000 | (((PROG_HANDLER - addr) >> 2) & 0x03ffffff));
    stl_be_p(rom + addr + 4, 0x5aa00000 | vector);
}

static void test_cpu(void)
{
    g_autofree uint8_t *rom = g_malloc0(ROM_SIZE);
    g_autofree char *path = NULL;
    g_autoptr(GError) err = NULL;
    QTestState *qts;
    uint32_t done = 0;
    int fd, i;

    if (!qtest_has_accel("tcg")) {
        g_test_skip("needs TCG");
        return;
    }

    stl_be_p(rom, 0xc0000000 | PROG_MAIN >> 2);
    for (i = 1; i < PROG_HANDLER / 8; i++) {
        put_handler(rom, i);
    }
    for (i = 0; i < ARRAY_SIZE(prog_handler); i++) {
        stl_be_p(rom + PROG_HANDLER + 4 * i, prog_handler[i]);
    }
    for (i = 0; i < ARRAY_SIZE(prog_main); i++) {
        stl_be_p(rom + PROG_MAIN + 4 * i, prog_main[i]);
    }

    fd = g_file_open_tmp("m88k-test-XXXXXX", &path, &err);
    g_assert_no_error(err);
    g_assert_cmpint(write(fd, rom, ROM_SIZE), ==, ROM_SIZE);
    close(fd);

    qts = qtest_initf("-machine luna88k -accel tcg -bios %s", path);
    for (i = 0; i < 1000 && done != PROG_GOOD; i++) {
        g_usleep(10 * 1000);
        done = qtest_readl(qts, PROG_DONE);
    }
    g_assert_cmphex(done, ==, PROG_GOOD);

    for (i = 0; i < ARRAY_SIZE(prog_results); i++) {
        g_assert_cmphex(qtest_readl(qts, PROG_RESULTS + 4 * i), ==,
                        prog_results[i]);
    }
    for (i = 0; i < ARRAY_SIZE(prog_log); i++) {
        uint64_t entry = PROG_LOG + 24 * i;

        g_assert_cmpint(qtest_readl(qts, entry), ==, prog_log[i].vector);
        if (prog_log[i].sxip) {
            g_assert_cmphex(qtest_readl(qts, entry + 4), ==,
                            prog_log[i].sxip);
        }
        g_assert_cmphex(qtest_readl(qts, entry + 8), ==, prog_log[i].snip);
        if (prog_log[i].dmt0) {
            g_assert_cmphex(qtest_readl(qts, entry + 12), ==,
                            prog_log[i].dmt0);
            g_assert_cmphex(qtest_readl(qts, entry + 16) & ~3, ==,
                            prog_log[i].dma0);
        }
        g_assert_cmphex(qtest_readl(qts, entry + 20), ==, EPSR);
    }
    /* and no other exception */
    g_assert_cmpint(qtest_readl(qts, PROG_LOG + 24 * i), ==, 0);

    qtest_quit(qts);
    unlink(path);
}

/* -------- the board -------- */

static QTestState *board_init(const char *args)
{
    return qtest_initf("-machine luna88k %s", args);
}

/* The Ethernet address is text, four bits in each longword */
static void test_fuse_rom(void)
{
    QTestState *qts = board_init("-nic user,mac=00:00:0a:12:34:56");
    char text[21] = "";

    for (int i = 0; i < 20; i++) {
        text[i] = (qtest_readl(qts, FUSE_ROM + 8 * i) >> 28) << 4 |
                  qtest_readl(qts, FUSE_ROM + 8 * i + 4) >> 28;
    }
    g_assert_cmpstr(text, ==, "ENADDR=00000A123456");
    qtest_quit(qts);
}

static void test_interrupts(void)
{
    QTestState *qts = board_init("");

    /* The clock runs, but its interrupt is off */
    qtest_clock_step(qts, 11 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, INT_CTL), ==, 0);

    qtest_writel(qts, INT_CTL, INT_MASK(LEVEL_CLOCK) | INT_MASK(LEVEL_SOFT));
    g_assert_cmpint(INT_LEVEL(qtest_readl(qts, INT_CTL)), ==, LEVEL_CLOCK);
    g_assert_cmpint(qtest_readb(qts, INT_CTL) >> 5, ==, LEVEL_CLOCK);

    /* A software interrupt waits behind it, and a read takes it back */
    qtest_writel(qts, SOFT_INT, 0xffffffff);
    g_assert_cmpint(INT_LEVEL(qtest_readl(qts, INT_CTL)), ==, LEVEL_CLOCK);
    qtest_writel(qts, CLOCK_ACK, 0xffffffff);
    g_assert_cmpint(INT_LEVEL(qtest_readl(qts, INT_CTL)), ==, LEVEL_SOFT);
    qtest_readl(qts, SOFT_INT);
    g_assert_cmpint(INT_LEVEL(qtest_readl(qts, INT_CTL)), ==, 0);

    /* 100 ticks a second */
    qtest_clock_step(qts, 10 * 1000 * 1000);
    g_assert_cmpint(INT_LEVEL(qtest_readl(qts, INT_CTL)), ==, LEVEL_CLOCK);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/cpu", test_cpu);
    qtest_add_func("/luna88k/fuse-rom", test_fuse_rom);
    qtest_add_func("/luna88k/interrupts", test_interrupts);

    return g_test_run();
}
