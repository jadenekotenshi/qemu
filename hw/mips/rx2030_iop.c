/*
 * MIPS RS2030 / RC2030 I/O processor (IOP)
 *
 * The RS2030 (and the RC2030, the same board without graphics) has two
 * processors. The R2000 runs RISC/os and sees only its RAM, the graphics
 * board and one command register. An NEC V50 runs the IOP firmware from
 * the board's EPROM and drives every other chip: serial ports, keyboard,
 * clock and NVRAM, floppy, SCSI and Ethernet. The two talk through
 * mailboxes in R2000 RAM and through interrupts.
 *
 * This device runs the real V50 firmware in an interpreter (nec_v50.c).
 * At power-on the V50 tests the board, prints the results on SCC channel B,
 * copies the R2000 PROM from its EPROM into R2000 RAM and then releases the
 * R2000 from reset.
 *
 * The chip models here are just enough for the power-on tests. Board
 * layout from MAME's src/mame/mips/mips.cpp (BSD-3-Clause, Patrick
 * Mackinlay).
 *
 * V50 memory:
 *   00000-1ffff  128 KiB IOP RAM
 *   20000-3ffff  window into R2000 memory: 32 pages of 4 KiB, page n goes
 *                to the R2000 physical page in MMU register n
 *   80000-bffff  256 KiB EPROM, mirrored at c0000-fffff
 *
 * V50 I/O ports (8-bit devices on the low byte unless noted):
 *   0000-003f  MMU registers (16 bit)
 *   0040-0048  WD37C65 floppy: status, data, DOR, CCR
 *   0080-0082  AIC-6250 SCSI: address, data
 *   00c0-00c4  8042 keyboard controller: data, status/command
 *   0100-0106  Z85C30 SCC: B control, B data, A control, A data
 *   0140-0142  Am7990 LANCE: RDP, RAP (16 bit)
 *   0180-018a  Ethernet address PROM
 *   01c0       interface status (both bytes)
 *   0200-0202  Z8038 FIO: FIFO, control
 *   0241/0281  DS1287 address/data (high byte)
 *   02c0       command to the R2000 side
 *   0381       LED (high byte)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "chardev/char-fe.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/input/ps2.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "hw/net/pcnet.h"
#include "system/address-spaces.h"
#include "system/rtc.h"
#include "system/system.h"
#include "ui/input.h"
#include "trace.h"

#include "nec_v50.h"
#include "aic6250.h"
#include "rx2030_iop.h"

#define IOP_HZ          10000000        /* 20 MHz crystal, divided by 2 */
#define IOP_SLICE_NS    (1 * SCALE_MS)  /* run the V50 in 1 ms slices */
#define IOPB_BASE       0x1000          /* RISC/os's struct iopb, in R2000 RAM */
#define IOPB_SIZE       0x1000          /* with the blocks iop_alloc gives */
#define IOPB_QUIET_CYCLES       (IOP_HZ / 2000)    /* 0.5 ms */
#define IOPB_MAX_EXTRA_CYCLES   (IOP_HZ / 1000)    /* 1 ms */
#define IOP_RAM_SIZE    (128 * KiB)
#define IOP_ROM_SIZE    (256 * KiB)
#define SCC_RXQ_SIZE    256

/* interface status: the V50 reads it at 0x1c0, the R2000 at 0x02000003 */
#define IF_FPU_ABSENT   0x01
#define IF_DBG_ABSENT   0x02
#define IF_IOP_IRQ      0x04
#define IF_VID_ABSENT   0x10
#define IF_IOP_IACK     0x40
#define IF_IOP_NERR     0x80

OBJECT_DECLARE_SIMPLE_TYPE(RX2030IOPState, RX2030_IOP)

typedef struct SCCChannel {
    RX2030IOPState *iop;
    CharFrontend chr;
    uint8_t wr[16];
    uint8_t ptr;
    uint8_t rxq[SCC_RXQ_SIZE];
    unsigned rxh, rxt;
    bool tx_ip;                 /* transmit buffer empty interrupt pending */
} SCCChannel;

struct RX2030IOPState {
    SysBusDevice parent_obj;

    /* properties */
    char *romfile;
    char *nvram_file;
    bool video;

    MemoryRegion cmdreg;
    qemu_irq r2k_irq[4];        /* R2000 interrupts 0, 1, 2 and 4 */
    qemu_irq r2k_reset;         /* high while the R2000 is held in reset */
    QEMUTimer *timer;
    int64_t base_ns;            /* virtual time of V50 cycle 0 */
    uint64_t cycles;            /* V50 cycles since the last reset */
    uint64_t iopb_written;      /* V50 cycle of its last write to the IOPB */
    bool rom_loaded;            /* without the EPROM the V50 does not run */
    bool r2k_held;

    v50 v;
    uint8_t ram[IOP_RAM_SIZE];
    uint8_t rom[IOP_ROM_SIZE];
    uint16_t mmu[32];
    uint8_t iop_if;

    /* DS1287 */
    uint8_t rtc_addr;
    uint8_t rtc[64];
    uint64_t rtc_next;          /* V50 cycle of the next clock update */
    bool nvram_dirty;
    Notifier exit_notifier;

    /* 8042 keyboard controller and keyboard */
    PS2KbdState *kbd;
    uint8_t kbc_cmdbyte, kbc_outport, kbc_obuf;
    bool kbc_sys, kbc_a2, kbc_obf;
    uint8_t kbc_q[8];           /* the controller's own answers */
    unsigned kbc_qh, kbc_qt;
    uint8_t kbc_expect;         /* controller command waiting for its data */

    /* Z85C30: 0 = channel A, 1 = channel B */
    SCCChannel scc[2];

    /* RS2030 mouse on SCC channel A */
    QemuInputHandlerState *mouse;
    int mouse_dx, mouse_dy;
    uint8_t mouse_btn, mouse_sent_btn;
    uint8_t mouse_btnq[16];     /* button states not sent yet, in order */
    unsigned mouse_btnq_len;
    uint8_t mouse_pkt[5];
    unsigned mouse_pos, mouse_len;
    uint64_t mouse_next;        /* V50 cycle of the next byte */

    /* Am7990 */
    PCNetState lance;           /* Am7990: the PCnet core in LANCE mode */

    /* WD37C65 */
    uint8_t fdc_cmd[9], fdc_res[8];
    int fdc_ncmd, fdc_need, fdc_nres, fdc_resi;
    bool fdc_int;
    uint8_t fdc_st0, fdc_pcn[4], fdc_dor;

    /* AIC-6250 */
    AIC6250State aic;
    bool dma_busy, dma_again;

    /* Z8038 FIO, port 1 side */
    struct {
        uint8_t cr0, cr1, cr2, cr3, isr[4], ivr, bcc, msg_out, msg_in;
        uint8_t pm, pmask, buf;
        uint8_t ptr;                /* register pointer */
        bool sel;                   /* the next control write is data */
        uint8_t fifo[128];
        unsigned head, len;
    } fio;

    /* log the first accesses to each unknown port only */
    uint8_t unknown_seen[0x400];
};

/* ---- R2000 memory, seen through the window ----------------------------- */

static uint8_t r2k_read(RX2030IOPState *s, uint32_t pa)
{
    return address_space_ldub(&address_space_memory, pa,
                              MEMTXATTRS_UNSPECIFIED, NULL);
}

static void r2k_write(RX2030IOPState *s, uint32_t pa, uint8_t val)
{
    if (pa >= IOPB_BASE && pa < IOPB_BASE + IOPB_SIZE) {
        s->iopb_written = s->cycles;
    }
    if (pa >= 0x1000 && pa < 0x1180 && (pa & 0xc) == 0x8) {
        trace_rx2030_iop_sem((pa - 0x1000) >> 4, pa & 3, val, s->cycles);
    }
    address_space_stb(&address_space_memory, pa, val,
                      MEMTXATTRS_UNSPECIFIED, NULL);
}

static uint32_t window_pa(RX2030IOPState *s, uint32_t addr)
{
    return ((uint32_t)s->mmu[(addr >> 12) & 0x1f] << 12) | (addr & 0xfff);
}

static uint8_t iop_mem_read8(void *opaque, uint32_t addr)
{
    RX2030IOPState *s = opaque;

    if (addr < 0x20000) {
        return s->ram[addr];
    }
    if (addr < 0x40000) {
        return r2k_read(s, window_pa(s, addr));
    }
    if (addr >= 0x80000) {
        return s->rom[addr & (IOP_ROM_SIZE - 1)];
    }
    qemu_log_mask(LOG_GUEST_ERROR, "rx2030-iop: read of unmapped V50 memory "
                  "0x%05x\n", addr);
    return 0xff;
}

static void iop_mem_write8(void *opaque, uint32_t addr, uint8_t val)
{
    RX2030IOPState *s = opaque;

    if (addr < 0x20000) {
        s->ram[addr] = val;
    } else if (addr < 0x40000) {
        r2k_write(s, window_pa(s, addr), val);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "rx2030-iop: write to unmapped V50 "
                      "memory 0x%05x = 0x%02x\n", addr, val);
    }
}

/* ---- DS1287 clock and NVRAM -------------------------------------------- */

static bool rtc_binary(RX2030IOPState *s)
{
    return s->rtc[0x0b] & 0x04;
}

static int rtc_get(RX2030IOPState *s, int reg)
{
    uint8_t v = s->rtc[reg];

    return rtc_binary(s) ? v : (v >> 4) * 10 + (v & 0x0f);
}

static void rtc_put(RX2030IOPState *s, int reg, int val)
{
    s->rtc[reg] = rtc_binary(s) ? val : ((val / 10) << 4) | (val % 10);
}

static void rtc_set_time(RX2030IOPState *s, const struct tm *tm)
{
    rtc_put(s, 0, tm->tm_sec);
    rtc_put(s, 2, tm->tm_min);
    rtc_put(s, 4, tm->tm_hour);             /* 24-hour mode assumed */
    rtc_put(s, 6, tm->tm_wday + 1);
    rtc_put(s, 7, tm->tm_mday);
    rtc_put(s, 8, tm->tm_mon + 1);
    rtc_put(s, 9, tm->tm_year % 100);
}

static void rtc_tick(RX2030IOPState *s)
{
    static const int mdays[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    int sec, min, hour, day, mon, year, dim;

    s->rtc_next += IOP_HZ;
    if ((s->rtc[0x0b] & 0x80) || (s->rtc[0x0a] & 0x70) != 0x20) {
        return;                             /* SET bit, or oscillator off */
    }
    sec = rtc_get(s, 0) + 1;
    min = rtc_get(s, 2);
    hour = rtc_get(s, 4);
    day = rtc_get(s, 7);
    mon = rtc_get(s, 8);
    year = rtc_get(s, 9);
    if (sec >= 60) {
        sec = 0;
        if (++min >= 60) {
            min = 0;
            if (++hour >= 24) {
                hour = 0;
                rtc_put(s, 6, rtc_get(s, 6) % 7 + 1);
                dim = (mon >= 1 && mon <= 12) ? mdays[mon - 1] : 31;
                if (mon == 2 && (year % 4) == 0) {
                    dim = 29;
                }
                if (++day > dim) {
                    day = 1;
                    if (++mon > 12) {
                        mon = 1;
                        year = (year + 1) % 100;
                    }
                }
            }
        }
    }
    rtc_put(s, 0, sec);
    rtc_put(s, 2, min);
    rtc_put(s, 4, hour);
    rtc_put(s, 7, day);
    rtc_put(s, 8, mon);
    rtc_put(s, 9, year);
    s->rtc[0x0c] |= 0x10;                   /* update-ended flag */
}

static uint8_t rtc_read(RX2030IOPState *s)
{
    int reg = s->rtc_addr & 0x3f;
    uint8_t v = s->rtc[reg];

    switch (reg) {
    case 0x0a:
        v &= 0x7f;
        if (s->rtc_next - s->cycles < IOP_HZ / 4096) {
            v |= 0x80;                      /* update in progress soon */
        }
        break;
    case 0x0c:
        v = s->rtc[0x0c] ? (s->rtc[0x0c] | 0x80) : 0;
        s->rtc[0x0c] = 0;
        break;
    case 0x0d:
        v = 0x80;                           /* battery is good */
        break;
    }
    return v;
}

static void rtc_write(RX2030IOPState *s, uint8_t val)
{
    int reg = s->rtc_addr & 0x3f;

    if (reg == 0x0c || reg == 0x0d) {
        return;
    }
    if (s->rtc[reg] != val) {
        s->rtc[reg] = val;
        s->nvram_dirty = true;
    }
}

static void nvram_save(RX2030IOPState *s)
{
    GError *err = NULL;

    s->nvram_dirty = false;
    if (!s->nvram_file) {
        return;
    }
    if (!g_file_set_contents(s->nvram_file, (const char *)s->rtc,
                             sizeof(s->rtc), &err)) {
        warn_report("rx2030-iop: could not write NVRAM file '%s': %s",
                    s->nvram_file, err->message);
        g_error_free(err);
    }
}

static bool nvram_load(RX2030IOPState *s, Error **errp)
{
    g_autofree gchar *buf = NULL;
    GError *err = NULL;
    gsize len;

    /* oscillator on, 24-hour binary mode, battery good */
    memset(s->rtc, 0, sizeof(s->rtc));
    s->rtc[0x0a] = 0x20;
    s->rtc[0x0b] = 0x06;
    s->rtc[0x0d] = 0x80;
    if (!s->nvram_file) {
        return true;
    }
    if (!g_file_get_contents(s->nvram_file, &buf, &len, &err)) {
        if (g_error_matches(err, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
            g_error_free(err);
            return true;                    /* created on the first write */
        }
        error_setg(errp, "could not read NVRAM file '%s': %s",
                   s->nvram_file, err->message);
        g_error_free(err);
        return false;
    }
    if (len != sizeof(s->rtc)) {
        error_setg(errp, "NVRAM file '%s' must be 64 bytes, not %zu",
                   s->nvram_file, (size_t)len);
        return false;
    }
    memcpy(s->rtc, buf, sizeof(s->rtc));
    return true;
}

static void rx2030_iop_exit(Notifier *n, void *data)
{
    RX2030IOPState *s = container_of(n, RX2030IOPState, exit_notifier);

    if (s->nvram_dirty) {
        nvram_save(s);
    }
}

/* ---- 8042 keyboard controller and keyboard ----------------------------- */

/*
 * The firmware polls the 8042; its interrupt goes nowhere. The output
 * buffer takes the controller's own answers first, then keyboard bytes.
 * The 8042 runs MIPS's own program and does not translate scan codes: the
 * firmware sets the translate bit of the command byte, but it also puts
 * the keyboard in scan code set 1.
 */
static void kbc_push(RX2030IOPState *s, uint8_t val)
{
    unsigned next = (s->kbc_qt + 1) % ARRAY_SIZE(s->kbc_q);

    if (next != s->kbc_qh) {
        s->kbc_q[s->kbc_qt] = val;
        s->kbc_qt = next;
    }
}

static void kbc_fill(RX2030IOPState *s)
{
    PS2State *kbd = PS2_DEVICE(s->kbd);

    if (s->kbc_obf) {
        return;
    }
    if (s->kbc_qh != s->kbc_qt) {
        s->kbc_obuf = s->kbc_q[s->kbc_qh];
        s->kbc_qh = (s->kbc_qh + 1) % ARRAY_SIZE(s->kbc_q);
        s->kbc_obf = true;
    } else if (!(s->kbc_cmdbyte & 0x10) && !ps2_queue_empty(kbd)) {
        s->kbc_obuf = ps2_read_data(kbd);
        s->kbc_obf = true;
    }
}

static uint8_t kbc_read_data(RX2030IOPState *s)
{
    kbc_fill(s);
    trace_rx2030_iop_kbc_data(s->kbc_obuf, s->kbc_obf, s->cycles);
    s->kbc_obf = false;
    return s->kbc_obuf;
}

static uint8_t kbc_read_status(RX2030IOPState *s)
{
    kbc_fill(s);
    return (s->kbc_obf ? 0x01 : 0) | (s->kbc_sys ? 0x04 : 0) |
           (s->kbc_a2 ? 0x08 : 0) | 0x10;
}

/*
 * A real keyboard answers a reset at once, and sends the end of its
 * self-test (0xaa) some 300 ms later. RISC/os sends its next command at
 * once and never waits for the 0xaa. A 0xaa in the middle of its commands
 * is taken as the ACK of the next one: the kernel then runs one byte ahead
 * of the IOP, which takes a command only while the status semaphore is
 * clear, and the two can wait for each other forever. Its LED commands
 * come about 300 ms apart, so no delay is safe. Like MAME, which answers
 * the reset as "set defaults", drop the 0xaa.
 */
static void kbd_drop_bat(RX2030IOPState *s)
{
    PS2State *kbd = PS2_DEVICE(s->kbd);

    while (!ps2_queue_empty(kbd)) {
        uint8_t b = ps2_read_data(kbd);

        if (b == 0xaa) {
            trace_rx2030_iop_kbd_bat(s->cycles);
        } else {
            kbc_push(s, b);
        }
    }
}

static void kbc_write_data(RX2030IOPState *s, uint8_t val)
{
    s->kbc_a2 = false;
    switch (s->kbc_expect) {
    case 0x60:
        s->kbc_cmdbyte = val;
        s->kbc_sys = val & 0x04;
        break;
    case 0xd1:
        s->kbc_outport = val;
        break;
    default:
        trace_rx2030_iop_kbd(val);
        ps2_write_keyboard(s->kbd, val);
        if (val == 0xff) {
            kbd_drop_bat(s);
        }
        break;
    }
    s->kbc_expect = 0;
}

static void kbc_write_cmd(RX2030IOPState *s, uint8_t val)
{
    s->kbc_a2 = true;
    trace_rx2030_iop_kbc(val);
    switch (val) {
    case 0x20:
        kbc_push(s, s->kbc_cmdbyte);
        break;
    case 0x60:
    case 0xd1:
        s->kbc_expect = val;
        break;
    case 0xaa:                              /* self-test */
        kbc_push(s, 0x55);
        s->kbc_sys = true;
        break;
    case 0xab:                              /* interface test */
        kbc_push(s, 0x00);
        break;
    case 0xad:
        s->kbc_cmdbyte |= 0x10;
        break;
    case 0xae:
        s->kbc_cmdbyte &= ~0x10;
        break;
    case 0xc0:                              /* input port */
        kbc_push(s, 0xbf);
        break;
    case 0xd0:
        kbc_push(s, s->kbc_outport);
        break;
    case 0xe0:                              /* test inputs */
        kbc_push(s, 0x00);
        break;
    }
}

/* ---- Z85C30 serial ports ----------------------------------------------- */

/*
 * Interrupts without INTACK cycles: the firmware polls RR3 and RR2, so the
 * interrupt-under-service latches never set. Characters go out at once, so
 * the transmit buffer is always empty and TX IP sets after each one.
 */
static bool scc_rx_ip(SCCChannel *ch)
{
    int mode = (ch->wr[1] >> 3) & 3;

    return ch->rxh != ch->rxt && mode != 0 && mode != 3;
}

static bool scc_tx_ip(SCCChannel *ch)
{
    return ch->tx_ip && (ch->wr[1] & 0x02);
}

/* RR3 on channel A: B ext, B TX, B RX, A ext, A TX, A RX */
static uint8_t scc_rr3(RX2030IOPState *s)
{
    return (scc_tx_ip(&s->scc[1]) ? 0x02 : 0) |
           (scc_rx_ip(&s->scc[1]) ? 0x04 : 0) |
           (scc_tx_ip(&s->scc[0]) ? 0x10 : 0) |
           (scc_rx_ip(&s->scc[0]) ? 0x20 : 0);
}

/* RR2 on channel B: the vector with the highest pending source in it */
static uint8_t scc_rr2_b(RX2030IOPState *s)
{
    uint8_t rr3 = scc_rr3(s), vec = s->scc[0].wr[2];
    int code = 3;                           /* nothing pending */

    if (rr3 & 0x20) {
        code = 6;                           /* A receive */
    } else if (rr3 & 0x10) {
        code = 4;                           /* A transmit */
    } else if (rr3 & 0x04) {
        code = 2;                           /* B receive */
    } else if (rr3 & 0x02) {
        code = 0;                           /* B transmit */
    }
    if (s->scc[0].wr[9] & 0x10) {           /* status high: bits 4-6, reversed */
        int rev = ((code & 1) << 2) | (code & 2) | ((code >> 2) & 1);

        return (vec & ~0x70) | (rev << 4);
    }
    return (vec & ~0x0e) | (code << 1);
}

static void scc_update(RX2030IOPState *s)
{
    v50_set_intp(&s->v, 3, (s->scc[0].wr[9] & 0x08) && scc_rr3(s));
}

static int scc_can_receive(void *opaque)
{
    SCCChannel *ch = opaque;

    return SCC_RXQ_SIZE - 1 - ((ch->rxt - ch->rxh) % SCC_RXQ_SIZE);
}

static void scc_rx_push(SCCChannel *ch, uint8_t val)
{
    unsigned next = (ch->rxt + 1) % SCC_RXQ_SIZE;

    if (next != ch->rxh) {
        ch->rxq[ch->rxt] = val;
        ch->rxt = next;
    }
}

static void scc_receive(void *opaque, const uint8_t *buf, int size)
{
    SCCChannel *ch = opaque;
    int i;

    for (i = 0; i < size; i++) {
        scc_rx_push(ch, buf[i]);
    }
    scc_update(ch->iop);
}

static void scc_reset_chan(SCCChannel *ch)
{
    memset(ch->wr, 0, sizeof(ch->wr));
    ch->ptr = 0;
    ch->rxh = ch->rxt = 0;
    ch->tx_ip = false;
}

static uint8_t scc_read_ctl(RX2030IOPState *s, int n)
{
    SCCChannel *ch = &s->scc[n];
    int reg = ch->ptr;

    ch->ptr = 0;
    switch (reg) {
    case 0:                     /* RX ready, TX empty, DCD, CTS, TX underrun */
        return (ch->rxh != ch->rxt ? 0x01 : 0) | 0x04 | 0x08 | 0x20 | 0x40;
    case 1:
        return 0x01;            /* all sent */
    case 2:
        return n ? scc_rr2_b(s) : s->scc[0].wr[2];
    case 3:
        return n ? 0 : scc_rr3(s);
    case 12:
    case 13:
    case 15:
        return ch->wr[reg];
    default:
        return 0;
    }
}

static void scc_write_ctl(RX2030IOPState *s, int n, uint8_t val)
{
    SCCChannel *ch = &s->scc[n];

    if (ch->ptr == 0) {
        ch->ptr = val & 7;
        switch ((val >> 3) & 7) {
        case 1:
            ch->ptr |= 8;       /* point high */
            break;
        case 5:
            ch->tx_ip = false;  /* reset TX interrupt pending */
            scc_update(s);
            break;
        }
        return;
    }
    ch->wr[ch->ptr] = val;
    if (ch->ptr == 9) {
        switch (val >> 6) {
        case 1:
            scc_reset_chan(&s->scc[1]);
            break;
        case 2:
            scc_reset_chan(&s->scc[0]);
            break;
        case 3:
            scc_reset_chan(&s->scc[0]);
            scc_reset_chan(&s->scc[1]);
            break;
        }
        s->scc[0].wr[9] = s->scc[1].wr[9] = val & 0x3f;
    }
    ch->ptr = 0;
    scc_update(s);
}

static uint8_t scc_read_data(RX2030IOPState *s, int n)
{
    SCCChannel *ch = &s->scc[n];
    uint8_t val = 0;

    if (ch->rxh != ch->rxt) {
        val = ch->rxq[ch->rxh];
        ch->rxh = (ch->rxh + 1) % SCC_RXQ_SIZE;
        qemu_chr_fe_accept_input(&ch->chr);
        scc_update(s);
    }
    return val;
}

static void scc_write_data(RX2030IOPState *s, int n, uint8_t val)
{
    SCCChannel *ch = &s->scc[n];

    if (ch->wr[14] & 0x10) {    /* local loopback */
        scc_rx_push(ch, val);
    } else {
        /* XXX blocks the main loop; fine for a console at 9600 baud */
        qemu_chr_fe_write_all(&ch->chr, &val, 1);
    }
    ch->tx_ip = true;
    scc_update(s);
}

/* ---- the RS2030 mouse, on SCC channel A (tty0) ----------------------- */

/*
 * A Mouse Systems mouse, as RISCwindows' X server reads it from
 * /dev/mouse (tty0): 1200 baud, 5 bytes a report:
 *   1 0 0 0 0 L M R        buttons, 0 = down
 *   X1, Y1, X2, Y2         signed counts; right and up are positive
 * Motion adds up while a report is on the line, so none is lost; each
 * change of the buttons gets a report of its own, so no click is lost.
 */
#define MOUSE_BYTE_CYCLES   (IOP_HZ / 120)

static void iop_mouse_event(DeviceState *dev, QemuConsole *src,
                            QemuInputEvent *evt)
{
    static const uint8_t bits[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT] = 0x04,
        [INPUT_BUTTON_MIDDLE] = 0x02,
        [INPUT_BUTTON_RIGHT] = 0x01,
    };
    RX2030IOPState *s = RX2030_IOP(dev);

    switch (evt->type) {
    case INPUT_EVENT_KIND_REL:
        if (evt->rel.axis == INPUT_AXIS_X) {
            s->mouse_dx += evt->rel.value;
        } else if (evt->rel.axis == INPUT_AXIS_Y) {
            s->mouse_dy -= evt->rel.value;
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        if (evt->btn.down) {
            s->mouse_btn |= bits[evt->btn.button];
        } else {
            s->mouse_btn &= ~bits[evt->btn.button];
        }
        if (s->mouse_btnq_len < ARRAY_SIZE(s->mouse_btnq)) {
            s->mouse_btnq[s->mouse_btnq_len++] = s->mouse_btn;
        }
        break;
    default:
        break;
    }
}

/* motion not sent to the guest yet, the report on the line included */
static int iop_mouse_backlog(DeviceState *dev)
{
    RX2030IOPState *s = RX2030_IOP(dev);
    int n = abs(s->mouse_dx) + abs(s->mouse_dy);
    unsigned i;

    for (i = MAX(s->mouse_pos, 1); i < s->mouse_len; i++) {
        n += abs((int8_t)s->mouse_pkt[i]);
    }
    return n;
}

static const QemuInputHandler iop_mouse_handler = {
    .name = "RS2030 mouse",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_REL,
    .event = iop_mouse_event,
    .backlog = iop_mouse_backlog,
};

/*
 * At most 127 counts a byte, and at least -120: 0x80-0x87 would look like
 * the first byte of a report.
 */
static int mouse_take(int *count)
{
    int n = MAX(-120, MIN(127, *count));

    *count -= n;
    return n;
}

static void mouse_tick(RX2030IOPState *s)
{
    SCCChannel *ch = &s->scc[0];

    s->mouse_next = s->cycles + MOUSE_BYTE_CYCLES;
    if (s->mouse_pos == s->mouse_len) {
        uint8_t btn = s->mouse_sent_btn;

        if (s->mouse_btnq_len) {
            btn = s->mouse_btnq[0];
            memmove(s->mouse_btnq, s->mouse_btnq + 1, --s->mouse_btnq_len);
        } else if (!s->mouse_dx && !s->mouse_dy) {
            return;
        }
        s->mouse_sent_btn = btn;
        s->mouse_pkt[0] = 0x80 | (~btn & 7);
        s->mouse_pkt[1] = mouse_take(&s->mouse_dx);
        s->mouse_pkt[2] = mouse_take(&s->mouse_dy);
        s->mouse_pkt[3] = mouse_take(&s->mouse_dx);
        s->mouse_pkt[4] = mouse_take(&s->mouse_dy);
        s->mouse_pos = 0;
        s->mouse_len = 5;
    }
    /* the byte is lost if the receiver is off, as on the real line */
    if (ch->wr[3] & 0x01) {
        scc_rx_push(ch, s->mouse_pkt[s->mouse_pos]);
        scc_update(s);
    }
    s->mouse_pos++;
}

/* ---- Am7990 LANCE ----------------------------------------------------- */

/*
 * The LANCE is a bus master on R2000 RAM: its 24-bit addresses are R2000
 * physical addresses, and the bytes of its 16-bit words are in the same
 * places as the R2000 sees them (the low byte at the even address). Its
 * registers are at V50 ports 0x140 (RDP) and 0x142 (RAP); it interrupts
 * on INTP5. The Ethernet address PROM is at ports 0x180-0x18a.
 */
static bool lance_dma(RX2030IOPState *s, hwaddr addr, uint8_t *buf, int len,
                      bool swap, bool write)
{
    MemTxResult res;
    int i;

    if (swap) {
        /* CSR3 BSWP: the bytes of each data word change places */
        addr &= ~1;
        len &= ~1;
        if (write) {
            for (i = 0; i < len; i += 2) {
                bswap16s((uint16_t *)(buf + i));
            }
        }
    }
    res = address_space_rw(&address_space_memory, addr & 0xffffff,
                           MEMTXATTRS_UNSPECIFIED, buf, len, write);
    if (swap) {
        for (i = 0; i < len; i += 2) {
            bswap16s((uint16_t *)(buf + i));
        }
    }
    return res == MEMTX_OK;
}

static bool lance_dma_read(void *opaque, hwaddr addr, uint8_t *buf, int len,
                           int do_bswap)
{
    return lance_dma(RX2030_IOP(opaque), addr, buf, len, do_bswap, false);
}

static bool lance_dma_write(void *opaque, hwaddr addr, uint8_t *buf, int len,
                            int do_bswap)
{
    return lance_dma(RX2030_IOP(opaque), addr, buf, len, do_bswap, true);
}

static void lance_irq(void *opaque, int n, int level)
{
    RX2030IOPState *s = opaque;

    v50_set_intp(&s->v, 5, level);
}

static NetClientInfo lance_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = pcnet_receive,
    .link_status_changed = pcnet_set_link_status,
};

static uint16_t lance_read(RX2030IOPState *s, int reg)
{
    return pcnet_ioport_readw(&s->lance, reg ? 2 : 0);
}

static void lance_write(RX2030IOPState *s, int reg, uint16_t val)
{
    pcnet_ioport_writew(&s->lance, reg ? 2 : 0, val);
}

/* ---- WD37C65 floppy (765 commands, no drive) --------------------------- */

static int fdc_params(uint8_t cmd)
{
    switch (cmd & 0x1f) {
    case 0x02: case 0x05: case 0x06: case 0x09: case 0x0c:
    case 0x11: case 0x19: case 0x1d:
        return 9;
    case 0x03: case 0x0f:
        return 3;
    case 0x04: case 0x07: case 0x0a:
        return 2;
    case 0x0d:
        return 6;
    default:
        return 1;
    }
}

static void fdc_set_int(RX2030IOPState *s, bool on)
{
    s->fdc_int = on;
    v50_set_intp(&s->v, 6, on);
}

static void fdc_execute(RX2030IOPState *s)
{
    uint8_t cmd = s->fdc_cmd[0], drv = s->fdc_cmd[1] & 3;
    int i;

    s->fdc_nres = 0;
    s->fdc_resi = 0;
    switch (cmd & 0x1f) {
    case 0x03:                              /* specify */
        break;
    case 0x04:                              /* sense drive status */
        s->fdc_res[s->fdc_nres++] = 0x28 | (s->fdc_cmd[1] & 7);
        break;
    case 0x07:                              /* recalibrate */
        s->fdc_pcn[drv] = 0;
        s->fdc_st0 = 0x20 | drv;
        fdc_set_int(s, true);
        break;
    case 0x0f:                              /* seek */
        s->fdc_pcn[drv] = s->fdc_cmd[2];
        s->fdc_st0 = 0x20 | drv;
        fdc_set_int(s, true);
        break;
    case 0x08:                              /* sense interrupt status */
        if (s->fdc_int) {
            s->fdc_res[s->fdc_nres++] = s->fdc_st0;
            s->fdc_res[s->fdc_nres++] = s->fdc_pcn[s->fdc_st0 & 3];
            fdc_set_int(s, false);
        } else {
            s->fdc_res[s->fdc_nres++] = 0x80;
        }
        break;
    case 0x02: case 0x05: case 0x06: case 0x09: case 0x0a:
    case 0x0c: case 0x0d: case 0x11: case 0x19: case 0x1d:
        /* data commands: there is no drive, so "not ready" */
        s->fdc_res[s->fdc_nres++] = 0x48 | (s->fdc_cmd[1] & 7);
        s->fdc_res[s->fdc_nres++] = 0x00;
        s->fdc_res[s->fdc_nres++] = 0x00;
        for (i = 0; i < 4; i++) {
            s->fdc_res[s->fdc_nres++] =
                s->fdc_ncmd > 2 + i ? s->fdc_cmd[2 + i] : 0;
        }
        s->fdc_st0 = 0x48 | drv;
        fdc_set_int(s, true);
        break;
    default:
        s->fdc_res[s->fdc_nres++] = 0x80;   /* invalid command */
        break;
    }
    trace_rx2030_iop_fdc(cmd, s->fdc_nres);
    s->fdc_ncmd = 0;
}

static uint8_t fdc_msr(RX2030IOPState *s)
{
    if (s->fdc_resi < s->fdc_nres) {
        return 0x80 | 0x40 | 0x10;          /* RQM, to the CPU, busy */
    }
    return 0x80 | (s->fdc_ncmd ? 0x10 : 0);
}

static uint8_t fdc_read_data(RX2030IOPState *s)
{
    uint8_t val;

    if (s->fdc_resi >= s->fdc_nres) {
        return 0xff;
    }
    val = s->fdc_res[s->fdc_resi++];
    if (s->fdc_resi == s->fdc_nres && s->fdc_nres == 7 && s->fdc_int) {
        fdc_set_int(s, false);              /* result phase of a data command */
    }
    return val;
}

static void fdc_write_data(RX2030IOPState *s, uint8_t val)
{
    if (s->fdc_resi < s->fdc_nres) {
        return;
    }
    if (s->fdc_ncmd == 0) {
        s->fdc_need = fdc_params(val);
        s->fdc_nres = s->fdc_resi = 0;
    }
    s->fdc_cmd[s->fdc_ncmd++] = val;
    if (s->fdc_ncmd >= s->fdc_need) {
        fdc_execute(s);
    }
}

static void fdc_write_dor(RX2030IOPState *s, uint8_t val)
{
    if (!(s->fdc_dor & 0x04) && (val & 0x04)) {
        s->fdc_st0 = 0xc0;                  /* out of reset: "ready changed" */
        s->fdc_ncmd = s->fdc_nres = s->fdc_resi = 0;
        fdc_set_int(s, true);
    }
    s->fdc_dor = val;
}

/* ---- AIC-6250 SCSI: interrupt on INTP7, DMA on channel 1 -------------- */

static void iop_aic_irq(void *opaque, int level)
{
    RX2030IOPState *s = opaque;

    v50_set_intp(&s->v, 7, level);
}

/*
 * Move DMA data between the AIC-6250 and R2000 RAM while the chip asks for
 * it and channel 1 runs. DMA always goes through the R2000 window: address
 * bits 16-12 pick the window register, as for the V50's own accesses.
 */
static void iop_aic_kick_dma(void *opaque)
{
    RX2030IOPState *s = opaque;

    if (s->dma_busy) {
        s->dma_again = true;
        return;
    }
    s->dma_busy = true;
    do {
        s->dma_again = false;
        while (aic6250_breq(&s->aic)) {
            uint32_t addr, pa;
            int kind = v50_dma_cycle(&s->v, 1, &addr);

            if (!kind) {
                break;
            }
            pa = window_pa(s, addr);
            if (kind & V50_DMA_TO_MEM) {
                uint16_t w = aic6250_dma_read16(&s->aic);

                r2k_write(s, pa, w);
                if (kind & V50_DMA_WORD) {
                    r2k_write(s, pa + 1, w >> 8);
                }
            } else {
                uint16_t w = r2k_read(s, pa);

                if (kind & V50_DMA_WORD) {
                    w |= r2k_read(s, pa + 1) << 8;
                }
                aic6250_dma_write16(&s->aic, w);
            }
        }
    } while (s->dma_again);
    s->dma_busy = false;
}

/* ---- the link between the V50 and the R2000 ---------------------------- */

/* the V50 writes port 0x2c0 */
static void cpu_interface_write(RX2030IOPState *s, uint8_t val)
{
    static const int r2k_int[4] = { 0, 1, 2, 4 };

    trace_rx2030_iop_cpu_interface(val);
    switch (val) {
    case 0: case 1: case 2: case 3:
        trace_rx2030_iop_r2000_irq(r2k_int[val], 1);
        qemu_irq_raise(s->r2k_irq[val]);
        break;
    case 4:
        if (s->r2k_held) {
            s->r2k_held = false;
            trace_rx2030_iop_r2000_reset(0);
            qemu_irq_lower(s->r2k_reset);
        } else {
            v50_set_intp(&s->v, 2, 0);
        }
        s->iop_if = (s->iop_if | IF_IOP_IACK) & ~IF_IOP_IRQ;
        break;
    case 6:
        /*
         * Hold the R2000 in reset: the firmware does this before it copies
         * the PROM into R2000 RAM, at power-on and when RISC/os reboots.
         */
        if (!s->r2k_held) {
            s->r2k_held = true;
            trace_rx2030_iop_r2000_reset(1);
            qemu_irq_raise(s->r2k_reset);
        }
        break;
    }
}

/* the R2000 reads and writes 0x02000000-0x02000003; the register is byte 3 */
static uint64_t cmdreg_read(void *opaque, hwaddr addr, unsigned size)
{
    RX2030IOPState *s = opaque;

    return addr + size == 4 ? s->iop_if : 0;
}

static void cmdreg_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    static const int r2k_int[4] = { 0, 1, 2, 4 };
    RX2030IOPState *s = opaque;
    uint8_t cmd = val;

    if (addr + size != 4) {
        return;
    }
    trace_rx2030_iop_cmdreg(cmd, s->cycles);
    switch (cmd) {
    case 0: case 1: case 2: case 3:
        trace_rx2030_iop_r2000_irq(r2k_int[cmd], 0);
        qemu_irq_lower(s->r2k_irq[cmd]);
        break;
    case 4:                                 /* interrupt the IOP */
        s->iop_if = (s->iop_if | IF_IOP_IRQ) & ~IF_IOP_IACK;
        v50_set_intp(&s->v, 2, 1);
        break;
    case 6:                                 /* LED on, LED off */
    case 7:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "rx2030-iop: R2000 command %u\n", cmd);
        break;
    }
}

static const MemoryRegionOps cmdreg_ops = {
    .read = cmdreg_read,
    .write = cmdreg_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

/* ---- Z8038 FIO ---------------------------------------------------------- */

/*
 * The parallel port. The V50 is port 1 of the FIO: 0x200 is the FIFO,
 * 0x202 the control port, where a write selects a register and the next
 * write or a read reaches it. Port 2 (the printer side) is not there: the
 * FIFO only fills, and the FIO raises no interrupts. That is enough for
 * the power-on Parallel Port Register Test. Register behaviour as in
 * MAME's src/devices/machine/z8038.cpp (BSD-3-Clause, Patrick Mackinlay).
 */
#define FIO_CR0_RESET   0x01
#define FIO_CR0_P2M_IO  0x08
#define FIO_CR0_MIE     0x80
#define FIO_CR1_FBCR    0x40
#define FIO_CR3_DIR     0x10
#define FIO_CR3_P2DIR   0x20
#define FIO_CR3_CLR     0x40
#define FIO_CR3_P2CLR   0x80
#define FIO_ISR0_MIP    0x20
#define FIO_ISR1_PMIP   0x02
#define FIO_ISR1_PMF    0x01
#define FIO_ISR2_EIP    0x02
#define FIO_ISR2_UF     0x01
#define FIO_ISR2_OF     0x10
#define FIO_ISR2_BCCIP  0x20
#define FIO_ISR3_BE     0x01
#define FIO_ISR3_EIP    0x02
#define FIO_ISR3_BF     0x10
#define FIO_ISR3_FIP    0x20

static void fio_update(RX2030IOPState *s)
{
    if ((s->fio.buf & ~s->fio.pmask) == (s->fio.pm & ~s->fio.pmask)) {
        s->fio.isr[1] |= FIO_ISR1_PMIP | FIO_ISR1_PMF;
    } else {
        s->fio.isr[1] &= ~FIO_ISR1_PMF;
    }
    if (s->fio.len == s->fio.bcc) {
        s->fio.isr[2] |= FIO_ISR2_BCCIP;
    }
    if (s->fio.len == sizeof(s->fio.fifo)) {
        s->fio.isr[3] |= FIO_ISR3_BF | FIO_ISR3_FIP;
    }
    if (!s->fio.len) {
        s->fio.isr[3] |= FIO_ISR3_BE | FIO_ISR3_EIP;
    }
}

static void fio_clear(RX2030IOPState *s)
{
    s->fio.head = s->fio.len = 0;
    fio_update(s);
}

static uint8_t fio_fifo_read(RX2030IOPState *s)
{
    if (s->fio.len) {
        s->fio.buf = s->fio.fifo[s->fio.head];
        s->fio.head = (s->fio.head + 1) % sizeof(s->fio.fifo);
        s->fio.len--;
        fio_update(s);
    } else {
        s->fio.isr[2] |= FIO_ISR2_UF | FIO_ISR2_EIP;
    }
    return s->fio.buf;
}

static void fio_fifo_write(RX2030IOPState *s, uint8_t val)
{
    if (s->fio.len < sizeof(s->fio.fifo)) {
        s->fio.buf = val;
        s->fio.fifo[(s->fio.head + s->fio.len) % sizeof(s->fio.fifo)] = val;
        s->fio.len++;
        fio_update(s);
    } else {
        s->fio.isr[2] |= FIO_ISR2_OF | FIO_ISR2_EIP;
    }
}

static void fio_reset(RX2030IOPState *s)
{
    s->fio.cr0 = FIO_CR0_RESET;
    s->fio.cr1 = s->fio.cr2 = s->fio.cr3 = 0;
    fio_clear(s);
}

static uint8_t fio_ctl_read(RX2030IOPState *s)
{
    uint8_t v = 0;

    /* in the reset state only control register 0 answers */
    if (s->fio.cr0 & FIO_CR0_RESET) {
        return s->fio.cr0;
    }
    switch (s->fio.ptr) {
    case 0:
        v = s->fio.cr0;
        break;
    case 1:
        v = s->fio.cr1;
        break;
    case 2 ... 5:
        v = s->fio.isr[s->fio.ptr - 2];
        break;
    case 6:                                 /* no interrupt pending: code 0 */
        v = s->fio.cr0 & FIO_CR0_MIE ? s->fio.ivr & 0xf1 : s->fio.ivr;
        break;
    case 7:
        v = s->fio.len;
        s->fio.cr1 &= ~FIO_CR1_FBCR;
        break;
    case 8:
        v = s->fio.bcc;
        break;
    case 9:
        v = s->fio.cr2;
        break;
    case 10:                                /* direction as port 1 sees it */
        v = s->fio.cr3 & FIO_CR3_P2DIR ? s->fio.cr3 ^ FIO_CR3_DIR : s->fio.cr3;
        break;
    case 11:
        v = s->fio.msg_out;
        break;
    case 12:
        v = s->fio.msg_in;
        s->fio.isr[0] &= ~FIO_ISR0_MIP;
        break;
    case 13:
        v = s->fio.pm;
        break;
    case 14:
        v = s->fio.pmask;
        break;
    case 15:
        v = fio_fifo_read(s);
        break;
    }
    s->fio.sel = false;
    return v;
}

/* the interrupt status commands in bits 7-5 (and 3-1 for registers 1-3) */
static uint8_t fio_isr_cmd(uint8_t isr, uint8_t cmd, uint8_t ius, uint8_t ip,
                           uint8_t ie)
{
    switch (cmd) {
    case 1:
        return isr & ~(ius | ip);
    case 2:
        return isr | ius;
    case 3:
        return isr & ~ius;
    case 4:
        return isr | ip;
    case 5:
        return isr & ~ip;
    case 6:
        return isr | ie;
    case 7:
        return isr & ~ie;
    }
    return isr;
}

static void fio_cr3_write(RX2030IOPState *s, uint8_t val)
{
    uint8_t mask;

    if (s->fio.cr0 & FIO_CR0_P2M_IO) {
        /* port 2 is in i/o mode: all but the unused and input bits */
        s->fio.cr3 = val & ~0x05;
        if (!(s->fio.cr3 & (FIO_CR3_P2CLR | FIO_CR3_CLR))) {
            fio_clear(s);
        }
        return;
    }
    /* clear and direction only while port 1 controls them */
    mask = FIO_CR3_P2CLR | FIO_CR3_P2DIR | 0x0a |
           (val & FIO_CR3_P2CLR ? 0 : FIO_CR3_CLR) |
           (val & FIO_CR3_P2DIR ? 0 : FIO_CR3_DIR);
    s->fio.cr3 = (s->fio.cr3 & ~mask) | (val & mask);
    if (!(s->fio.cr3 & (FIO_CR3_P2CLR | FIO_CR3_CLR))) {
        fio_clear(s);
    }
}

static void fio_ctl_write(RX2030IOPState *s, uint8_t val)
{
    uint8_t *isr;

    /* writing 00 leaves the reset state */
    if (s->fio.cr0 & FIO_CR0_RESET) {
        if (!val) {
            s->fio.cr0 = 0;
            s->fio.ptr = 0;
            s->fio.sel = false;
        }
        return;
    }
    s->fio.sel = !s->fio.sel;
    if (s->fio.sel) {
        s->fio.ptr = val & 0xf;
        return;
    }
    switch (s->fio.ptr) {
    case 0:
        if (val & FIO_CR0_RESET) {
            fio_reset(s);
        } else {
            s->fio.cr0 = val;
        }
        break;
    case 1:
        s->fio.cr1 = val & 0x4f;
        break;
    case 2 ... 5:
        isr = &s->fio.isr[s->fio.ptr - 2];
        *isr = fio_isr_cmd(*isr, val >> 5, 0x80, 0x20, 0x40);
        if (s->fio.ptr != 2) {
            *isr = fio_isr_cmd(*isr, (val >> 1) & 7, 0x08, 0x02, 0x04);
        }
        break;
    case 6:
        s->fio.ivr = val;
        break;
    case 8:
        s->fio.bcc = val & 0x7f;
        if (s->fio.len == s->fio.bcc) {
            s->fio.isr[2] |= FIO_ISR2_BCCIP;
        }
        break;
    case 9:
        s->fio.cr2 = val & 0x03;
        break;
    case 10:
        fio_cr3_write(s, val);
        break;
    case 11:                                /* to port 2's message in */
        s->fio.msg_out = val;
        break;
    case 13:
        s->fio.pm = val;
        break;
    case 14:
        s->fio.pmask = val;
        break;
    case 15:
        fio_fifo_write(s, val);
        break;
    }
}

/* ---- V50 I/O ports ----------------------------------------------------- */

static void unknown_port(RX2030IOPState *s, bool write, uint16_t port,
                         uint8_t val)
{
    if (port < ARRAY_SIZE(s->unknown_seen)) {
        if (s->unknown_seen[port] >= 4) {
            return;
        }
        s->unknown_seen[port]++;
    }
    qemu_log_mask(LOG_UNIMP, "rx2030-iop: %s unknown port 0x%04x%s0x%02x "
                  "(V50 at %04x:%04x)\n", write ? "write to" : "read of", port,
                  write ? " = " : " -> ", val, s->v.cpu.op_cs, s->v.cpu.op_ip);
}

static uint8_t iop_io_read8(void *opaque, uint16_t port)
{
    RX2030IOPState *s = opaque;

    if (port < 0x40) {
        return s->mmu[port >> 1] >> ((port & 1) * 8);
    }
    switch (port) {
    case 0x040:
        return fdc_msr(s);
    case 0x042:
        return fdc_read_data(s);
    case 0x080:
        return aic6250_read(&s->aic, 0);
    case 0x082:
        return aic6250_read(&s->aic, 1);
    case 0x0c0:
        return kbc_read_data(s);
    case 0x0c4:
        return kbc_read_status(s);
    case 0x100:
        return scc_read_ctl(s, 1);
    case 0x102:
        return scc_read_data(s, 1);
    case 0x104:
        return scc_read_ctl(s, 0);
    case 0x106:
        return scc_read_data(s, 0);
    case 0x140:
        return lance_read(s, 0);
    case 0x141:
        return lance_read(s, 0) >> 8;
    case 0x142:
        return lance_read(s, 1);
    case 0x143:
        return lance_read(s, 1) >> 8;
    case 0x1c0:
    case 0x1c1:
        return s->iop_if;
    case 0x200:
        return fio_fifo_read(s);
    case 0x202:
        return fio_ctl_read(s);
    case 0x281:
        return rtc_read(s);
    }
    if (port >= 0x180 && port <= 0x18a && !(port & 1)) {
        return s->lance.conf.macaddr.a[(port - 0x180) >> 1];
    }
    unknown_port(s, false, port, 0xff);
    return 0xff;
}

static void iop_io_write8(void *opaque, uint16_t port, uint8_t val)
{
    RX2030IOPState *s = opaque;

    if (port < 0x40) {
        uint16_t *m = &s->mmu[port >> 1];

        *m = (port & 1) ? (*m & 0x00ff) | (val << 8) : (*m & 0xff00) | val;
        return;
    }
    switch (port) {
    case 0x042:
        fdc_write_data(s, val);
        return;
    case 0x044:
        fdc_write_dor(s, val);
        return;
    case 0x048: /* floppy CCR: data rate */
        return;
    case 0x080:
        if (trace_event_get_state_backends(TRACE_RX2030_IOP_AIC_CALLER)) {
            /* the firmware's register helpers: push bp; push dx; out */
            uint32_t sp = (s->v.cpu.s[2] << 4) + s->v.cpu.r[4] + 4;

            trace_rx2030_iop_aic_caller(val, s->v.cpu.op_cs,
                                        iop_mem_read8(s, sp) |
                                        iop_mem_read8(s, sp + 1) << 8);
        }
        aic6250_write(&s->aic, 0, val);
        return;
    case 0x082:
        aic6250_write(&s->aic, 1, val);
        return;
    case 0x0c0:
        kbc_write_data(s, val);
        return;
    case 0x0c4:
        kbc_write_cmd(s, val);
        return;
    case 0x100:
        scc_write_ctl(s, 1, val);
        return;
    case 0x102:
        scc_write_data(s, 1, val);
        return;
    case 0x104:
        scc_write_ctl(s, 0, val);
        return;
    case 0x106:
        scc_write_data(s, 0, val);
        return;
    case 0x140:
        lance_write(s, 0, (lance_read(s, 0) & 0xff00) | val);
        return;
    case 0x142:
        lance_write(s, 1, val);
        return;
    case 0x200:
        fio_fifo_write(s, val);
        return;
    case 0x202:
        fio_ctl_write(s, val);
        return;
    case 0x241:
        s->rtc_addr = val;
        return;
    case 0x281:
        rtc_write(s, val);
        return;
    case 0x2c0:
        cpu_interface_write(s, val);
        return;
    case 0x381:
        trace_rx2030_iop_led(val);
        return;
    }
    unknown_port(s, true, port, val);
}

static uint16_t iop_io_read16(void *opaque, uint16_t port)
{
    RX2030IOPState *s = opaque;

    if (port < 0x40) {
        return s->mmu[port >> 1];
    }
    if (port == 0x140 || port == 0x142) {
        return lance_read(s, (port >> 1) & 1);
    }
    return iop_io_read8(s, port) | (iop_io_read8(s, port + 1) << 8);
}

static void iop_io_write16(void *opaque, uint16_t port, uint16_t val)
{
    RX2030IOPState *s = opaque;

    if (port < 0x40) {
        s->mmu[port >> 1] = val;
        return;
    }
    if (port == 0x140 || port == 0x142) {
        lance_write(s, (port >> 1) & 1, val);
        return;
    }
    iop_io_write8(s, port, val & 0xff);
    iop_io_write8(s, port + 1, val >> 8);
}

static void iop_scu_tx(void *opaque, uint8_t byte)
{
    trace_rx2030_iop_scu_tx(byte);
}

static void iop_log(void *opaque, const char *msg)
{
    qemu_log_mask(LOG_GUEST_ERROR, "rx2030-iop: %s\n", msg);
}

/* ---- running the V50 --------------------------------------------------- */

/*
 * The two processors take turns here, a slice each, but on the board they
 * run at once. The firmware updates the IOPB in steps: after a keyboard
 * command it sets the status semaphore, puts the keyboard's answer in the
 * queue and sets the status again. A turn that ends between the steps shows
 * RISC/os a half-done update for a whole slice, where the real R2000 could
 * see it for some microseconds. Its keyboard driver can then send the next
 * command while the last one still waits in the IOCB, and spin with
 * interrupts off until the firmware takes it. The late status comes, the
 * firmware takes no command while a status is set, and about one boot in
 * four hung. So a turn goes on until the V50 has not written to the IOPB
 * for a while.
 */
static bool iop_iopb_busy(RX2030IOPState *s, uint64_t target)
{
    return s->cycles - s->iopb_written < IOPB_QUIET_CYCLES &&
           s->cycles < target + IOPB_MAX_EXTRA_CYCLES;
}

static void rx2030_iop_run(void *opaque)
{
    RX2030IOPState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t target = muldiv64(now - s->base_ns, IOP_HZ,
                               NANOSECONDS_PER_SECOND);

    while (s->cycles < target || iop_iopb_busy(s, target)) {
        s->cycles += v50_step(&s->v);
        if (aic6250_breq(&s->aic)) {
            iop_aic_kick_dma(s);        /* the firmware may have set up DMA */
        }
        if (s->cycles >= s->rtc_next) {
            rtc_tick(s);
        }
        if (s->mouse && s->cycles >= s->mouse_next) {
            mouse_tick(s);
        }
        if (s->v.cpu.stop) {
            error_report("rx2030-iop: the V50 stopped at %04x:%04x; "
                         "see the log (-d guest_errors)",
                         s->v.cpu.op_cs, s->v.cpu.op_ip);
            return;
        }
    }
    if (s->nvram_dirty) {
        nvram_save(s);
    }
    trace_rx2030_iop_slice(s->v.cpu.op_cs, s->v.cpu.op_ip, s->v.cpu.halted);
    timer_mod(s->timer, now + IOP_SLICE_NS);
}

/* ---- device ------------------------------------------------------------ */

static void rx2030_iop_reset_hold(Object *obj, ResetType type)
{
    RX2030IOPState *s = RX2030_IOP(obj);
    int i;

    timer_del(s->timer);
    v50_reset(&s->v);
    memset(s->ram, 0, sizeof(s->ram));
    memset(s->mmu, 0, sizeof(s->mmu));
    s->iop_if = IF_IOP_NERR | IF_DBG_ABSENT | (s->video ? 0 : IF_VID_ABSENT);
    s->r2k_held = true;

    /* the clock and NVRAM have a battery; only the flags start over */
    s->rtc_addr = 0;
    s->rtc[0x0c] = 0;

    s->kbc_cmdbyte = s->kbc_outport = s->kbc_obuf = 0;
    s->kbc_sys = s->kbc_a2 = s->kbc_obf = false;
    s->kbc_qh = s->kbc_qt = 0;
    s->kbc_expect = 0;

    s->mouse_dx = s->mouse_dy = 0;
    s->mouse_btn = s->mouse_sent_btn = 0;
    s->mouse_btnq_len = 0;
    s->mouse_pos = s->mouse_len = 0;
    s->mouse_next = 0;

    for (i = 0; i < 2; i++) {
        scc_reset_chan(&s->scc[i]);
    }

    pcnet_h_reset(&s->lance);

    s->fdc_ncmd = s->fdc_need = s->fdc_nres = s->fdc_resi = 0;
    s->fdc_int = false;
    s->fdc_st0 = s->fdc_dor = 0;
    memset(s->fdc_pcn, 0, sizeof(s->fdc_pcn));

    aic6250_reset(&s->aic);
    memset(&s->fio, 0, sizeof(s->fio));
    fio_reset(s);
}

static void rx2030_iop_reset_exit(Object *obj, ResetType type)
{
    RX2030IOPState *s = RX2030_IOP(obj);
    int i;

    for (i = 0; i < ARRAY_SIZE(s->r2k_irq); i++) {
        qemu_irq_lower(s->r2k_irq[i]);
    }
    trace_rx2030_iop_r2000_reset(1);
    qemu_irq_raise(s->r2k_reset);

    s->base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->cycles = 0;
    s->iopb_written = 0;
    s->rtc_next = IOP_HZ;
    if (s->rom_loaded) {
        timer_mod(s->timer, s->base_ns + IOP_SLICE_NS);
    }
}

static void rx2030_iop_realize(DeviceState *dev, Error **errp)
{
    RX2030IOPState *s = RX2030_IOP(dev);
    g_autofree char *filename = NULL;
    v50_board board = {
        .opaque = s,
        .mem_read8 = iop_mem_read8,
        .mem_write8 = iop_mem_write8,
        .io_read8 = iop_io_read8,
        .io_write8 = iop_io_write8,
        .io_read16 = iop_io_read16,
        .io_write16 = iop_io_write16,
        .scu_tx = iop_scu_tx,
        .log = iop_log,
    };
    struct tm tm;
    ssize_t size;
    int i;

    /* no EPROM image: the device exists, but the V50 never starts */
    memset(s->rom, 0xff, sizeof(s->rom));
    if (s->romfile) {
        filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, s->romfile);
        if (!filename) {
            error_setg(errp, "could not find the IOP EPROM image '%s'",
                       s->romfile);
            return;
        }
        if (get_image_size(filename, NULL) != IOP_ROM_SIZE) {
            error_setg(errp, "'%s' is not a 256 KiB IOP EPROM image",
                       filename);
            return;
        }
        size = load_image_size(filename, s->rom, IOP_ROM_SIZE);
        if (size != IOP_ROM_SIZE) {
            error_setg(errp, "could not read the IOP EPROM image '%s'",
                       filename);
            return;
        }
        s->rom_loaded = true;
    }
    if (!nvram_load(s, errp)) {
        return;
    }
    /*
     * The IOP firmware reads the clock in binary 24-hour mode, which the
     * PROM's inittod command sets. NVRAM files from MAME are in BCD mode,
     * which makes December into June: set the mode the firmware expects.
     */
    s->rtc[0x0b] |= 0x06;
    qemu_get_timedate(&tm, 0);
    rtc_set_time(s, &tm);
    if (s->nvram_file) {
        s->exit_notifier.notify = rx2030_iop_exit;
        qemu_add_exit_notifier(&s->exit_notifier);
    }

    s->kbd = PS2_KBD_DEVICE(qdev_new(TYPE_PS2_KBD_DEVICE));
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(s->kbd), errp)) {
        return;
    }

    if (s->video) {
        s->mouse = qemu_input_handler_register(DEVICE(s), &iop_mouse_handler);
    }

    s->lance.irq = qemu_allocate_irq(lance_irq, s, 0);
    s->lance.phys_mem_read = lance_dma_read;
    s->lance.phys_mem_write = lance_dma_write;
    s->lance.dma_opaque = dev;
    s->lance.lance_compat = true;
    s->lance.lance_loop = true;
    pcnet_common_init(dev, &s->lance, &lance_net_info);

    v50_init(&s->v, &board);
    s->aic.opaque = s;
    s->aic.set_irq = iop_aic_irq;
    s->aic.kick_dma = iop_aic_kick_dma;
    aic6250_init(&s->aic, DEVICE(s));
    scsi_bus_legacy_handle_cmdline(&s->aic.bus);
    for (i = 0; i < 2; i++) {
        s->scc[i].iop = s;
        qemu_chr_fe_set_handlers(&s->scc[i].chr, scc_can_receive, scc_receive,
                                 NULL, NULL, &s->scc[i], NULL, true);
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rx2030_iop_run, s);
}

static void rx2030_iop_init(Object *obj)
{
    RX2030IOPState *s = RX2030_IOP(obj);

    memory_region_init_io(&s->cmdreg, obj, &cmdreg_ops, s,
                          "rx2030-iop.cmdreg", 4);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->cmdreg);
    qdev_init_gpio_out_named(DEVICE(obj), s->r2k_irq, "r2000-irq",
                             ARRAY_SIZE(s->r2k_irq));
    qdev_init_gpio_out_named(DEVICE(obj), &s->r2k_reset, "r2000-reset", 1);
}

static const Property rx2030_iop_properties[] = {
    DEFINE_PROP_STRING("romfile", RX2030IOPState, romfile),
    DEFINE_PROP_STRING("nvram", RX2030IOPState, nvram_file),
    DEFINE_PROP_BOOL("video", RX2030IOPState, video, false),
    DEFINE_NIC_PROPERTIES(RX2030IOPState, lance.conf),
    DEFINE_PROP_CHR("chrA", RX2030IOPState, scc[0].chr),
    DEFINE_PROP_CHR("chrB", RX2030IOPState, scc[1].chr),
};

/* the V50 state is not saved yet, so refuse snapshots instead of breaking */
static const VMStateDescription vmstate_rx2030_iop = {
    .name = TYPE_RX2030_IOP,
    .unmigratable = 1,
};

static void rx2030_iop_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "MIPS RS2030 I/O processor (NEC V50)";
    dc->realize = rx2030_iop_realize;
    dc->vmsd = &vmstate_rx2030_iop;
    rc->phases.hold = rx2030_iop_reset_hold;
    rc->phases.exit = rx2030_iop_reset_exit;
    device_class_set_props(dc, rx2030_iop_properties);
}

static const TypeInfo rx2030_iop_types[] = {
    {
        .name = TYPE_RX2030_IOP,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RX2030IOPState),
        .instance_init = rx2030_iop_init,
        .class_init = rx2030_iop_class_init,
    },
};

DEFINE_TYPES(rx2030_iop_types)
