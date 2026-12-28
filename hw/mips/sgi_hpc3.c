/*
 * SGI HPC3 peripheral controller of the Indy: DMA channels, SCSI
 * (WD33C93A), Ethernet (SEEQ 80C03), clock and NVRAM (DS1386)
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bcd.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/audio/sgi_hal2.h"
#include "hw/mips/sgi_indy.h"
#include "hw/nvram/eeprom93xx.h"
#include "hw/scsi/wd33c93.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "net/eth.h"
#include "qapi/error.h"
#include "system/address-spaces.h"
#include "system/rtc.h"
#include "system/system.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(SGIHPC3State, SGI_HPC3)

#define HPC3_SIZE           0x80000

#define PDMA_STRIDE         0x2000
#define PDMA_END            0x18000
#define ENET_CRBDP          0x18000
#define ENET_CPFXBDP        0x1a000
#define ENET_PPFXBDP        0x1a004
#define MISC_BASE           0x30000
#define MISC_INTSTAT        0x30000
#define MISC_GIO_MISC       0x30004
#define MISC_EEPROM         0x30008
#define MISC_INTSTAT_BUG    0x3000c
#define MISC_BUS_ERROR      0x30010
#define SCSI_REGS           0x40000
#define SCSI_REGS_2         0x44000
#define SEEQ_REGS           0x54000
#define PBUS_PIO            0x58000
#define PBUS_DMACFG         0x5c000
#define PBUS_PIOCFG         0x5d000
#define PBUS_PROM_WE        0x5e000
#define PBUS_GEN_OUT        0x5f000
#define PBUS_BBRAM          0x60000

#define CH_SCSI0            8
#define CH_SCSI1            9
#define CH_ENET_RX          10
#define CH_ENET_TX          11
#define NUM_CH              12

/* registers of a channel */
#define PDMA_CBP            0x0000
#define PDMA_NBDP           0x0004
#define PDMA_PBUS_CTRL      0x1000
#define PDMA_BC             0x1000
#define PDMA_CTRL           0x1004
#define PDMA_GIO            0x1008
#define PDMA_DEV            0x100c
#define SCSI_DMACFG         0x1010
#define SCSI_PIOCFG         0x1014
#define ENET_RX_RESET       0x1014
#define ENET_RX_DMACFG      0x1018
#define ENET_RX_PIOCFG      0x101c

/* PBUS channel control */
#define PBUS_INT            0x01    /* read */
#define PBUS_ACT            0x02    /* read */
#define PBUS_LITTLE         0x02    /* write */
#define PBUS_CH_ACT         0x10
#define PBUS_CH_ACT_LD      0x20
#define PBUS_DMACFG_DS16    (1 << 18)

/* SCSI channel control */
#define SCSI_INT            0x01
#define SCSI_ENDIAN         0x02
#define SCSI_DIR            0x04
#define SCSI_FLUSH          0x08
#define SCSI_ACTIVE         0x10
#define SCSI_AMASK          0x20
#define SCSI_RESET          0x40

/* Ethernet channel control */
#define ENET_ACTIVE         0x200
#define ENET_AMASK          0x400
#define ENET_RX_RBO         0x800
#define ENET_RX_SEEQ_MASK   0xbf
#define ENET_TX_SEEQ_MASK   0xff
#define ENET_BC_EOX_SAMPLED 0x10000000
#define ENET_BC_TXD         0x8000

#define RX_RESET_CH_RESET   0x01
#define RX_RESET_CLRINT     0x02    /* write; read: interrupt pending */

/* descriptor word 1 */
#define DESC_EOX            0x80000000
#define DESC_EOP            0x40000000
#define DESC_XIE            0x20000000
#define DESC_ROWN           0x00004000
#define DESC_COUNT          0x00003fff

#define INTSTAT_SCSI0_DEV   0x01
#define INTSTAT_SCSI0_DMA   0x02
#define INTSTAT_ENET_DEV    0x10

#define EEPROM_CS           (1 << 1)
#define EEPROM_CLK          (1 << 2)
#define EEPROM_TO           (1 << 3)
#define EEPROM_FROM         (1 << 4)
#define EEPROM_WORDS        128

/* SEEQ 80C03 */
#define SEEQ_RX             6
#define SEEQ_TX             7
#define SEEQ_OLD            0x80    /* status already read */
#define SEEQ_RX_GOOD        0x20
#define SEEQ_RX_END         0x10
#define SEEQ_RX_OVERFLOW    0x01
#define SEEQ_RX_MATCH       0xc0
#define SEEQ_RX_ALL         0x40
#define SEEQ_RX_STA         0x80
#define SEEQ_RX_MULTI       0xc0
#define SEEQ_TX_BANK        0x60
#define SEEQ_TX_SUCCESS     0x08
#define SEEQ_NO_SQE         0x01

/* On the wire a frame takes 51 us at least */
#define TX_GAP_NS           60000
#define TX_MAX_FRAME        (16 * 1024)

/*
 * A frame waits when the driver is about to make room for it, which on the
 * wire it has the time for: when it would fill the last descriptor and the
 * driver still has frames to take out of the ring, and after the channel
 * stopped at the last one, until the driver starts it again.
 */
#define RX_HOLD_MAX_NS      (100 * SCALE_MS)
#define RX_HOLD_POLL_NS     SCALE_MS
#define RX_FILLED_MAX       64

/* DS1386 */
#define NVRAM_SIZE          8192
#define RTC_CSEC            0
#define RTC_SEC             1
#define RTC_MIN             2
#define RTC_HOUR            4
#define RTC_WDAY            6
#define RTC_MDAY            8
#define RTC_MONTH           9
#define RTC_YEAR            10
#define RTC_CMD             11
#define RTC_CMD_TE          0x80    /* the registers follow the clock */
#define RTC_BASE_YEAR       1940

/* the PROM's settings in the NVRAM */
#define SETTINGS            64
#define SETTINGS_SIZE       256
#define SETTINGS_REV        8
#define SETTINGS_MAC        250

typedef struct HPC3Channel {
    uint32_t cbp, nbdp, bc, ctrl, gio, dev, dmacfg, piocfg;
    bool active, irq;
    bool eox, eop, xie;
} HPC3Channel;

struct SGIHPC3State {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq[SGI_HPC3_IRQS];
    WD33C93State wd;
    DeviceState *hal2;
    eeprom_t *eeprom;

    HPC3Channel ch[NUM_CH];
    uint32_t intstat, gio_misc, eeprom_reg, gen_out, prom_we;
    uint32_t pbus_pio[0x1000];

    /* Ethernet */
    NICState *nic;
    NICConf conf;
    uint32_t crbdp, cpfxbdp, ppfxbdp;
    uint32_t rx_reset;
    bool tx_new_packet;
    bool tx_end_new;                /* the guest can't know of the end yet */
    uint32_t tx_desc;
    bool enet_int;
    uint8_t seeq_rx_cmd, seeq_rx_stat, seeq_tx_cmd, seeq_tx_stat;
    uint8_t station[6];
    uint8_t tx_buf[TX_MAX_FRAME];
    uint32_t tx_len;
    QEMUTimer *tx_timer, *rx_timer;
    int64_t tx_next_ns;
    int64_t hold_since;             /* 0: no frame held */
    uint32_t rx_filled[RX_FILLED_MAX];
    uint32_t rx_filled_n;

    /* DS1386 */
    char *nvram_file;
    int nvram_fd;
    uint8_t nvram[NVRAM_SIZE];
    int64_t rtc_offset;             /* the guest's clock less the host's */
};

static uint32_t mem_ldl(uint32_t addr)
{
    return address_space_ldl_be(&address_space_memory, addr,
                                MEMTXATTRS_UNSPECIFIED, NULL);
}

static void mem_stw(uint32_t addr, uint16_t val)
{
    address_space_stw_be(&address_space_memory, addr, val,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

/* ---- interrupts ---- */

static void hpc3_update_irq(SGIHPC3State *s)
{
    uint32_t pbus = 0;
    int i;

    s->intstat = deposit32(s->intstat, 1, 1, s->ch[CH_SCSI0].irq);
    s->intstat = deposit32(s->intstat, 4, 1, s->enet_int);
    qemu_set_irq(s->irq[SGI_HPC3_IRQ_SCSI],
                 (s->intstat & (INTSTAT_SCSI0_DEV | INTSTAT_SCSI0_DMA)) != 0);
    qemu_set_irq(s->irq[SGI_HPC3_IRQ_ENET], s->enet_int);
    for (i = 0; i < CH_SCSI0; i++) {
        pbus |= s->ch[i].irq;
    }
    qemu_set_irq(s->irq[SGI_HPC3_IRQ_PBUS], pbus != 0);
}

static void ch_set_irq(SGIHPC3State *s, int n, bool level)
{
    if (s->ch[n].irq != level) {
        trace_sgi_hpc3_dma_irq(n, level);
        s->ch[n].irq = level;
        hpc3_update_irq(s);
    }
}

/* The WD33C93A's interrupt; the driver's acknowledge settles the DMA's too */
static void hpc3_scsi_irq(void *opaque, int n, int level)
{
    SGIHPC3State *s = opaque;

    s->intstat = deposit32(s->intstat, 0, 1, !!level);
    if (!level) {
        s->ch[CH_SCSI0].irq = false;
    }
    hpc3_update_irq(s);
}

/* ---- descriptors ---- */

static void ch_set_active(SGIHPC3State *s, int n, bool active)
{
    if (s->ch[n].active != active) {
        trace_sgi_hpc3_active(n, active);
        s->ch[n].active = active;
    }
}

static void ch_fetch(SGIHPC3State *s, int n)
{
    HPC3Channel *c = &s->ch[n];
    int links = 0;

    for (;;) {
        uint32_t desc = c->nbdp;

        if (n == CH_ENET_RX) {
            s->crbdp = desc;
        } else if (n == CH_ENET_TX && s->tx_new_packet) {
            s->ppfxbdp = s->cpfxbdp;
            s->cpfxbdp = desc;
            s->tx_new_packet = false;
        }
        if (n == CH_ENET_TX) {
            s->tx_desc = desc;
        }
        c->cbp = mem_ldl(desc);
        c->bc = mem_ldl(desc + 4);
        c->nbdp = mem_ldl(desc + 8);
        c->eox = c->bc & DESC_EOX;
        c->eop = c->bc & DESC_EOP;
        c->xie = c->bc & DESC_XIE;
        trace_sgi_hpc3_desc(n, desc, c->cbp, c->bc, c->nbdp);
        if (n == CH_ENET_TX && c->eox) {
            c->bc |= ENET_BC_EOX_SAMPLED;
        }
        if (c->bc & DESC_COUNT) {
            return;
        }
        /* no data: the end, or a link to the next one */
        if (c->eox || ++links > 4096) {
            ch_set_active(s, n, false);
            if (c->xie && n <= CH_SCSI1) {
                ch_set_irq(s, n, true);
            }
            return;
        }
    }
}

/* The descriptor is done: go to the next one, or stop */
static void ch_next(SGIHPC3State *s, int n)
{
    HPC3Channel *c = &s->ch[n];
    bool xie = c->xie;

    if (c->eox) {
        ch_set_active(s, n, false);
    } else {
        ch_fetch(s, n);
    }
    if (xie && n <= CH_SCSI1) {
        ch_set_irq(s, n, true);
    }
}

/* ---- SCSI ---- */

static int hpc3_scsi_dma(void *opaque, uint8_t *buf, int len, bool to_mem)
{
    SGIHPC3State *s = opaque;
    HPC3Channel *c = &s->ch[CH_SCSI0];
    int done = 0;

    while (done < len && c->active) {
        int n = MIN(len - done, c->bc & DESC_COUNT);

        address_space_rw(&address_space_memory, c->cbp,
                         MEMTXATTRS_UNSPECIFIED, buf + done, n, to_mem);
        c->cbp += n;
        c->bc -= n;
        done += n;
        if (!(c->bc & DESC_COUNT)) {
            ch_next(s, CH_SCSI0);
        }
    }
    return done;
}

static uint32_t scsi_ch_read(SGIHPC3State *s, int n, uint32_t reg)
{
    HPC3Channel *c = &s->ch[n];
    uint32_t val;

    switch (reg) {
    case PDMA_CBP:
        return c->cbp;
    case PDMA_NBDP:
        return c->nbdp;
    case PDMA_BC:
        return c->bc;
    case PDMA_CTRL:
        val = (c->ctrl & ~(SCSI_INT | SCSI_ACTIVE)) |
              (c->active ? SCSI_ACTIVE : 0) | (c->irq ? SCSI_INT : 0);
        ch_set_irq(s, n, false);
        return val;
    case PDMA_GIO:
        return c->gio;
    case PDMA_DEV:
        return c->dev;
    case SCSI_DMACFG:
        return c->dmacfg;
    case SCSI_PIOCFG:
        return c->piocfg;
    }
    return 0;
}

static void scsi_ch_write(SGIHPC3State *s, int n, uint32_t reg, uint32_t val)
{
    HPC3Channel *c = &s->ch[n];
    bool was_active = c->active;
    bool was_reset, active;

    switch (reg) {
    case PDMA_CBP:
        c->cbp = val;
        break;
    case PDMA_NBDP:
        c->nbdp = val;
        break;
    case PDMA_BC:
        c->bc = val;
        c->eox = val & DESC_EOX;
        c->xie = val & DESC_XIE;
        break;
    case PDMA_CTRL:
        was_reset = c->ctrl & SCSI_RESET;
        c->ctrl = val & ~(SCSI_ACTIVE | SCSI_FLUSH);
        active = val & SCSI_AMASK ? was_active : (val & SCSI_ACTIVE) != 0;
        if (val & (SCSI_RESET | SCSI_FLUSH)) {
            active = false;
        }
        ch_set_active(s, n, active);
        if (active && !was_active) {
            ch_fetch(s, n);
        }
        if (n == CH_SCSI0) {
            if (val & SCSI_RESET) {
                wd33c93_set_reset(&s->wd, true);
            } else if (was_reset) {
                wd33c93_set_reset(&s->wd, false);
            }
            if (c->active && !was_active) {
                wd33c93_dma_kick(&s->wd);
            }
        }
        break;
    case PDMA_GIO:
        c->gio = val;
        break;
    case PDMA_DEV:
        c->dev = val;
        break;
    case SCSI_DMACFG:
        c->dmacfg = val;
        break;
    case SCSI_PIOCFG:
        c->piocfg = val;
        break;
    }
}

/* ---- PBUS: the audio channels ---- */

/*
 * One sample.  In memory, each takes a 32-bit word: 16-bit samples go out
 * from bits 23:8 and come in to bits 31:16.
 */
static bool hpc3_pbus_dma(void *opaque, int n, uint32_t *val, bool to_mem)
{
    SGIHPC3State *s = opaque;
    HPC3Channel *c;
    bool wide;

    if (n < 0 || n >= CH_SCSI0 || !s->ch[n].active) {
        return false;
    }
    c = &s->ch[n];
    wide = c->dmacfg & PBUS_DMACFG_DS16;
    if (to_mem) {
        uint32_t w = wide ? *val << 16 : *val << 24;

        if (wide && (c->ctrl & PBUS_LITTLE)) {
            w = (uint32_t)bswap16(*val) << 16;
        }
        address_space_stl_be(&address_space_memory, c->cbp, w,
                             MEMTXATTRS_UNSPECIFIED, NULL);
    } else {
        uint32_t w = mem_ldl(c->cbp);

        *val = wide ? extract32(w, 8, 16) : w >> 24;
    }
    c->cbp += 4;
    c->bc -= MIN(4, c->bc & DESC_COUNT);
    if (!(c->bc & DESC_COUNT)) {
        ch_next(s, n);
    }
    return true;
}

static uint32_t pbus_ch_read(SGIHPC3State *s, int n, uint32_t reg)
{
    HPC3Channel *c = &s->ch[n];
    uint32_t val;

    switch (reg) {
    case PDMA_CBP:
        if (s->hal2) {
            sgi_hal2_dma_sync(s->hal2, n);  /* the samples due by now */
        }
        return c->cbp;
    case PDMA_NBDP:
        return c->nbdp;
    case PDMA_PBUS_CTRL:
        val = (c->irq ? PBUS_INT : 0) | (c->active ? PBUS_ACT : 0);
        ch_set_irq(s, n, false);
        return val;
    }
    return 0;
}

static void pbus_ch_write(SGIHPC3State *s, int n, uint32_t reg, uint32_t val)
{
    HPC3Channel *c = &s->ch[n];
    bool was_active = c->active;

    switch (reg) {
    case PDMA_CBP:
        c->cbp = val;
        break;
    case PDMA_NBDP:
        c->nbdp = val;
        break;
    case PDMA_PBUS_CTRL:
        c->ctrl = val;
        if (val & PBUS_CH_ACT_LD) {
            ch_set_active(s, n, (val & PBUS_CH_ACT) != 0);
            if (c->active && !was_active) {
                ch_fetch(s, n);
            }
            if (s->hal2 && c->active != was_active) {
                sgi_hal2_dma_kick(s->hal2, n, c->active);
            }
        }
        break;
    }
}

/* ---- Ethernet ---- */

static void enet_update(SGIHPC3State *s, bool dma_irq)
{
    bool rx = !(s->seeq_rx_stat & SEEQ_OLD) &&
              (s->seeq_rx_stat & s->seeq_rx_cmd & 0x1f);
    bool tx = !(s->seeq_tx_stat & SEEQ_OLD) &&
              (s->seeq_tx_stat & s->seeq_tx_cmd & 0x0f);

    /* the HPC3 keeps it until the driver writes CLRINT */
    if ((rx || tx || dma_irq) && !s->enet_int) {
        s->enet_int = true;
        hpc3_update_irq(s);
    }
}

static void enet_clear_int(SGIHPC3State *s)
{
    s->seeq_rx_stat |= SEEQ_OLD;
    s->seeq_tx_stat |= SEEQ_OLD;
    s->tx_end_new = false;
    s->enet_int = false;
    hpc3_update_irq(s);
}

static void seeq_reset(SGIHPC3State *s)
{
    s->seeq_rx_cmd = 0;
    s->seeq_rx_stat = SEEQ_OLD;
    s->seeq_tx_cmd = 0;
    s->seeq_tx_stat = SEEQ_OLD | SEEQ_TX_SUCCESS;
    memset(s->station, 0, sizeof(s->station));
    s->tx_len = 0;
    s->tx_end_new = false;
}

static uint8_t seeq_read(SGIHPC3State *s, int reg)
{
    uint8_t val = 0;

    switch (reg) {
    case 5:
        val = SEEQ_NO_SQE;      /* and a carrier */
        break;
    case SEEQ_RX:
        val = s->seeq_rx_stat;
        s->seeq_rx_stat |= SEEQ_OLD;
        break;
    case SEEQ_TX:
        val = s->seeq_tx_stat;
        s->seeq_tx_stat |= SEEQ_OLD;
        break;
    }
    trace_sgi_hpc3_seeq_read(reg, val);
    return val;
}

static void seeq_write(SGIHPC3State *s, int reg, uint8_t val)
{
    trace_sgi_hpc3_seeq_write(reg, val);
    switch (reg) {
    case 0 ... 5:
        /* the other banks hold the multicast hash, which passes all */
        if ((s->seeq_tx_cmd & SEEQ_TX_BANK) == 0) {
            s->station[reg] = val;
        }
        break;
    case SEEQ_RX:
        s->seeq_rx_cmd = val;
        enet_update(s, false);
        qemu_flush_queued_packets(qemu_get_queue(s->nic));
        break;
    case SEEQ_TX:
        s->seeq_tx_cmd = val;
        enet_update(s, false);
        break;
    }
}

static void enet_tx_schedule(SGIHPC3State *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!timer_pending(s->tx_timer)) {
        s->tx_next_ns = MAX(now + 1000, s->tx_next_ns);
        timer_mod(s->tx_timer, s->tx_next_ns);
    }
}

/* Send one packet; false if there is none */
static bool enet_tx_packet(SGIHPC3State *s)
{
    HPC3Channel *c = &s->ch[CH_ENET_TX];
    bool irq = false, sent = false;

    if (s->rx_reset & RX_RESET_CH_RESET) {
        s->tx_len = 0;
        return false;
    }
    while (c->active && !sent) {
        uint32_t n = c->bc & DESC_COUNT;

        if (s->tx_len + n > sizeof(s->tx_buf)) {
            s->tx_len = 0;
        }
        address_space_read(&address_space_memory, c->cbp,
                           MEMTXATTRS_UNSPECIFIED, s->tx_buf + s->tx_len, n);
        s->tx_len += n;
        c->cbp += n;
        c->bc &= ~DESC_COUNT;
        irq = c->xie;
        if (c->eop) {
            sent = true;
            s->tx_new_packet = true;
            /* before the channel stops: a restart looks for this mark */
            if (s->cpfxbdp) {
                mem_stw(s->cpfxbdp + 6, ENET_BC_TXD);
            }
        }
        ch_next(s, CH_ENET_TX);
    }
    if (!sent) {
        return false;
    }
    trace_sgi_hpc3_enet_tx(s->tx_len);
    s->tx_next_ns += TX_GAP_NS;
    if (s->tx_len) {
        qemu_send_packet(qemu_get_queue(s->nic), s->tx_buf, s->tx_len);
    }
    s->tx_len = 0;
    s->seeq_tx_stat = SEEQ_TX_SUCCESS;
    s->tx_end_new = !c->active;
    enet_update(s, irq);
    return c->active;
}

/*
 * The host can run the timer much later than asked, macOS 1.5 ms: then send
 * all packets whose time has come.
 */
static void enet_tx(void *opaque)
{
    SGIHPC3State *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    do {
        if (!enet_tx_packet(s)) {
            return;
        }
    } while (s->tx_next_ns <= now);
    enet_tx_schedule(s);
}

/*
 * IRIX 5.3 queues a packet, moves the end of the chain on and then looks if
 * the channel runs.  If not, it walks the ring for an unsent descriptor, for
 * ever if there is none.  On the wire the packet can't be out by then.  Here
 * it can, when the host holds the CPU's thread up.  So the first look after
 * the last packet still finds the channel running, unless the guest took the
 * interrupt before, or has queued more, which it must start.
 */
static bool enet_tx_active(SGIHPC3State *s)
{
    bool end_new = s->tx_end_new;

    s->tx_end_new = false;
    return s->ch[CH_ENET_TX].active ||
           (end_new && (mem_ldl(s->tx_desc + 4) & DESC_EOX));
}

static bool enet_rx_wanted(SGIHPC3State *s, const uint8_t *buf)
{
    switch (s->seeq_rx_cmd & SEEQ_RX_MATCH) {
    case SEEQ_RX_ALL:
        return true;
    case SEEQ_RX_STA:
        return is_broadcast_ether_addr(buf) || !memcmp(buf, s->station, 6);
    case SEEQ_RX_MULTI:
        return is_multicast_ether_addr(buf) || !memcmp(buf, s->station, 6);
    }
    return false;
}

/* Is the current descriptor the last, with older ones not taken yet? */
static bool enet_rx_last(SGIHPC3State *s)
{
    uint32_t i, n = 0;

    if (!(mem_ldl(s->crbdp + 4) & DESC_EOX)) {
        return false;
    }
    /* a driver sets bit 14 again when it gives a descriptor back */
    for (i = 0; i < s->rx_filled_n; i++) {
        uint32_t d = s->rx_filled[i];

        if (d != s->crbdp && !(mem_ldl(d + 4) & DESC_ROWN)) {
            s->rx_filled[n++] = d;
        }
    }
    s->rx_filled_n = n;
    return n != 0;
}

static void enet_rx_flush(void *opaque)
{
    SGIHPC3State *s = opaque;

    qemu_flush_queued_packets(qemu_get_queue(s->nic));
}

/* Let a frame wait? */
static bool enet_rx_hold(SGIHPC3State *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!s->hold_since) {
        s->hold_since = now;
    }
    if (now - s->hold_since >= RX_HOLD_MAX_NS) {
        return false;
    }
    timer_mod(s->rx_timer, now + RX_HOLD_POLL_NS);
    return true;
}

static bool enet_can_receive(NetClientState *nc)
{
    return true;
}

static ssize_t enet_receive(NetClientState *nc, const uint8_t *buf,
                            size_t size)
{
    SGIHPC3State *s = qemu_get_nic_opaque(nc);
    HPC3Channel *c = &s->ch[CH_ENET_RX];
    static const uint8_t pad[2];
    uint8_t status = SEEQ_RX_GOOD | SEEQ_RX_END;
    uint32_t room, need = size + 3;
    bool irq;

    if (size < ETH_HLEN || !enet_rx_wanted(s, buf)) {
        return size;
    }
    if ((s->rx_reset & RX_RESET_CH_RESET) || !c->active) {
        /* hold_since: it stopped by itself, not that long ago */
        if (!(s->rx_reset & RX_RESET_CH_RESET) && s->hold_since &&
            enet_rx_hold(s)) {
            return 0;
        }
        trace_sgi_hpc3_enet_rx_lost(size);
        return size;
    }
    if (enet_rx_last(s) && enet_rx_hold(s)) {
        return 0;
    }
    s->hold_since = 0;

    room = c->bc & DESC_COUNT;
    trace_sgi_hpc3_enet_rx(size, s->crbdp, room);
    if (need > room) {
        /* one frame never spans descriptors: overrun, and stop */
        address_space_write(&address_space_memory, c->cbp,
                            MEMTXATTRS_UNSPECIFIED, pad, MIN(2, room));
        if (room > 2) {
            address_space_write(&address_space_memory, c->cbp + 2,
                                MEMTXATTRS_UNSPECIFIED, buf,
                                MIN(size, room - 2));
        }
        c->ctrl |= ENET_RX_RBO;
        ch_set_active(s, CH_ENET_RX, false);
        enet_update(s, true);
        return size;
    }

    address_space_write(&address_space_memory, c->cbp, MEMTXATTRS_UNSPECIFIED,
                        pad, 2);
    address_space_write(&address_space_memory, c->cbp + 2,
                        MEMTXATTRS_UNSPECIFIED, buf, size);
    address_space_write(&address_space_memory, c->cbp + 2 + size,
                        MEMTXATTRS_UNSPECIFIED, &status, 1);
    c->cbp += need;
    c->bc -= need;
    irq = c->xie;

    /*
     * The driver moves the end of the chain on while the channel runs, so
     * look at it in memory again; then give the descriptor back, before the
     * channel stops or goes on.
     */
    c->eox = mem_ldl(s->crbdp + 4) & DESC_EOX;
    mem_stw(s->crbdp + 6, c->bc & DESC_COUNT);
    if (s->rx_filled_n == RX_FILLED_MAX) {
        memmove(s->rx_filled, s->rx_filled + 1,
                (RX_FILLED_MAX - 1) * sizeof(s->rx_filled[0]));
        s->rx_filled_n--;
    }
    s->rx_filled[s->rx_filled_n++] = s->crbdp;
    if (c->eox) {
        irq = true;
    }
    ch_next(s, CH_ENET_RX);
    if (!c->active) {
        s->hold_since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    s->seeq_rx_stat = status;
    enet_update(s, irq);
    return size;
}

static uint32_t enet_ch_read(SGIHPC3State *s, int n, uint32_t reg)
{
    HPC3Channel *c = &s->ch[n];
    bool rx = n == CH_ENET_RX;
    bool active;
    uint32_t val;

    switch (reg) {
    case PDMA_CBP:
        return c->cbp;
    case PDMA_NBDP:
        return c->nbdp;
    case PDMA_BC:
        return c->bc | (!rx && c->eox ? ENET_BC_EOX_SAMPLED : 0);
    case PDMA_CTRL:
        val = c->ctrl & ~ENET_ACTIVE;
        active = c->active;
        if (rx) {
            val = (val & ~ENET_RX_SEEQ_MASK) |
                  (s->seeq_rx_stat & ENET_RX_SEEQ_MASK);
            c->ctrl &= ~ENET_RX_RBO;
            if (s->hold_since) {
                timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            }
        } else {
            val = (val & ~ENET_TX_SEEQ_MASK) | s->seeq_tx_stat;
            active = enet_tx_active(s);
        }
        return val | (active ? ENET_ACTIVE : 0);
    case PDMA_GIO:
        return c->gio;
    case PDMA_DEV:
        return c->dev;
    }
    if (rx) {
        switch (reg) {
        case ENET_RX_RESET:
            return s->rx_reset | (s->enet_int ? RX_RESET_CLRINT : 0);
        case ENET_RX_DMACFG:
            return c->dmacfg;
        case ENET_RX_PIOCFG:
            return c->piocfg;
        }
    }
    return 0;
}

static void enet_reset_write(SGIHPC3State *s, uint32_t val)
{
    bool was_reset = s->rx_reset & RX_RESET_CH_RESET;

    s->rx_reset = val & ~RX_RESET_CLRINT;
    if ((val & RX_RESET_CH_RESET) && !was_reset) {
        ch_set_active(s, CH_ENET_RX, false);
        ch_set_active(s, CH_ENET_TX, false);
        s->rx_filled_n = 0;
        seeq_reset(s);
    } else if (!(val & RX_RESET_CH_RESET) && was_reset) {
        seeq_reset(s);
    }
    if (val & RX_RESET_CLRINT) {
        enet_clear_int(s);
        if (s->ch[CH_ENET_RX].ctrl & ENET_RX_RBO) {
            enet_update(s, true);
        }
    }
}

static void enet_ch_write(SGIHPC3State *s, int n, uint32_t reg, uint32_t val)
{
    HPC3Channel *c = &s->ch[n];
    bool rx = n == CH_ENET_RX;
    bool was_active = c->active;

    switch (reg) {
    case PDMA_CBP:
        c->cbp = val;
        break;
    case PDMA_NBDP:
        c->nbdp = val;
        break;
    case PDMA_BC:
        c->bc = val;
        c->eox = val & DESC_EOX;
        c->xie = val & DESC_XIE;
        break;
    case PDMA_CTRL:
        c->ctrl = val & ~ENET_ACTIVE;
        if (val & ENET_AMASK) {
            break;
        }
        ch_set_active(s, n, (val & ENET_ACTIVE) != 0);
        if (rx && was_active != c->active) {
            s->hold_since = 0;
        }
        if (was_active || !c->active) {
            break;
        }
        if (rx) {
            s->rx_filled_n = 0;
            if (!(s->rx_reset & RX_RESET_CH_RESET)) {
                ch_fetch(s, n);
            }
            timer_mod(s->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        } else {
            s->tx_new_packet = true;
            s->tx_end_new = false;
            ch_fetch(s, n);
            enet_tx_schedule(s);
        }
        break;
    case PDMA_GIO:
        c->gio = val;
        break;
    case PDMA_DEV:
        c->dev = val;
        break;
    case ENET_RX_RESET:
        if (rx) {
            enet_reset_write(s, val);
        }
        break;
    case ENET_RX_DMACFG:
        c->dmacfg = val;
        break;
    case ENET_RX_PIOCFG:
        c->piocfg = val;
        break;
    }
}

/* ---- DS1386 clock and NVRAM ---- */

static void rtc_update(SGIHPC3State *s)
{
    struct tm tm;

    if (!(s->nvram[RTC_CMD] & RTC_CMD_TE)) {
        return;
    }
    qemu_get_timedate(&tm, s->rtc_offset);
    s->nvram[RTC_CSEC] = to_bcd(qemu_clock_get_ms(rtc_clock) / 10 % 100);
    s->nvram[RTC_SEC] = to_bcd(tm.tm_sec);
    s->nvram[RTC_MIN] = to_bcd(tm.tm_min);
    s->nvram[RTC_HOUR] = to_bcd(tm.tm_hour);
    s->nvram[RTC_WDAY] = tm.tm_wday + 1;
    s->nvram[RTC_MDAY] = to_bcd(tm.tm_mday);
    s->nvram[RTC_MONTH] = to_bcd(tm.tm_mon + 1);
    s->nvram[RTC_YEAR] = to_bcd((tm.tm_year + 1900 - RTC_BASE_YEAR) % 100);
}

static void rtc_set(SGIHPC3State *s)
{
    struct tm tm = {
        .tm_sec = from_bcd(s->nvram[RTC_SEC] & 0x7f),
        .tm_min = from_bcd(s->nvram[RTC_MIN] & 0x7f),
        .tm_hour = from_bcd(s->nvram[RTC_HOUR] & 0x3f),
        .tm_mday = from_bcd(s->nvram[RTC_MDAY] & 0x3f),
        .tm_mon = from_bcd(s->nvram[RTC_MONTH] & 0x1f) - 1,
        .tm_year = from_bcd(s->nvram[RTC_YEAR]) + RTC_BASE_YEAR - 1900,
    };

    if (tm.tm_mday < 1 || tm.tm_mon < 0 || tm.tm_mon > 11) {
        return;
    }
    s->rtc_offset = qemu_timedate_diff(&tm);
}

static bool rtc_is_time(int reg)
{
    switch (reg) {
    case RTC_CSEC:
    case RTC_SEC:
    case RTC_MIN:
    case RTC_HOUR:
    case RTC_WDAY:
    case RTC_MDAY:
    case RTC_MONTH:
    case RTC_YEAR:
        return true;
    }
    return false;
}

/* lseek + read/write: Windows has no pread or pwrite */
static ssize_t nvram_io(int fd, uint8_t *buf, int len, int off, bool write_it)
{
    if (lseek(fd, off, SEEK_SET) != off) {
        return -1;
    }
    return write_it ? write(fd, buf, len) : read(fd, buf, len);
}

static void nvram_save(SGIHPC3State *s, int off, int len)
{
    if (s->nvram_fd >= 0 &&
        nvram_io(s->nvram_fd, s->nvram + off, len, off, true) != len) {
        warn_report_once("sgi-hpc3: could not write the NVRAM file");
    }
}

static uint8_t bbram_read(SGIHPC3State *s, uint32_t reg)
{
    reg %= NVRAM_SIZE;
    if (rtc_is_time(reg)) {
        rtc_update(s);
    }
    return s->nvram[reg];
}

static void bbram_write(SGIHPC3State *s, uint32_t reg, uint8_t val)
{
    uint8_t old;

    reg %= NVRAM_SIZE;
    if (reg == RTC_CMD) {
        rtc_update(s);
    }
    old = s->nvram[reg];
    s->nvram[reg] = val;
    if (rtc_is_time(reg)) {
        /* with updates on, the clock takes it at once */
        if (s->nvram[RTC_CMD] & RTC_CMD_TE) {
            rtc_set(s);
        }
    } else if (reg == RTC_CMD && (val & ~old & RTC_CMD_TE)) {
        rtc_set(s);
    }
    if (old != val) {
        nvram_save(s, reg, 1);
    }
}

/*
 * The settings' checksum: seeded with 0xa5, XOR of every byte but itself,
 * rotated left after each 16-bit word.
 */
static uint8_t settings_checksum(const uint8_t *p)
{
    uint8_t sum = 0xa5;
    int i;

    for (i = 0; i < SETTINGS_SIZE; i += 2) {
        sum ^= i ? p[i] : 0;
        sum ^= p[i + 1];
        sum = rol8(sum, 1);
    }
    return sum;
}

/*
 * A new NVRAM gets the PROM's own defaults, as from the factory, so the
 * first boot has its tune.  The -nic option's MAC address goes in too.
 */
static void nvram_seed(SGIHPC3State *s)
{
    static const struct {
        int off;
        const char *text;
    } defaults[] = {
        { 2, "g" }, { 116, "9600" }, { 121, "0" }, { 122, "PST8PDT" },
        { 178, "Y" }, { 232, "80" }, { 236, "y" }, { 239, "y" },
    };
    static const uint8_t qemu_default[] = { 0x52, 0x54, 0x00, 0x12, 0x34 };
    static const uint8_t sgi_oui[] = { 0x08, 0x00, 0x69 };
    uint8_t *p = s->nvram + SETTINGS;
    uint8_t *mac = p + SETTINGS_MAC;
    int i;

    if (buffer_is_zero(p, SETTINGS_MAC)) {
        p[1] = SETTINGS_REV;
        for (i = 0; i < ARRAY_SIZE(defaults); i++) {
            memcpy(p + defaults[i].off, defaults[i].text,
                   strlen(defaults[i].text));
        }
        p[0] = settings_checksum(p);
    }

    /*
     * A MAC on the command line wins, then the one in the NVRAM.  IRIX takes
     * only SGI's own prefix, so QEMU's default address gets that.
     */
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    if (!memcmp(s->conf.macaddr.a, qemu_default, sizeof(qemu_default))) {
        if (!buffer_is_zero(mac, 6) && !is_multicast_ether_addr(mac)) {
            memcpy(s->conf.macaddr.a, mac, 6);
        } else {
            memcpy(s->conf.macaddr.a, sgi_oui, sizeof(sgi_oui));
        }
    }
    if (memcmp(mac, s->conf.macaddr.a, 6)) {
        memcpy(mac, s->conf.macaddr.a, 6);
        p[0] = settings_checksum(p);
    }
    s->nvram[RTC_CMD] |= RTC_CMD_TE;
    nvram_save(s, 0, SETTINGS + SETTINGS_SIZE);
}

static bool nvram_open(SGIHPC3State *s, Error **errp)
{
    ssize_t len;

    s->nvram_fd = -1;
    if (s->nvram_file && *s->nvram_file) {
        s->nvram_fd = qemu_create(s->nvram_file, O_RDWR | O_BINARY, 0644,
                                  errp);
        if (s->nvram_fd < 0) {
            return false;
        }
        len = nvram_io(s->nvram_fd, s->nvram, NVRAM_SIZE, 0, false);
        if (len < 0) {
            error_setg_errno(errp, errno, "could not read '%s'",
                             s->nvram_file);
            return false;
        }
        if (len < NVRAM_SIZE) {
            nvram_save(s, 0, NVRAM_SIZE);
        }
    }
    nvram_seed(s);
    return true;
}

/* ---- registers ---- */

static uint32_t hpc3_readl(SGIHPC3State *s, uint32_t off)
{
    int n;

    switch (off) {
    case 0 ... PDMA_END - 1:
        n = off / PDMA_STRIDE;
        off %= PDMA_STRIDE;
        if (n < CH_SCSI0) {
            return pbus_ch_read(s, n, off);
        } else if (n < CH_ENET_RX) {
            return scsi_ch_read(s, n, off);
        }
        return enet_ch_read(s, n, off);
    case ENET_CRBDP:
        return s->crbdp;
    case ENET_CPFXBDP:
        return s->cpfxbdp;
    case ENET_PPFXBDP:
        return s->ppfxbdp;
    case MISC_INTSTAT:
    case MISC_INTSTAT_BUG:
        return s->intstat;
    case MISC_GIO_MISC:
        return s->gio_misc;
    case MISC_EEPROM:
        return (s->eeprom_reg & ~EEPROM_FROM) |
               (eeprom93xx_read(s->eeprom) ? EEPROM_FROM : 0);
    case SCSI_REGS ... SCSI_REGS + 7:
    case SCSI_REGS_2 ... SCSI_REGS_2 + 7:
        return wd33c93_read(&s->wd, (off >> 2) & 1);
    case SEEQ_REGS ... SEEQ_REGS + 0x1f:
        return seeq_read(s, (off >> 2) & 7);
    case PBUS_PIO ... PBUS_DMACFG - 1:
        return s->pbus_pio[(off - PBUS_PIO) >> 2];
    case PBUS_DMACFG ... PBUS_PIOCFG - 1:
        return s->ch[(off - PBUS_DMACFG) >> 9].dmacfg;
    case PBUS_PIOCFG ... PBUS_PROM_WE - 1:
        n = (off - PBUS_PIOCFG) >> 8;
        return n < CH_SCSI0 ? s->ch[n].piocfg : 0;
    case PBUS_PROM_WE:
        return s->prom_we;
    case PBUS_GEN_OUT:
        return s->gen_out;
    case PBUS_BBRAM ... PBUS_BBRAM + 0x1ffff:
        return bbram_read(s, (off - PBUS_BBRAM) >> 2);
    }
    return 0;
}

static void hpc3_writel(SGIHPC3State *s, uint32_t off, uint32_t val)
{
    int n;

    switch (off) {
    case 0 ... PDMA_END - 1:
        n = off / PDMA_STRIDE;
        off %= PDMA_STRIDE;
        if (n < CH_SCSI0) {
            pbus_ch_write(s, n, off, val);
        } else if (n < CH_ENET_RX) {
            scsi_ch_write(s, n, off, val);
        } else {
            enet_ch_write(s, n, off, val);
        }
        break;
    case ENET_CRBDP:
        s->crbdp = val;
        break;
    case ENET_CPFXBDP:
        s->cpfxbdp = val;
        break;
    case ENET_PPFXBDP:
        s->ppfxbdp = val;
        break;
    case MISC_INTSTAT:
    case MISC_INTSTAT_BUG:
        /* write 1 to clear */
        if (val & INTSTAT_SCSI0_DMA) {
            ch_set_irq(s, CH_SCSI0, false);
        }
        break;
    case MISC_GIO_MISC:
        s->gio_misc = val;
        break;
    case MISC_EEPROM:
        s->eeprom_reg = val;
        eeprom93xx_write(s->eeprom, !!(val & EEPROM_CS), !!(val & EEPROM_CLK),
                         !!(val & EEPROM_TO));
        break;
    case SCSI_REGS ... SCSI_REGS + 7:
    case SCSI_REGS_2 ... SCSI_REGS_2 + 7:
        wd33c93_write(&s->wd, (off >> 2) & 1, val);
        break;
    case SEEQ_REGS ... SEEQ_REGS + 0x1f:
        seeq_write(s, (off >> 2) & 7, val);
        break;
    case PBUS_PIO ... PBUS_DMACFG - 1:
        s->pbus_pio[(off - PBUS_PIO) >> 2] = val;
        break;
    case PBUS_DMACFG ... PBUS_PIOCFG - 1:
        s->ch[(off - PBUS_DMACFG) >> 9].dmacfg = val;
        break;
    case PBUS_PIOCFG ... PBUS_PROM_WE - 1:
        n = (off - PBUS_PIOCFG) >> 8;
        if (n < CH_SCSI0) {
            s->ch[n].piocfg = val;
        }
        break;
    case PBUS_PROM_WE:
        s->prom_we = val;
        break;
    case PBUS_GEN_OUT:
        s->gen_out = val;
        break;
    case PBUS_BBRAM ... PBUS_BBRAM + 0x1ffff:
        bbram_write(s, (off - PBUS_BBRAM) >> 2, val);
        break;
    }
}

/* Registers of 8-bit devices, in the low byte of each word */
static bool hpc3_is_byte_reg(uint32_t off)
{
    return (off >= SCSI_REGS && off < PBUS_DMACFG) || off >= PBUS_BBRAM ||
           (off & ~3) == MISC_EEPROM;
}

static uint64_t hpc3_read(void *opaque, hwaddr addr, unsigned size)
{
    SGIHPC3State *s = opaque;
    uint32_t off = addr & ~3;
    int shift = (4 - size - (addr & 3)) * 8;
    uint32_t val;

    if (size < 4 && hpc3_is_byte_reg(off)) {
        if (shift) {
            return 0;
        }
    } else if (size < 4 && off < PDMA_END && shift &&
               ((off % PDMA_STRIDE) & 0x1000)) {
        /* flags that a read clears are in the low byte */
        return 0;
    }
    val = hpc3_readl(s, off);
    if (off < SCSI_REGS || (off >= PBUS_DMACFG && off < PBUS_BBRAM)) {
        trace_sgi_hpc3_read((uint32_t)addr, size, val);
    }
    return size == 4 ? val : extract32(val, shift, size * 8);
}

static void hpc3_write(void *opaque, hwaddr addr, uint64_t value,
                       unsigned size)
{
    SGIHPC3State *s = opaque;
    uint32_t off = addr & ~3;
    int shift = (4 - size - (addr & 3)) * 8;
    uint32_t val = value;

    if (off < SCSI_REGS || (off >= PBUS_DMACFG && off < PBUS_BBRAM)) {
        trace_sgi_hpc3_write((uint32_t)addr, size, val);
    }
    if (size < 4) {
        if (hpc3_is_byte_reg(off)) {
            if (shift) {
                return;
            }
        } else if (off < PDMA_END) {
            HPC3Channel *c = &s->ch[off / PDMA_STRIDE];

            switch (off % PDMA_STRIDE) {
            case PDMA_CBP:
                c->cbp = deposit32(c->cbp, shift, size * 8, val);
                return;
            case PDMA_NBDP:
                c->nbdp = deposit32(c->nbdp, shift, size * 8, val);
                return;
            }
            if (shift) {
                return;
            }
        } else {
            return;
        }
    }
    hpc3_writel(s, off, val);
}

static const MemoryRegionOps hpc3_ops = {
    .read = hpc3_read,
    .write = hpc3_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/* ---- device ---- */

WD33C93State *sgi_hpc3_scsi(DeviceState *dev)
{
    return &SGI_HPC3(dev)->wd;
}

void sgi_hpc3_set_hal2(DeviceState *dev, DeviceState *hal2)
{
    SGIHPC3State *s = SGI_HPC3(dev);

    s->hal2 = hal2;
    sgi_hal2_set_dma(hal2, hpc3_pbus_dma, s);
}

static NetClientInfo hpc3_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = enet_can_receive,
    .receive = enet_receive,
};

static void hpc3_reset_hold(Object *obj, ResetType type)
{
    SGIHPC3State *s = SGI_HPC3(obj);
    int i;

    for (i = 0; i < NUM_CH; i++) {
        bool was_active = s->ch[i].active;

        memset(&s->ch[i], 0, sizeof(s->ch[i]));
        s->ch[i].nbdp = 0x80000000;
        if (was_active && i < CH_SCSI0 && s->hal2) {
            sgi_hal2_dma_kick(s->hal2, i, false);
        }
    }
    s->intstat = 0;
    s->gio_misc = 0;
    s->eeprom_reg = 0;
    s->gen_out = 0;
    s->prom_we = 0;
    memset(s->pbus_pio, 0, sizeof(s->pbus_pio));
    s->crbdp = 0;
    s->cpfxbdp = 0;
    s->ppfxbdp = 0;
    s->rx_reset = 0;
    s->tx_new_packet = false;
    s->tx_desc = 0;
    s->enet_int = false;
    s->hold_since = 0;
    s->rx_filled_n = 0;
    timer_del(s->tx_timer);
    timer_del(s->rx_timer);
    seeq_reset(s);
    hpc3_update_irq(s);
}

static void hpc3_realize(DeviceState *dev, Error **errp)
{
    SGIHPC3State *s = SGI_HPC3(dev);
    uint16_t *data;
    int i;

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->wd), errp)) {
        return;
    }
    wd33c93_set_dma(&s->wd, hpc3_scsi_dma, s);
    qdev_connect_gpio_out(DEVICE(&s->wd), 0,
                          qdev_get_gpio_in_named(dev, "wd33c93", 0));

    s->eeprom = eeprom93xx_new(dev, EEPROM_WORDS);
    data = eeprom93xx_data(s->eeprom);
    for (i = 0; i < EEPROM_WORDS; i++) {
        data[i] = 0xffff;
    }

    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, enet_tx, s);
    s->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, enet_rx_flush, s);
    if (!nvram_open(s, errp)) {
        return;
    }
    s->nic = qemu_new_nic(&hpc3_net_info, &s->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static void hpc3_init(Object *obj)
{
    SGIHPC3State *s = SGI_HPC3(obj);
    int i;

    memory_region_init_io(&s->mmio, obj, &hpc3_ops, s, "sgi-hpc3", HPC3_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    for (i = 0; i < SGI_HPC3_IRQS; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    qdev_init_gpio_in_named(DEVICE(obj), hpc3_scsi_irq, "wd33c93", 1);
    object_initialize_child(obj, "wd33c93", &s->wd, TYPE_WD33C93);
    /* a real SCSI bus gives 5 to 10 MB/s; nothing here needs that pace */
    qdev_prop_set_uint32(DEVICE(&s->wd), "dma-burst", 65536);
    qdev_prop_set_uint64(DEVICE(&s->wd), "dma-burst-ns", 0);
    qdev_prop_set_uint64(DEVICE(&s->wd), "disconnect-ns", 5000);
    /* the PROM takes a disk that rejects its sync request for a fault */
    qdev_prop_set_bit(DEVICE(&s->wd), "sync", true);
}

static int hpc3_post_load(void *opaque, int version_id)
{
    SGIHPC3State *s = opaque;

    if (s->tx_len > sizeof(s->tx_buf) || s->rx_filled_n > RX_FILLED_MAX) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_hpc3_channel = {
    .name = "sgi-hpc3/channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cbp, HPC3Channel),
        VMSTATE_UINT32(nbdp, HPC3Channel),
        VMSTATE_UINT32(bc, HPC3Channel),
        VMSTATE_UINT32(ctrl, HPC3Channel),
        VMSTATE_UINT32(gio, HPC3Channel),
        VMSTATE_UINT32(dev, HPC3Channel),
        VMSTATE_UINT32(dmacfg, HPC3Channel),
        VMSTATE_UINT32(piocfg, HPC3Channel),
        VMSTATE_BOOL(active, HPC3Channel),
        VMSTATE_BOOL(irq, HPC3Channel),
        VMSTATE_BOOL(eox, HPC3Channel),
        VMSTATE_BOOL(eop, HPC3Channel),
        VMSTATE_BOOL(xie, HPC3Channel),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_hpc3 = {
    .name = "sgi-hpc3",
    .version_id = 2,
    .minimum_version_id = 1,
    .post_load = hpc3_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, SGIHPC3State, NUM_CH, 1,
                             vmstate_hpc3_channel, HPC3Channel),
        VMSTATE_UINT32(intstat, SGIHPC3State),
        VMSTATE_UINT32(gio_misc, SGIHPC3State),
        VMSTATE_UINT32(eeprom_reg, SGIHPC3State),
        VMSTATE_UINT32(gen_out, SGIHPC3State),
        VMSTATE_UINT32(prom_we, SGIHPC3State),
        VMSTATE_UINT32_ARRAY(pbus_pio, SGIHPC3State, 0x1000),
        VMSTATE_UINT32(crbdp, SGIHPC3State),
        VMSTATE_UINT32(cpfxbdp, SGIHPC3State),
        VMSTATE_UINT32(ppfxbdp, SGIHPC3State),
        VMSTATE_UINT32(rx_reset, SGIHPC3State),
        VMSTATE_BOOL(tx_new_packet, SGIHPC3State),
        VMSTATE_BOOL(enet_int, SGIHPC3State),
        VMSTATE_UINT8(seeq_rx_cmd, SGIHPC3State),
        VMSTATE_UINT8(seeq_rx_stat, SGIHPC3State),
        VMSTATE_UINT8(seeq_tx_cmd, SGIHPC3State),
        VMSTATE_UINT8(seeq_tx_stat, SGIHPC3State),
        VMSTATE_UINT8_ARRAY(station, SGIHPC3State, 6),
        VMSTATE_UINT8_ARRAY(tx_buf, SGIHPC3State, TX_MAX_FRAME),
        VMSTATE_UINT32(tx_len, SGIHPC3State),
        VMSTATE_TIMER_PTR(tx_timer, SGIHPC3State),
        VMSTATE_TIMER_PTR(rx_timer, SGIHPC3State),
        VMSTATE_INT64(tx_next_ns, SGIHPC3State),
        VMSTATE_INT64(hold_since, SGIHPC3State),
        VMSTATE_UINT32_ARRAY(rx_filled, SGIHPC3State, RX_FILLED_MAX),
        VMSTATE_UINT32(rx_filled_n, SGIHPC3State),
        VMSTATE_UINT8_ARRAY(nvram, SGIHPC3State, NVRAM_SIZE),
        VMSTATE_INT64(rtc_offset, SGIHPC3State),
        VMSTATE_BOOL_V(tx_end_new, SGIHPC3State, 2),
        VMSTATE_UINT32_V(tx_desc, SGIHPC3State, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const Property hpc3_properties[] = {
    DEFINE_NIC_PROPERTIES(SGIHPC3State, conf),
    DEFINE_PROP_STRING("nvram", SGIHPC3State, nvram_file),
};

static void hpc3_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->desc = "SGI HPC3 peripheral controller";
    dc->realize = hpc3_realize;
    dc->vmsd = &vmstate_hpc3;
    dc->user_creatable = false;
    device_class_set_props(dc, hpc3_properties);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    rc->phases.hold = hpc3_reset_hold;
}

static const TypeInfo hpc3_info = {
    .name = TYPE_SGI_HPC3,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SGIHPC3State),
    .instance_init = hpc3_init,
    .class_init = hpc3_class_init,
};

static void hpc3_register_types(void)
{
    type_register_static(&hpc3_info);
}

type_init(hpc3_register_types)
