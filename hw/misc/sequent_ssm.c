/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sequent SSM2 (System Services Module)
 *
 * The service board of a Symmetry: two console ports, the clock, the
 * front panel, the scan chains that start and stop the processors, a SCSI
 * bus and, as an option, a VME bus (sequent_vme.c). It is a computer of its
 * own. The kernel writes a command block to memory and sends the SSM an
 * interrupt over the SLIC bus; the SSM does the work, writes the result to
 * the block and answers with an interrupt.
 *
 * No dump of the firmware is known. This does what Sequent's header files
 * say (ssm_misc.h, ssm_scsi.h, sc.h, scan.h) and what the DYNIX/ptx kernel
 * expects.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "chardev/char-fe.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/misc/sequent_slicbus.h"
#include "hw/misc/vme.h"
#include "hw/scsi/scsi.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "scsi/constants.h"
#include "system/address-spaces.h"
#include "system/dma.h"
#include "system/rtc.h"
#include "system/runstate.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(SequentSSMState, SEQUENT_SSM)

/* The bins the SSM listens to */
#define BIN_PUTC        1               /* a character for the console */
#define BIN_MISC        2
#define BIN_CONS        4
#define BIN_PRINT       5
#define BIN_SCSI        6

/* struct ssm_misc */
#define SM_WHO          0x00
#define SM_CMD          0x01
#define SM_UN           0x04
#define SM_DEST         0xa4
#define SM_BIN          0xa5
#define SM_MESG         0xa6
#define SM_STAT         0xbf
#define SM_BLOCKS       8

#define SM_FP           0x01
#define SM_VME          0x02
#define SM_WDT          0x03
#define SM_ERR          0x04
#define SM_TOD          0x05
#define SM_POWER        0x06
#define SM_BOOT         0x07
#define SM_LOG          0x08
#define SM_NVRAM        0x09
#define SM_RAM          0x0a
#define SM_SCANLIB      0x0c
#define SM_PARAM        0x0f

#define SM_SET          0x01
#define SM_GET          0x02
#define SM_DS_BASE      0x10
#define SM_INTR         0x80
#define SM_OK           0x01
#define SM_BAD_ARGS     0xff

#define FPST_LOCAL      0x04
#define FPST_DCOK       0x10

#define BNAMESIZE       80
#define BOOT_STRINGS    0x0e            /* 0: the kernel, 1: the dumper, ... */

#define RB_HALT                 0x08    /* do not boot again */

/* The chip between the system bus and the VME bus, as a subslave */
#define IO_PIC                  0x68
#define PIC_REVISION            1
#define  PIC_WIDE               0x12    /* it can do VME */
#define PIC_IO_ADDR             3       /* bits 31-24 of the window */

#define SCAN_UNHOLD_PROC        6
#define SCAN_HOLD_PROC          7
#define SCAN_TEST_HOLD_ACK      8

/* Console command blocks */
#define CONS_UNITS      2
#define CB_SIZE         0x20
#define CB_ADDR         0x04
#define CB_TIMEO        0x08
#define CB_COUNT        0x0c
#define CB_CMD          0x0e
#define CB_STATUS       0x0f

#define CCB_RECV_CB     0
#define CCB_XMIT_CB     1
#define CCB_MSG_CB      2
#define CCB_IENABLE     0x80
#define CCB_GTTY        0x02
#define CCB_STTY        0x03
#define CCB_INIT        0x04
#define CCB_OK          0x01
#define CCB_TIMEO       0x03
#define CCB_BREAK       0x07

#define CCM_CTS         0x0008
#define CCM_DSR         0x0010
#define CCM_DCD         0x0040

/* Printer command blocks */
#define PCB_XMIT_V      1
#define PCB_MSG_V       2
#define PCB_IENABLE     0x80
#define PCB_INIT        0x02
#define PCB_OK          0x01
#define PCB_ERR         0x02

/* SCSI command blocks */
#define SCB_SIZE        64
#define SCB_SENSE       0x00
#define SCB_SLEN        0x04
#define SCB_CMD         0x05
#define SCB_CLEN        0x07
#define SCB_SCMD        0x08
#define SCB_ADDR        0x18
#define SCB_IOVEC       0x1c
#define SCB_COUNT       0x20
#define SCB_STATUS      0x24
#define SCB_COMPCODE    0x27
#define SCB_SHARED      0x28

#define ICB_SDEST       0x06
#define ICB_SVEC        0x07
#define ICB_SCMD        0x08
#define ICB_TARGET      0x0a
#define ICB_LUNIT       0x0b
#define ICB_ID          0x10

#define SCB_PROBEVEC    0xfe
#define SCB_BOOTVEC     0xff
#define SCB_IENABLE     0x80
#define SCB_READ        0x02
#define SCB_WRITE       0x03
#define SCB_REMOVE_ID   0x05
#define SCB_RESET       0x08
#define SCB_OK          0x01
#define SCB_BAD_CB      0x02
#define SCB_NO_TARGET   0x03
#define SCB_SCSI_ERR    0x04

#define SCSI_IDS        127             /* 2 * 127 is SCB_PROBEVEC */
#define SCSI_PAGE       4096
#define RX_SIZE         4096

/* The SSM's own memory. Only the kernel's messages are in it, for dmesg */
#define LOG_ADDR        0x40000
#define LOG_SIZE        (16 * KiB)      /* the kernel takes it as a short */

typedef struct SSMAddr {                /* an address in four messages */
    uint32_t addr;
    uint8_t left;
    uint8_t vec;
} SSMAddr;

typedef struct SSMConsole {
    SequentSSMState *ssm;
    CharFrontend chr;
    QEMUTimer *timer;
    uint8_t rx[RX_SIZE];
    uint32_t rx_head, rx_count;
    bool reading;
    uint8_t bin, dest, vec;
    uint8_t mode[8];
} SSMConsole;

typedef struct SSMUnit {                /* a SCSI device the kernel set up */
    uint32_t cbs;
    uint8_t target, lun;
    uint8_t dest, vec, bin;
    bool used;
} SSMUnit;

typedef struct SSMRequest {
    uint32_t cb;
    uint8_t unit, n;
    QEMUSGList sg;
} SSMRequest;

struct SequentSSMState {
    SysBusDevice parent_obj;

    SequentSLICBus *slic;
    SequentVMEState *vme;
    uint32_t node;
    uint32_t scsi_id;

    SSMAddr misc_addr;
    uint32_t misc[SM_BLOCKS];
    unsigned misc_next;
    uint32_t fpst;
    char boot_string[BOOT_STRINGS][BNAMESIZE];      /* of this boot */
    char boot_default[BOOT_STRINGS][BNAMESIZE];     /* in the NVRAM */
    uint8_t log[LOG_SIZE];              /* a ring; a reset keeps it */
    uint32_t log_next;

    int64_t tod_offset;
    QEMUTimer *tod_timer;
    int64_t tod_next;
    uint32_t tod_period;                /* ms; 0: no interrupts */
    uint8_t tod_dest, tod_vec, tod_bin;

    SSMAddr cons_addr;
    uint32_t cons_cbs;
    SSMConsole cons[CONS_UNITS];

    SSMAddr print_addr;
    uint32_t print_cbs;
    uint8_t print_bin, print_dest, print_vec;

    SSMAddr scsi_addr;
    SCSIBus bus;
    SSMUnit unit[SCSI_IDS];
};

/* Guest memory */

static uint8_t get8(uint32_t addr)
{
    return address_space_ldub(&address_space_memory, addr,
                              MEMTXATTRS_UNSPECIFIED, NULL);
}

static uint16_t get16(uint32_t addr)
{
    return address_space_lduw_le(&address_space_memory, addr,
                                 MEMTXATTRS_UNSPECIFIED, NULL);
}

static uint32_t get32(uint32_t addr)
{
    return address_space_ldl_le(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, NULL);
}

static void put8(uint32_t addr, uint8_t val)
{
    address_space_stb(&address_space_memory, addr, val,
                      MEMTXATTRS_UNSPECIFIED, NULL);
}

static void put16(uint32_t addr, uint16_t val)
{
    address_space_stw_le(&address_space_memory, addr, val,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

static void put32(uint32_t addr, uint32_t val)
{
    address_space_stl_le(&address_space_memory, addr, val,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

/* The byte the kernel polls: last, after the rest of the block */
static void put_status(uint32_t addr, uint8_t val)
{
    smp_wmb();      /* the kernel reads the block once it sees this byte */
    put8(addr, val);
}

/* Low byte first; true when the address is complete */
static bool ssm_addr_byte(SSMAddr *a, uint8_t data)
{
    a->addr = a->addr >> 8 | (uint32_t)data << 24;
    return --a->left == 0;
}

static void ssm_addr_start(SSMAddr *a, uint8_t vec)
{
    a->addr = 0;
    a->left = 4;
    a->vec = vec;
}

/* The clock */

static void ssm_tod_cb(void *opaque)
{
    SequentSSMState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!s->tod_period) {
        return;
    }
    s->tod_next += s->tod_period * (int64_t)SCALE_MS;
    if (now - s->tod_next > NANOSECONDS_PER_SECOND) {
        s->tod_next = now;
    }
    timer_mod(s->tod_timer, s->tod_next);
    sequent_slicbus_mintr(s->slic, s->tod_dest, s->tod_bin, s->tod_vec);
}

/* Local time: the kernel takes the clock for UTC only if it is told so */
static int64_t ssm_tod(SequentSSMState *s)
{
    struct tm tm;

    qemu_get_timedate(&tm, s->tod_offset);
    return mktimegm(&tm);
}

/* Commands for the many small services */

static uint8_t ssm_scan(SequentSSMState *s, uint8_t cmd, uint32_t un)
{
    uint8_t sic = get8(un), tap = get8(un + 1), chain = get8(un + 2);
    uint32_t buf = get32(un + 4), result = 0;

    trace_sequent_ssm_scan(cmd, sic, tap, chain, get16(un + 8));
    switch (tap) {
    case SCAN_UNHOLD_PROC:
        sequent_slicbus_start_cpu(s->slic, sic);
        break;
    case SCAN_HOLD_PROC:
        sequent_slicbus_hold_cpu(s->slic, sic);
        break;
    case SCAN_TEST_HOLD_ACK:
        result = sequent_slicbus_cpu_held(s->slic, sic);
        break;
    default:
        break;
    }
    if (buf) {
        put32(buf, result);
    }
    return SM_OK;
}

static uint8_t ssm_boot_info(SequentSSMState *s, uint8_t cmd, uint32_t un)
{
    uint8_t which = get8(un);
    char *str;

    if (cmd == SM_DS_BASE + 2) {        /* SM_REBOOT */
        if (get16(un + 4) & RB_HALT) {
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        } else {
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        }
        return SM_OK;
    }
    if (which >= BOOT_STRINGS) {
        return SM_BAD_ARGS;
    }
    str = cmd >= SM_DS_BASE ? s->boot_default[which] : s->boot_string[which];
    switch (cmd) {
    case SM_SET:
    case SM_DS_BASE + 1:                /* SM_SET_DFT */
        address_space_read(&address_space_memory, un + 6,
                           MEMTXATTRS_UNSPECIFIED, str, BNAMESIZE);
        str[BNAMESIZE - 1] = '\0';
        break;
    case SM_GET:
    case SM_DS_BASE:                    /* SM_GET_DFT */
        put16(un + 2, strlen(str) + 1);
        put16(un + 4, 0);
        address_space_write(&address_space_memory, un + 6,
                            MEMTXATTRS_UNSPECIFIED, str, BNAMESIZE);
        break;
    default:
        return SM_BAD_ARGS;
    }
    return SM_OK;
}

void sequent_ssm_booted(DeviceState *ssm, const char *name)
{
    SequentSSMState *s = SEQUENT_SSM(ssm);

    pstrcpy(s->boot_string[0], BNAMESIZE, name);
    if (!s->boot_default[0][0]) {
        pstrcpy(s->boot_default[0], BNAMESIZE, name);
    }
}

static void ssm_log_info(SequentSSMState *s, uint32_t un)
{
    put32(un, LOG_ADDR);
    put32(un + 4, LOG_ADDR + s->log_next);
    put16(un + 8, LOG_SIZE);
}

/* Copy between the SSM's memory and the kernel's */
static void ssm_ram(SequentSSMState *s, uint8_t cmd, uint32_t un)
{
    uint32_t loc = get32(un), addr = get32(un + 4), i;
    uint16_t size = get16(un + 8);

    for (i = 0; i < size; i++) {
        uint32_t off = loc + i - LOG_ADDR;

        if (cmd == SM_GET) {
            put8(addr + i, off < LOG_SIZE ? s->log[off] : 0);
        } else if (off < LOG_SIZE) {
            s->log[off] = get8(addr + i);
        }
    }
}

static uint8_t ssm_misc_command(SequentSSMState *s, uint8_t who, uint8_t cmd,
                                uint32_t un)
{
    switch (who) {
    case SM_FP:
        if (cmd == SM_GET) {
            put32(un, s->fpst | FPST_DCOK);
        } else {
            s->fpst = get32(un);
        }
        return SM_OK;
    case SM_TOD:
        if (cmd == SM_GET) {
            put32(un, ssm_tod(s));
        } else if (cmd == SM_SET) {
            s->tod_offset += (int64_t)get32(un) - ssm_tod(s);
        } else if (cmd == SM_DS_BASE) {
            /* Sequent calls it a frequency, but it is 1000 / hz */
            s->tod_period = MIN(get32(un), 1000);
            s->tod_dest = get8(un + 4);
            s->tod_vec = get8(un + 5);
            s->tod_bin = get8(un + 6) & 7;
            s->tod_next = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            ssm_tod_cb(s);
        } else {
            return SM_BAD_ARGS;
        }
        return SM_OK;
    case SM_POWER:
        if (cmd == SM_GET) {
            put32(un + 4, 0);
        }
        return SM_OK;
    case SM_BOOT:
        return ssm_boot_info(s, cmd, un);
    case SM_LOG:
        ssm_log_info(s, un);
        return SM_OK;
    case SM_NVRAM:
        put16(un, 0);
        return SM_OK;
    case SM_PARAM:
        put16(un + 10, 0);
        return SM_OK;
    case SM_SCANLIB:
        return ssm_scan(s, cmd, un);
    case SM_VME:
        return !s->vme || sequent_vme_command(s->vme, cmd, un) ?
               SM_OK : SM_BAD_ARGS;
    case SM_RAM:
        ssm_ram(s, cmd, un);
        return SM_OK;
    case SM_WDT:
    case SM_ERR:
        return SM_OK;
    default:
        qemu_log_mask(LOG_UNIMP, "sequent-ssm: misc command %u for %u\n",
                      cmd, who);
        return SM_BAD_ARGS;
    }
}

/*
 * A misc message is the number of a service. The kernel has more than one
 * command block (the scan library has its own): take the newest one that
 * waits for that service.
 */
static void ssm_misc_message(SequentSSMState *s, uint8_t data)
{
    unsigned i;

    if (s->misc_addr.left) {
        if (ssm_addr_byte(&s->misc_addr, data)) {
            trace_sequent_ssm_address("misc", s->misc_addr.addr);
            for (i = 0; i < SM_BLOCKS; i++) {
                if (s->misc[i] == s->misc_addr.addr) {
                    return;
                }
            }
            s->misc[s->misc_next++ % SM_BLOCKS] = s->misc_addr.addr;
        }
        return;
    }
    if (data == 0) {
        ssm_addr_start(&s->misc_addr, 0);
        return;
    }
    for (i = 0; i < SM_BLOCKS; i++) {
        uint32_t sm = s->misc[(s->misc_next - 1 - i) % SM_BLOCKS];
        uint8_t cmd, stat;

        if (!sm || get8(sm + SM_WHO) != data || get8(sm + SM_STAT)) {
            continue;
        }
        cmd = get8(sm + SM_CMD);
        stat = ssm_misc_command(s, data, cmd & ~SM_INTR, sm + SM_UN);
        trace_sequent_ssm_misc(sm, data, cmd, stat);
        put_status(sm + SM_STAT, stat);
        if (cmd & SM_INTR) {
            sequent_slicbus_mintr(s->slic, get8(sm + SM_DEST),
                                  get8(sm + SM_BIN) & 7, get8(sm + SM_MESG));
        }
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "sequent-ssm: no block for service %u\n",
                  data);
}

/* Console */

static uint32_t cons_cb(SSMConsole *c, int cb)
{
    unsigned unit = c - c->ssm->cons;

    return c->ssm->cons_cbs + (unit * 4 + cb) * CB_SIZE;
}

static void cons_done(SSMConsole *c, int cb, uint8_t status)
{
    uint32_t p = cons_cb(c, cb);
    uint8_t cmd = get8(p + CB_CMD);

    put_status(p + CB_STATUS, status);
    if (cmd & CCB_IENABLE && cb <= CCB_XMIT_CB) {
        sequent_slicbus_mintr(c->ssm->slic, c->dest, c->bin,
                              c->vec + (c - c->ssm->cons) * 2 + cb);
    }
}

static void cons_receive_done(SSMConsole *c)
{
    uint32_t p = cons_cb(c, CCB_RECV_CB);
    uint32_t addr = get32(p + CB_ADDR), count = get16(p + CB_COUNT);

    timer_del(c->timer);
    c->reading = false;
    while (count && c->rx_count) {
        put8(addr++, c->rx[c->rx_head]);
        c->rx_head = (c->rx_head + 1) % RX_SIZE;
        c->rx_count--;
        count--;
    }
    put16(p + CB_COUNT, count);
    cons_done(c, CCB_RECV_CB, count ? CCB_TIMEO : CCB_OK);
    qemu_chr_fe_accept_input(&c->chr);
}

static void cons_timer_cb(void *opaque)
{
    SSMConsole *c = opaque;

    if (c->reading && c->rx_count) {
        cons_receive_done(c);
    }
}

/* A read ends when the buffer is full or a while after the first byte */
static void cons_receive_check(SSMConsole *c)
{
    uint32_t p = cons_cb(c, CCB_RECV_CB);

    if (!c->reading || !c->rx_count) {
        return;
    }
    if (c->rx_count >= get16(p + CB_COUNT)) {
        cons_receive_done(c);
    } else if (!timer_pending(c->timer)) {
        timer_mod(c->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  MIN(get32(p + CB_TIMEO), 1000));
    }
}

static int cons_can_receive(void *opaque)
{
    SSMConsole *c = opaque;

    return RX_SIZE - c->rx_count;
}

static void cons_receive(void *opaque, const uint8_t *buf, int size)
{
    SSMConsole *c = opaque;
    int i;

    for (i = 0; i < size && c->rx_count < RX_SIZE; i++) {
        c->rx[(c->rx_head + c->rx_count++) % RX_SIZE] = buf[i];
    }
    cons_receive_check(c);
}

static void cons_event(void *opaque, QEMUChrEvent event)
{
    SSMConsole *c = opaque;

    if (event == CHR_EVENT_BREAK && c->reading) {
        c->reading = false;
        timer_del(c->timer);
        cons_done(c, CCB_RECV_CB, CCB_BREAK);
    }
}

static void cons_transmit(SSMConsole *c)
{
    uint32_t p = cons_cb(c, CCB_XMIT_CB);
    uint32_t count = get16(p + CB_COUNT);
    g_autofree uint8_t *buf = g_malloc(count + 1);

    address_space_read(&address_space_memory, get32(p + CB_ADDR),
                       MEMTXATTRS_UNSPECIFIED, buf, count);
    qemu_chr_fe_write_all(&c->chr, buf, count);
    put16(p + CB_COUNT, 0);
    cons_done(c, CCB_XMIT_CB, CCB_OK);
}

static void cons_mode(SSMConsole *c)
{
    uint32_t p = cons_cb(c, CCB_MSG_CB);
    int i;

    switch (get8(p + CB_CMD) & 0x0f) {
    case CCB_INIT:
        c->bin = get8(p + 4) & 7;
        c->dest = get8(p + 5);
        c->vec = get8(p + 6);
        break;
    case CCB_STTY:
        for (i = 0; i < 8; i++) {
            c->mode[i] = get8(p + 4 + i);
        }
        break;
    case CCB_GTTY:
        for (i = 0; i < 8; i++) {
            put8(p + 4 + i, c->mode[i]);
        }
        put16(p + CB_COUNT, CCM_CTS | CCM_DSR | CCM_DCD);
        break;
    default:
        break;
    }
    cons_done(c, CCB_MSG_CB, CCB_OK);
}

static void ssm_cons_message(SequentSSMState *s, uint8_t data)
{
    SSMConsole *c;

    if (s->cons_addr.left) {
        if (ssm_addr_byte(&s->cons_addr, data)) {
            s->cons_cbs = s->cons_addr.addr;
            trace_sequent_ssm_address("console", s->cons_cbs);
        }
        return;
    }
    trace_sequent_ssm_cons(data);
    c = &s->cons[data >> 2 & 1];
    if (data == 0xc0) {
        ssm_addr_start(&s->cons_addr, 0);
    } else if (data & 0x30) {           /* stop, flush: the kernel polls */
        if ((data & 3) == CCB_RECV_CB) {
            c->rx_count = 0;
            c->reading = false;
            timer_del(c->timer);
        }
        if (s->cons_cbs) {
            put_status(cons_cb(c, data & 3) + CB_STATUS, CCB_OK);
        }
    } else if (s->cons_cbs) {
        switch (data & 3) {
        case CCB_RECV_CB:
            c->reading = true;
            cons_receive_check(c);
            break;
        case CCB_XMIT_CB:
            cons_transmit(c);
            break;
        case CCB_MSG_CB:
            cons_mode(c);
            break;
        default:
            break;
        }
    }
}

/* The printer port, with no printer: the error line is on */
static void ssm_print_message(SequentSSMState *s, uint8_t data)
{
    uint32_t p;
    uint8_t cmd, stat = PCB_ERR;

    if (s->print_addr.left) {
        if (ssm_addr_byte(&s->print_addr, data)) {
            s->print_cbs = s->print_addr.addr;
            trace_sequent_ssm_address("printer", s->print_cbs);
        }
        return;
    }
    if (data == 0) {
        ssm_addr_start(&s->print_addr, 0);
        return;
    }
    if (!s->print_cbs || data > PCB_MSG_V) {
        return;
    }
    p = s->print_cbs + (data - PCB_XMIT_V) * CB_SIZE;
    cmd = get8(p + CB_CMD);
    if (data == PCB_MSG_V) {
        if ((cmd & 0x0f) == PCB_INIT) {
            s->print_bin = get8(p + 4) & 7;
            s->print_dest = get8(p + 5);
            s->print_vec = get8(p + 6);
        }
        stat = PCB_OK;
    }
    put_status(p + CB_STATUS, stat);
    if (cmd & PCB_IENABLE) {
        sequent_slicbus_mintr(s->slic, s->print_dest, s->print_bin,
                              s->print_vec);
    }
}

/* SCSI */

static void ssm_scsi_done(SequentSSMState *s, uint32_t cb, unsigned unit,
                          unsigned n, uint8_t code)
{
    SSMUnit *u = &s->unit[unit];
    uint8_t cmd = get8(cb + SCB_CMD);

    trace_sequent_ssm_scsi_done(unit, n, code, get8(cb + SCB_STATUS),
                                get32(cb + SCB_COUNT));
    put_status(cb + SCB_COMPCODE, code);
    if (cmd & SCB_IENABLE) {
        sequent_slicbus_mintr(s->slic, u->dest, u->bin, u->vec + n);
    }
}

static void ssm_scsi_complete(SCSIRequest *req, size_t residual)
{
    SSMRequest *r = req->hba_private;
    SequentSSMState *s = container_of(req->bus, SequentSSMState, bus);
    uint32_t count = get32(r->cb + SCB_COUNT);

    if (req->status == CHECK_CONDITION) {
        uint8_t sense[SCSI_SENSE_BUF_SIZE];
        uint32_t addr = get32(r->cb + SCB_SENSE);
        int len = scsi_req_get_sense(req, sense, get8(r->cb + SCB_SLEN));

        if (addr && len > 0) {
            address_space_write(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, sense, len);
        }
    }
    /* what was not transferred, of what the kernel has room for */
    if (req->cmd.mode == SCSI_XFER_NONE) {
        residual = count;
    } else if (count > req->cmd.xfer) {
        residual += count - req->cmd.xfer;
    }
    put32(r->cb + SCB_COUNT, MIN(residual, count));
    put8(r->cb + SCB_STATUS, req->status);
    ssm_scsi_done(s, r->cb, r->unit, r->n, SCB_OK);
    scsi_req_unref(req);
}

static void ssm_scsi_fail(SCSIRequest *req)
{
    SSMRequest *r = req->hba_private;
    SequentSSMState *s = container_of(req->bus, SequentSSMState, bus);

    ssm_scsi_done(s, r->cb, r->unit, r->n, SCB_SCSI_ERR);
    scsi_req_unref(req);
}

static void ssm_scsi_cancel(SCSIRequest *req)
{
    scsi_req_unref(req);
}

static QEMUSGList *ssm_scsi_sg_list(SCSIRequest *req)
{
    SSMRequest *r = req->hba_private;

    return &r->sg;
}

static void ssm_scsi_free(SCSIBus *bus, void *priv)
{
    SSMRequest *r = priv;

    qemu_sglist_destroy(&r->sg);
    g_free(r);
}

static const SCSIBusInfo ssm_scsi_info = {
    .tcq = true,
    .max_target = 7,
    .max_lun = 7,
    .complete = ssm_scsi_complete,
    .fail = ssm_scsi_fail,
    .cancel = ssm_scsi_cancel,
    .get_sg_list = ssm_scsi_sg_list,
    .free_request = ssm_scsi_free,
};

/* The first message after the address: set a device up */
static void ssm_scsi_init_unit(SequentSSMState *s, uint32_t cb, uint8_t vec)
{
    int id = 0;
    SSMUnit *u;

    if (vec == SCB_BOOTVEC) {
        for (id = 1; id < SCSI_IDS && s->unit[id].used; id++) {
        }
    }
    if (id == SCSI_IDS) {
        put32(cb + ICB_ID, -1);
        put_status(cb + SCB_COMPCODE, SCB_BAD_CB);
        return;
    }
    u = &s->unit[id];
    u->used = true;
    u->cbs = cb;
    u->dest = get8(cb + ICB_SDEST);
    u->vec = get8(cb + ICB_SVEC);
    u->bin = get8(cb + ICB_SCMD) & 7;
    u->target = get8(cb + ICB_TARGET);
    u->lun = get8(cb + ICB_LUNIT);
    trace_sequent_ssm_scsi_unit(id, u->target, u->lun, cb, u->bin, u->vec);
    put32(cb + ICB_ID, id);
    put_status(cb + SCB_COMPCODE, SCB_OK);
}

static void ssm_scsi_sg_init(SequentSSMState *s, SSMRequest *r,
                             const uint8_t *shared)
{
    uint32_t addr = ldl_le_p(shared + SCB_ADDR);
    uint32_t iovec = ldl_le_p(shared + SCB_IOVEC);
    uint32_t count = ldl_le_p(shared + SCB_COUNT);

    qemu_sglist_init(&r->sg, DEVICE(s), 16, &address_space_memory);
    if (!iovec) {
        qemu_sglist_add(&r->sg, addr, count);
        return;
    }
    addr %= SCSI_PAGE;
    while (count) {
        uint32_t n = MIN(count, SCSI_PAGE - addr);

        qemu_sglist_add(&r->sg, (get32(iovec) & -SCSI_PAGE) + addr, n);
        iovec += 4;
        addr = 0;
        count -= n;
    }
}

static void ssm_scsi_command(SequentSSMState *s, uint8_t data)
{
    unsigned unit = data >> 1, n = data & 1;
    SSMUnit *u = &s->unit[unit];
    uint32_t cb = u->cbs + n * SCB_SIZE;
    uint8_t shared[SCB_SHARED];
    uint8_t cmd, clen;
    SCSIDevice *d;
    SCSIRequest *req;
    SSMRequest *r;

    if (!u->used) {
        qemu_log_mask(LOG_GUEST_ERROR, "sequent-ssm: SCSI unit %u?\n", unit);
        return;
    }
    address_space_read(&address_space_memory, cb, MEMTXATTRS_UNSPECIFIED,
                       shared, sizeof(shared));
    cmd = shared[SCB_CMD] & 0x0f;
    clen = shared[SCB_CLEN];
    trace_sequent_ssm_scsi_command(unit, n, u->target, u->lun, cmd,
                                   shared[SCB_SCMD],
                                   ldl_le_p(shared + SCB_ADDR),
                                   ldl_le_p(shared + SCB_IOVEC),
                                   ldl_le_p(shared + SCB_COUNT));
    if (cmd != SCB_READ && cmd != SCB_WRITE) {
        if (cmd == SCB_REMOVE_ID && unit) {
            u->used = false;
        } else if (cmd == SCB_RESET) {
            bus_cold_reset(BUS(&s->bus));
        }
        ssm_scsi_done(s, cb, unit, n, cmd <= SCB_RESET ? SCB_OK : SCB_BAD_CB);
        return;
    }
    d = scsi_device_find(&s->bus, 0, u->target, u->lun);
    if (!d || u->target == s->scsi_id) {
        ssm_scsi_done(s, cb, unit, n, SCB_NO_TARGET);
        return;
    }
    if (clen != 6 && clen != 10 && clen != 12) {
        ssm_scsi_done(s, cb, unit, n, SCB_BAD_CB);
        return;
    }
    r = g_new0(SSMRequest, 1);
    r->cb = cb;
    r->unit = unit;
    r->n = n;
    ssm_scsi_sg_init(s, r, shared);
    req = scsi_req_new(d, data, u->lun, shared + SCB_SCMD, clen, r);
    if (scsi_req_enqueue(req)) {
        scsi_req_continue(req);
    }
}

static void ssm_scsi_message(SequentSSMState *s, uint8_t data)
{
    if (s->scsi_addr.left) {
        if (ssm_addr_byte(&s->scsi_addr, data)) {
            ssm_scsi_init_unit(s, s->scsi_addr.addr, s->scsi_addr.vec);
        }
    } else if (data >= SCB_PROBEVEC) {
        ssm_addr_start(&s->scsi_addr, data);
    } else {
        ssm_scsi_command(s, data);
    }
}

/* The board */

static void ssm_message(void *opaque, unsigned bin, uint8_t data)
{
    SequentSSMState *s = opaque;

    switch (bin) {
    case BIN_PUTC:
        qemu_chr_fe_write_all(&s->cons[0].chr, &data, 1);
        s->log[s->log_next] = data;
        s->log_next = (s->log_next + 1) % LOG_SIZE;
        break;
    case BIN_MISC:
        ssm_misc_message(s, data);
        break;
    case BIN_CONS:
        ssm_cons_message(s, data);
        break;
    case BIN_PRINT:
        ssm_print_message(s, data);
        break;
    case BIN_SCSI:
        ssm_scsi_message(s, data);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "sequent-ssm: message 0x%02x in bin %u\n",
                      data, bin);
        break;
    }
}

static uint8_t ssm_pic_read(void *opaque, uint8_t reg)
{
    return reg == PIC_REVISION ? PIC_WIDE : 0;
}

static void ssm_pic_write(void *opaque, uint8_t reg, uint8_t val)
{
    SequentSSMState *s = opaque;

    if (reg == PIC_IO_ADDR && s->vme) {
        sequent_vme_set_window(s->vme, (uint32_t)val << 24);
    }
}

static const SequentSLICSubslave ssm_pic = {
    .addr = IO_PIC,
    .read = ssm_pic_read,
    .write = ssm_pic_write,
};

static void ssm_reset_hold(Object *obj, ResetType type)
{
    SequentSSMState *s = SEQUENT_SSM(obj);
    int i;

    memset(s->misc, 0, sizeof(s->misc));
    memset(s->unit, 0, sizeof(s->unit));
    s->misc_next = 0;
    s->misc_addr.left = s->cons_addr.left = 0;
    s->print_addr.left = s->scsi_addr.left = 0;
    s->cons_cbs = s->print_cbs = 0;
    s->fpst = FPST_LOCAL;
    s->tod_period = 0;
    timer_del(s->tod_timer);
    for (i = 0; i < CONS_UNITS; i++) {
        s->cons[i].reading = false;
        s->cons[i].rx_count = 0;
        timer_del(s->cons[i].timer);
    }
}

static void ssm_realize(DeviceState *dev, Error **errp)
{
    SequentSSMState *s = SEQUENT_SSM(dev);
    int i;

    if (!s->slic) {
        error_setg(errp, "the SSM needs a SLIC bus");
        return;
    }
    for (i = 0; i < CONS_UNITS; i++) {
        SSMConsole *c = &s->cons[i];

        c->ssm = s;
        c->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, cons_timer_cb, c);
        qemu_chr_fe_set_handlers(&c->chr, cons_can_receive, cons_receive,
                                 cons_event, NULL, c, NULL, true);
    }
    s->tod_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ssm_tod_cb, s);
    scsi_bus_init(&s->bus, sizeof(s->bus), dev, &ssm_scsi_info);
    sequent_slicbus_add_board(s->slic, s->node, SEQUENT_SLB_SSM2,
                              ssm_message, s);
    sequent_slicbus_board_subslave(s->slic, s->node, &ssm_pic);
}

static const Property ssm_properties[] = {
    DEFINE_PROP_LINK("slic", SequentSSMState, slic, TYPE_SEQUENT_SLICBUS,
                     SequentSLICBus *),
    DEFINE_PROP_LINK("vme", SequentSSMState, vme, TYPE_SEQUENT_VME,
                     SequentVMEState *),
    DEFINE_PROP_UINT32("node", SequentSSMState, node, 60),
    DEFINE_PROP_UINT32("scsi-id", SequentSSMState, scsi_id, 7),
    DEFINE_PROP_CHR("local", SequentSSMState, cons[0].chr),
    DEFINE_PROP_CHR("remote", SequentSSMState, cons[1].chr),
};

/* A copy of the machine in mid-flight would lose the SCSI requests */
static const VMStateDescription vmstate_ssm = {
    .name = TYPE_SEQUENT_SSM,
    .unmigratable = 1,
};

static void ssm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = ssm_realize;
    dc->vmsd = &vmstate_ssm;
    dc->desc = "Sequent System Services Module";
    dc->user_creatable = false;
    rc->phases.hold = ssm_reset_hold;
    device_class_set_props(dc, ssm_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo ssm_types[] = {
    {
        .name = TYPE_SEQUENT_SSM,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(SequentSSMState),
        .class_init = ssm_class_init,
    },
};

DEFINE_TYPES(ssm_types)
