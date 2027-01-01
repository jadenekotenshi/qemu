/*
 * QTest: the Sun Ultra 80 machine's own devices
 *
 * The test drives the registers of the Psycho bridge, the EBus and the SCSI
 * controller itself. Only the test of the SHUTDOWN instruction runs a small
 * PROM of its own.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qemu/units.h"

#define PSYCHO          0x1fe00000000ULL
#define IOMMU_CTRL      (PSYCHO + 0x200)
#define IOMMU_TSB       (PSYCHO + 0x208)
#define TIMER0_COUNT    (PSYCHO + 0x1c00)
#define TIMER0_LIMIT    (PSYCHO + 0x1c08)
#define OBIO_ICLR(ino)  (PSYCHO + 0x1800 + ((ino) - 0x20) * 8)
#define OBIO_INT_DIAG   (PSYCHO + 0xa808)
#define CONFIG(dev, fn, reg) \
    (PSYCHO + 0x1000000 + ((dev) << 11) + ((fn) << 8) + (reg))
#define PCI_MEM_B       0x1ff80000000ULL

#define TIMER_IEN       0x80000000U
#define TIMER_RELOAD    0x40000000U

#define EBUS            0x1fff1000000ULL
#define NVRAM           EBUS
#define FD(r)           (EBUS + 0x3023f0 + (r))
#define SC_INDEX        (EBUS + 0x500000)
#define SC_DATA         (EBUS + 0x500004)
#define PLL             (EBUS + 0x504000)
#define MBOX(n)         (EBUS + 0x730000 + (n) * 4)
#define FD_DOR          2
#define FD_MSR          4
#define FD_DATA         5

#define SC_CTRL_POR     0x80000000U
#define SC_CTRL_B_POR   0x10000000U

#define UPA_PORT(n)     (0x1c000000000ULL + (n) * 0x200000000ULL)

#define TSB             0x100000
#define DATABUF         0x200000
#define DVMA            0xff800000U

#define PROM_SIZE       (1 * MiB)
#define RAN             0x7f0           /* the CPU came to SHUTDOWN */
#define WOKE            0x7f8           /* and got past it */

static QTestState *start(const char *args)
{
    return qtest_initf("-machine ultra80 -nographic -serial null %s", args);
}

static uint32_t sc_control(QTestState *qts)
{
    qtest_writeb(qts, SC_INDEX, 0);
    return qtest_readl(qts, SC_DATA);
}

static void test_reset_reason(void)
{
    QTestState *qts = start("");

    g_assert_cmphex(sc_control(qts), ==, SC_CTRL_POR);
    qtest_writeb(qts, PLL, 0);
    qtest_qmp_eventwait(qts, "RESET");
    g_assert_cmphex(sc_control(qts), ==, SC_CTRL_B_POR);
    qtest_system_reset(qts);
    g_assert_cmphex(sc_control(qts), ==, SC_CTRL_POR);
    qtest_quit(qts);
}

/* OpenBoot throws the variables away unless the checksum is right */
static void test_nvram(void)
{
    QTestState *qts = start("-prom-env auto-boot?=false");

    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x65f), ==, 0xff);
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x660), ==, 0x14);
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x661), ==, 'S');
    /* the IDPROM: format 1, sun4u */
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x1fd8), ==, 0x01);
    g_assert_cmphex(qtest_readb(qts, NVRAM + 0x1fd9), ==, 0x80);
    qtest_quit(qts);
}

static void test_cpus(void)
{
    QTestState *qts = start("-smp 4");

    for (int i = 0; i < 4; i++) {
        g_assert_cmphex(qtest_readq(qts, UPA_PORT(i)) >> 56, ==, 0xfc);
        qtest_writel(qts, MBOX(i), 0x86 + i * 0x100);
    }
    for (int i = 0; i < 4; i++) {
        g_assert_cmphex(qtest_readl(qts, MBOX(i)), ==, 0x86 + i * 0x100);
    }
    qtest_quit(qts);
}

static void test_timer(void)
{
    QTestState *qts = start("");

    qtest_writeq(qts, TIMER0_LIMIT, 0);
    qtest_writeq(qts, TIMER0_COUNT, 0);
    qtest_clock_step(qts, 5000 * 1000);
    g_assert_cmpint(qtest_readq(qts, TIMER0_COUNT), ==, 5000);
    /* a reload zeroes the count, and the count starts over at the limit */
    qtest_writeq(qts, TIMER0_LIMIT, TIMER_IEN | TIMER_RELOAD | 1000);
    g_assert_cmpint(qtest_readq(qts, TIMER0_COUNT), ==, 0);
    qtest_clock_step(qts, 999 * 1000);
    g_assert_cmpint(qtest_readq(qts, TIMER0_COUNT), ==, 999);
    qtest_quit(qts);
}

/* PCI is little-endian: swap what a CPU of the other kind would store */
static void le_writel(QTestState *qts, uint64_t addr, uint32_t val)
{
    qtest_writel(qts, addr, bswap32(val));
}

static uint32_t le_readl(QTestState *qts, uint64_t addr)
{
    return bswap32(qtest_readl(qts, addr));
}

/*
 * A SCSI channel runs SCRIPTS out of its own RAM, a PCI address below 2 GB,
 * and copies from main memory, above that and through the IOMMU. Then it
 * interrupts: INO 0x20 for channel 0, 0x26 for channel 1.
 */
static void test_scsi_dma(const void *opaque)
{
    int fn = GPOINTER_TO_INT(opaque);
    unsigned shift = fn ? 12 : 0;
    uint64_t regs = PCI_MEM_B + 0x10000, ram = PCI_MEM_B + 0x20000;
    QTestState *qts = start("");

    g_assert_cmphex(qtest_readl(qts, CONFIG(3, fn, 0)), ==,
                    bswap32(0x000f1000));
    g_assert_cmphex(qtest_readb(qts, CONFIG(3, fn, 0x3d)), ==, 1 + fn);
    le_writel(qts, CONFIG(3, fn, 0x14), 0x10000);
    le_writel(qts, CONFIG(3, fn, 0x18), 0x20000);
    le_writel(qts, CONFIG(3, fn, 0x04), 0x6);

    qtest_writeq(qts, TSB, 0x8000000000000002ULL | DATABUF);
    qtest_writeq(qts, IOMMU_TSB, TSB);
    qtest_writeq(qts, IOMMU_CTRL, 1);
    qtest_writel(qts, DATABUF + 0x40, 0x01234567);

    le_writel(qts, ram, 0xc0000004);            /* move memory, 4 bytes */
    le_writel(qts, ram + 4, DVMA + 0x40);
    le_writel(qts, ram + 8, 0x20800);
    le_writel(qts, ram + 12, 0x98080000);       /* interrupt */
    le_writel(qts, ram + 16, 0x55);

    g_assert_cmphex((qtest_readq(qts, OBIO_INT_DIAG) >> shift) & 3, ==, 0);
    qtest_writeb(qts, regs + 0x39, 0x04);       /* DIEN: SCRIPTS interrupts */
    le_writel(qts, regs + 0x2c, 0x20000);       /* DSP: go */
    for (int i = 0; i < 1000 && !(qtest_readb(qts, regs + 0x14) & 1); i++) {
        qtest_clock_step(qts, 100000);
    }
    g_assert_cmphex(qtest_readl(qts, ram + 0x800), ==, 0x01234567);
    g_assert_cmphex((qtest_readq(qts, OBIO_INT_DIAG) >> shift) & 3, !=, 0);
    g_assert_cmphex(qtest_readb(qts, regs + 0x0c) & 4, ==, 4);
    qtest_writeq(qts, OBIO_ICLR(fn ? 0x26 : 0x20), 0);
    g_assert_cmphex((qtest_readq(qts, OBIO_INT_DIAG) >> shift) & 3, ==, 0);
    qtest_quit(qts);
}

/* The floppy is unit 2: a seek has to say so, or OpenBoot asks forever */
static QTestState *start_floppy_seek(void)
{
    static const uint8_t recalibrate[] = { 0x07, 0x02 };
    QTestState *qts = start("");

    qtest_writeb(qts, FD(FD_DOR), 0);
    qtest_writeb(qts, FD(FD_DOR), 0x0c);
    for (int i = 0; i < 4; i++) {
        qtest_writeb(qts, FD(FD_DATA), 0x08);
        qtest_readb(qts, FD(FD_DATA));
        qtest_readb(qts, FD(FD_DATA));
    }
    for (int i = 0; i < ARRAY_SIZE(recalibrate); i++) {
        g_assert_cmphex(qtest_readb(qts, FD(FD_MSR)) & 0xc0, ==, 0x80);
        qtest_writeb(qts, FD(FD_DATA), recalibrate[i]);
    }
    qtest_clock_step(qts, 1000000000);
    return qts;
}

static void check_floppy_unit(QTestState *qts)
{
    uint8_t st0;

    qtest_writeb(qts, FD(FD_DATA), 0x08);
    st0 = qtest_readb(qts, FD(FD_DATA));
    g_assert_cmphex(st0 & 0x23, ==, 0x22);
}

static void test_floppy_unit(void)
{
    QTestState *qts = start_floppy_seek();

    check_floppy_unit(qts);
    qtest_quit(qts);
}

/* The unit goes with a saved state */
static void test_floppy_unit_migrate(void)
{
    g_autofree char *dir = g_dir_make_tmp("ultra80-XXXXXX", NULL);
    g_autofree char *state = g_strdup_printf("%s/state", dir);
    g_autofree char *uri = g_strdup_printf("file:%s", state);
    QTestState *qts = start_floppy_seek(), *to;
    bool done = false;

    qtest_qmp_assert_success(qts, "{ 'execute': 'migrate',"
                             " 'arguments': { 'uri': %s } }", uri);
    while (!done) {
        QDict *rsp = qtest_qmp_assert_success_ref(qts,
                                         "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(rsp, "status");

        g_assert_cmpstr(status, !=, "failed");
        done = !g_strcmp0(status, "completed");
        qobject_unref(rsp);
        g_usleep(10000);
    }
    qtest_quit(qts);

    to = start("-incoming defer");
    qtest_qmp_assert_success(to, "{ 'execute': 'migrate-incoming',"
                             " 'arguments': { 'uri': %s } }", uri);
    qtest_qmp_eventwait(to, "RESUME");
    check_floppy_unit(to);
    qtest_quit(to);
    unlink(state);
    rmdir(dir);
}

/* SHUTDOWN stops the CPU, and only a reset starts it again */
static void test_shutdown(void)
{
    static const uint32_t code[] = {
        0x82102001,             /* mov    1, %g1 */
        0xc2702000 | RAN,       /* stx    %g1, [RAN] */
        0x81b01000,             /* shutdown */
        0xc2702000 | WOKE,      /* stx    %g1, [WOKE] */
        0x10800000,             /* ba     . */
        0x01000000,             /* nop */
    };
    g_autofree uint8_t *prom = g_malloc0(PROM_SIZE);
    g_autofree char *path = NULL;
    QTestState *qts;
    int fd;

    memcpy(prom, "OBMD", 4);
    for (int i = 0; i < ARRAY_SIZE(code); i++) {
        stl_be_p(prom + 0x20 + i * 4, code[i]);
    }
    fd = g_file_open_tmp("ultra80-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, prom, PROM_SIZE), ==, PROM_SIZE);
    close(fd);

    qts = qtest_initf("-M ultra80 -accel tcg -nographic -serial null -bios %s",
                      path);
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < 1000 && !qtest_readq(qts, RAN); i++) {
            g_usleep(10000);
        }
        g_assert_cmphex(qtest_readq(qts, RAN), ==, 1);
        g_usleep(200000);
        g_assert_cmphex(qtest_readq(qts, WOKE), ==, 0);
        qtest_writeq(qts, RAN, 0);
        qtest_system_reset(qts);
    }
    qtest_quit(qts);
    unlink(path);
}

/* Two Creators, each in its own UPA port and with its own memory */
static void test_two_creators(void)
{
    QTestState *qts = qtest_init("-machine ultra80,creators=2 -display none "
                                 "-serial null -vga std");
    /* the FCode: "upa-portid" is my-space 1c0 - 2/, not a number */
    static const uint8_t portid[] = {
        0x01, 0x03, 0x10, 0x00, 0x00, 0x01, 0xc0, 0x1f, 0x57, 0x01, 0x11,
        0x12, 0x0a, 'u', 'p', 'a', '-', 'p', 'o', 'r', 't', 'i', 'd',
    };

    for (int i = 0; i < 2; i++) {
        uint64_t card = UPA_PORT(0x1e - i);
        uint8_t rom[2048];
        bool found = false;

        qtest_memread(qts, card, rom, sizeof(rom));
        g_assert_cmphex(rom[0], ==, 0xf1);
        for (int j = 0; j + sizeof(portid) <= sizeof(rom); j++) {
            found |= !memcmp(rom + j, portid, sizeof(portid));
        }
        g_assert_true(found);
        /* a pixel each, in the 24-bit view */
        qtest_writel(qts, card + 0x2000000, 0x00112233 * (i + 1));
    }
    g_assert_cmphex(qtest_readl(qts, UPA_PORT(0x1e) + 0x2000000) & 0xffffff,
                    ==, 0x112233);
    g_assert_cmphex(qtest_readl(qts, UPA_PORT(0x1d) + 0x2000000) & 0xffffff,
                    ==, 0x224466);
    qtest_quit(qts);
}

/*
 * The PGX64's registers lie over the last 2 KiB of its 8 MiB, in both halves
 * of the aperture. BUS_CNTL turns them off, and the memory is there then.
 */
static void test_pgx64_windows(void)
{
    uint64_t fb = PCI_MEM_B + 0x1000000, half = 0x800000;
    uint64_t block1 = fb + half - 0x800, block0 = fb + half - 0x400;
    uint64_t bus_cntl = PCI_MEM_B + 0x2000000 + 0x4a0;
    QTestState *qts = start("-device ati-rage-pro,vram-mb=8,addr=2");
    uint32_t bus, reg0, reg1;

    g_assert_cmphex(qtest_readl(qts, CONFIG(2, 0, 0)), ==,
                    bswap32(0x47501002));
    le_writel(qts, CONFIG(2, 0, 0x10), 0x1000000);
    le_writel(qts, CONFIG(2, 0, 0x18), 0x2000000);
    le_writel(qts, CONFIG(2, 0, 0x04), 0x2);

    bus = le_readl(qts, bus_cntl) | (1u << 27);
    le_writel(qts, bus_cntl, bus);
    g_assert_cmphex(le_readl(qts, block0 + 0xa0), ==,
                    le_readl(qts, bus_cntl));
    reg0 = le_readl(qts, block0);
    reg1 = le_readl(qts, block1);

    /* block 1 off alone, then both */
    le_writel(qts, bus_cntl, bus & ~(1u << 27));
    le_writel(qts, block1, 0x11223344);
    g_assert_cmphex(le_readl(qts, block1), ==, 0x11223344);
    g_assert_cmphex(le_readl(qts, block0), ==, reg0);

    le_writel(qts, bus_cntl, bus | (1u << 4));
    le_writel(qts, block0, 0x55667788);
    g_assert_cmphex(le_readl(qts, block0), ==, 0x55667788);
    g_assert_cmphex(le_readl(qts, block0 + half), ==, 0x55667788);
    g_assert_cmphex(le_readl(qts, block1 + half), ==, 0x11223344);

    /* and back: the registers did not take those values */
    le_writel(qts, bus_cntl, bus);
    g_assert_cmphex(le_readl(qts, block0), ==, reg0);
    g_assert_cmphex(le_readl(qts, block1), ==, reg1);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/ultra80/reset-reason", test_reset_reason);
    qtest_add_func("/ultra80/nvram", test_nvram);
    qtest_add_func("/ultra80/cpus", test_cpus);
    qtest_add_func("/ultra80/psycho/timer", test_timer);
    qtest_add_data_func("/ultra80/scsi-dma/0", GINT_TO_POINTER(0),
                        test_scsi_dma);
    qtest_add_data_func("/ultra80/scsi-dma/1", GINT_TO_POINTER(1),
                        test_scsi_dma);
    qtest_add_func("/ultra80/two-creators", test_two_creators);
    qtest_add_func("/ultra80/pgx64-windows", test_pgx64_windows);
    qtest_add_func("/ultra80/floppy-unit", test_floppy_unit);
    qtest_add_func("/ultra80/floppy-unit-migrate",
                   test_floppy_unit_migrate);
    if (qtest_has_accel("tcg")) {
        qtest_add_func("/ultra80/shutdown", test_shutdown);
    }
    return g_test_run();
}
