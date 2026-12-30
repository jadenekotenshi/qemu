/*
 * QEMU Sun Happy Meal Ethernet emulation
 *
 * Copyright (c) 2017 Mark Cave-Ayland
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "hw/net/sunhme.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/net/mii.h"
#include "net/net.h"
#include "qemu/module.h"
#include "net/checksum.h"
#include "net/eth.h"
#include "system/system.h"
#include "trace.h"
#include "qom/object.h"



#define HME_SEBI_RESET                 0x0
#define HME_SEB_RESET_ETX              0x1
#define HME_SEB_RESET_ERX              0x2

#define HME_SEBI_STAT                  0x100
#define HME_SEBI_STAT_LINUXBUG         0x108
#define HME_SEB_STAT_GOTFRAME          0x1
#define HME_SEB_STAT_SENTFRAME         0x100
#define HME_SEB_STAT_RXTOHOST          0x10000
#define HME_SEB_STAT_NORXD             0x20000
#define HME_SEB_STAT_MIFIRQ            0x800000
#define HME_SEB_STAT_HOSTTOTX          0x1000000
#define HME_SEB_STAT_TXALL             0x2000000

#define HME_SEBI_IMASK                 0x104
#define HME_SEBI_IMASK_LINUXBUG        0x10c


#define HME_ETXI_PENDING               0x0

#define HME_ETXI_RING                  0x8
#define HME_ETXI_RING_ADDR             0xffffff00
#define HME_ETXI_RING_OFFSET           0xff

#define HME_ETXI_RSIZE                 0x2c


#define HME_ERXI_CFG                   0x0
#define HME_ERX_CFG_DMAENABLE          0x1
#define HME_ERX_CFG_RINGSIZE           0x600
#define HME_ERX_CFG_RINGSIZE_SHIFT     9
#define HME_ERX_CFG_BYTEOFFSET         0x38
#define HME_ERX_CFG_BYTEOFFSET_SHIFT   3
#define HME_ERX_CFG_CSUMSTART          0x7f0000
#define HME_ERX_CFG_CSUMSHIFT          16

#define HME_ERXI_RING                  0x4
#define HME_ERXI_RING_ADDR             0xffffff00
#define HME_ERXI_RING_OFFSET           0xff


#define HME_MACI_XIFCFG                0x0
#define HME_MAC_XIFCFG_XLBACK          0x2
#define HME_MAC_XIFCFG_MLBACK          0x4

#define HME_MACI_TXCFG                 0x20c
#define HME_MAC_TXCFG_ENABLE           0x1

#define HME_MACI_RXCFG                 0x30c
#define HME_MAC_RXCFG_ENABLE           0x1
#define HME_MAC_RXCFG_PMISC            0x40
#define HME_MAC_RXCFG_HENABLE          0x800

#define HME_MACI_MACADDR2              0x318
#define HME_MACI_MACADDR1              0x31c
#define HME_MACI_MACADDR0              0x320

#define HME_MACI_HASHTAB3              0x340
#define HME_MACI_HASHTAB2              0x344
#define HME_MACI_HASHTAB1              0x348
#define HME_MACI_HASHTAB0              0x34c


#define HME_MIFI_BBCLK                 0x0
#define HME_MIFI_BBDATA                0x4
#define HME_MIFI_BBOENAB               0x8
#define HME_MIFI_FO                    0xc
#define HME_MIF_FO_ST                  0xc0000000
#define HME_MIF_FO_ST_SHIFT            30
#define HME_MIF_FO_OPC                 0x30000000
#define HME_MIF_FO_OPC_SHIFT           28
#define HME_MIF_FO_PHYAD               0x0f800000
#define HME_MIF_FO_PHYAD_SHIFT         23
#define HME_MIF_FO_REGAD               0x007c0000
#define HME_MIF_FO_REGAD_SHIFT         18
#define HME_MIF_FO_TAMSB               0x20000
#define HME_MIF_FO_TALSB               0x10000
#define HME_MIF_FO_DATA                0xffff

#define HME_MIFI_CFG                   0x10
#define HME_MIF_CFG_PSELECT            0x1
#define HME_MIF_CFG_POLL               0x2
#define HME_MIF_CFG_BBMODE             0x4
#define HME_MIF_CFG_PRADDR             0xf8
#define HME_MIF_CFG_PRADDR_SHIFT       3
#define HME_MIF_CFG_MDI0               0x100
#define HME_MIF_CFG_MDI1               0x200
#define HME_MIF_CFG_PADDR              0x7c00
#define HME_MIF_CFG_PADDR_SHIFT        10

#define HME_MIFI_IMASK                 0x14

#define HME_MIFI_STAT                  0x18


/* Wired HME PHY addresses */
#define HME_PHYAD_INTERNAL     1
#define HME_PHYAD_EXTERNAL     0

#define MII_COMMAND_START      0x1
#define MII_COMMAND_READ       0x2
#define MII_COMMAND_WRITE      0x1


/* Maximum size of buffer */
#define HME_FIFO_SIZE          0x800

/* Size of TX/RX descriptor */
#define HME_DESC_SIZE          0x8

#define HME_XD_OWN             0x80000000
#define HME_XD_OFL             0x40000000
#define HME_XD_SOP             0x40000000
#define HME_XD_EOP             0x20000000
#define HME_XD_RXLENMSK        0x3fff0000
#define HME_XD_RXLENSHIFT      16
#define HME_XD_RXCKSUM         0xffff
#define HME_XD_TXLENMSK        0x00001fff
#define HME_XD_TXCKSUM         0x10000000
#define HME_XD_TXCSSTUFF       0xff00000
#define HME_XD_TXCSSTUFFSHIFT  20
#define HME_XD_TXCSSTART       0xfc000
#define HME_XD_TXCSSTARTSHIFT  14

#define HME_MII_REGS_SIZE      0x20

static void sunhme_dma_read(SunHMEState *s, hwaddr addr, void *buf, size_t len)
{
    address_space_read(s->as, addr, MEMTXATTRS_UNSPECIFIED, buf, len);
}

static void sunhme_dma_write(SunHMEState *s, hwaddr addr, const void *buf,
                             size_t len)
{
    address_space_write(s->as, addr, MEMTXATTRS_UNSPECIFIED, buf, len);
}

/* descriptor words are little endian on PCI and big endian on SBus */
static uint32_t sunhme_ld(SunHMEState *s, hwaddr addr)
{
    uint32_t v = 0;

    sunhme_dma_read(s, addr, &v, 4);
    return s->big_endian ? be32_to_cpu(v) : le32_to_cpu(v);
}

static void sunhme_st(SunHMEState *s, hwaddr addr, uint32_t val)
{
    uint32_t v = s->big_endian ? cpu_to_be32(val) : cpu_to_le32(val);

    sunhme_dma_write(s, addr, &v, 4);
}

static void sunhme_update_irq(SunHMEState *s);

/*
 * The guest resets the transmitter and the receiver (Linux when it takes
 * the interface down and frees its interrupt, and before it sets the rings
 * up). The reset engine's interrupt status goes, and the receiver puts no
 * more frames into the ring until the guest enables its DMA again: a frame
 * that arrived after the reset went into the ring the guest had released
 * and raised an interrupt nobody handled.
 */
static void sunhme_reset_tx(SunHMEState *s)
{
    s->sebregs[HME_SEBI_STAT >> 2] &= ~(HME_SEB_STAT_SENTFRAME |
                                        HME_SEB_STAT_HOSTTOTX |
                                        HME_SEB_STAT_TXALL);
    sunhme_update_irq(s);

    /* Indicate TX reset complete */
    s->sebregs[HME_SEBI_RESET] &= ~HME_SEB_RESET_ETX;
}

static void sunhme_reset_rx(SunHMEState *s)
{
    s->erxregs[HME_ERXI_CFG >> 2] &= ~HME_ERX_CFG_DMAENABLE;
    s->sebregs[HME_SEBI_STAT >> 2] &= ~(HME_SEB_STAT_GOTFRAME |
                                        HME_SEB_STAT_RXTOHOST |
                                        HME_SEB_STAT_NORXD);
    sunhme_update_irq(s);

    /* Indicate RX reset complete */
    s->sebregs[HME_SEBI_RESET] &= ~HME_SEB_RESET_ERX;
}

/*
 * The MIF signals an interrupt while its status register has a bit that
 * its interrupt mask doesn't mask; the global status register shows that
 * as MIFIRQ, until the guest reads the MIF status (which clears it).
 */
static bool sunhme_mif_irq(SunHMEState *s)
{
    uint32_t mifmask = ~(s->mifregs[HME_MIFI_IMASK >> 2]) & 0xffff;

    return s->mifregs[HME_MIFI_STAT >> 2] & mifmask;
}

static void sunhme_update_irq(SunHMEState *s)
{
    int level;

    /* MIF interrupt mask (16-bit) */
    uint32_t mifmask = ~(s->mifregs[HME_MIFI_IMASK >> 2]) & 0xffff;
    uint32_t mif = s->mifregs[HME_MIFI_STAT >> 2] & mifmask;

    /* Main SEB interrupt mask (include MIF status from above) */
    uint32_t sebmask = ~(s->sebregs[HME_SEBI_IMASK >> 2]) &
                       ~HME_SEB_STAT_MIFIRQ;
    uint32_t seb = s->sebregs[HME_SEBI_STAT >> 2] & sebmask;
    if (mif) {
        seb |= HME_SEB_STAT_MIFIRQ;
    }

    level = (seb ? 1 : 0);
    trace_sunhme_update_irq(mifmask, mif, sebmask, seb, level);

    s->set_irq(s->irq_opaque, level);
}

static void sunhme_seb_write(void *opaque, hwaddr addr,
                          uint64_t val, unsigned size)
{
    SunHMEState *s = opaque;

    trace_sunhme_seb_write(addr, val);

    /* Handly buggy Linux drivers before 4.13 which have
       the wrong offsets for HME_SEBI_STAT and HME_SEBI_IMASK */
    switch (addr) {
    case HME_SEBI_STAT_LINUXBUG:
        addr = HME_SEBI_STAT;
        break;
    case HME_SEBI_IMASK_LINUXBUG:
        addr = HME_SEBI_IMASK;
        break;
    default:
        break;
    }

    switch (addr) {
    case HME_SEBI_RESET:
        if (val & HME_SEB_RESET_ETX) {
            sunhme_reset_tx(s);
        }
        if (val & HME_SEB_RESET_ERX) {
            sunhme_reset_rx(s);
        }
        val = s->sebregs[HME_SEBI_RESET >> 2];
        break;
    }

    s->sebregs[addr >> 2] = val;
}

static uint64_t sunhme_seb_read(void *opaque, hwaddr addr,
                             unsigned size)
{
    SunHMEState *s = opaque;
    uint64_t val;

    /* Handly buggy Linux drivers before 4.13 which have
       the wrong offsets for HME_SEBI_STAT and HME_SEBI_IMASK */
    switch (addr) {
    case HME_SEBI_STAT_LINUXBUG:
        addr = HME_SEBI_STAT;
        break;
    case HME_SEBI_IMASK_LINUXBUG:
        addr = HME_SEBI_IMASK;
        break;
    default:
        break;
    }

    val = s->sebregs[addr >> 2];

    switch (addr) {
    case HME_SEBI_STAT:
        /*
         * MIFIRQ comes from the MIF's status and mask, it isn't kept in
         * the register: without it here the guest found no cause for the
         * interrupt a link change raised, never read the MIF status that
         * would clear it, and the line stayed up.
         */
        if (sunhme_mif_irq(s)) {
            val |= HME_SEB_STAT_MIFIRQ;
        }
        /* Autoclear status (except MIF) */
        s->sebregs[HME_SEBI_STAT >> 2] &= HME_SEB_STAT_MIFIRQ;
        sunhme_update_irq(s);
        break;
    }

    trace_sunhme_seb_read(addr, val);

    return val;
}

static const MemoryRegionOps sunhme_seb_ops = {
    .read = sunhme_seb_read,
    .write = sunhme_seb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void sunhme_transmit(SunHMEState *s);

static void sunhme_etx_write(void *opaque, hwaddr addr,
                          uint64_t val, unsigned size)
{
    SunHMEState *s = opaque;

    trace_sunhme_etx_write(addr, val);

    switch (addr) {
    case HME_ETXI_PENDING:
        if (val) {
            sunhme_transmit(s);
        }
        break;
    }

    s->etxregs[addr >> 2] = val;
}

static uint64_t sunhme_etx_read(void *opaque, hwaddr addr,
                             unsigned size)
{
    SunHMEState *s = opaque;
    uint64_t val;

    val = s->etxregs[addr >> 2];

    trace_sunhme_etx_read(addr, val);

    return val;
}

static const MemoryRegionOps sunhme_etx_ops = {
    .read = sunhme_etx_read,
    .write = sunhme_etx_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void sunhme_erx_write(void *opaque, hwaddr addr,
                          uint64_t val, unsigned size)
{
    SunHMEState *s = opaque;

    trace_sunhme_erx_write(addr, val);

    s->erxregs[addr >> 2] = val;
}

static uint64_t sunhme_erx_read(void *opaque, hwaddr addr,
                             unsigned size)
{
    SunHMEState *s = opaque;
    uint64_t val;

    val = s->erxregs[addr >> 2];

    trace_sunhme_erx_read(addr, val);

    return val;
}

static const MemoryRegionOps sunhme_erx_ops = {
    .read = sunhme_erx_read,
    .write = sunhme_erx_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void sunhme_mac_write(void *opaque, hwaddr addr,
                          uint64_t val, unsigned size)
{
    SunHMEState *s = opaque;
    uint64_t oldval = s->macregs[addr >> 2];

    trace_sunhme_mac_write(addr, val);

    s->macregs[addr >> 2] = val;

    switch (addr) {
    case HME_MACI_RXCFG:
        if (!(oldval & HME_MAC_RXCFG_ENABLE) &&
             (val & HME_MAC_RXCFG_ENABLE)) {
            qemu_flush_queued_packets(qemu_get_queue(s->nic));
        }
        break;
    }
}

static uint64_t sunhme_mac_read(void *opaque, hwaddr addr,
                             unsigned size)
{
    SunHMEState *s = opaque;
    uint64_t val;

    val = s->macregs[addr >> 2];

    trace_sunhme_mac_read(addr, val);

    return val;
}

static const MemoryRegionOps sunhme_mac_ops = {
    .read = sunhme_mac_read,
    .write = sunhme_mac_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void sunhme_mii_write(SunHMEState *s, uint8_t reg, uint16_t data)
{
    trace_sunhme_mii_write(reg, data);

    switch (reg) {
    case MII_BMCR:
        if (data & MII_BMCR_RESET) {
            /* Autoclear reset bit, enable auto negotiation */
            data &= ~MII_BMCR_RESET;
            data |= MII_BMCR_AUTOEN;
        }
        if (data & MII_BMCR_ANRESTART) {
            /* Autoclear auto negotiation restart */
            data &= ~MII_BMCR_ANRESTART;

            /* Indicate negotiation complete */
            s->miiregs[MII_BMSR] |= MII_BMSR_AN_COMP;

            if (!qemu_get_queue(s->nic)->link_down) {
                s->miiregs[MII_ANLPAR] |= MII_ANLPAR_TXFD;
                s->miiregs[MII_BMSR] |= MII_BMSR_LINK_ST;
            }
        }
        break;
    }

    s->miiregs[reg] = data;
}

static uint16_t sunhme_mii_read(SunHMEState *s, uint8_t reg)
{
    uint16_t data = s->miiregs[reg];

    trace_sunhme_mii_read(reg, data);

    return data;
}

/*
 * MIF bit-bang mode, which Sun's OpenBoot and the Solaris hme driver use:
 * the driver clocks MDC (BBCLK), drives MDIO (BBDATA) while BBOENAB is set,
 * and reads the internal transceiver's MDIO in MDI0. A frame is a preamble
 * of ones, start 01, the opcode (10 read, 01 write), the PHY and the
 * register address, two turnaround bits and 16 data bits. Drivers read the
 * line while the clock is low, before the next rising edge. In a read, the
 * PHY drives the second turnaround bit (0) and the data, each after a
 * rising edge, and holds the last data bit until the next one.
 */
static void sunhme_bb_line(SunHMEState *s)
{
    uint32_t *cfg = &s->mifregs[HME_MIFI_CFG >> 2];
    int pos = s->bb_read_pos;
    bool level = true;

    if (pos == 1) {
        level = false;
    } else if (pos >= 2 && pos <= 17) {
        level = s->bb_read_data & (0x8000 >> (pos - 2));
    }
    /* only the internal PHY exists: the external line reads as absent */
    *cfg &= ~(HME_MIF_CFG_MDI0 | HME_MIF_CFG_MDI1);
    if (level) {
        *cfg |= HME_MIF_CFG_MDI0;
    }
}

static void sunhme_bb_clock(SunHMEState *s)
{
    bool oe = s->mifregs[HME_MIFI_BBOENAB >> 2] & 1;
    int bit = s->mifregs[HME_MIFI_BBDATA >> 2] & 1;
    bool ours = !(s->mifregs[HME_MIFI_CFG >> 2] & HME_MIF_CFG_PSELECT);
    uint8_t op, phy, reg;

    if (s->bb_read_pos >= 0) {
        if (++s->bb_read_pos > 17) {
            s->bb_read_pos = -1;
        }
    } else if (oe && !s->bb_count) {
        if (bit) {
            s->bb_ones = MIN(s->bb_ones + 1, 32);
        } else if (s->bb_ones) {
            s->bb_bits = 0;
            s->bb_count = 1;
        }
    } else if (oe) {
        s->bb_bits = (s->bb_bits << 1) | bit;
        s->bb_count++;
        if (s->bb_count == 2 && !bit) {
            /* not a start: 00 */
            s->bb_count = 0;
            s->bb_ones = 0;
        } else if (s->bb_count == 14) {
            op = (s->bb_bits >> 10) & 3;
            phy = (s->bb_bits >> 5) & 0x1f;
            reg = s->bb_bits & 0x1f;
            trace_sunhme_bb_frame(op, phy, reg);
            if (op != MII_COMMAND_WRITE) {
                if (op == MII_COMMAND_READ && ours &&
                    phy == HME_PHYAD_INTERNAL) {
                    s->bb_read_data = sunhme_mii_read(s, reg);
                    s->bb_read_pos = 0;
                }
                s->bb_count = 0;
                s->bb_ones = 0;
            }
        } else if (s->bb_count == 32) {
            phy = (s->bb_bits >> 23) & 0x1f;
            reg = (s->bb_bits >> 18) & 0x1f;
            if (ours && phy == HME_PHYAD_INTERNAL) {
                sunhme_mii_write(s, reg, s->bb_bits & 0xffff);
            }
            s->bb_count = 0;
            s->bb_ones = 0;
        }
    }
    sunhme_bb_line(s);
}

static void sunhme_mif_write(void *opaque, hwaddr addr,
                          uint64_t val, unsigned size)
{
    SunHMEState *s = opaque;
    uint8_t cmd, reg;
    uint16_t data;

    trace_sunhme_mif_write(addr, val);

    switch (addr) {
    case HME_MIFI_BBCLK:
        if ((val & 1) && !(s->mifregs[HME_MIFI_BBCLK >> 2] & 1)) {
            s->mifregs[addr >> 2] = val;
            sunhme_bb_clock(s);
            return;
        }
        break;
    case HME_MIFI_CFG:
        /* Mask the read-only bits */
        val &= ~(HME_MIF_CFG_MDI0 | HME_MIF_CFG_MDI1);
        val |= s->mifregs[HME_MIFI_CFG >> 2] &
               (HME_MIF_CFG_MDI0 | HME_MIF_CFG_MDI1);
        break;
    case HME_MIFI_FO:
        /* Detect start of MII command */
        if ((val & HME_MIF_FO_ST) >> HME_MIF_FO_ST_SHIFT
                != MII_COMMAND_START) {
            val |= HME_MIF_FO_TALSB;
            break;
        }

        /* Internal phy only */
        if ((val & HME_MIF_FO_PHYAD) >> HME_MIF_FO_PHYAD_SHIFT
                != HME_PHYAD_INTERNAL) {
            val |= HME_MIF_FO_TALSB;
            break;
        }

        cmd = (val & HME_MIF_FO_OPC) >> HME_MIF_FO_OPC_SHIFT;
        reg = (val & HME_MIF_FO_REGAD) >> HME_MIF_FO_REGAD_SHIFT;
        data = (val & HME_MIF_FO_DATA);

        switch (cmd) {
        case MII_COMMAND_WRITE:
            sunhme_mii_write(s, reg, data);
            break;

        case MII_COMMAND_READ:
            val &= ~HME_MIF_FO_DATA;
            val |= sunhme_mii_read(s, reg);
            break;
        }

        val |= HME_MIF_FO_TALSB;
        break;
    }

    s->mifregs[addr >> 2] = val;
}

static uint64_t sunhme_mif_read(void *opaque, hwaddr addr,
                             unsigned size)
{
    SunHMEState *s = opaque;
    uint64_t val;
    uint32_t cfg;
    uint8_t reg;

    val = s->mifregs[addr >> 2];

    switch (addr) {
    case HME_MIFI_STAT:
        /*
         * While the MIF polls a PHY register, the upper half holds the
         * register's last value. Solaris 7's hme reads the link state
         * there; with 0 it took the link for down and reset the PHY
         * ("Using Internal Transceiver", "Link Up") every few seconds.
         */
        cfg = s->mifregs[HME_MIFI_CFG >> 2];
        if ((cfg & HME_MIF_CFG_POLL) &&
            ((cfg & HME_MIF_CFG_PADDR) >> HME_MIF_CFG_PADDR_SHIFT) ==
            HME_PHYAD_INTERNAL) {
            reg = (cfg & HME_MIF_CFG_PRADDR) >> HME_MIF_CFG_PRADDR_SHIFT;
            val = (val & 0xffff) | ((uint32_t)s->miiregs[reg] << 16);
        }
        /* Autoclear MIF interrupt status */
        s->mifregs[HME_MIFI_STAT >> 2] = 0;
        sunhme_update_irq(s);
        break;
    }

    trace_sunhme_mif_read(addr, val);

    return val;
}

static const MemoryRegionOps sunhme_mif_ops = {
    .read = sunhme_mif_read,
    .write = sunhme_mif_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static bool sunhme_can_receive(NetClientState *nc);
static ssize_t sunhme_receive(NetClientState *nc, const uint8_t *buf,
                              size_t size);

/*
 * The MAC says it sent the frame (SENTFRAME). In loopback, at the XIF or in
 * the PHY, the frame comes back in, and does not go out: Sun's OpenBoot
 * tests the NIC so before it boots from the network.
 */
static void sunhme_transmit_frame(SunHMEState *s, uint8_t *buf, int size)
{
    NetClientState *nc = qemu_get_queue(s->nic);

    s->sebregs[HME_SEBI_STAT >> 2] |= HME_SEB_STAT_SENTFRAME;
    if ((s->macregs[HME_MACI_XIFCFG >> 2] &
         (HME_MAC_XIFCFG_XLBACK | HME_MAC_XIFCFG_MLBACK)) ||
        (s->miiregs[MII_BMCR] & MII_BMCR_LOOPBACK)) {
        if (sunhme_can_receive(nc)) {
            sunhme_receive(nc, buf, size);
        }
        return;
    }
    qemu_send_packet(nc, buf, size);
}

static inline int sunhme_get_tx_ring_count(SunHMEState *s)
{
    return (s->etxregs[HME_ETXI_RSIZE >> 2] + 1) << 4;
}

static inline int sunhme_get_tx_ring_nr(SunHMEState *s)
{
    return s->etxregs[HME_ETXI_RING >> 2] & HME_ETXI_RING_OFFSET;
}

static inline void sunhme_set_tx_ring_nr(SunHMEState *s, int i)
{
    uint32_t ring = s->etxregs[HME_ETXI_RING >> 2] & ~HME_ETXI_RING_OFFSET;
    ring |= i & HME_ETXI_RING_OFFSET;

    s->etxregs[HME_ETXI_RING >> 2] = ring;
}

static void sunhme_transmit(SunHMEState *s)
{
    hwaddr tb, addr;
    uint32_t intstatus, status, buffer, sum = 0;
    int cr, nr, len, xmit_pos, csum_offset = 0, csum_stuff_offset = 0;
    uint16_t csum = 0;
    uint8_t xmit_buffer[HME_FIFO_SIZE];

    tb = s->etxregs[HME_ETXI_RING >> 2] & HME_ETXI_RING_ADDR;
    nr = sunhme_get_tx_ring_count(s);
    cr = sunhme_get_tx_ring_nr(s);

    status = sunhme_ld(s, tb + cr * HME_DESC_SIZE);
    buffer = sunhme_ld(s, tb + cr * HME_DESC_SIZE + 4);

    xmit_pos = 0;
    while (status & HME_XD_OWN) {
        trace_sunhme_tx_desc(buffer, status, cr, nr);

        /* Copy data into transmit buffer */
        addr = buffer;
        len = status & HME_XD_TXLENMSK;

        if (xmit_pos + len > HME_FIFO_SIZE) {
            len = HME_FIFO_SIZE - xmit_pos;
        }

        sunhme_dma_read(s, addr, &xmit_buffer[xmit_pos], len);
        xmit_pos += len;

        /* Detect start of packet for TX checksum */
        if (status & HME_XD_SOP) {
            sum = 0;
            csum_offset = (status & HME_XD_TXCSSTART) >> HME_XD_TXCSSTARTSHIFT;
            csum_stuff_offset = (status & HME_XD_TXCSSTUFF) >>
                                HME_XD_TXCSSTUFFSHIFT;
        }

        if (status & HME_XD_TXCKSUM) {
            /* Only start calculation from csum_offset */
            if (xmit_pos - len <= csum_offset && xmit_pos > csum_offset) {
                sum += net_checksum_add(xmit_pos - csum_offset,
                                        xmit_buffer + csum_offset);
                trace_sunhme_tx_xsum_add(csum_offset, xmit_pos - csum_offset);
            } else {
                sum += net_checksum_add(len, xmit_buffer + xmit_pos - len);
                trace_sunhme_tx_xsum_add(xmit_pos - len, len);
            }
        }

        /* Detect end of packet for TX checksum */
        if (status & HME_XD_EOP) {
            /* Stuff the checksum if required */
            if (status & HME_XD_TXCKSUM) {
                csum = net_checksum_finish(sum);
                stw_be_p(xmit_buffer + csum_stuff_offset, csum);
                trace_sunhme_tx_xsum_stuff(csum, csum_stuff_offset);
            }

            if (s->macregs[HME_MACI_TXCFG >> 2] & HME_MAC_TXCFG_ENABLE) {
                sunhme_transmit_frame(s, xmit_buffer, xmit_pos);
                trace_sunhme_tx_done(xmit_pos);
            }
        }

        /* Update status */
        status &= ~HME_XD_OWN;
        sunhme_st(s, tb + cr * HME_DESC_SIZE, status);

        /* Move onto next descriptor */
        cr++;
        if (cr >= nr) {
            cr = 0;
        }
        sunhme_set_tx_ring_nr(s, cr);

        status = sunhme_ld(s, tb + cr * HME_DESC_SIZE);
        buffer = sunhme_ld(s, tb + cr * HME_DESC_SIZE + 4);

        /* Indicate TX complete */
        intstatus = s->sebregs[HME_SEBI_STAT >> 2];
        intstatus |= HME_SEB_STAT_HOSTTOTX;
        s->sebregs[HME_SEBI_STAT >> 2] = intstatus;

        /* Autoclear TX pending */
        s->etxregs[HME_ETXI_PENDING >> 2] = 0;

        sunhme_update_irq(s);
    }

    /* TX FIFO now clear */
    intstatus = s->sebregs[HME_SEBI_STAT >> 2];
    intstatus |= HME_SEB_STAT_TXALL;
    s->sebregs[HME_SEBI_STAT >> 2] = intstatus;
    sunhme_update_irq(s);
}

static bool sunhme_can_receive(NetClientState *nc)
{
    SunHMEState *s = qemu_get_nic_opaque(nc);

    return !!(s->macregs[HME_MACI_RXCFG >> 2] & HME_MAC_RXCFG_ENABLE);
}

static void sunhme_link_status_changed(NetClientState *nc)
{
    SunHMEState *s = qemu_get_nic_opaque(nc);

    if (nc->link_down) {
        s->miiregs[MII_ANLPAR] &= ~MII_ANLPAR_TXFD;
        s->miiregs[MII_BMSR] &= ~MII_BMSR_LINK_ST;
    } else {
        s->miiregs[MII_ANLPAR] |= MII_ANLPAR_TXFD;
        s->miiregs[MII_BMSR] |= MII_BMSR_LINK_ST;
    }

    /* Exact bits unknown */
    s->mifregs[HME_MIFI_STAT >> 2] = 0xffff;
    sunhme_update_irq(s);
}

static inline int sunhme_get_rx_ring_count(SunHMEState *s)
{
    uint32_t rings = (s->erxregs[HME_ERXI_CFG >> 2] & HME_ERX_CFG_RINGSIZE)
                      >> HME_ERX_CFG_RINGSIZE_SHIFT;

    switch (rings) {
    case 0:
        return 32;
    case 1:
        return 64;
    case 2:
        return 128;
    case 3:
        return 256;
    }

    return 0;
}

static inline int sunhme_get_rx_ring_nr(SunHMEState *s)
{
    return s->erxregs[HME_ERXI_RING >> 2] & HME_ERXI_RING_OFFSET;
}

static inline void sunhme_set_rx_ring_nr(SunHMEState *s, int i)
{
    uint32_t ring = s->erxregs[HME_ERXI_RING >> 2] & ~HME_ERXI_RING_OFFSET;
    ring |= i & HME_ERXI_RING_OFFSET;

    s->erxregs[HME_ERXI_RING >> 2] = ring;
}

static ssize_t sunhme_receive(NetClientState *nc, const uint8_t *buf,
                              size_t size)
{
    SunHMEState *s = qemu_get_nic_opaque(nc);
    hwaddr rb, addr;
    uint32_t intstatus, status, buffer, buffersize, sum;
    uint16_t csum;
    int nr, cr, len, rxoffset, csum_offset;

    trace_sunhme_rx_incoming(size);

    /* Do nothing if MAC RX disabled */
    if (!(s->macregs[HME_MACI_RXCFG >> 2] & HME_MAC_RXCFG_ENABLE)) {
        return 0;
    }

    /* Drop the frame while the receiver's DMA is off (after a reset) */
    if (!(s->erxregs[HME_ERXI_CFG >> 2] & HME_ERX_CFG_DMAENABLE)) {
        trace_sunhme_rx_filter_reject();
        return -1;
    }

    trace_sunhme_rx_filter_destmac(buf[0], buf[1], buf[2],
                                   buf[3], buf[4], buf[5]);

    /* Check destination MAC address */
    if (!(s->macregs[HME_MACI_RXCFG >> 2] & HME_MAC_RXCFG_PMISC)) {
        /* Try and match local MAC address */
        if (((s->macregs[HME_MACI_MACADDR0 >> 2] & 0xff00) >> 8) == buf[0] &&
             (s->macregs[HME_MACI_MACADDR0 >> 2] & 0xff) == buf[1] &&
            ((s->macregs[HME_MACI_MACADDR1 >> 2] & 0xff00) >> 8) == buf[2] &&
             (s->macregs[HME_MACI_MACADDR1 >> 2] & 0xff) == buf[3] &&
            ((s->macregs[HME_MACI_MACADDR2 >> 2] & 0xff00) >> 8) == buf[4] &&
             (s->macregs[HME_MACI_MACADDR2 >> 2] & 0xff) == buf[5]) {
            /* Matched local MAC address */
            trace_sunhme_rx_filter_local_match();
        } else if (buf[0] == 0xff && buf[1] == 0xff && buf[2] == 0xff &&
                   buf[3] == 0xff && buf[4] == 0xff && buf[5] == 0xff) {
            /* Matched broadcast address */
            trace_sunhme_rx_filter_bcast_match();
        } else if (s->macregs[HME_MACI_RXCFG >> 2] & HME_MAC_RXCFG_HENABLE) {
            /* Didn't match local address, check hash filter */
            int mcast_idx = net_crc32_le(buf, ETH_ALEN) >> 26;
            if (!(s->macregs[(HME_MACI_HASHTAB0 >> 2) - (mcast_idx >> 4)] &
                    (1 << (mcast_idx & 0xf)))) {
                /* Didn't match hash filter */
                trace_sunhme_rx_filter_hash_nomatch();
                trace_sunhme_rx_filter_reject();
                return -1;
            } else {
                trace_sunhme_rx_filter_hash_match();
            }
        } else {
            /* Not for us */
            trace_sunhme_rx_filter_reject();
            return -1;
        }
    } else {
        trace_sunhme_rx_filter_promisc_match();
    }

    trace_sunhme_rx_filter_accept();

    rb = s->erxregs[HME_ERXI_RING >> 2] & HME_ERXI_RING_ADDR;
    nr = sunhme_get_rx_ring_count(s);
    cr = sunhme_get_rx_ring_nr(s);

    status = sunhme_ld(s, rb + cr * HME_DESC_SIZE);
    buffer = sunhme_ld(s, rb + cr * HME_DESC_SIZE + 4);

    /* If we don't own the current descriptor then indicate overflow error */
    if (!(status & HME_XD_OWN)) {
        s->sebregs[HME_SEBI_STAT >> 2] |= HME_SEB_STAT_NORXD;
        sunhme_update_irq(s);
        trace_sunhme_rx_norxd();
        return -1;
    }

    rxoffset = (s->erxregs[HME_ERXI_CFG >> 2] & HME_ERX_CFG_BYTEOFFSET) >>
                HME_ERX_CFG_BYTEOFFSET_SHIFT;

    addr = buffer + rxoffset;
    buffersize = (status & HME_XD_RXLENMSK) >> HME_XD_RXLENSHIFT;

    /* Detect receive overflow */
    len = size;
    if (size > buffersize) {
        status |= HME_XD_OFL;
        len = buffersize;
    }

    sunhme_dma_write(s, addr, buf, len);

    trace_sunhme_rx_desc(buffer, rxoffset, status, len, cr, nr);

    /* Calculate the receive checksum */
    csum_offset = (s->erxregs[HME_ERXI_CFG >> 2] & HME_ERX_CFG_CSUMSTART) >>
                  HME_ERX_CFG_CSUMSHIFT << 1;
    sum = 0;
    sum += net_checksum_add(len - csum_offset, (uint8_t *)buf + csum_offset);
    csum = net_checksum_finish(sum);

    trace_sunhme_rx_xsum_calc(csum);

    /* Update status */
    status &= ~HME_XD_OWN;
    status &= ~HME_XD_RXLENMSK;
    status |= len << HME_XD_RXLENSHIFT;
    status &= ~HME_XD_RXCKSUM;
    status |= csum;

    sunhme_st(s, rb + cr * HME_DESC_SIZE, status);

    cr++;
    if (cr >= nr) {
        cr = 0;
    }

    sunhme_set_rx_ring_nr(s, cr);

    /* Indicate RX complete */
    intstatus = s->sebregs[HME_SEBI_STAT >> 2];
    intstatus |= HME_SEB_STAT_GOTFRAME | HME_SEB_STAT_RXTOHOST;
    s->sebregs[HME_SEBI_STAT >> 2] = intstatus;

    sunhme_update_irq(s);

    return len;
}

static NetClientInfo net_sunhme_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = sunhme_can_receive,
    .receive = sunhme_receive,
    .link_status_changed = sunhme_link_status_changed,
};

void sunhme_core_realize(SunHMEState *s, Object *owner, DeviceState *dev,
                         AddressSpace *as, bool big_endian,
                         void (*set_irq)(void *opaque, int level),
                         void *irq_opaque)
{
    static const struct {
        const char *name;
        const MemoryRegionOps *ops;
        hwaddr off;
        uint64_t size;
    } regs[] = {
        { "sunhme.seb", &sunhme_seb_ops, 0x0, HME_SEB_REG_SIZE },
        { "sunhme.etx", &sunhme_etx_ops, 0x2000, HME_ETX_REG_SIZE },
        { "sunhme.erx", &sunhme_erx_ops, 0x4000, HME_ERX_REG_SIZE },
        { "sunhme.mac", &sunhme_mac_ops, 0x6000, HME_MAC_REG_SIZE },
        { "sunhme.mif", &sunhme_mif_ops, 0x7000, HME_MIF_REG_SIZE },
    };
    MemoryRegion *mrs[] = { &s->sebreg, &s->etxreg, &s->erxreg, &s->macreg,
                            &s->mifreg };
    int i;

    s->as = as;
    s->big_endian = big_endian;
    s->set_irq = set_irq;
    s->irq_opaque = irq_opaque;

    memory_region_init(&s->hme, owner, "sunhme", HME_REG_SIZE);
    for (i = 0; i < ARRAY_SIZE(regs); i++) {
        s->ops[i] = *regs[i].ops;
        s->ops[i].endianness = big_endian ? DEVICE_BIG_ENDIAN
                                          : DEVICE_LITTLE_ENDIAN;
        memory_region_init_io(mrs[i], owner, &s->ops[i], s, regs[i].name,
                              regs[i].size);
        memory_region_add_subregion(&s->hme, regs[i].off, mrs[i]);
    }

    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&net_sunhme_info, &s->conf,
                          object_get_typename(owner), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

/*
 * The card's own address in the MAC address registers, where firmware
 * without another source for it reads it, as from the sungem's.
 */
void sunhme_core_load_macaddr(SunHMEState *s)
{
    const uint8_t *ma = s->conf.macaddr.a;

    s->macregs[HME_MACI_MACADDR0 >> 2] = (ma[0] << 8) | ma[1];
    s->macregs[HME_MACI_MACADDR1 >> 2] = (ma[2] << 8) | ma[3];
    s->macregs[HME_MACI_MACADDR2 >> 2] = (ma[4] << 8) | ma[5];
}

void sunhme_core_reset(SunHMEState *s)
{
    /* Configure internal transceiver */
    s->mifregs[HME_MIFI_CFG >> 2] |= HME_MIF_CFG_MDI0;
    s->bb_count = 0;
    s->bb_ones = 0;
    s->bb_read_pos = -1;

    /* Advertise auto, 100Mbps FD */
    s->miiregs[MII_ANAR] = MII_ANAR_TXFD;
    s->miiregs[MII_BMSR] = MII_BMSR_AUTONEG | MII_BMSR_100TX_FD |
                           MII_BMSR_AN_COMP;

    if (!qemu_get_queue(s->nic)->link_down) {
        s->miiregs[MII_ANLPAR] |= MII_ANLPAR_TXFD;
        s->miiregs[MII_BMSR] |= MII_BMSR_LINK_ST;
    }

    /* Set manufacturer */
    s->miiregs[MII_PHYID1] = DP83840_PHYID1;
    s->miiregs[MII_PHYID2] = DP83840_PHYID2;

    /* Configure default interrupt mask */
    s->mifregs[HME_MIFI_IMASK >> 2] = 0xffff;
    s->sebregs[HME_SEBI_IMASK >> 2] = 0xff7fffff;
}
