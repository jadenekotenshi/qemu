/*
 * Hitachi HD63450 DMA controller
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Four channels with a memory and a device address, a 16-bit count of
 * operands, and one block after another from a second set of registers
 * (continue) or from a list in memory (array and linked array chaining).
 *
 * The data path is the board's: it asks for the next operands, moves them
 * between its device and memory, and says how many they were.  That way a
 * disk sector goes in one piece.  Not modelled: transfers that the chip
 * starts by itself (auto-request), a memory address that counts down, and
 * the PCL pins.
 *
 * Reference: the HD63450 data sheet, and MAME (hd63450.cpp by Barry
 * Rodewald).
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/core/irq.h"
#include "hw/dma/hd63450.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "trace.h"

/* offsets in the 64 bytes of a channel */
enum {
    R_CSR = 0x00, R_CER, R_DCR = 0x04, R_OCR, R_SCR, R_CCR,
    R_MTC = 0x0a, R_MAR = 0x0c, R_DAR = 0x14, R_BTC = 0x1a, R_BAR = 0x1c,
    R_NIV = 0x25, R_EIV = 0x27, R_MFC = 0x29, R_CPR = 0x2d, R_DFC = 0x31,
    R_BFC = 0x39, R_GCR = 0x3f,
};

#define CSR_COC             0x80    /* channel operation complete */
#define CSR_BTC             0x40    /* block transfer complete */
#define CSR_NDT             0x20    /* normal device termination */
#define CSR_ERR             0x10
#define CSR_ACT             0x08
#define CSR_PCT             0x02
#define CSR_PCS             0x01
#define CSR_INTS            (CSR_COC | CSR_BTC | CSR_NDT | CSR_ERR | CSR_PCT)

#define CCR_STR             0x80
#define CCR_CNT             0x40
#define CCR_HLT             0x20
#define CCR_SAB             0x10
#define CCR_INT             0x08

#define OCR_TO_MEMORY       0x80
#define OCR_CHAIN           0x0c
#define   OCR_CHAIN_ARRAY   0x08
#define   OCR_CHAIN_LINK    0x0c
#define SCR_MAC             0x0c
#define   SCR_MAC_UP        0x04

#define CER_ABORT           0x11

static const uint8_t hd63450_operand[4] = { 1, 2, 4, 1 };

static bool hd63450_request(HD63450Channel *c)
{
    return (c->ccr & CCR_INT) && (c->csr & CSR_INTS);
}

static void hd63450_update(HD63450State *s)
{
    bool req = false;

    for (int i = 0; i < HD63450_CHANNELS; i++) {
        req |= hd63450_request(&s->ch[i]);
    }
    qemu_set_irq(s->irq, req);
}

int hd63450_iack(HD63450State *s)
{
    HD63450Channel *best = NULL;

    for (int i = 0; i < HD63450_CHANNELS; i++) {
        HD63450Channel *c = &s->ch[i];

        if (hd63450_request(c) &&
            (!best || (c->cpr & 3) < (best->cpr & 3))) {
            best = c;
        }
    }
    if (!best) {
        return -1;
    }
    return best->csr & CSR_ERR ? best->eiv : best->niv;
}

void hd63450_set_kick(HD63450State *s, HD63450KickFn fn, void *opaque)
{
    s->kick = fn;
    s->kick_opaque = opaque;
}

static uint32_t hd63450_fetch(HD63450Channel *c, int bytes)
{
    uint8_t buf[4] = { 0 };

    address_space_read(&address_space_memory, c->bar, MEMTXATTRS_UNSPECIFIED,
                       buf + 4 - bytes, bytes);
    c->bar += bytes;
    return ldl_be_p(buf);
}

/* Take the next block from the list in memory */
static void hd63450_chain(HD63450Channel *c)
{
    c->mar = hd63450_fetch(c, 4);
    c->mtc = hd63450_fetch(c, 2);
    if ((c->ocr & OCR_CHAIN) == OCR_CHAIN_LINK) {
        c->bar = hd63450_fetch(c, 4);
    } else if (c->btc) {
        c->btc--;
    }
}

static void hd63450_start(HD63450State *s, int channel)
{
    HD63450Channel *c = &s->ch[channel];

    c->csr &= ~(CSR_COC | CSR_BTC | CSR_NDT | CSR_ERR);
    c->csr |= CSR_ACT;
    if (c->ocr & 0x08) {
        hd63450_chain(c);
    }
    trace_hd63450_start(channel, c->ocr, c->mar, c->mtc);
    if ((c->scr & SCR_MAC) != SCR_MAC_UP) {
        qemu_log_mask(LOG_UNIMP, "hd63450: sequence control 0x%02x\n",
                      c->scr);
    }
    if (s->kick) {
        s->kick(s->kick_opaque, channel);
    }
}

uint32_t hd63450_next(HD63450State *s, int channel, uint32_t *mar,
                      bool *to_memory)
{
    HD63450Channel *c = &s->ch[channel];

    *mar = c->mar;
    *to_memory = c->ocr & OCR_TO_MEMORY;
    if (!(c->csr & CSR_ACT) || (c->ccr & CCR_HLT)) {
        return 0;
    }
    return c->mtc ? c->mtc : 0x10000;
}

void hd63450_done(HD63450State *s, int channel, uint32_t count)
{
    HD63450Channel *c = &s->ch[channel];

    if (!count) {
        return;
    }
    c->mar += count * hd63450_operand[(c->ocr >> 4) & 3];
    c->mtc -= count;
    if (c->mtc) {
        return;
    }

    /* the end of the block: is there another one? */
    if ((c->ocr & OCR_CHAIN) == OCR_CHAIN_ARRAY && c->btc) {
        hd63450_chain(c);
        return;
    }
    if ((c->ocr & OCR_CHAIN) == OCR_CHAIN_LINK && c->bar) {
        hd63450_chain(c);
        return;
    }
    if (c->ccr & CCR_CNT) {
        c->mar = c->bar;
        c->mtc = c->btc;
        c->csr |= CSR_BTC;
        c->ccr &= ~CCR_CNT;
        hd63450_update(s);
        return;
    }
    trace_hd63450_complete(channel);
    c->csr |= CSR_COC | CSR_BTC | CSR_NDT;
    c->csr &= ~CSR_ACT;
    c->ccr &= ~(CCR_STR | CCR_CNT);
    hd63450_update(s);
}

static void hd63450_control(HD63450State *s, int channel, uint8_t val)
{
    HD63450Channel *c = &s->ch[channel];
    bool resumed = (c->ccr & CCR_HLT) && !(val & CCR_HLT);

    c->ccr = val & ~CCR_SAB;
    if (val & CCR_SAB) {
        if (c->csr & CSR_ACT) {
            c->csr = (c->csr & ~CSR_ACT) | CSR_COC | CSR_ERR;
            c->cer = CER_ABORT;
        }
        c->ccr &= ~(CCR_STR | CCR_CNT);
    } else if ((val & CCR_STR) && !(c->csr & CSR_ACT)) {
        hd63450_start(s, channel);
    } else if (resumed && s->kick) {
        s->kick(s->kick_opaque, channel);
    }
}

static uint32_t *hd63450_address(HD63450Channel *c, int reg)
{
    switch (reg & ~3) {
    case R_MAR:
        return &c->mar;
    case R_DAR:
        return &c->dar;
    case R_BAR:
        return &c->bar;
    default:
        return NULL;
    }
}

static uint8_t *hd63450_byte(HD63450State *s, HD63450Channel *c, int reg)
{
    switch (reg) {
    case R_CSR:
        return &c->csr;
    case R_CER:
        return &c->cer;
    case R_DCR:
        return &c->dcr;
    case R_OCR:
        return &c->ocr;
    case R_SCR:
        return &c->scr;
    case R_CCR:
        return &c->ccr;
    case R_NIV:
        return &c->niv;
    case R_EIV:
        return &c->eiv;
    case R_MFC:
        return &c->mfc;
    case R_CPR:
        return &c->cpr;
    case R_DFC:
        return &c->dfc;
    case R_BFC:
        return &c->bfc;
    case R_GCR:
        return &s->gcr;
    default:
        return NULL;
    }
}

static uint64_t hd63450_read(void *opaque, hwaddr addr, unsigned size)
{
    HD63450State *s = opaque;
    HD63450Channel *c = &s->ch[addr >> 6];
    int reg = addr & 0x3f;
    uint32_t *a = hd63450_address(c, reg);
    uint8_t *b = hd63450_byte(s, c, reg);
    uint8_t val = 0xff;

    if (a) {
        val = *a >> (24 - 8 * (reg & 3));
    } else if (b) {
        val = *b;
    } else if (reg == R_MTC || reg == R_MTC + 1) {
        val = c->mtc >> (reg & 1 ? 0 : 8);
    } else if (reg == R_BTC || reg == R_BTC + 1) {
        val = c->btc >> (reg & 1 ? 0 : 8);
    }
    trace_hd63450_read((int)(addr >> 6), reg, val);
    return val;
}

static void hd63450_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    HD63450State *s = opaque;
    HD63450Channel *c = &s->ch[addr >> 6];
    int reg = addr & 0x3f;
    uint32_t *a = hd63450_address(c, reg);
    uint8_t *b = hd63450_byte(s, c, reg);

    trace_hd63450_write((int)(addr >> 6), reg, val);
    if (a) {
        *a = deposit32(*a, 24 - 8 * (reg & 3), 8, val);
    } else if (reg == R_MTC || reg == R_MTC + 1) {
        c->mtc = deposit32(c->mtc, reg & 1 ? 0 : 8, 8, val);
    } else if (reg == R_BTC || reg == R_BTC + 1) {
        c->btc = deposit32(c->btc, reg & 1 ? 0 : 8, 8, val);
    } else if (reg == R_CSR) {
        /* ones clear the bits, but not ACT and PCS */
        c->csr &= ~(val & ~(CSR_ACT | CSR_PCS));
        if (val & CSR_ERR) {
            c->cer = 0;
        }
    } else if (reg == R_CCR) {
        hd63450_control(s, addr >> 6, val);
    } else if (b && reg != R_CER) {
        *b = val;
    }
    hd63450_update(s);
}

static const MemoryRegionOps hd63450_ops = {
    .read = hd63450_read,
    .write = hd63450_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void hd63450_reset_hold(Object *obj, ResetType type)
{
    HD63450State *s = HD63450(obj);

    for (int i = 0; i < HD63450_CHANNELS; i++) {
        s->ch[i] = (HD63450Channel) { .niv = 0x0f, .eiv = 0x0f };
    }
    s->gcr = 0;
    hd63450_update(s);
}

static void hd63450_init(Object *obj)
{
    HD63450State *s = HD63450(obj);

    memory_region_init_io(&s->mmio, obj, &hd63450_ops, s, TYPE_HD63450,
                          0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription vmstate_hd63450_channel = {
    .name = "hd63450-channel",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(csr, HD63450Channel),
        VMSTATE_UINT8(cer, HD63450Channel),
        VMSTATE_UINT8(dcr, HD63450Channel),
        VMSTATE_UINT8(ocr, HD63450Channel),
        VMSTATE_UINT8(scr, HD63450Channel),
        VMSTATE_UINT8(ccr, HD63450Channel),
        VMSTATE_UINT8(niv, HD63450Channel),
        VMSTATE_UINT8(eiv, HD63450Channel),
        VMSTATE_UINT8(mfc, HD63450Channel),
        VMSTATE_UINT8(cpr, HD63450Channel),
        VMSTATE_UINT8(dfc, HD63450Channel),
        VMSTATE_UINT8(bfc, HD63450Channel),
        VMSTATE_UINT16(mtc, HD63450Channel),
        VMSTATE_UINT16(btc, HD63450Channel),
        VMSTATE_UINT32(mar, HD63450Channel),
        VMSTATE_UINT32(dar, HD63450Channel),
        VMSTATE_UINT32(bar, HD63450Channel),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_hd63450 = {
    .name = TYPE_HD63450,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, HD63450State, HD63450_CHANNELS, 1,
                             vmstate_hd63450_channel, HD63450Channel),
        VMSTATE_UINT8(gcr, HD63450State),
        VMSTATE_END_OF_LIST()
    },
};

static void hd63450_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    dc->vmsd = &vmstate_hd63450;
    dc->desc = "Hitachi HD63450 DMA controller";
    dc->user_creatable = false;
    rc->phases.hold = hd63450_reset_hold;
}

static const TypeInfo hd63450_types[] = {
    {
        .name = TYPE_HD63450,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(HD63450State),
        .instance_init = hd63450_init,
        .class_init = hd63450_class_init,
    },
};

DEFINE_TYPES(hd63450_types)
