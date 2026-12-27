/*
 * QTest: the receive ring of the PCnet
 *
 * A host backend hands over frames far faster than a wire does, so the card
 * holds a frame that finds no free receive buffer until the guest gives one
 * back, whether the guest then writes CSR0 or not. A driver on another CPU
 * takes a buffer as soon as OWN is clear, so the card writes OWN last.
 *
 * The CPU is not used. The test sets up the rings in RAM as a driver would,
 * and sends and receives frames on a socket netdev.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci-pc.h"
#include "qemu/bswap.h"
#include "qemu/sockets.h"
#include "qemu/atomic.h"
#include "qemu/units.h"
#include <sys/mman.h>

#define DEVFN           QPCI_DEVFN(4, 0)

/* Registers in BAR 0, 16 bit */
#define RDP             0x10
#define RAP             0x12

#define CSR0_INIT       0x0001
#define CSR0_STRT       0x0002
#define CSR0_IDON       0x0100
#define CSR0_RINT       0x0400
#define CSR0_MISS       0x1000
#define CSR_MISSC       112

#define MODE_PROM       0x8000

/* The 16-bit structures, in RAM */
#define INIT_PA         0x10000
#define RX_RING_PA      0x11000
#define TX_RING_PA      0x12000
#define RX_BUF_PA       0x20000
#define RX_BUF(i)       (RX_BUF_PA + (i) * 0x800)

#define MD_OWN          0x80000000u
#define MD_STP          0x02000000u
#define MD_ENP          0x01000000u

#define FCS_LEN         4

typedef struct {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar bar;
    int sock;
} Card;

static void csr_write(Card *c, int csr, uint16_t val)
{
    qpci_io_writew(c->dev, c->bar, RAP, csr);
    qpci_io_writew(c->dev, c->bar, RDP, val);
}

static uint16_t csr_read(Card *c, int csr)
{
    qpci_io_writew(c->dev, c->bar, RAP, csr);
    return qpci_io_readw(c->dev, c->bar, RDP);
}

static uint32_t rx_ring(int i)
{
    return RX_RING_PA + 8 * i;
}

static void rx_give(Card *c, int i, int len)
{
    qtest_writel(c->qts, rx_ring(i) + 4, (uint16_t)-len);
    qtest_writel(c->qts, rx_ring(i), MD_OWN | RX_BUF(i));
}

/*
 * Start the card with 1 << rx_log receive and 1 << tx_log send descriptors.
 * @opts: more options for QEMU
 */
static void card_start_opts(Card *c, int rx_log, int tx_log, const char *opts)
{
    int sv[2];
    int i;

    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    c->sock = sv[1];
    c->qts = qtest_initf("-machine pc -m 16 -nodefaults "
                         "-netdev socket,id=n0,fd=%d "
                         "-device pcnet,netdev=n0,addr=4 %s", sv[0], opts);
    close(sv[0]);
    c->bus = qpci_new_pc(c->qts, NULL);
    c->dev = qpci_device_find(c->bus, DEVFN);
    g_assert_nonnull(c->dev);
    qpci_device_enable(c->dev);
    c->bar = qpci_iomap(c->dev, 0, NULL);

    qtest_memset(c->qts, INIT_PA, 0, 0x10000);
    qtest_writew(c->qts, INIT_PA, MODE_PROM);
    for (i = 0; i < 6; i++) {
        qtest_writeb(c->qts, INIT_PA + 2 + i, "\x52\x54\x00\x12\x34\x56"[i]);
    }
    qtest_writel(c->qts, INIT_PA + 16, ((uint32_t)rx_log << 29) | RX_RING_PA);
    qtest_writel(c->qts, INIT_PA + 20, ((uint32_t)tx_log << 29) | TX_RING_PA);

    csr_write(c, 1, INIT_PA & 0xffff);
    csr_write(c, 2, INIT_PA >> 16);
    csr_write(c, 0, CSR0_INIT);
    g_assert_cmphex(csr_read(c, 0) & CSR0_IDON, ==, CSR0_IDON);
}

static void card_start(Card *c, int rx_log, int tx_log)
{
    card_start_opts(c, rx_log, tx_log, "");
}

static void card_stop(Card *c)
{
    g_free(c->dev);
    qpci_free_pc(c->bus);
    qtest_quit(c->qts);
    close(c->sock);
}

static uint8_t pattern(int frame, int i)
{
    return i < 12 ? 0xff : frame * 37 + i + (i >> 8);
}

static void send_frame(Card *c, int frame, int len)
{
    g_autofree uint8_t *buf = g_malloc(4 + len);
    int i;

    stl_be_p(buf, len);
    for (i = 0; i < len; i++) {
        buf[4 + i] = pattern(frame, i);
    }
    g_assert_cmpint(qemu_send_full(c->sock, buf, 4 + len), ==, 4 + len);
}

static bool rx_filled(Card *c, int i)
{
    return !(qtest_readl(c->qts, rx_ring(i)) & MD_OWN);
}

static void rx_wait(Card *c, int i)
{
    int n;

    for (n = 0; n < 500 && !rx_filled(c, i); n++) {
        g_usleep(10 * 1000);
    }
    g_assert_true(rx_filled(c, i));
}

/* One frame in one buffer */
static void rx_check(Card *c, int i, int frame, int len)
{
    g_autofree uint8_t *buf = g_malloc(len);
    int n;

    rx_wait(c, i);
    g_assert_cmphex(qtest_readl(c->qts, rx_ring(i)) & 0xff000000, ==,
                    MD_STP | MD_ENP);
    g_assert_cmpint(qtest_readw(c->qts, rx_ring(i) + 6), ==, len + FCS_LEN);
    qtest_memread(c->qts, RX_BUF(i), buf, len);
    for (n = 0; n < len; n++) {
        g_assert_cmphex(buf[n], ==, pattern(frame, n));
    }
}

/*
 * Twice as many frames as the ring has buffers. With @poll the guest gives
 * the buffers back without a write to CSR0, and only the card's poll timer
 * can find them.
 */
static void test_ring_full(const void *data)
{
    bool poll = GPOINTER_TO_INT(data);
    Card c;
    int i;

    card_start(&c, 2, 0);
    for (i = 0; i < 4; i++) {
        rx_give(&c, i, 1536);
    }
    csr_write(&c, 0, CSR0_STRT);
    for (i = 0; i < 8; i++) {
        send_frame(&c, i, 200 + i);
    }
    rx_wait(&c, 3);
    /* the other four come at once: time for them to reach the card */
    g_usleep(200 * 1000);
    g_assert_cmphex(csr_read(&c, 0) & CSR0_MISS, ==, 0);
    g_assert_cmpint(csr_read(&c, CSR_MISSC), ==, 0);

    for (i = 0; i < 4; i++) {
        rx_check(&c, i, i, 200 + i);
        rx_give(&c, i, 1536);
    }
    if (poll) {
        qtest_clock_step(c.qts, 100 * 1000 * 1000);
    } else {
        csr_write(&c, 0, CSR0_RINT);
    }
    for (i = 0; i < 4; i++) {
        rx_check(&c, i, 4 + i, 204 + i);
    }
    card_stop(&c);
}

/*
 * The guest gives the buffers back in order, but the card may look between two
 * of them and find the second free and not yet the first. It must wait for
 * the first: a guest that waits there does not look at the second.
 */
static void test_ring_order(void)
{
    Card c;
    int i;

    card_start(&c, 2, 0);
    for (i = 0; i < 4; i++) {
        rx_give(&c, i, 1536);
    }
    csr_write(&c, 0, CSR0_STRT);
    for (i = 0; i < 6; i++) {
        send_frame(&c, i, 200 + i);
    }
    rx_wait(&c, 3);
    g_usleep(200 * 1000);
    for (i = 0; i < 4; i++) {
        rx_check(&c, i, i, 200 + i);
    }

    rx_give(&c, 1, 1536);
    csr_write(&c, 0, CSR0_RINT);
    qtest_clock_step(c.qts, 100 * 1000 * 1000);
    g_assert_false(rx_filled(&c, 1));

    rx_give(&c, 0, 1536);
    csr_write(&c, 0, CSR0_RINT);
    rx_check(&c, 0, 4, 204);
    rx_check(&c, 1, 5, 205);
    card_stop(&c);
}

/*
 * A driver on another CPU takes a buffer as soon as OWN is clear and gives it
 * back at once. So the card must clear OWN last, and not write the descriptor
 * again: that would take the buffer back from the card, and both would wait.
 * The test looks at the descriptor in shared memory, while the card writes it.
 */
static void test_ring_once(void)
{
    g_autofree char *path = NULL;
    g_autofree char *opts = NULL;
    Card c;
    uint8_t *ram;
    int fd, n;

    fd = g_file_open_tmp("pcnet-rx-ring-XXXXXX", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 16 * MiB), ==, 0);
    ram = mmap(NULL, 16 * MiB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    g_assert(ram != MAP_FAILED);
    close(fd);

    opts = g_strdup_printf("-machine memory-backend=ram -object memory-backend-"
                           "file,id=ram,size=16M,share=on,mem-path=%s", path);
    card_start_opts(&c, 2, 0, opts);
    unlink(path);
    for (n = 0; n < 4; n++) {
        rx_give(&c, n, 1536);
    }
    csr_write(&c, 0, CSR0_STRT);

    for (n = 0; n < 5000; n++) {
        uint32_t *rmd = (uint32_t *)(ram + rx_ring(n % 4));
        int64_t end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
        uint32_t status;

        send_frame(&c, n, 60);
        do {
            status = le32_to_cpu(qatomic_read(rmd));
        } while ((status & MD_OWN) && g_get_monotonic_time() < end);
        g_assert_cmphex(status & 0xff000000, ==, MD_STP | MD_ENP);

        qatomic_set(rmd, cpu_to_le32(MD_OWN | RX_BUF(n % 4)));
    }
    munmap(ram, 16 * MiB);
    card_stop(&c);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_device("pcnet")) {
        qtest_add_data_func("/pcnet/rx-ring-full/csr0", GINT_TO_POINTER(false),
                            test_ring_full);
        qtest_add_data_func("/pcnet/rx-ring-full/poll", GINT_TO_POINTER(true),
                            test_ring_full);
        qtest_add_func("/pcnet/rx-ring-full/order", test_ring_order);
        qtest_add_func("/pcnet/rx-ring-full/once", test_ring_once);
    }
    return g_test_run();
}
