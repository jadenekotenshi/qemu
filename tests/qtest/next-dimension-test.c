/*
 * QTest for the NeXTdimension board of the NeXTcube
 *
 * The board starts without its ROM. The test looks at the NBICs, the
 * memory, the VRAM and the registers from the 68040's side, then programs
 * the flash with a few i860 instructions, which leave a word in the
 * memory, wait for an interrupt and answer with another one.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define INT_STATUS      0x02007000
#define INT_REMOTE      0x00010000

#define NBIC_CONTROL    0x02020000
#define NBIC_ID         0x02020004
#define CPU_SLOT_ID     0xf0fffff0

#define BOARD           0x20000000
#define SLOT            0xf2000000

#define ND_RAM          (BOARD + 0x08000000)
#define ND_VRAM         (BOARD + 0x0e000000)
#define ND_DMEM         (BOARD + 0x0f000000)
#define ND_RAMDAC       (BOARD + 0x0f200000)
#define ND_CSR0         (BOARD + 0x0f800000)
#define ND_CSR1         (BOARD + 0x0f800010)
#define ND_SID          (BOARD + 0x0f800030)
#define ND_ROM          (BOARD + 0x0ff00000)
#define ND_NBIC_MASK    (SLOT + 0x00ffffec)
#define ND_NBIC_ID      (SLOT + 0x00fffff0)

#define CSR0_RESET      0x001
#define CSR0_CS8        0x002
#define CSR0_IMASK      0x004
#define CSR0_INT        0x008
#define CSR0_VBL_INT    0x080

static QTestState *nd_start(const char *args)
{
    return qtest_initf("-M next-cube,nextdimension=on "
                       "-global next-dimension.romfile= %s", args);
}

/* An ID is a byte in each of four longs */
static uint32_t nbic_id(QTestState *qts, uint32_t addr)
{
    uint32_t id = 0;

    for (int i = 0; i < 4; i++) {
        id = id << 8 | qtest_readb(qts, addr + i * 4);
    }
    return id;
}

static void test_nbic(void)
{
    QTestState *qts = nd_start("");

    g_assert_cmphex(nbic_id(qts, ND_NBIC_ID), ==, 0xc0000001);

    qtest_writel(qts, NBIC_ID, 0x80000000 | 0x12345);
    g_assert_cmphex(nbic_id(qts, CPU_SLOT_ID), ==, 0x80012345);
    qtest_writel(qts, NBIC_CONTROL, 0x18000000);
    g_assert_cmphex(qtest_readl(qts, NBIC_CONTROL), ==, 0x18000000);
    qtest_quit(qts);
}

/* The Turbo cube answers in slot 0 too: NeXTSTEP asks there first */
static void test_nbic_turbo(void)
{
    QTestState *qts = qtest_init("-M next-cube-turbo,nextdimension=on "
                                 "-global next-dimension.romfile=");

    qtest_readb(qts, CPU_SLOT_ID);
    g_assert_cmphex(nbic_id(qts, ND_NBIC_ID), ==, 0xc0000001);
    qtest_quit(qts);
}

static void test_memory(void)
{
    QTestState *qts = nd_start("-global next-dimension.ram-mb=8");

    /* two banks of 4 MB, each repeating through its 16 MB, and no more */
    qtest_writel(qts, ND_RAM + 0x100000, 0x01020304);
    qtest_writel(qts, ND_RAM + 0x1100000, 0x05060708);
    g_assert_cmphex(qtest_readl(qts, ND_RAM + 0x100000), ==, 0x01020304);
    g_assert_cmphex(qtest_readl(qts, ND_RAM + 0x500000), ==, 0x01020304);
    g_assert_cmphex(qtest_readl(qts, ND_RAM + 0xd00000), ==, 0x01020304);
    g_assert_cmphex(qtest_readl(qts, ND_RAM + 0x1500000), ==, 0x05060708);
    qtest_writel(qts, ND_RAM + 0x2100000, 0x090a0b0c);
    g_assert_cmphex(qtest_readl(qts, ND_RAM + 0x2100000), ==, 0);

    qtest_writel(qts, ND_VRAM + 0x1000, 0xff8040c0);
    g_assert_cmphex(qtest_readl(qts, ND_VRAM + 0xc01000), ==, 0xff8040c0);
    qtest_quit(qts);
}

static void test_registers(void)
{
    QTestState *qts = nd_start("");

    /* the slot, and stepping 1 */
    g_assert_cmphex(qtest_readl(qts, ND_SID), ==, 0x12);
    /* the last 16 MB are in the slot's space as well */
    g_assert_cmphex(qtest_readl(qts, SLOT + 0x800030), ==, 0x12);

    qtest_writel(qts, ND_DMEM + 0x40, 0xcafe1234);
    g_assert_cmphex(qtest_readw(qts, ND_DMEM + 0x42), ==, 0x1234);

    /* the Bt463's ID, register 0x200 */
    qtest_writeb(qts, ND_RAMDAC, 0x00);
    qtest_writeb(qts, ND_RAMDAC + 4, 0x02);
    g_assert_cmphex(qtest_readb(qts, ND_RAMDAC + 8), ==, 0x2a);

    /* the vertical blanking, 68 times a second */
    qtest_writel(qts, ND_CSR0, CSR0_CS8);
    g_assert_cmphex(qtest_readl(qts, ND_CSR0) & CSR0_VBL_INT, ==, 0);
    qtest_clock_step(qts, 16 * 1000 * 1000);
    g_assert_cmphex(qtest_readl(qts, ND_CSR0) & CSR0_VBL_INT, !=, 0);
    qtest_quit(qts);
}

static bool wait_for(QTestState *qts, uint32_t addr, uint32_t mask,
                     uint32_t val)
{
    for (int i = 0; i < 1000; i++) {
        if ((qtest_readl(qts, addr) & mask) == val) {
            return true;
        }
        g_usleep(10 * 1000);
    }
    return false;
}

static void test_i860(void)
{
    static const uint32_t program[] = {
        0x30b20000,     /* ld.c   %epsr,%r18 */
        0xee520080,     /* orh    0x0080,%r18,%r18      big-endian data */
        0x38a09000,     /* st.c   %r18,%epsr */
        0xec10f800,     /* orh    0xf800,%r0,%r16 */
        0xec111234,     /* orh    0x1234,%r0,%r17 */
        0xe6315678,     /* or     0x5678,%r17,%r17 */
        0x1e008801,     /* st.l   %r17,0(%r16) */
        0xec030002,     /* orh    0x0002,%r0,%r3 */
        0x30a20000,     /* ld.c   %epsr,%r2 */
        0xc0601000,     /* and    %r2,%r3,%r0           INT */
        0x77fffffd,     /* bc.t   -3 */
        0xa0000000,     /* nop */
        0xec10ff80,     /* orh    0xff80,%r0,%r16 */
        0xe4110001,     /* or     1,%r0,%r17 */
        0x1e008811,     /* st.l   %r17,16(%r16)         CSR1 */
        0x6bffffff,     /* br     . */
        0xa0000000,     /* nop */
    };
    QTestState *qts = nd_start("");

    /* the flash: its ID, then a byte at a time, one in each long */
    qtest_writeb(qts, ND_ROM, 0x90);
    g_assert_cmphex(qtest_readb(qts, ND_ROM), ==, 0x89);
    g_assert_cmphex(qtest_readb(qts, ND_ROM + 4), ==, 0xb4);
    for (int i = 0; i < sizeof(program); i++) {
        uint32_t addr = ND_ROM + (0x1ff00 + i) * 4;

        qtest_writeb(qts, addr, 0x40);
        qtest_writeb(qts, addr, program[i / 4] >> (i % 4 * 8));
    }
    qtest_writeb(qts, ND_ROM, 0x00);
    g_assert_cmphex(qtest_readb(qts, ND_ROM + 0x1ff01 * 4), ==, 0x00);
    g_assert_cmphex(qtest_readb(qts, ND_ROM + 0x1ff02 * 4), ==, 0xb2);

    qtest_writeb(qts, ND_NBIC_MASK, 0x80);
    qtest_writel(qts, ND_CSR0, CSR0_RESET | CSR0_CS8);
    g_assert_true(wait_for(qts, ND_RAM, 0xffffffff, 0x12345678));
    g_assert_cmphex(qtest_readl(qts, INT_STATUS) & INT_REMOTE, ==, 0);

    qtest_writel(qts, ND_CSR0, CSR0_CS8 | CSR0_IMASK | CSR0_INT);
    g_assert_true(wait_for(qts, INT_STATUS, INT_REMOTE, INT_REMOTE));
    qtest_writel(qts, ND_CSR1, 0);
    g_assert_true(wait_for(qts, INT_STATUS, INT_REMOTE, 0));

    /* a reset alone starts the ROM again, whatever CSR0 was */
    qtest_writel(qts, ND_CSR1, 0);
    qtest_writel(qts, ND_CSR0, 0);
    qtest_writel(qts, ND_RAM, 0);
    qtest_writel(qts, ND_CSR0, CSR0_RESET);
    g_assert_cmphex(qtest_readl(qts, ND_CSR0) & (CSR0_RESET | CSR0_CS8), ==,
                    CSR0_CS8);
    g_assert_true(wait_for(qts, ND_RAM, 0xffffffff, 0x12345678));
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/next-dimension/nbic", test_nbic);
    qtest_add_func("/next-dimension/nbic-turbo", test_nbic_turbo);
    qtest_add_func("/next-dimension/memory", test_memory);
    qtest_add_func("/next-dimension/registers", test_registers);
    qtest_add_func("/next-dimension/i860", test_i860);
    return g_test_run();
}
