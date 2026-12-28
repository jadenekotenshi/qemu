/*
 * QTest: the chips of the SGI Indy (IP24)
 *
 * The IDs that the PROM and IRIX look at, the power button, and the end of
 * the Ethernet's rings.  Nothing runs on the CPU there: the test
 * drives the registers itself.  The last test runs a small PROM.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"
#include "qemu/bswap.h"

#define MC_SYSID        0x1fa0001cULL
#define MC_MEMCFG0      0x1fa000c4ULL

#define HPC3            0x1fb80000ULL
#define ENET_RX_NBDP    (HPC3 + 0x14004)
#define ENET_RX_CTRL    (HPC3 + 0x15004)
#define ENET_RESET      (HPC3 + 0x15014)
#define ENET_TX_NBDP    (HPC3 + 0x16004)
#define ENET_TX_CTRL    (HPC3 + 0x17004)
#define SEEQ_RX_CMD     (HPC3 + 0x5401b)
#define IOC             (HPC3 + 0x59800)
#define IOC_PANEL       (IOC + 0x53)
#define IOC_SYS_ID      (IOC + 0x5b)
#define IOC_L1_STAT     (IOC + 0x8b)

#define SYS_ID_INDY     0x26
#define PANEL_POWER     0x01
#define PANEL_POWER_INT 0x02
#define PANEL_IDLE      0xf2
#define L1_PANEL        0x02

#define RESET_CLRINT    0x02
#define TX_ACTIVE       0x200
#define RX_ACTIVE       0x200
#define RX_ALL          0x40            /* promiscuous */

/* a transmit descriptor: buffer, flags and count, next */
#define RING            0x08100000ULL
#define DESC(n)         (RING + (n) * 16)
#define BUFFER          0x08110000
#define DESC_EOX        0x80000000
#define DESC_EOP        0x40000000
#define DESC_XIE        0x20000000
#define DESC_TXD        0x00008000
#define DESC_ROWN       0x00004000

#define INDY_ARGS       "-machine indy,graphics=off "

static void test_ids(void)
{
    QTestState *qts = qtest_init(INDY_ARGS);

    /* the MC's revision and the EISA bit */
    g_assert_cmphex(qtest_readl(qts, MC_SYSID), ==, 0x13);
    g_assert_cmphex(qtest_readb(qts, IOC_SYS_ID), ==, SYS_ID_INDY);
    qtest_quit(qts);
}

static void test_power_button(void)
{
    QTestState *qts = qtest_init(INDY_ARGS);
    uint8_t panel;

    g_assert_cmphex(qtest_readb(qts, IOC_PANEL), ==, PANEL_IDLE | PANEL_POWER);
    g_assert_cmphex(qtest_readb(qts, IOC_L1_STAT) & L1_PANEL, ==, 0);

    qtest_qmp_assert_success(qts, "{ 'execute': 'system_powerdown' }");
    qtest_qmp_eventwait(qts, "POWERDOWN");
    panel = qtest_readb(qts, IOC_PANEL);
    g_assert_cmphex(panel, ==, (PANEL_IDLE | PANEL_POWER) & ~PANEL_POWER_INT);
    g_assert_cmphex(qtest_readb(qts, IOC_L1_STAT) & L1_PANEL, ==, L1_PANEL);

    /* a one in the interrupt's bit clears it */
    qtest_writeb(qts, IOC_PANEL, PANEL_POWER | PANEL_POWER_INT);
    g_assert_cmphex(qtest_readb(qts, IOC_L1_STAT) & L1_PANEL, ==, 0);

    /* the power supply goes off: QEMU ends */
    qtest_writeb(qts, IOC_PANEL, 0);
    qtest_qmp_eventwait(qts, "SHUTDOWN");
    qtest_quit(qts);
}

/* One packet at the end of the chain */
static void tx_queue(QTestState *qts, int n)
{
    qtest_writel(qts, DESC(n), BUFFER);
    qtest_writel(qts, DESC(n) + 4, DESC_EOX | DESC_EOP | DESC_XIE | 60);
    qtest_writel(qts, DESC(n) + 8, DESC(n + 1));
    if (n) {
        qtest_writel(qts, DESC(n - 1) + 4,
                     qtest_readl(qts, DESC(n - 1) + 4) & ~DESC_EOX);
    }
}

static void tx_start(QTestState *qts, int n)
{
    qtest_writel(qts, ENET_TX_NBDP, DESC(n));
    qtest_writel(qts, ENET_TX_CTRL, TX_ACTIVE);
}

static bool tx_sent(QTestState *qts, int n)
{
    return qtest_readl(qts, DESC(n) + 4) & DESC_TXD;
}

static bool tx_active(QTestState *qts)
{
    return qtest_readl(qts, ENET_TX_CTRL) & TX_ACTIVE;
}

/*
 * IRIX 5.3 looks if the channel runs right after it queued a packet, and
 * hangs if that packet is out already.
 */
static void test_enet_tx_end(void)
{
    QTestState *qts = qtest_init(INDY_ARGS "-m 64");

    qtest_writel(qts, MC_MEMCFG0, 0x2f200000);  /* 64 MB at 0x08000000 */
    qtest_writel(qts, DESC(0), 0x12345678);
    g_assert_cmphex(qtest_readl(qts, DESC(0)), ==, 0x12345678);

    /* both are out before the driver looks: the end is news once */
    tx_queue(qts, 0);
    tx_queue(qts, 1);
    tx_start(qts, 0);
    g_assert_true(tx_active(qts));
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_true(tx_sent(qts, 0));
    g_assert_true(tx_sent(qts, 1));
    g_assert_true(tx_active(qts));
    g_assert_false(tx_active(qts));

    /* the channel stopped before the next was queued: start it */
    tx_queue(qts, 2);
    tx_start(qts, 2);
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_true(tx_sent(qts, 2));
    tx_queue(qts, 3);
    g_assert_false(tx_active(qts));
    g_assert_false(tx_sent(qts, 3));

    /* the interrupt says that it is at the end */
    tx_start(qts, 3);
    qtest_clock_step(qts, 1000 * 1000);
    g_assert_true(tx_sent(qts, 3));
    qtest_writel(qts, ENET_RESET, RESET_CLRINT);
    g_assert_false(tx_active(qts));

    qtest_quit(qts);
}

/* A descriptor for one received frame, the last of the chain */
static void rx_queue(QTestState *qts, int n)
{
    qtest_writel(qts, DESC(n), BUFFER);
    qtest_writel(qts, DESC(n) + 4, DESC_EOX | DESC_XIE | DESC_ROWN | 1586);
    qtest_writel(qts, DESC(n) + 8, DESC(n + 1));
    qtest_writel(qts, BUFFER + 16, 0);
}

static void rx_start(QTestState *qts, int n)
{
    rx_queue(qts, n);
    qtest_writel(qts, ENET_RX_NBDP, DESC(n));
    qtest_writel(qts, ENET_RX_CTRL, RX_ACTIVE);
}

/* From the other end of the wire: a frame that says n in its data */
static void rx_send(int fd, uint8_t n)
{
    uint8_t frame[4 + 60] = { 0, 0, 0, 60, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

    memset(frame + 4 + 14, n, 4);
    g_assert_cmpint(write(fd, frame, sizeof(frame)), ==, sizeof(frame));
}

/* The frame that came in, 0 if none does */
static uint8_t rx_wait(QTestState *qts, int n)
{
    int i;

    for (i = 0; i < 20; i++) {
        if (!(qtest_readl(qts, DESC(n) + 4) & DESC_ROWN)) {
            /* two bytes of padding come first */
            return qtest_readb(qts, BUFFER + 16);
        }
        g_usleep(10000);
    }
    return 0;
}

/*
 * The channel stops at the last descriptor.  The frames that come before the
 * driver starts it again wait, but not for ever.
 */
static void test_enet_rx_hold(void)
{
    QTestState *qts;
    int fd[2];

    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, fd), ==, 0);
    qts = qtest_initf(INDY_ARGS "-m 64 -nic socket,fd=%d", fd[1]);
    close(fd[1]);
    qtest_writel(qts, MC_MEMCFG0, 0x2f200000);
    qtest_writel(qts, ENET_RESET, 0);
    qtest_writeb(qts, SEEQ_RX_CMD, RX_ALL);
    qtest_clock_step(qts, 1000);

    rx_start(qts, 0);
    rx_send(fd[0], 1);
    rx_send(fd[0], 2);
    g_assert_cmpint(rx_wait(qts, 0), ==, 1);
    g_assert_cmphex(qtest_readl(qts, ENET_RX_CTRL) & RX_ACTIVE, ==, 0);
    qtest_clock_step(qts, 10 * 1000 * 1000);
    rx_start(qts, 1);
    g_assert_cmpint(rx_wait(qts, 1), ==, 2);

    /* nobody comes for this one */
    rx_send(fd[0], 3);
    g_usleep(50000);
    qtest_clock_step(qts, 200 * 1000 * 1000);
    rx_start(qts, 2);
    g_assert_cmpint(rx_wait(qts, 2), ==, 0);
    rx_send(fd[0], 4);
    g_assert_cmpint(rx_wait(qts, 2), ==, 4);

    qtest_quit(qts);
    close(fd[0]);
}

/*
 * A kernel reads the instruction at EPC with EXL set, where it can't take a
 * TLB miss: on a real CPU the page is in the TLB, since the instruction came
 * from it.  IRIX 6.5 does so for the cvt.s.l of an R5000 rev 1.0.
 *
 * The PROM below maps its page 1 at 0x00400000 and calls the break there.
 * Before each call it writes 40 random TLB entries, which drive that page's
 * entry out about every second time.  The break's handler writes a wired
 * entry and loads the instruction.  Counts the breaks at RESULTS, and writes
 * to RESULTS + 4 when the load took an exception or got something else.
 */
#define RESULTS         0x08000800ULL
#define PROM_SIZE       (512 * 1024)
#define BREAKS          2000
#define SECONDS         10

/* at 0x000 */
static const uint32_t reset_code[] = {
    0x3c04bfa0,     /*        lui   a0, 0xbfa0      the memory controller */
    0x3c052f20,     /*        lui   a1, 0x2f20 */
    0xac8500c4,     /*        sw    a1, 0xc4(a0)    64 MB at 0x08000000 */
    0x3c050040,     /*        lui   a1, 0x0040 */
    0x40856000,     /*        mtc0  a1, Status      BEV: kernel mode */
    0x40802800,     /*        mtc0  zero, PageMask */
    0x24050001,     /*        addiu a1, zero, 1 */
    0x40853000,     /*        mtc0  a1, Wired */
    0x40801000,     /*        mtc0  zero, EntryLo0 */
    0x40801800,     /*        mtc0  zero, EntryLo1 */
    0x3c13a800,     /*        lui   s3, 0xa800      the results */
    0x40057800,     /*        mfc0  a1, PRId */
    0xae650808,     /*        sw    a1, 0x808(s3) */
    0x3c06c000,     /*        lui   a2, 0xc000 */
    0x34c80000,     /*        ori   t0, a2, 0       a new page for each entry */
    0x24090040,     /*        addiu t1, zero, 64 */
    0x40885000,     /* clear: mtc0  t0, EntryHi */
    0x42000006,     /*        tlbwr */
    0x2529ffff,     /*        addiu t1, t1, -1 */
    0x1520fffc,     /*        bne   t1, zero, clear */
    0x25082000,     /*        addiu t0, t0, 0x2000 */
    0x341b0000,     /*        ori   k1, zero, 0 */
    0x34100000,     /*        ori   s0, zero, 0 */
    0x3c190040,     /*        lui   t9, 0x0040 */
    0x37391000,     /*        ori   t9, t9, 0x1000 */
    0x01064025,     /* round: or    t0, t0, a2      stay in kernel space */
    0x24090028,     /*        addiu t1, zero, 40 */
    0x40885000,     /* evict: mtc0  t0, EntryHi */
    0x42000006,     /*        tlbwr */
    0x2529ffff,     /*        addiu t1, t1, -1 */
    0x1520fffc,     /*        bne   t1, zero, evict */
    0x25082000,     /*        addiu t0, t0, 0x2000 */
    0x0320f809,     /*        jalr  t9 */
    0x40805000,     /*        mtc0  zero, EntryHi */
    0xae700800,     /*        sw    s0, 0x800(s3) */
    0x1000fff5,     /*        b     round */
    0x00000000,     /*        nop */
};

/* at 0x200, the TLB refill vector */
static const uint32_t refill_code[] = {
    0x3c1a007f,     /*        lui   k0, 0x007f      the PROM, uncached */
    0x375a0012,     /*        ori   k0, k0, 0x0012 */
    0x409a1000,     /*        mtc0  k0, EntryLo0 */
    0x275a0040,     /*        addiu k0, k0, 0x40 */
    0x409a1800,     /*        mtc0  k0, EntryLo1 */
    0x42000006,     /*        tlbwr */
    0x40801000,     /*        mtc0  zero, EntryLo0 */
    0x40801800,     /*        mtc0  zero, EntryLo1 */
    0x42000018,     /*        eret */
};

/* at 0x380, the general exception vector */
static const uint32_t general_code[] = {
    0x17600010,     /*        bne   k1, zero, lost */
    0x241b0001,     /*        addiu k1, zero, 1 */
    0x40885000,     /*        mtc0  t0, EntryHi     the wired entry, a new page */
    0x40800000,     /*        mtc0  zero, Index */
    0x42000002,     /*        tlbwi */
    0x25082000,     /*        addiu t0, t0, 0x2000 */
    0x40805000,     /*        mtc0  zero, EntryHi */
    0x401a7000,     /*        mfc0  k0, EPC */
    0x8f5a0000,     /*        lw    k0, 0(k0)       the instruction */
    0x241b000d,     /*        addiu k1, zero, 0xd */
    0x175b0006,     /*        bne   k0, k1, lost */
    0x401a7000,     /*        mfc0  k0, EPC */
    0x275a0004,     /*        addiu k0, k0, 4 */
    0x409a7000,     /*        mtc0  k0, EPC */
    0x26100001,     /*        addiu s0, s0, 1 */
    0x341b0000,     /*        ori   k1, zero, 0 */
    0x42000018,     /*        eret */
    0xae7b0804,     /* lost:  sw    k1, 0x804(s3) */
    0x1000fffe,     /*        b     lost */
    0x00000000,     /*        nop */
};

/* at 0x1000, seen at 0x00401000 */
static const uint32_t mapped_code[] = {
    0x0000000d,     /*        break */
    0x03e00008,     /*        jr    ra */
    0x00000000,     /*        nop */
};

static void put_code(uint8_t *prom, uint32_t at, const uint32_t *code,
                     size_t words)
{
    for (size_t i = 0; i < words; i++) {
        stl_be_p(prom + at + i * 4, code[i]);
    }
}

static void test_tlb_epc(const void *data)
{
    const char *cpu = data;
    g_autofree uint8_t *prom = g_malloc0(PROM_SIZE);
    g_autofree char *path = NULL;
    gint64 end = g_get_monotonic_time() + SECONDS * G_TIME_SPAN_SECOND;
    uint32_t breaks = 0, lost = 0, prid;
    QTestState *qts;
    int fd;

    put_code(prom, 0x000, reset_code, ARRAY_SIZE(reset_code));
    put_code(prom, 0x200, refill_code, ARRAY_SIZE(refill_code));
    put_code(prom, 0x380, general_code, ARRAY_SIZE(general_code));
    put_code(prom, 0x1000, mapped_code, ARRAY_SIZE(mapped_code));
    fd = g_file_open_tmp("indy-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, prom, PROM_SIZE), ==, PROM_SIZE);
    close(fd);

    qts = qtest_initf(INDY_ARGS "-accel tcg -m 64 -cpu %s -bios %s", cpu, path);
    while (g_get_monotonic_time() < end && !lost && breaks < BREAKS) {
        g_usleep(10000);
        breaks = qtest_readl(qts, RESULTS);
        lost = qtest_readl(qts, RESULTS + 4);
    }
    prid = qtest_readl(qts, RESULTS + 8);
    qtest_quit(qts);
    unlink(path);

    g_test_message("%s: %u breaks, lost: %u", cpu, breaks, lost);
    g_assert_cmpuint(lost, ==, 0);
    g_assert_cmpuint(breaks, >=, BREAKS);
    g_assert_cmphex(prid >> 8, ==, g_str_equal(cpu, "R5000") ? 0x23 : 0x04);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/indy/ids", test_ids);
    qtest_add_func("/indy/power-button", test_power_button);
    qtest_add_func("/indy/enet-tx-end", test_enet_tx_end);
    qtest_add_func("/indy/enet-rx-hold", test_enet_rx_hold);
    if (qtest_has_accel("tcg")) {
        qtest_add_data_func("/indy/tlb-epc/R4400SC", "R4400SC", test_tlb_epc);
        qtest_add_data_func("/indy/tlb-epc/R5000", "R5000", test_tlb_epc);
    }
    return g_test_run();
}
