/*
 * QTest: failed commands and resets of the LSI 53C895A
 *
 * The CPU is not used: the test puts SCRIPTS programs in RAM, as a driver
 * would, and starts them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "libqos/pci-pc.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "qemu/bswap.h"

#define DEVFN           QPCI_DEVFN(4, 0)

/* Registers in BAR 1 */
#define SCNTL1          0x01
#define  SCNTL1_RST     0x08
#define  SCNTL1_CON     0x10
#define SCID            0x04
#define  SCID_RRE       0x40
#define SSID            0x0a
#define DSTAT           0x0c
#define  DSTAT_SIR      0x04
#define SSTAT1          0x0e
#define ISTAT0          0x14
#define  ISTAT0_DIP     0x01
#define  ISTAT0_SIP     0x02
#define  ISTAT0_INTF    0x04
#define  ISTAT0_SIGP    0x20
#define  ISTAT0_SRST    0x40
#define DSP             0x2c
#define DSPS            0x30
#define SIEN0           0x40
#define SIST0           0x42
#define  SIST0_RSL      0x10
#define SIST1           0x43

/* SCRIPTS instructions, first word */
#define PHASE_DO        0
#define PHASE_DI        1
#define PHASE_CMD       2
#define PHASE_ST        3
#define PHASE_MO        6
#define PHASE_MI        7
#define MOVE(phase, n)  (0x08000000 | (phase) << 24 | (n))
#define SELECT_ATN(id)  (0x41000008 | (id) << 16)
#define DISCONNECT      0x48000000
#define WAIT_RESELECT   0x50000000
#define SET_ATN         0x58000008
#define INT             0x98080000
#define INTFLY          0x98180000

#define SCRIPT_PA       0x10000
#define MSG_PA          0x12000
#define CDB_PA          0x12100
#define STATUS_PA       0x12200
#define MSGIN_PA        0x12300
#define DATA_PA         0x13000

/*
 * IDENTIFY with the disconnect privilege, as the drivers send it: without it
 * the target stays on the bus while the disk works.
 */
#define IDENTIFY        0xc0

/* More properties for the controller: each test runs with "" and with these */
#define TASK_ATTRIBUTES ",task-attributes=on"

typedef struct {
    QTestState *qts;
    QPCIBus *bus;
    QPCIDevice *dev;
    QPCIBar bar;
    uint32_t end;       /* of the program */
} Hba;

static uint8_t reg_read(Hba *h, int reg)
{
    return qpci_io_readb(h->dev, h->bar, reg);
}

static void reg_write(Hba *h, int reg, uint8_t val)
{
    qpci_io_writeb(h->dev, h->bar, reg, val);
}

static void hba_find(Hba *h)
{
    h->bus = qpci_new_pc(h->qts, NULL);
    h->dev = qpci_device_find(h->bus, DEVFN);
    g_assert_nonnull(h->dev);
    qpci_device_enable(h->dev);
    h->bar = qpci_iomap(h->dev, 1, NULL);
}

static void hba_start(Hba *h, const char *props, const char *disks)
{
    h->qts = qtest_initf("-machine pc -m 16 -nodefaults "
                         "-device lsi53c895a,id=scsi,addr=4%s %s", props,
                         disks);
    hba_find(h);
}

static void hba_stop(Hba *h)
{
    g_free(h->dev);
    qpci_free_pc(h->bus);
    qtest_quit(h->qts);
}

static void script(Hba *h, uint32_t insn, uint32_t arg)
{
    qtest_writel(h->qts, h->end, insn);
    qtest_writel(h->qts, h->end + 4, arg);
    h->end += 8;
}

static void script_new(Hba *h)
{
    h->end = SCRIPT_PA;
}

static void script_start(Hba *h)
{
    qpci_io_writel(h->dev, h->bar, DSP, SCRIPT_PA);
}

/* Wait for an INT instruction and return its argument */
static uint32_t script_wait(Hba *h)
{
    int i;

    for (i = 0; i < 500 && !(reg_read(h, ISTAT0) &
                             (ISTAT0_DIP | ISTAT0_SIP)); i++) {
        g_usleep(10 * 1000);
        qtest_clock_step(h->qts, 1000 * 1000);     /* the SCRIPTS' timer */
    }
    g_assert_cmphex(reg_read(h, ISTAT0) & (ISTAT0_DIP | ISTAT0_SIP), ==,
                    ISTAT0_DIP);
    g_assert_cmphex(reg_read(h, DSTAT) & DSTAT_SIR, ==, DSTAT_SIR);
    return qpci_io_readl(h->dev, h->bar, DSPS);
}

static uint32_t script_run(Hba *h)
{
    script_start(h);
    return script_wait(h);
}

/* SELECT a target with ATN, send the message bytes, then the command */
static void script_command_len(Hba *h, int id, const uint8_t *cdb, int len)
{
    qtest_writeb(h->qts, MSG_PA, IDENTIFY);
    qtest_memwrite(h->qts, CDB_PA, cdb, len);

    script_new(h);
    script(h, SELECT_ATN(id), SCRIPT_PA + 0x800);
    script(h, MOVE(PHASE_MO, 1), MSG_PA);
    script(h, MOVE(PHASE_CMD, len), CDB_PA);
}

static void script_command(Hba *h, int id, const uint8_t *cdb)
{
    script_command_len(h, id, cdb, 6);
}

/* SELECT, message and command of one more command in the same program */
static void script_next_command(Hba *h, int id, const uint8_t *cdb)
{
    qtest_memwrite(h->qts, CDB_PA + 0x10, cdb, 6);
    script(h, SELECT_ATN(id), SCRIPT_PA + 0x800);
    script(h, MOVE(PHASE_MO, 1), MSG_PA);
    script(h, MOVE(PHASE_CMD, 6), CDB_PA + 0x10);
}

/*
 * The data of a read: the target disconnects while the disk works, and
 * reselects when it has the data
 */
static void script_read_data(Hba *h, int len)
{
    script(h, MOVE(PHASE_MI, 2), MSGIN_PA);     /* SAVE POINTERS, DISCONNECT */
    script(h, DISCONNECT, 0);
    script(h, WAIT_RESELECT, SCRIPT_PA + 0x800);
    script(h, MOVE(PHASE_MI, 1), MSGIN_PA);     /* IDENTIFY */
    script(h, MOVE(PHASE_DI, len), DATA_PA);
}

/* The end of a command: status, COMMAND COMPLETE, bus free */
static void script_status(Hba *h)
{
    script(h, MOVE(PHASE_ST, 1), STATUS_PA);
    script(h, MOVE(PHASE_MI, 1), MSGIN_PA);
    script(h, DISCONNECT, 0);
    script(h, INT, 0);

    /* where SELECT goes when the chip is connected already */
    h->end = SCRIPT_PA + 0x800;
    script(h, INT, 0xbad);
}

static void test_unit_ready(Hba *h, int id)
{
    static const uint8_t cdb[6] = { 0x00 };
    int i;

    /* CHECK CONDITION at first: there was a reset */
    for (i = 0; i < 3; i++) {
        script_command(h, id, cdb);
        script_status(h);
        g_assert_cmphex(script_run(h), ==, 0);
        g_assert_cmphex(qtest_readb(h->qts, MSGIN_PA), ==, 0);
        if (qtest_readb(h->qts, STATUS_PA) == 0) {
            return;
        }
    }
    g_assert_not_reached();
}

static void bus_reset(Hba *h)
{
    reg_write(h, SCNTL1, reg_read(h, SCNTL1) | SCNTL1_RST);
    reg_write(h, SCNTL1, reg_read(h, SCNTL1) & ~SCNTL1_RST);
}

static uint64_t disk_stat(Hba *h, const char *node, const char *stat)
{
    QDict *rsp = qtest_qmp(h->qts, "{'execute': 'query-blockstats'}");
    const QListEntry *e;
    uint64_t n = UINT64_MAX;

    QLIST_FOREACH_ENTRY(qdict_get_qlist(rsp, "return"), e) {
        QDict *d = qobject_to(QDict, qlist_entry_obj(e));

        if (!g_strcmp0(qdict_get_try_str(d, "node-name"), node)) {
            n = qdict_get_int(qdict_get_qdict(d, "stats"), stat);
        }
    }
    qobject_unref(rsp);
    g_assert_cmpuint(n, !=, UINT64_MAX);
    return n;
}

static void chip_reset(Hba *h)
{
    reg_write(h, ISTAT0, ISTAT0_SRST);
    reg_write(h, ISTAT0, 0);
}

/* Target 0 fails every read (a disk error on the host), target 1 is fine */
#define BAD_DISK(opts) \
    "-blockdev null-co,node-name=null0,size=1048576 " \
    "-blockdev driver=blkdebug,node-name=bad,image=null0," \
    "inject-error.0.event=none,inject-error.0.iotype=read," \
    "inject-error.0.errno=5" opts " " \
    "-blockdev null-co,node-name=good,size=1048576 " \
    "-device scsi-hd,drive=good,scsi-id=1 " \
    "-device scsi-hd,drive=bad,scsi-id=0"

static const uint8_t bad_read[6] = { 0x08, 0, 0, 1, 1, 0 };

/* A read of the bad disk, up to the point where the bus is free */
static void script_bad_read(Hba *h)
{
    script_command(h, 0, bad_read);
    script(h, MOVE(PHASE_MI, 2), MSGIN_PA);
    script(h, DISCONNECT, 0);
}

/* The bad disk reselects, says who it is and gives the status */
static void script_bad_status(Hba *h)
{
    script(h, WAIT_RESELECT, SCRIPT_PA + 0x800);
    script(h, MOVE(PHASE_MI, 1), MSGIN_PA + 8);
    script_status(h);
    qtest_writeb(h->qts, MSGIN_PA + 8, 0xff);
    qtest_writeb(h->qts, STATUS_PA, 0xff);
}

static void check_bad_status(Hba *h)
{
    static const uint8_t sense[6] = { 0x03, 0, 0, 0, 18, 0 };

    g_assert_cmphex(reg_read(h, SSID), ==, 0x80);
    g_assert_cmphex(qtest_readb(h->qts, MSGIN_PA + 8), ==, 0x80);
    g_assert_cmphex(qtest_readb(h->qts, STATUS_PA), ==, 2);
    g_assert_cmphex(qtest_readb(h->qts, MSGIN_PA), ==, 0);
    g_assert_cmphex(reg_read(h, SCNTL1) & SCNTL1_CON, ==, 0);

    script_command(h, 0, sense);
    script(h, MOVE(PHASE_DI, 18), DATA_PA);
    script_status(h);
    g_assert_cmphex(script_run(h), ==, 0);
    g_assert_cmphex(qtest_readb(h->qts, DATA_PA + 2), ==, 0x0b);
}

static void wait_read_error(Hba *h, int n)
{
    int i;

    for (i = 0; i < 500; i++) {
        if (disk_stat(h, "bad", "failed_rd_operations") == n) {
            return;
        }
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

/* The bad disk's read has failed, and nothing waits for a reselection */
static void start_bad_read(Hba *h, const char *props)
{
    hba_start(h, props, BAD_DISK(""));
    test_unit_ready(h, 0);
    test_unit_ready(h, 1);
    script_bad_read(h);
    script(h, INT, 0x600d);
    g_assert_cmphex(script_run(h), ==, 0x600d);
    wait_read_error(h, 1);
}

/*
 * A read fails when its target has left the bus. The target reselects to give
 * the status: at once when SCRIPTS wait for it, else when they do.
 */
static void test_error_status(const void *data)
{
    const char *props = data;
    Hba h;

    hba_start(&h, props, BAD_DISK(""));
    test_unit_ready(&h, 0);
    script_bad_read(&h);
    script_bad_status(&h);
    g_assert_cmphex(script_run(&h), ==, 0);
    check_bad_status(&h);
    hba_stop(&h);

    start_bad_read(&h, props);
    g_assert_cmphex(reg_read(&h, SCNTL1) & SCNTL1_CON, ==, 0);
    script_new(&h);
    script_bad_status(&h);
    g_assert_cmphex(script_run(&h), ==, 0);
    check_bad_status(&h);
    hba_stop(&h);
}

/*
 * The same while another target is in its data phase: that command goes on,
 * with a status of its own.
 */
static void test_error_other_target(const void *data)
{
    const char *props = data;
    static const uint8_t write6[6] = { 0x0a, 0, 0, 0, 2, 0 };
    Hba h;

    hba_start(&h, props, BAD_DISK(""));
    test_unit_ready(&h, 0);
    test_unit_ready(&h, 1);
    script_bad_read(&h);
    script_next_command(&h, 1, write6);
    script(&h, MOVE(PHASE_DO, 512), DATA_PA);
    script(&h, INT, 0x600d);
    g_assert_cmphex(script_run(&h), ==, 0x600d);
    wait_read_error(&h, 1);
    g_assert_cmphex(reg_read(&h, SSTAT1) & 7, ==, PHASE_DO);

    qtest_writeb(h.qts, STATUS_PA + 1, 0xff);
    script_new(&h);
    script(&h, MOVE(PHASE_DO, 512), DATA_PA);
    script(&h, MOVE(PHASE_ST, 1), STATUS_PA + 1);
    script(&h, MOVE(PHASE_MI, 1), MSGIN_PA);
    script(&h, DISCONNECT, 0);
    script_bad_status(&h);
    g_assert_cmphex(script_run(&h), ==, 0);
    g_assert_cmphex(qtest_readb(h.qts, STATUS_PA + 1), ==, 0);
    check_bad_status(&h);
    hba_stop(&h);
}

/*
 * The driver gives up on such a command before it has the status: with each
 * reset and each message for it. A reset of the chip ended QEMU.
 */
static void test_error_reset(const void *data)
{
    const char *props = data;
    enum { BUS_AND_CHIP, CHIP, MACHINE, ABORT, ABORT_TAG, DEVICE_RESET,
           N_CASES };
    static const uint8_t msgs[N_CASES] = {
        [ABORT] = 0x06, [ABORT_TAG] = 0x0d, [DEVICE_RESET] = 0x0c,
    };
    int i, connected;
    Hba h;

    /* SCRIPTS wait for the reselection: whatever they make of it, reset */
    hba_start(&h, props, BAD_DISK(""));
    test_unit_ready(&h, 0);
    script_bad_read(&h);
    script_bad_status(&h);
    script_start(&h);
    wait_read_error(&h, 1);
    bus_reset(&h);
    chip_reset(&h);
    test_unit_ready(&h, 0);
    hba_stop(&h);

    for (i = 0; i < N_CASES * 2; i++) {
        int how = i / 2;

        connected = i & 1;      /* it has reselected already */
        start_bad_read(&h, props);
        if (connected) {
            script_new(&h);
            script(&h, WAIT_RESELECT, SCRIPT_PA + 0x800);
            script(&h, INT, 0x600d);
            g_assert_cmphex(script_run(&h), ==, 0x600d);
            g_assert_cmphex(reg_read(&h, SCNTL1) & SCNTL1_CON, ==,
                            SCNTL1_CON);
        }
        switch (how) {
        case BUS_AND_CHIP:
            bus_reset(&h);
            reg_read(&h, SIST0);
            reg_read(&h, SIST1);
            /* fall through */
        case CHIP:
            chip_reset(&h);
            break;
        case MACHINE:
            qtest_system_reset(h.qts);
            g_free(h.dev);
            qpci_free_pc(h.bus);
            hba_find(&h);
            break;
        default:
            script_new(&h);
            if (connected) {
                script(&h, SET_ATN, 0);
            } else {
                script(&h, SELECT_ATN(0), SCRIPT_PA + 0x800);
                qtest_writeb(h.qts, MSG_PA, IDENTIFY);
                script(&h, MOVE(PHASE_MO, 1), MSG_PA);
                script(&h, SET_ATN, 0);
            }
            qtest_writeb(h.qts, MSG_PA + 1, msgs[how]);
            script(&h, MOVE(PHASE_MO, 1), MSG_PA + 1);
            script(&h, INT, 0x600d);
            g_assert_cmphex(script_run(&h), ==, 0x600d);
            /* and end with a chip reset, as the drivers' next step */
            chip_reset(&h);
            break;
        }
        g_assert_cmphex(reg_read(&h, SCNTL1) & SCNTL1_CON, ==, 0);
        test_unit_ready(&h, 1);
        test_unit_ready(&h, 0);
        hba_stop(&h);
    }
}

/*
 * The bad disk behind a throttle filter: one request passes, and the next
 * waits until the test moves the clock.
 */
#define SLOW_BAD_DISK \
    "-object throttle-group,id=tg,x-iops-total=1 " \
    "-blockdev null-co,node-name=null0,size=1048576 " \
    "-blockdev driver=blkdebug,node-name=bad0,image=null0," \
    "inject-error.0.event=none,inject-error.0.iotype=read," \
    "inject-error.0.errno=5 " \
    "-blockdev driver=throttle,node-name=bad,throttle-group=tg,file=bad0 " \
    "-device scsi-hd,drive=bad,scsi-id=0"

/*
 * The read fails when the SCRIPTS are stopped and the driver has taken their
 * interrupt. The reselection raises its own interrupt, and the SCRIPTS stay
 * stopped until the driver starts them.
 */
static void test_error_stopped(const void *data)
{
    const char *props = data;
    uint32_t dsp;
    Hba h;

    hba_start(&h, props, SLOW_BAD_DISK);
    test_unit_ready(&h, 0);

    /* the first read takes what the throttle lets through */
    script_bad_read(&h);
    script_bad_status(&h);
    g_assert_cmphex(script_run(&h), ==, 0);
    check_bad_status(&h);

    reg_write(&h, SIEN0, SIST0_RSL);
    reg_write(&h, SCID, SCID_RRE | 7);
    script_bad_read(&h);
    script(&h, INT, 0x600d);
    g_assert_cmphex(script_run(&h), ==, 0x600d);
    dsp = qpci_io_readl(h.dev, h.bar, DSP);
    g_assert_cmpuint(disk_stat(&h, "bad", "failed_rd_operations"), ==, 1);
    g_assert_cmphex(reg_read(&h, ISTAT0) & (ISTAT0_DIP | ISTAT0_SIP), ==, 0);

    qtest_clock_step(h.qts, 2000 * 1000 * 1000);
    wait_read_error(&h, 2);
    g_assert_cmphex(reg_read(&h, ISTAT0) & (ISTAT0_DIP | ISTAT0_SIP), ==,
                    ISTAT0_SIP);
    g_assert_cmphex(qpci_io_readl(h.dev, h.bar, DSP), ==, dsp);
    g_assert_cmphex(reg_read(&h, SIST0), ==, SIST0_RSL);
    g_assert_cmphex(reg_read(&h, SIST1), ==, 0);
    g_assert_cmphex(reg_read(&h, SCNTL1) & SCNTL1_CON, ==, SCNTL1_CON);

    /* the driver's answer: take IDENTIFY and the status */
    qtest_writeb(h.qts, MSGIN_PA + 8, 0xff);
    qtest_writeb(h.qts, STATUS_PA, 0xff);
    script_new(&h);
    script(&h, MOVE(PHASE_MI, 1), MSGIN_PA + 8);
    script_status(&h);
    g_assert_cmphex(script_run(&h), ==, 0);
    check_bad_status(&h);
    hba_stop(&h);
}

/*
 * A reset while two disks work: the I/O that one disk ends while the other
 * has its reset must not make the SCRIPTS send the next command.
 */
static void test_reset_busy(const void *data)
{
    const char *props = data;
    enum { CHIP, MACHINE, BUS, N_CASES };
    static const uint8_t read6[6] = { 0x08, 0, 0, 0, 1, 0 };
    static const char *disks[] = {
        "-blockdev null-co,node-name=d0,size=1048576,latency-ns=50000000 "
        "-blockdev null-co,node-name=d1,size=1048576,latency-ns=200000000 "
        "-device scsi-hd,drive=d0,scsi-id=0 -device scsi-hd,drive=d1,scsi-id=1",
        "-blockdev null-co,node-name=d0,size=1048576,latency-ns=200000000 "
        "-blockdev null-co,node-name=d1,size=1048576,latency-ns=50000000 "
        "-device scsi-hd,drive=d0,scsi-id=0 -device scsi-hd,drive=d1,scsi-id=1",
    };
    int i;

    for (i = 0; i < N_CASES * ARRAY_SIZE(disks); i++) {
        int fast = i % ARRAY_SIZE(disks);
        Hba h;

        hba_start(&h, props, disks[fast]);
        test_unit_ready(&h, 0);
        test_unit_ready(&h, 1);

        script_command(&h, 0, read6);
        script(&h, MOVE(PHASE_MI, 2), MSGIN_PA);
        script(&h, DISCONNECT, 0);
        script_next_command(&h, 1, read6);
        script_read_data(&h, 512);
        script(&h, MOVE(PHASE_ST, 1), STATUS_PA);
        script(&h, MOVE(PHASE_MI, 1), MSGIN_PA);
        script(&h, DISCONNECT, 0);
        script_next_command(&h, !fast, read6);
        script(&h, MOVE(PHASE_MI, 2), MSGIN_PA);
        script(&h, DISCONNECT, 0);
        script(&h, INT, 0x600d);
        script_start(&h);

        switch (i / ARRAY_SIZE(disks)) {
        case BUS:
            bus_reset(&h);
            reg_read(&h, SIST0);
            reg_read(&h, SIST1);
            reg_read(&h, DSTAT);        /* if the program was faster */
            break;
        case CHIP:
            chip_reset(&h);
            break;
        case MACHINE:
            qtest_system_reset(h.qts);
            g_free(h.dev);
            qpci_free_pc(h.bus);
            hba_find(&h);
            break;
        }
        test_unit_ready(&h, 0);
        test_unit_ready(&h, 1);
        hba_stop(&h);
    }
}

/*
 * The SCRIPTS go on after an interrupt on the fly, so an INT can come before
 * the driver has cleared INTF. A read of DSTAT clears it and DIP all the same.
 */
static void test_dstat_intf(const void *data)
{
    const char *props = data;
    Hba h;

    hba_start(&h, props, "");
    script_new(&h);
    script(&h, INTFLY, 0);
    script(&h, INT, 0x600d);
    script_start(&h);
    g_assert_cmphex(reg_read(&h, ISTAT0) & (ISTAT0_INTF | ISTAT0_DIP), ==,
                    ISTAT0_INTF | ISTAT0_DIP);
    g_assert_cmphex(reg_read(&h, DSTAT) & DSTAT_SIR, ==, DSTAT_SIR);
    g_assert_cmphex(reg_read(&h, ISTAT0) & (ISTAT0_INTF | ISTAT0_DIP), ==,
                    ISTAT0_INTF);
    g_assert_cmphex(reg_read(&h, DSTAT) & DSTAT_SIR, ==, 0);
    reg_write(&h, ISTAT0, ISTAT0_INTF);
    g_assert_cmphex(reg_read(&h, ISTAT0) & (ISTAT0_INTF | ISTAT0_DIP), ==, 0);
    hba_stop(&h);
}

static void add_tests(const char *prefix, const char *props)
{
    static const struct {
        const char *name;
        void (*fn)(const void *data);
    } tests[] = {
        { "error/status", test_error_status },
        { "error/other-target", test_error_other_target },
        { "error/reset", test_error_reset },
        { "error/stopped", test_error_stopped },
        { "reset-busy", test_reset_busy },
        { "dstat-intf", test_dstat_intf },
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(tests); i++) {
        g_autofree char *path = g_strdup_printf("/lsi53c895a/%s%s", prefix,
                                                tests[i].name);

        qtest_add_data_func(path, props, tests[i].fn);
    }
}

/*
 * With wait-intf a second INTF waits for the acknowledge of the first: a
 * driver that starts a command before it acknowledges the last interrupt
 * would clear both. A SIGP that comes in that pause must not get lost, and
 * the pause ends by itself.
 */
static void test_wait_intf(void)
{
    Hba h;

    hba_start(&h, ",wait-intf=on", "");
    script_new(&h);
    script(&h, INTFLY, 0);
    script(&h, INTFLY, 0);
    script(&h, WAIT_RESELECT, SCRIPT_PA + 0x800);
    h.end = SCRIPT_PA + 0x800;
    script(&h, INT, 0x51);

    script_start(&h);
    g_assert_cmphex(reg_read(&h, ISTAT0), ==, ISTAT0_INTF);
    reg_write(&h, ISTAT0, ISTAT0_SIGP);
    g_assert_cmphex(reg_read(&h, ISTAT0), ==, ISTAT0_INTF | ISTAT0_SIGP);
    reg_write(&h, ISTAT0, ISTAT0_INTF);
    g_assert_cmphex(reg_read(&h, ISTAT0) & ISTAT0_INTF, ==, ISTAT0_INTF);
    g_assert_cmphex(script_wait(&h), ==, 0x51);
    chip_reset(&h);

    script_new(&h);
    script(&h, INTFLY, 0);
    script(&h, INTFLY, 0);
    script(&h, INT, 0x52);
    script_start(&h);
    qtest_clock_step(h.qts, 9 * 1000 * 1000);
    g_assert_cmphex(reg_read(&h, ISTAT0), ==, ISTAT0_INTF);
    qtest_clock_step(h.qts, 2 * 1000 * 1000);
    g_assert_cmphex(reg_read(&h, ISTAT0), ==, ISTAT0_INTF | ISTAT0_DIP);
    g_assert_cmphex(script_wait(&h), ==, 0x52);
    hba_stop(&h);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (qtest_has_device("lsi53c895a") && qtest_has_device("scsi-hd")) {
        add_tests("", "");
        add_tests("task-attributes/", TASK_ATTRIBUTES);
        qtest_add_func("lsi53c895a/wait-intf", test_wait_intf);
    }

    return g_test_run();
}
