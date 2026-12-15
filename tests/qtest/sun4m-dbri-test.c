/*
 * QTest: the DBRI's registers on the SS-20 and the SPARCstation LX
 *
 * The DBRI fetches its commands from a queue in memory through the IOMMU:
 * REG8 is the queue pointer, and the chip stops on a WAIT command with
 * REG8 on it. Solaris 2.6's driver checks REG8 before it adds commands;
 * when it read 0 there (the registers were an unimplemented device), the
 * driver reset the chip in a routine that, under the SS-20 PROM's
 * "isdn-disabled", dereferenced a null pointer and panicked.
 *
 * The test checks that the registers keep what is written, that the soft
 * reset bit clears them, that the PIO pins read what the board connects, and that the chip
 * walks a queue through the IOMMU (commands of one, two and three words
 * and a JUMP) to its WAIT, goes on from there when REG0's P bit is set,
 * and stops on a queue it can't read. Nothing runs on the CPU.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

typedef struct {
    const char *machine;
    uint64_t dbri_base;         /* the registers, slot offset 0x10000 */
    uint64_t iommu_base;
} DbriCase;

static const DbriCase ss20 = { "SS-20", 0xee0010000ULL, 0xfe0000000ULL };
static const DbriCase lx = { "LX", 0x50010000ULL, 0x10000000ULL };

#define REG(c, n)               ((c)->dbri_base + (n) * 4)
#define R0_RESET                0x00000001
#define R0_PROGRAM              0x00008000

#define CMD_WAIT                0x00000000
#define CMD_PAUSE               0x10000000
#define CMD_JUMP                0x20000000
#define CMD_IIQ                 0x30000000
#define CMD_SDP                 0x50000000
#define CMD_DTS                 0x70000000
#define CMD_TEST                0xd0000000

#define IOMMU_CTRL(c)           ((c)->iommu_base + 0x0000)
#define IOMMU_BASE(c)           ((c)->iommu_base + 0x0004)
#define IOMMU_CTRL_64M_ENAB     0x9     /* range 64 MB, enable */
#define IOPTE_WRITE             0x4
#define IOPTE_VALID             0x2
#define DVMA_START_64M          0xfc000000U

/* the IOMMU table, and two queue pages that are not adjacent in memory */
#define IOPT_PA                 0x100000
#define QUEUE_PA                0x200000
#define QUEUE_DVMA              0xfc010000U
#define JUMP_PA                 0x300000
#define JUMP_DVMA               0xfc011000U
#define UNMAPPED_DVMA           0xfc020000U

static QTestState *start(const DbriCase *c)
{
    return qtest_initf("-M %s -m 64 -nodefaults", c->machine);
}

static void test_registers(const void *opaque)
{
    const DbriCase *c = opaque;
    QTestState *qts = start(c);
    int i;

    /* PIO2 (codec on the board) and PIO1 (not in reset) read high */
    for (i = 0; i < 10; i++) {
        /* REG9 is the interrupt queue pointer, one word in */
        uint32_t want = (i == 2) ? 0x6 : (i == 9) ? 0x4 : 0;

        g_assert_cmphex(qtest_readl(qts, REG(c, i)), ==, want);
    }

    /* REG0 keeps its bits; the P bit doesn't stay set */
    qtest_writel(qts, REG(c, 0), 0x00005010);
    g_assert_cmphex(qtest_readl(qts, REG(c, 0)), ==, 0x00005010);
    qtest_writel(qts, REG(c, 3), 0x12345678);
    g_assert_cmphex(qtest_readl(qts, REG(c, 3)), ==, 0x12345678);

    /* the pins the guest drives read as driven, with their enables */
    qtest_writel(qts, REG(c, 2), 0xf0);
    g_assert_cmphex(qtest_readl(qts, REG(c, 2)), ==, 0xf0);
    qtest_writel(qts, REG(c, 2), 0xff);
    g_assert_cmphex(qtest_readl(qts, REG(c, 2)), ==, 0xff);

    /* soft reset */
    qtest_writel(qts, REG(c, 0), R0_RESET);
    g_assert_cmphex(qtest_readl(qts, REG(c, 0)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, REG(c, 2)), ==, 0x6);
    g_assert_cmphex(qtest_readl(qts, REG(c, 3)), ==, 0);

    qtest_quit(qts);
}

static void map_page(QTestState *qts, uint32_t dvma, uint32_t pa)
{
    uint32_t idx = (dvma - DVMA_START_64M) >> 12;

    qtest_writel(qts, IOPT_PA + idx * 4,
                 (pa >> 4) | IOPTE_WRITE | IOPTE_VALID);
}

static void put_words(QTestState *qts, uint32_t pa, const uint32_t *w,
                      int n)
{
    int i;

    for (i = 0; i < n; i++) {
        qtest_writel(qts, pa + i * 4, w[i]);
    }
}

static void test_command_queue(const void *opaque)
{
    const DbriCase *c = opaque;
    QTestState *qts = start(c);
    /* IIQ, SDP, DTS, PAUSE, then a JUMP to the other page */
    static const uint32_t queue[] = {
        CMD_IIQ, 0xfc030000,
        CMD_SDP | 0x491, 0x00000000,
        CMD_DTS | 0x3c210, 0x00000000, 0x00000000,
        CMD_PAUSE,
        CMD_JUMP, JUMP_DVMA,
    };
    static const uint32_t jumped[] = {
        CMD_SDP | 0x492, 0x00000000,
        CMD_WAIT,
    };
    static const uint32_t more[] = {
        CMD_TEST, 0x00000000,
        CMD_WAIT,
    };
    const uint32_t wait1 = JUMP_DVMA + 2 * 4;
    const uint32_t wait2 = wait1 + 2 * 4;

    qtest_writel(qts, IOMMU_BASE(c), IOPT_PA >> 4);
    qtest_writel(qts, IOMMU_CTRL(c), IOMMU_CTRL_64M_ENAB);
    map_page(qts, QUEUE_DVMA, QUEUE_PA);
    map_page(qts, JUMP_DVMA, JUMP_PA);
    put_words(qts, QUEUE_PA, queue, ARRAY_SIZE(queue));
    put_words(qts, JUMP_PA, jumped, ARRAY_SIZE(jumped));

    /* writing REG8 starts the chip; it stops on the WAIT */
    qtest_writel(qts, REG(c, 8), QUEUE_DVMA);
    g_assert_cmphex(qtest_readl(qts, REG(c, 8)), ==, wait1);

    /* nothing new: the P bit leaves it on the same WAIT */
    qtest_writel(qts, REG(c, 0), R0_PROGRAM);
    g_assert_cmphex(qtest_readl(qts, REG(c, 8)), ==, wait1);
    g_assert_cmphex(qtest_readl(qts, REG(c, 0)), ==, 0);

    /* commands written over the WAIT run when the P bit is set */
    put_words(qts, JUMP_PA + 2 * 4, more, ARRAY_SIZE(more));
    qtest_writel(qts, REG(c, 0), 0x00005010 | R0_PROGRAM);
    g_assert_cmphex(qtest_readl(qts, REG(c, 8)), ==, wait2);
    g_assert_cmphex(qtest_readl(qts, REG(c, 0)), ==, 0x00005010);

    /* a queue it can't read: it stops where it is */
    qtest_writel(qts, REG(c, 8), UNMAPPED_DVMA);
    g_assert_cmphex(qtest_readl(qts, REG(c, 8)), ==, UNMAPPED_DVMA);

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_data_func("/sun4m/dbri/registers/ss20", &ss20, test_registers);
    qtest_add_data_func("/sun4m/dbri/registers/lx", &lx, test_registers);
    qtest_add_data_func("/sun4m/dbri/command-queue/ss20", &ss20,
                        test_command_queue);
    qtest_add_data_func("/sun4m/dbri/command-queue/lx", &lx,
                        test_command_queue);

    return g_test_run();
}
