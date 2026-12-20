/*
 * QTest: the sunhme's receiver after a reset, on sun4u
 *
 * Linux resets the sunhme's transmitter and receiver (a write of both bits
 * to the global reset register) when it takes the interface down, and then
 * frees the interrupt. The model only acknowledged the reset: the receiver
 * kept putting frames into the old ring and raised an interrupt for each.
 * Linux has no handler for it any more and doesn't clear the sabre's
 * request, and the sabre, which keeps one request at a time, then held
 * back every other interrupt: Debian 13 lost its IDE interrupts at
 * power-off, or panicked in the driver's handler when the interface came
 * up again.
 *
 * After a reset the receiver must take no frame until the guest enables
 * its DMA again (ERX configuration bit 0), and the reset drops the
 * transmit and receive status that is still pending.
 *
 * A link change (QMP set_link) sets the MIF's status and, with the MIF
 * interrupt unmasked (Solaris unmasks it), raises the NIC's interrupt. The
 * global status register didn't show MIFIRQ, so Solaris's handler found
 * no cause, never read the MIF status that clears it, and the line stayed
 * up; the guest stopped clearing the request, and no other interrupt got
 * through.
 *
 * Nothing runs on the CPU, so the test sets up what the firmware and the
 * driver would: bus 2 behind the simba bridge at 00:01.0 (pciB), the NIC in
 * its slot 0 (ino 0x10) with its registers in PCI memory, a receive ring in
 * RAM (the IOMMU is off, so DMA addresses are physical). Frames come in on
 * a socket netdev. The sabre's requests go to the test.
 *
 * With Sun's OpenBoot the sabre gives the PCI devices the INOs of an Ultra
 * 5/10 (its ultra5-irqs): device n of pciB has INO 0x10 + (n - 1) * 4, so
 * the NIC goes in slot 1 for INO 0x10. Each INO keeps its own state there
 * too: a request that waits for another INO's clear is sent after it. A
 * PROM file that starts with OpenBoot's magic turns this on; the CPU never
 * runs it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qemu/bswap.h"
#include "qemu/sockets.h"
#include "qobject/qdict.h"
#include "hw/pci/pci_regs.h"

#define SABRE_CONFIG    0x1fe00000000ULL    /* sabre registers (big-endian) */
#define PCI_CONFIG      0x1fe01000000ULL    /* PCI configuration space */
#define PCI_MEM         0x1ff00000000ULL    /* PCI memory space */
#define IMR_ENABLED     0x80000000
/* ino 0x10: INTA of slot 0 of pciB, the NIC; slot 4's map and its clear */
#define INO_NIC         0x10
#define PCI_IMR_SLOT4   (SABRE_CONFIG + 0xc00 + 4 * 8 + 4)
#define PCI_CLR_NIC     (SABRE_CONFIG + 0x1400 + INO_NIC * 8 + 4)
/* ino 0x20: the IDE controller, an OBIO interrupt */
#define INO_HDD         0x20
#define OBIO_IMR_HDD    (SABRE_CONFIG + 0x1004)
#define OBIO_CLR_HDD    (SABRE_CONFIG + 0x1804)

#define DEVFN_SIMBA_B   0x08                /* 00:01.0 */
#define BUS_B           2
#define DEVFN_HME       0x00                /* 02:00.0 */
#define DEVFN_HME_U5    0x08                /* 02:01.0 with ultra5-irqs */
#define HME_BAR         0x100000            /* in the bridge's 1 MB window */
#define HME             (PCI_MEM + HME_BAR)

/* Register blocks in BAR 0 (little-endian, 32-bit) */
#define SEB_RESET       0x0000
#define  SEB_RESET_ALL  0x3                 /* ETX and ERX */
#define SEB_STAT        0x0100              /* read clears all but MIF */
#define  STAT_RXTOHOST  0x10000
#define  STAT_MIFIRQ    0x800000
#define SEB_IMASK       0x0104
#define ERX_CFG         0x4000
#define  ERX_DMAENABLE  0x1                 /* ring of 32, no offset */
#define ERX_RING        0x4004
#define MAC_RXCFG       0x630c
#define  RXCFG_ENABLE   0x1
#define  RXCFG_PMISC    0x40
#define MIF_IMASK       0x7014              /* reset value 0xffff: all masked */
#define MIF_STAT        0x7018              /* read clears it */

/* Receive ring and buffers in RAM; descriptors are little-endian */
#define RING            0x100000
#define BUF             0x110000
#define BUF_SIZE        0x600
#define XD_OWN          0x80000000
#define XD_LEN_SHIFT    16
#define XD_LEN_MASK     0x3fff0000

static int sock[2];
static int hme_devfn;
static char *obp_file;

static uint64_t cfg_addr(int bus, int devfn, int reg)
{
    return PCI_CONFIG + (bus << 16) + (devfn << 8) + reg;
}

/* Byte accesses only: configuration space is little-endian */
static void cfg_write(QTestState *qts, int bus, int devfn, int reg,
                      uint32_t val, int len)
{
    int i;

    for (i = 0; i < len; i++) {
        qtest_writeb(qts, cfg_addr(bus, devfn, reg + i), val >> (8 * i));
    }
}

static uint8_t cfg_read(QTestState *qts, int bus, int devfn, int reg)
{
    return qtest_readb(qts, cfg_addr(bus, devfn, reg));
}

/* The CPU's stores are big-endian, the NIC's registers little-endian */
static void hme_write(QTestState *qts, uint32_t reg, uint32_t val)
{
    qtest_writel(qts, HME + reg, bswap32(val));
}

static uint32_t hme_read(QTestState *qts, uint32_t reg)
{
    return bswap32(qtest_readl(qts, HME + reg));
}

static void desc_write(QTestState *qts, int i, uint32_t status, uint32_t addr)
{
    uint32_t d[2] = { cpu_to_le32(status), cpu_to_le32(addr) };

    qtest_memwrite(qts, RING + i * 8, d, sizeof(d));
}

static uint32_t desc_status(QTestState *qts, int i)
{
    uint32_t status;

    qtest_memread(qts, RING + i * 8, &status, sizeof(status));
    return le32_to_cpu(status);
}

static const char *sabre;

static const char *find_sabre(QTestState *qts)
{
    static char path[64];
    int i;

    for (i = 0; i < 64; i++) {
        QDict *rsp;
        bool found;

        snprintf(path, sizeof(path), "/machine/unattached/device[%d]", i);
        rsp = qtest_qmp(qts, "{ 'execute': 'qom-get', 'arguments': "
                        "{ 'path': %s, 'property': 'type' } }", path);
        found = qdict_haskey(rsp, "return") &&
                !strcmp(qdict_get_str(rsp, "return"), "sabre");
        qobject_unref(rsp);
        if (found) {
            return path;
        }
    }
    g_assert_not_reached();
}

/* The ring with every descriptor owned by the NIC, receiving from slot 0 */
static void give_ring(QTestState *qts)
{
    int i;

    for (i = 0; i < 32; i++) {
        desc_write(qts, i, XD_OWN | (BUF_SIZE << XD_LEN_SHIFT),
                   BUF + i * BUF_SIZE);
    }
    hme_write(qts, ERX_RING, RING);
    hme_write(qts, ERX_CFG, ERX_DMAENABLE);
}

/*
 * A PROM that the machine takes for Sun's OpenBoot (its magic, "OBMD"), so
 * that it sets the sabre's ultra5-irqs. Under qtest the CPU doesn't run it.
 */
static char *make_obp_file(void)
{
    static const char magic[64] = "OBMD";
    char *path = NULL;
    int fd = g_file_open_tmp("sun4u-obp-XXXXXX.bin", &path, NULL);

    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, magic, sizeof(magic)), ==, sizeof(magic));
    close(fd);
    return path;
}

static QTestState *setup_layout(bool ultra5)
{
    QTestState *qts;

    /* Not qemu_socketpair(): QEMU inherits sock[1], so no close-on-exec */
    g_assert_cmpint(socketpair(AF_UNIX, SOCK_STREAM, 0, sock), ==, 0);
    if (ultra5) {
        /* Sun's OpenBoot: no slot 0 on pciB, slot 1 is INO 0x10 */
        obp_file = make_obp_file();
        hme_devfn = DEVFN_HME_U5;
        qts = qtest_initf("-machine sun4u -nodefaults -bios %s "
                          "-netdev socket,fd=%d,id=n0 "
                          "-device sunhme,netdev=n0,bus=pciB,addr=1",
                          obp_file, sock[1]);
    } else {
        /* OpenBIOS's interrupt numbers: slot 0 of pciB is INO 0x10 */
        hme_devfn = DEVFN_HME;
        qts = qtest_initf("-machine sun4u -nodefaults "
                          "-bios openbios-sparc64 "
                          "-netdev socket,fd=%d,id=n0 "
                          "-device sunhme,netdev=n0,bus=pciB,addr=0", sock[1]);
    }
    sabre = find_sabre(qts);
    qtest_irq_intercept_out_named(qts, sabre, "ivec-irq");
    qtest_writel(qts, PCI_IMR_SLOT4, IMR_ENABLED);

    /* Bus 2 behind 00:01.0, with a memory window at 1 MB */
    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_SECONDARY_BUS, BUS_B, 1);
    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_SUBORDINATE_BUS, BUS_B, 1);
    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_MEMORY_BASE, HME_BAR >> 16, 2);
    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_MEMORY_LIMIT, HME_BAR >> 16, 2);
    cfg_write(qts, 0, DEVFN_SIMBA_B, PCI_COMMAND,
              PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER, 2);
    g_assert_cmphex(cfg_read(qts, BUS_B, hme_devfn, PCI_VENDOR_ID), ==, 0x8e);
    cfg_write(qts, BUS_B, hme_devfn, PCI_BASE_ADDRESS_0, HME_BAR, 4);
    cfg_write(qts, BUS_B, hme_devfn, PCI_COMMAND,
              PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER, 2);

    /* What the driver sets up: reset, ring, every interrupt, any frame */
    hme_write(qts, SEB_RESET, SEB_RESET_ALL);
    g_assert_cmphex(hme_read(qts, SEB_RESET), ==, 0);
    give_ring(qts);
    hme_write(qts, SEB_IMASK, 0);
    hme_write(qts, MAC_RXCFG, RXCFG_ENABLE | RXCFG_PMISC);
    g_assert_false(qtest_get_irq(qts, INO_NIC));
    return qts;
}

static QTestState *setup(void)
{
    return setup_layout(false);
}

static void teardown(QTestState *qts)
{
    qtest_quit(qts);
    close(sock[0]);
    close(sock[1]);
    if (obp_file) {
        unlink(obp_file);
        g_free(obp_file);
        obp_file = NULL;
    }
}

/* A broadcast frame of len bytes on the wire (length-prefixed on the socket) */
static void send_frame(int len)
{
    uint8_t frame[256];
    uint32_t be_len = htonl(len);

    g_assert(len <= sizeof(frame));
    memset(frame, 0xff, 12);
    memset(frame + 12, len, len - 12);
    g_assert_cmpint(send(sock[0], &be_len, sizeof(be_len), 0), ==,
                    sizeof(be_len));
    g_assert_cmpint(send(sock[0], frame, len, 0), ==, len);
}

/* Let the main loop read the socket: poll until the NIC's request, or not */
static bool wait_request(QTestState *qts)
{
    int i;

    for (i = 0; i < 200; i++) {
        if (qtest_get_irq(qts, INO_NIC)) {
            return true;
        }
        qtest_clock_step(qts, 100000);
        g_usleep(1000);
    }
    return false;
}

/* The guest handles the NIC's interrupt: reads the status, clears the request */
static uint32_t handle(QTestState *qts)
{
    uint32_t stat = hme_read(qts, SEB_STAT);

    qtest_writel(qts, PCI_CLR_NIC, 0);
    g_assert_false(qtest_get_irq(qts, INO_NIC));
    return stat;
}

static int rx_len(QTestState *qts, int i)
{
    return (desc_status(qts, i) & XD_LEN_MASK) >> XD_LEN_SHIFT;
}

/* Received as set up: into descriptor 0, with an interrupt */
static void test_rx(void)
{
    QTestState *qts = setup();

    send_frame(60);
    g_assert_true(wait_request(qts));
    g_assert_cmphex(handle(qts) & STAT_RXTOHOST, ==, STAT_RXTOHOST);
    g_assert_false(desc_status(qts, 0) & XD_OWN);
    g_assert_cmpint(rx_len(qts, 0), ==, 60);
    teardown(qts);
}

/*
 * After a reset a frame is dropped: no interrupt, the ring untouched. With
 * DMA enabled again the next frame goes into the descriptor after the last
 * one used.
 */
static void test_no_rx_after_reset(void)
{
    QTestState *qts = setup();

    send_frame(60);
    g_assert_true(wait_request(qts));
    handle(qts);

    hme_write(qts, SEB_RESET, SEB_RESET_ALL);
    g_assert_cmphex(hme_read(qts, SEB_RESET), ==, 0);
    send_frame(100);
    g_assert_false(wait_request(qts));
    g_assert_cmphex(hme_read(qts, SEB_STAT) & STAT_RXTOHOST, ==, 0);
    g_assert_true(desc_status(qts, 1) & XD_OWN);

    hme_write(qts, ERX_CFG, ERX_DMAENABLE);
    send_frame(80);
    g_assert_true(wait_request(qts));
    handle(qts);
    g_assert_false(desc_status(qts, 1) & XD_OWN);
    g_assert_cmpint(rx_len(qts, 1), ==, 80);
    g_assert_true(desc_status(qts, 2) & XD_OWN);
    teardown(qts);
}

/* A reset drops the receive status still pending, and with it the line */
static void test_reset_drops_status(void)
{
    QTestState *qts = setup();

    send_frame(60);
    g_assert_true(wait_request(qts));

    hme_write(qts, SEB_RESET, SEB_RESET_ALL);
    qtest_writel(qts, PCI_CLR_NIC, 0);
    g_assert_false(qtest_get_irq(qts, INO_NIC));
    g_assert_cmphex(hme_read(qts, SEB_STAT) & STAT_RXTOHOST, ==, 0);
    teardown(qts);
}

static void set_link(QTestState *qts, bool up)
{
    qtest_qmp_assert_success(qts, "{ 'execute': 'set_link', 'arguments': "
                             "{ 'name': 'n0', 'up': %i } }", up);
}

/*
 * A link change with the MIF interrupt unmasked: the NIC's request comes,
 * the global status shows MIFIRQ (so the driver reads the MIF status), and
 * the read of the MIF status drops the line; down and up again.
 */
static void test_link_change_mif_irq(void)
{
    QTestState *qts = setup();
    int i;

    hme_write(qts, MIF_IMASK, 0);
    for (i = 0; i < 2; i++) {
        set_link(qts, i);
        g_assert_true(qtest_get_irq(qts, INO_NIC));
        g_assert_cmphex(hme_read(qts, SEB_STAT) & STAT_MIFIRQ, ==,
                        STAT_MIFIRQ);
        /* Reading the global status leaves MIFIRQ to the MIF status */
        g_assert_cmphex(hme_read(qts, SEB_STAT) & STAT_MIFIRQ, ==,
                        STAT_MIFIRQ);
        g_assert_cmphex(hme_read(qts, MIF_STAT), !=, 0);
        g_assert_cmphex(hme_read(qts, SEB_STAT) & STAT_MIFIRQ, ==, 0);
        /* The line is down: clearing the request brings no new one */
        g_assert_cmphex(handle(qts), ==, 0);
    }
    teardown(qts);
}

/* With the MIF interrupt masked, as after a reset, a link change raises none */
static void test_link_change_masked(void)
{
    QTestState *qts = setup();

    set_link(qts, false);
    g_assert_false(qtest_get_irq(qts, INO_NIC));
    g_assert_cmphex(hme_read(qts, SEB_STAT) & STAT_MIFIRQ, ==, 0);
    set_link(qts, true);
    g_assert_false(qtest_get_irq(qts, INO_NIC));
    teardown(qts);
}

/* The CPU tells the sabre that the guest took the vector on its way */
static void taken(QTestState *qts)
{
    qtest_set_irq_in(qts, sabre, "ivec-taken", 0, 1);
    qtest_set_irq_in(qts, sabre, "ivec-taken", 0, 0);
}

/*
 * With the Ultra 5/10's INOs: the NIC in slot 1 of pciB raises INO 0x10.
 * While the IDE controller's request is outstanding and not yet taken,
 * the NIC's link change waits; once the guest has taken the IDE vector the
 * NIC's request goes, and the IDE request stays pending until its clear.
 */
static void test_ultra5_irqs(void)
{
    QTestState *qts = setup_layout(true);

    hme_write(qts, MIF_IMASK, 0);
    set_link(qts, false);
    g_assert_true(qtest_get_irq(qts, INO_NIC));
    taken(qts);
    g_assert_cmphex(hme_read(qts, MIF_STAT), !=, 0);
    g_assert_cmphex(handle(qts), ==, 0);

    qtest_writel(qts, OBIO_IMR_HDD, IMR_ENABLED);
    qtest_set_irq_in(qts, sabre, "pbm-irq", INO_HDD, 1);
    g_assert_true(qtest_get_irq(qts, INO_HDD));
    set_link(qts, true);
    g_assert_false(qtest_get_irq(qts, INO_NIC));

    taken(qts);
    g_assert_true(qtest_get_irq(qts, INO_NIC));
    taken(qts);
    g_assert_cmphex(hme_read(qts, MIF_STAT), !=, 0);
    g_assert_cmphex(handle(qts), ==, 0);

    qtest_set_irq_in(qts, sabre, "pbm-irq", INO_HDD, 0);
    qtest_writel(qts, OBIO_CLR_HDD, 0);
    g_assert_false(qtest_get_irq(qts, INO_HDD));
    g_assert_false(qtest_get_irq(qts, INO_NIC));
    teardown(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("sun4u-sunhme-reset/rx", test_rx);
    qtest_add_func("sun4u-sunhme-reset/no-rx-after-reset",
                   test_no_rx_after_reset);
    qtest_add_func("sun4u-sunhme-reset/reset-drops-status",
                   test_reset_drops_status);
    qtest_add_func("sun4u-sunhme-reset/link-change-mif-irq",
                   test_link_change_mif_irq);
    qtest_add_func("sun4u-sunhme-reset/ultra5-irqs", test_ultra5_irqs);
    qtest_add_func("sun4u-sunhme-reset/link-change-masked",
                   test_link_change_masked);

    return g_test_run();
}
