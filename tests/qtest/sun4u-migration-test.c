/*
 * QTest: the sabre's, the IOMMU's and the ebus's state across a migration
 * on sun4u
 *
 * The sabre host bridge, the sun4u IOMMU and the PCI functions of the ebus
 * and of the sabre had no migration state. After a migration (or a loadvm,
 * which resets the machine first) the interrupt mapping registers were back
 * at their reset values with their valid bits clear, the outstanding
 * interrupt request was forgotten and the IOMMU was off: no interrupt from
 * the on-board devices reached the CPU (the serial console stayed silent),
 * DMA went to the DVMA address taken as a physical address, and the ebus's
 * BAR0 was unmapped.
 *
 * The machine is saved to a file by one QEMU and loaded by another with
 * -incoming. The sabre's interrupt lines are driven from the test, and its
 * requests go to the test instead of the CPU.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include "hw/pci/pci_regs.h"

#define SABRE_CONFIG    0x1fe00000000ULL    /* sabre registers (big-endian) */
#define IMR_ENABLED     0x80000000

/* ino 0x20: the IDE controller, an OBIO interrupt */
#define INO_HDD         0x20
#define OBIO_IMR_HDD    (SABRE_CONFIG + 0x1004)
#define OBIO_CLR_HDD    (SABRE_CONFIG + 0x1804)
/* ino 0x2b: the serial console, an OBIO interrupt */
#define OBIO_IMR_SER    (SABRE_CONFIG + 0x1000 + 0xb * 8 + 4)
/* ino 0x10: INTA of slot 0 of pciB, where the NIC goes */
#define INO_NIC         0x10
#define PCI_IMR_SLOT4   (SABRE_CONFIG + 0xc00 + 4 * 8 + 4)
#define PCI_CLR_NIC     (SABRE_CONFIG + 0x1400 + INO_NIC * 8 + 4)
#define PCI_CONTROL     (SABRE_CONFIG + 0x2000)
#define PCI_CONTROL_VAL 0x00000103

/* PCI configuration space, little-endian: byte accesses only */
#define PCI_CONFIG      0x1fe01000000ULL
#define DEVFN_SABRE     0x00                /* 00:00.0, the sabre's own */
#define DEVFN_SIMBA_A   0x09                /* 00:01.1 */
#define DEVFN_EBUS      0x08                /* 01:01.0 */
#define EBUS_BAR0       0x20000000

/* The IOMMU, at 0x200 in the sabre's registers */
#define IOMMU_CTRL      (SABRE_CONFIG + 0x200)
#define IOMMU_BASE      (SABRE_CONFIG + 0x208)
#define IOMMU_CTRL_VAL  0x0000000000070005ULL   /* TSB size 7, 64K, MMU_EN */
#define IOMMU_BASE_VAL  0x0000000000ffe000ULL

static char sabre[64];

static void find_sabre(QTestState *qts)
{
    int i;

    for (i = 0; i < 64; i++) {
        QDict *rsp;
        bool found;

        snprintf(sabre, sizeof(sabre), "/machine/unattached/device[%d]", i);
        rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': "
                        "{ 'path': %s, 'property': 'type' } }", sabre);
        found = qdict_haskey(rsp, "return") &&
                !strcmp(qdict_get_str(rsp, "return"), "sabre");
        qobject_unref(rsp);
        if (found) {
            return;
        }
    }
    g_assert_not_reached();
}

static uint64_t cfg_addr(int bus, int devfn, int reg)
{
    return PCI_CONFIG + (bus << 16) + (devfn << 8) + reg;
}

static uint32_t cfg_read(QTestState *qts, int bus, int devfn, int reg,
                         int len)
{
    uint32_t val = 0;
    int i;

    for (i = 0; i < len; i++) {
        val |= qtest_readb(qts, cfg_addr(bus, devfn, reg + i)) << (8 * i);
    }
    return val;
}

static void cfg_write(QTestState *qts, int bus, int devfn, int reg,
                      uint32_t val, int len)
{
    int i;

    for (i = 0; i < len; i++) {
        qtest_writeb(qts, cfg_addr(bus, devfn, reg + i), val >> (8 * i));
    }
}

static void line(QTestState *qts, int ino, int level)
{
    qtest_set_irq_in(qts, sabre, "pbm-irq", ino, level);
}

static void migrate_to_file(QTestState *qts, const char *uri)
{
    QDict *rsp;
    const char *status;
    int i;

    qtest_qmp_assert_success(qts, "{'execute': 'migrate',"
                             " 'arguments': {'uri': %s}}", uri);
    for (i = 0; i < 3000; i++) {
        rsp = qtest_qmp_assert_success_ref(qts,
                                           "{'execute': 'query-migrate'}");
        status = qdict_haskey(rsp, "status") ? qdict_get_str(rsp, "status")
                                             : "";
        if (!strcmp(status, "completed")) {
            qobject_unref(rsp);
            return;
        }
        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(rsp);
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

/*
 * The destination loads the file and resumes before our QMP client has
 * connected, so its RESUME event is lost: poll the status instead.
 */
static void wait_running(QTestState *qts)
{
    QDict *rsp;
    bool running;
    int i;

    for (i = 0; i < 1000; i++) {
        rsp = qtest_qmp_assert_success_ref(qts,
                                           "{'execute': 'query-status'}");
        running = !strcmp(qdict_get_str(rsp, "status"), "running");
        qobject_unref(rsp);
        if (running) {
            return;
        }
        g_usleep(10 * 1000);
    }
    g_error("destination not running 10 s after -incoming");
}

/* Saves src to a file, quits it and loads the file into a new QEMU */
static QTestState *migrate(QTestState *src)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    QTestState *dst;
    int fd;

    fd = g_file_open_tmp("sun4u-migration-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    migrate_to_file(src, uri);
    qtest_quit(src);

    dst = qtest_initf("-machine sun4u -nodefaults -incoming %s", uri);
    wait_running(dst);
    unlink(path);
    return dst;
}

/*
 * The guest's interrupt mapping and PCI control registers, an outstanding
 * IDE request and a NIC interrupt waiting behind it. On the other side the
 * registers read as on the source, and when the guest clears the IDE
 * request the NIC's comes.
 */
static void test_sabre(void)
{
    static const uint64_t regs[] = {
        OBIO_IMR_HDD, OBIO_IMR_SER, PCI_IMR_SLOT4, PCI_CONTROL
    };
    uint32_t val[ARRAY_SIZE(regs)];
    QTestState *src, *dst;
    int i;

    src = qtest_init("-machine sun4u -nodefaults");
    find_sabre(src);
    qtest_irq_intercept_out_named(src, sabre, "ivec-irq");
    qtest_writel(src, OBIO_IMR_HDD, IMR_ENABLED);
    qtest_writel(src, OBIO_IMR_SER, IMR_ENABLED);
    qtest_writel(src, PCI_IMR_SLOT4, IMR_ENABLED);
    qtest_writel(src, PCI_CONTROL, PCI_CONTROL_VAL);
    for (i = 0; i < ARRAY_SIZE(regs); i++) {
        val[i] = qtest_readl(src, regs[i]);
    }
    for (i = 0; i < 3; i++) {
        g_assert_cmphex(val[i] & IMR_ENABLED, ==, IMR_ENABLED);
    }
    g_assert_cmphex(val[3], ==, PCI_CONTROL_VAL);
    line(src, INO_HDD, 1);
    g_assert_true(qtest_get_irq(src, INO_HDD));
    line(src, INO_NIC, 1);
    g_assert_false(qtest_get_irq(src, INO_NIC));

    dst = migrate(src);
    find_sabre(dst);
    qtest_irq_intercept_out_named(dst, sabre, "ivec-irq");
    for (i = 0; i < ARRAY_SIZE(regs); i++) {
        g_assert_cmphex(qtest_readl(dst, regs[i]), ==, val[i]);
    }

    /* The guest handles the IDE interrupt: the NIC's request comes */
    line(dst, INO_HDD, 0);
    qtest_writel(dst, OBIO_CLR_HDD, 0);
    g_assert_true(qtest_get_irq(dst, INO_NIC));

    /* and once that is cleared, the next IDE interrupt gets through */
    line(dst, INO_NIC, 0);
    qtest_writel(dst, PCI_CLR_NIC, 0);
    g_assert_false(qtest_get_irq(dst, INO_NIC));
    line(dst, INO_HDD, 1);
    g_assert_true(qtest_get_irq(dst, INO_HDD));
    qtest_quit(dst);
}

/* The IOMMU's control and TSB base registers */
static void test_iommu(void)
{
    QTestState *src, *dst;

    src = qtest_init("-machine sun4u -nodefaults");
    qtest_writeq(src, IOMMU_CTRL, IOMMU_CTRL_VAL);
    qtest_writeq(src, IOMMU_BASE, IOMMU_BASE_VAL);
    g_assert_cmphex(qtest_readq(src, IOMMU_CTRL), ==, IOMMU_CTRL_VAL);

    dst = migrate(src);
    g_assert_cmphex(qtest_readq(dst, IOMMU_CTRL), ==, IOMMU_CTRL_VAL);
    g_assert_cmphex(qtest_readq(dst, IOMMU_BASE), ==, IOMMU_BASE_VAL);
    qtest_quit(dst);
}

/*
 * The PCI configuration space of the ebus (its BAR0, which OpenBSD reads,
 * its command register and interrupt line) and of the sabre's own PCI
 * function, as the firmware leaves them
 */
static void test_pci_config(void)
{
    QTestState *src, *dst;
    uint32_t cmd;

    src = qtest_init("-machine sun4u -nodefaults");
    /* simba A's bus numbers, so that bus 1 can be reached */
    cfg_write(src, 0, DEVFN_SIMBA_A, PCI_PRIMARY_BUS, 0x010100, 3);
    cfg_write(src, 1, DEVFN_EBUS, PCI_BASE_ADDRESS_0, EBUS_BAR0, 4);
    cmd = cfg_read(src, 1, DEVFN_EBUS, PCI_COMMAND, 2) | PCI_COMMAND_MEMORY;
    cfg_write(src, 1, DEVFN_EBUS, PCI_COMMAND, cmd, 2);
    cfg_write(src, 1, DEVFN_EBUS, PCI_INTERRUPT_LINE, 0x05, 1);
    cfg_write(src, 0, DEVFN_SABRE, PCI_INTERRUPT_LINE, 0x05, 1);
    g_assert_cmphex(cfg_read(src, 1, DEVFN_EBUS, PCI_BASE_ADDRESS_0, 4), ==,
                    EBUS_BAR0);

    dst = migrate(src);
    g_assert_cmphex(cfg_read(dst, 1, DEVFN_EBUS, PCI_BASE_ADDRESS_0, 4), ==,
                    EBUS_BAR0);
    g_assert_cmphex(cfg_read(dst, 1, DEVFN_EBUS, PCI_COMMAND, 2), ==, cmd);
    g_assert_cmphex(cfg_read(dst, 1, DEVFN_EBUS, PCI_INTERRUPT_LINE, 1), ==,
                    0x05);
    g_assert_cmphex(cfg_read(dst, 0, DEVFN_SABRE, PCI_INTERRUPT_LINE, 1), ==,
                    0x05);
    qtest_quit(dst);
}

/*
 * Where the sabre's interrupt request is in a saved machine: 248 bytes
 * into its section (pci_irq_in, pci_control[16], pci_irq_map[8],
 * pci_err_irq_map[4] and obio_irq_map[32] come first), after the
 * section's name, instance and version (2; 1 before the pending inos,
 * which come after it, were added). With no request outstanding it holds
 * NO_REQUEST.
 */
#define NO_REQUEST      0x41
#define REQUEST_OFFSET  (8 + 4 * (16 + 8 + 4 + 32))

static uint8_t *find_request(uint8_t *buf, size_t len)
{
    static const char name[] = "sabre";
    const size_t nlen = sizeof(name) - 1;
    uint8_t *found = NULL;
    size_t i;

    for (i = 0; i + nlen + 8 + REQUEST_OFFSET + 4 <= len; i++) {
        uint8_t *data = buf + i + nlen + 8;

        if (!memcmp(buf + i, name, nlen) &&
            (ldl_be_p(data - 4) == 1 || ldl_be_p(data - 4) == 2) &&
            ldl_be_p(data + REQUEST_OFFSET) == NO_REQUEST) {
            g_assert_null(found);
            found = data + REQUEST_OFFSET;
        }
    }
    g_assert_nonnull(found);
    return found;
}

/* Loads the file with the sabre's interrupt request set to request */
static bool load_request(const char *path, uint32_t request)
{
    g_autofree char *uri = g_strdup_printf("file:%s", path);
    g_autofree char *buf = NULL;
    QTestState *dst;
    uint8_t *field;
    bool loaded = false;
    gsize len;
    int i;

    g_assert_true(g_file_get_contents(path, &buf, &len, NULL));
    field = find_request((uint8_t *)buf, len);
    stl_be_p(field, request);
    g_assert_true(g_file_set_contents(path, buf, len, NULL));

    dst = qtest_init("-machine sun4u -nodefaults -incoming defer");
    qtest_qmp_assert_success(dst, "{'execute': 'migrate-incoming',"
                             " 'arguments': {'uri': %s,"
                             " 'exit-on-error': false}}", uri);
    for (i = 0; i < 3000; i++) {
        QDict *rsp = qtest_qmp_assert_success_ref(dst,
                                           "{'execute': 'query-migrate'}");
        const char *status = qdict_haskey(rsp, "status") ?
                             qdict_get_str(rsp, "status") : "";
        bool failed = !strcmp(status, "failed");

        loaded = !strcmp(status, "completed");
        qobject_unref(rsp);
        if (loaded || failed) {
            break;
        }
        g_usleep(10 * 1000);
    }
    g_assert_cmpint(i, <, 3000);
    if (loaded) {
        /* The sabre drives the line of the request it was given */
        find_sabre(dst);
        qtest_irq_intercept_out_named(dst, sabre, "ivec-irq");
        qtest_writel(dst, OBIO_IMR_HDD, IMR_ENABLED);
        line(dst, INO_HDD, 1);
        line(dst, INO_HDD, 0);
        qtest_writel(dst, OBIO_CLR_HDD, 0);
    }
    qtest_quit(dst);

    /* back to what find_request() looks for */
    stl_be_p(field, NO_REQUEST);
    g_assert_true(g_file_set_contents(path, buf, len, NULL));
    return loaded;
}

/*
 * The interrupt request in a saved machine is an index into the sabre's 64
 * interrupt lines: a file with any other value, but for the one that says
 * no request is outstanding, is not loaded.
 */
static void test_sabre_bad_request(void)
{
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    QTestState *src;
    int fd;

    fd = g_file_open_tmp("sun4u-migration-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);
    src = qtest_init("-machine sun4u -nodefaults");
    migrate_to_file(src, uri);
    qtest_quit(src);

    g_assert_true(load_request(path, NO_REQUEST));
    g_assert_true(load_request(path, INO_HDD));
    g_assert_true(load_request(path, 0x3f));
    g_assert_false(load_request(path, 0x40));
    g_assert_false(load_request(path, NO_REQUEST + 1));
    g_assert_false(load_request(path, 0xffffffff));
    unlink(path);
}

/*
 * A guest that writes its RAM while it is saved. The page it writes is dirty
 * again after it was sent, and the next sync of the dirty bitmap tells TCG
 * so. The RAM block of sun4u comes after the PROM's, and that call took the
 * offset in the block for its address: QEMU ended with an assertion in
 * tlb_reset_dirty_range_all().
 *
 * The PROM counts in a doubleword of RAM, from power-on reset: RED state,
 * MMU off. On the other side the count goes on.
 */
#define RAM_COUNT       0x800ULL
#define PROM_WORDS      0x100
#define PROM_RESET      (0x20 / 4)      /* power-on reset: prom + 0x20 */

static const uint32_t count_code[] = {
    0xa0102000,     /*        mov   0, %l0 */
    0xa0042001,     /* loop:  inc   %l0 */
    0xe0702800,     /*        stx   %l0, [%g0 + 0x800] */
    0x10bffffe,     /*        ba    loop */
    0x01000000,     /*         nop */
};

static char *write_count_prom(void)
{
    uint32_t be[PROM_WORDS];
    char *path = NULL;
    int fd, i;

    /* Anything else: b . */
    for (i = 0; i < PROM_WORDS; i++) {
        be[i] = cpu_to_be32(0x10800000);
    }
    for (i = 0; i < ARRAY_SIZE(count_code); i++) {
        be[PROM_RESET + i] = cpu_to_be32(count_code[i]);
    }
    fd = g_file_open_tmp("sun4u-migration-prom-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, be, sizeof(be)), ==, sizeof(be));
    close(fd);
    return path;
}

/* The count is past what it was, within 10 s */
static uint64_t wait_count(QTestState *qts, uint64_t was)
{
    uint64_t count;
    int i;

    for (i = 0; i < 1000; i++) {
        count = qtest_readq(qts, RAM_COUNT);
        if (count > was) {
            return count;
        }
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

static void test_dirty_ram(void)
{
    g_autofree char *prom = write_count_prom();
    g_autofree char *path = NULL;
    g_autofree char *uri = NULL;
    QTestState *src, *dst;
    uint64_t count;
    int fd;

    fd = g_file_open_tmp("sun4u-migration-XXXXXX.mig", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    close(fd);
    uri = g_strdup_printf("file:%s", path);

    src = qtest_initf("-machine sun4u -accel tcg -nodefaults -bios %s", prom);
    wait_count(src, 0);
    migrate_to_file(src, uri);
    count = qtest_readq(src, RAM_COUNT);
    qtest_quit(src);

    dst = qtest_initf("-machine sun4u -accel tcg -nodefaults -bios %s "
                      "-incoming %s", prom, uri);
    wait_running(dst);
    g_assert_cmpuint(qtest_readq(dst, RAM_COUNT), >=, count);
    wait_count(dst, count);
    qtest_quit(dst);
    unlink(path);
    unlink(prom);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4u-migration/sabre", test_sabre);
    qtest_add_func("sun4u-migration/sabre-bad-request", test_sabre_bad_request);
    qtest_add_func("sun4u-migration/iommu", test_iommu);
    qtest_add_func("sun4u-migration/pci-config", test_pci_config);
    if (qtest_has_accel("tcg")) {
        qtest_add_func("sun4u-migration/dirty-ram", test_dirty_ram);
    }

    return g_test_run();
}
