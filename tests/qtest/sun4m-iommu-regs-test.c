/*
 * QTest: the register bits the sun4m IOMMU keeps
 *
 * Sun's SPARCserver 600MP boot PROM writes 0x5a5a5a5a and 0xa5a5a5a5 to
 * the IOMMU's page table base register, its four SBus slot configuration
 * registers and, with the diagnostic bit of the control register set, its
 * TLB tags and data, and wants back the bits the 600MP's IOMMU keeps:
 * bits 31-10 of the base, bits 17-15 and 3-0 of each slot register (each
 * slot its own), all of a tag and all but bits 6-3 and 0 of a data entry.
 * QEMU kept the microSPARC-II's base bits (26-10) and bits 16 and 1-0 of
 * the slot registers. The other machines keep what they kept.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"

typedef struct {
    const char *machine;
    uint64_t iommu_base;
    uint32_t base_mask;
    uint32_t sbcfg_mask;
    uint32_t tlb_data_mask;
} IOMMUCase;

static const IOMMUCase cases[] = {
    { "SS-600MP", 0xfe0000000ULL, 0xfffffc00, 0x0003800f, 0xffffff86 },
    { "SS-10",    0xfe0000000ULL, 0x07fffc00, 0x00010003, 0xffffffff },
    { "SS-20",    0xfe0000000ULL, 0x07fffc00, 0x00010003, 0xffffffff },
    { "SS-5",     0x10000000ULL,  0x07fffc00, 0x00010003, 0xffffffff },
};

#define IOMMU_CTRL      0x0000
#define IOMMU_BASE      0x0004
#define IOMMU_TLB_TAG   0x0100
#define IOMMU_TLB_DATA  0x0200
#define IOMMU_SBCFG(n)  (0x1010 + 4 * (n))
#define IOMMU_CTRL_DIAG 0x2

#define PATTERN_A       0x5a5a5a5a
#define PATTERN_B       0xa5a5a5a5

static void test_base(const void *opaque)
{
    const IOMMUCase *c = opaque;
    QTestState *qts = qtest_initf("-machine %s", c->machine);
    uint64_t reg = c->iommu_base + IOMMU_BASE;

    qtest_writel(qts, reg, PATTERN_A);
    g_assert_cmphex(qtest_readl(qts, reg), ==, PATTERN_A & c->base_mask);
    qtest_writel(qts, reg, PATTERN_B);
    g_assert_cmphex(qtest_readl(qts, reg), ==, PATTERN_B & c->base_mask);
    qtest_writel(qts, reg, 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, reg), ==, c->base_mask);
    qtest_quit(qts);
}

/* as the PROM does it: one pattern to a slot, the other to the next */
static void test_sbcfg(const void *opaque)
{
    const IOMMUCase *c = opaque;
    QTestState *qts = qtest_initf("-machine %s", c->machine);
    int slot;

    for (slot = 0; slot < 4; slot++) {
        uint64_t reg = c->iommu_base + IOMMU_SBCFG(slot);
        uint64_t other = c->iommu_base + IOMMU_SBCFG((slot + 3) % 4);

        qtest_writel(qts, reg, PATTERN_A);
        qtest_writel(qts, other, PATTERN_B);
        g_assert_cmphex(qtest_readl(qts, reg), ==, PATTERN_A & c->sbcfg_mask);
        qtest_writel(qts, reg, PATTERN_B);
        qtest_writel(qts, other, PATTERN_A);
        g_assert_cmphex(qtest_readl(qts, reg), ==, PATTERN_B & c->sbcfg_mask);
        g_assert_cmphex(qtest_readl(qts, other), ==,
                        PATTERN_A & c->sbcfg_mask);
    }
    qtest_quit(qts);
}

static void test_tlb(const void *opaque)
{
    const IOMMUCase *c = opaque;
    QTestState *qts = qtest_initf("-machine %s", c->machine);
    int i;

    qtest_writel(qts, c->iommu_base + IOMMU_CTRL, IOMMU_CTRL_DIAG);
    for (i = 0; i < 16; i++) {
        uint64_t tag = c->iommu_base + IOMMU_TLB_TAG + 4 * i;
        uint64_t data = c->iommu_base + IOMMU_TLB_DATA + 4 * i;

        qtest_writel(qts, tag, PATTERN_A);
        qtest_writel(qts, data, PATTERN_A);
        g_assert_cmphex(qtest_readl(qts, tag), ==, PATTERN_A);
        g_assert_cmphex(qtest_readl(qts, data), ==,
                        PATTERN_A & c->tlb_data_mask);
        qtest_writel(qts, data, 0xffffffff);
        g_assert_cmphex(qtest_readl(qts, data), ==, c->tlb_data_mask);
    }
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    int i;

    g_test_init(&argc, &argv, NULL);

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        g_autofree char *base =
            g_strdup_printf("sun4m-iommu-regs/%s/base", cases[i].machine);
        g_autofree char *sbcfg =
            g_strdup_printf("sun4m-iommu-regs/%s/sbcfg", cases[i].machine);
        g_autofree char *tlb =
            g_strdup_printf("sun4m-iommu-regs/%s/tlb", cases[i].machine);

        qtest_add_data_func(base, &cases[i], test_base);
        qtest_add_data_func(sbcfg, &cases[i], test_sbcfg);
        qtest_add_data_func(tlb, &cases[i], test_tlb);
    }

    return g_test_run();
}
