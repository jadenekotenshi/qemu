/*
 * nec_v50.c - NEC V50 on-chip peripherals around the V30 core.
 *
 * Register layout and wiring follow MAME's v5x.cpp (BSD-3-Clause, Patrick
 * Mackinlay and others):
 *
 *   - peripherals decode when OPSEL enables them, OPHA != 0xFF and the high
 *     byte of the port equals OPHA
 *   - DMAU: 16 byte-wide registers at DULA & 0xF0
 *   - ICU, TCU, SCU: registers on every other byte, starting at xULA
 *   - TCU clock = 20 MHz input / (4 << TCKS[1:0]); the core runs at 10 MHz
 *   - TCU OUT0 -> ICU IR0; OUT1 -> SCU baud clock, and IR2 if OPCN bit 3
 *   - SCU interrupt -> ICU IR1 if OPCN bit 2, otherwise INTP1 drives IR1
 *   - INTP2 -> IR2 unless OPCN bit 3; INTP3-7 -> IR3-7
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#include "qemu/osdep.h"

#include "nec_v50.h"

#define OPSEL_DS 0x01
#define OPSEL_IS 0x02
#define OPSEL_TS 0x04
#define OPSEL_SS 0x08

static void vlog(v50 *v, const char *fmt, ...) G_GNUC_PRINTF(2, 3);

static void vlog(v50 *v, const char *fmt, ...)
{
    char buf[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (v->board.log) {
        v->board.log(v->board.opaque, buf);
    } else {
        fprintf(stderr, "%s\n", buf);
    }
}

/* ---- ICU (8259A) ------------------------------------------------------- */

static int icu_pending(v50_icu *p)
{
    uint8_t req = p->irr & ~p->imr;
    int k;

    for (k = 0; k < 8; k++) {
        int i = (p->lowest + 1 + k) & 7;
        if (req & (1 << i)) {
            return i;
        }
        if ((p->isr & (1 << i)) && !p->special_mask) {
            return -1;
        }
    }
    return -1;
}

static void icu_update(v50 *v)
{
    v30_set_irq(&v->cpu, icu_pending(&v->icu) >= 0);
}

static void icu_line(v50 *v, int n, int level)
{
    v50_icu *p = &v->icu;
    uint8_t bit = 1 << n;

    if (level) {
        if (!(p->lines & bit) || p->level_mode) {
            p->irr |= bit;
        }
        p->lines |= bit;
    } else {
        p->lines &= ~bit;
        p->irr &= ~bit;
    }
    icu_update(v);
}

static void icu_ack_level(v50_icu *p, int i)
{
    if (!p->aeoi) {
        p->isr |= 1 << i;
    }
    if (!p->level_mode) {
        p->irr &= ~(1 << i);
    }
}

static int v50_irq_ack(void *opaque)
{
    v50 *v = opaque;
    v50_icu *p = &v->icu;
    int i = icu_pending(p);

    if (i < 0) {
        i = 7;                                  /* spurious */
    } else {
        icu_ack_level(p, i);
    }
    icu_update(v);
    return (p->icw2 & 0xf8) | i;
}

static uint8_t icu_read(v50 *v, int reg)
{
    v50_icu *p = &v->icu;

    if (reg == 1) {
        return p->imr;
    }
    if (p->poll) {
        int i = icu_pending(p);
        p->poll = 0;
        if (i < 0) {
            return 0;
        }
        icu_ack_level(p, i);
        icu_update(v);
        return 0x80 | i;
    }
    return p->read_isr ? p->isr : p->irr;
}

static void icu_eoi_highest(v50_icu *p, int rotate)
{
    int k;

    for (k = 0; k < 8; k++) {
        int i = (p->lowest + 1 + k) & 7;
        if (p->isr & (1 << i)) {
            p->isr &= ~(1 << i);
            if (rotate) {
                p->lowest = i;
            }
            return;
        }
    }
}

static void icu_write(v50 *v, int reg, uint8_t val)
{
    v50_icu *p = &v->icu;

    if (reg == 0) {
        if (val & 0x10) {                       /* ICW1 */
            p->init = 2;
            p->need_icw4 = val & 1;
            p->need_icw3 = !(val & 2);
            p->level_mode = (val & 8) != 0;
            p->imr = 0;
            p->isr = 0;
            p->irr = 0;
            p->read_isr = 0;
            p->aeoi = 0;
            p->special_mask = 0;
            p->lowest = 7;
        } else if (val & 0x08) {                /* OCW3 */
            if (val & 0x04) {
                p->poll = 1;
            }
            if (val & 0x02) {
                p->read_isr = val & 1;
            }
            if (val & 0x40) {
                p->special_mask = (val & 0x20) != 0;
            }
        } else {                                /* OCW2 */
            int lvl = val & 7;
            switch (val >> 5) {
            case 1:
                icu_eoi_highest(p, 0);
                break;
            case 3:
                p->isr &= ~(1 << lvl);
                break;
            case 5:
                icu_eoi_highest(p, 1);
                break;
            case 6:
                p->lowest = lvl;
                break;
            case 7:
                p->isr &= ~(1 << lvl);
                p->lowest = lvl;
                break;
            default:
                break;
            }
        }
    } else {
        switch (p->init) {
        case 2:
            p->icw2 = val;
            p->init = p->need_icw3 ? 3 : (p->need_icw4 ? 4 : 0);
            break;
        case 3:
            p->icw3 = val;
            p->init = p->need_icw4 ? 4 : 0;
            break;
        case 4:
            p->icw4 = val;
            p->aeoi = (val & 2) != 0;
            p->init = 0;
            break;
        default:
            p->imr = val;
            break;
        }
    }
    icu_update(v);
}

/* ---- TCU (8254 subset) ------------------------------------------------- */

static void tcu_out(v50 *v, int n, int level)
{
    v50_tcu_ctr *t = &v->tcu[n];

    if (t->out == level) {
        return;
    }
    t->out = level;
    switch (n) {
    case 0:
        icu_line(v, 0, level);
        break;
    case 1:
        v->tout1 = level;
        if (v->opcn & 0x08) {
            icu_line(v, 2, level);
        }
        break;
    case 2:
        v->tout2 = level;
        break;
    }
}

static uint32_t tcu_period(const v50_tcu_ctr *t)
{
    return t->reload ? t->reload : 0x10000;
}

static void tcu_clock(v50 *v, int n)
{
    v50_tcu_ctr *t = &v->tcu[n];

    if (!t->armed) {
        return;
    }
    if (t->load_pending) {
        t->load_pending = 0;
        t->null_count = 0;
        t->count = tcu_period(t);
        return;
    }
    switch (t->mode) {
    case 0:                     /* interrupt on terminal count */
    case 1:
        t->count = (t->count - 1) & 0xffff;
        if (t->count == 0) {
            tcu_out(v, n, 1);
        }
        break;
    case 2:                                     /* rate generator */
        t->count--;
        if (t->count == 1) {
            tcu_out(v, n, 0);
        } else if (t->count == 0) {
            tcu_out(v, n, 1);
            t->count = tcu_period(t);
        }
        break;
    case 3:                                     /* square wave */
        if (t->count <= 2) {
            tcu_out(v, n, !t->out);
            t->count = tcu_period(t);
        } else {
            t->count -= 2;
        }
        break;
    case 4:                                     /* software strobe */
    case 5:
        t->count = (t->count - 1) & 0xffff;
        if (t->count == 0) {
            tcu_out(v, n, 0);
        } else if (!t->out) {
            tcu_out(v, n, 1);
        }
        break;
    }
}

static void tcu_advance(v50 *v, int cycles)
{
    uint32_t div = (4u << (v->tcks & 3)) / 2;   /* CPU cycles per clock */
    int n;

    v->tcu_phase += cycles;
    while (v->tcu_phase >= div) {
        v->tcu_phase -= div;
        for (n = 0; n < 3; n++) {
            if (!(v->tcks & (4 << n))) {        /* external TCLK is not wired */
                tcu_clock(v, n);
            }
        }
    }
}

static uint16_t tcu_current(const v50_tcu_ctr *t)
{
    return t->count & 0xffff;
}

static uint8_t tcu_read(v50 *v, int reg)
{
    v50_tcu_ctr *t;
    uint16_t val;
    uint8_t r;

    if (reg == 3) {
        return 0xff;
    }
    t = &v->tcu[reg];
    if (t->status_latched) {
        t->status_latched = 0;
        return t->status;
    }
    val = t->latched ? t->latch : tcu_current(t);
    switch (t->rw) {
    case 1:
        r = val & 0xff;
        t->latched = 0;
        break;
    case 2:
        r = val >> 8;
        t->latched = 0;
        break;
    default:
        if (!t->read_hi) {
            r = val & 0xff;
            t->read_hi = 1;
        } else {
            r = val >> 8;
            t->read_hi = 0;
            t->latched = 0;
        }
        break;
    }
    return r;
}

static void tcu_latch(v50_tcu_ctr *t)
{
    if (!t->latched) {
        t->latched = 1;
        t->latch = tcu_current(t);
        t->read_hi = 0;
    }
}

static void tcu_write(v50 *v, int reg, uint8_t val)
{
    v50_tcu_ctr *t;
    int n;

    if (reg == 3) {
        n = val >> 6;
        if (n == 3) {                           /* read-back command */
            int i;
            for (i = 0; i < 3; i++) {
                if (!(val & (2 << i))) {
                    continue;
                }
                t = &v->tcu[i];
                if (!(val & 0x20)) {
                    tcu_latch(t);
                }
                if (!(val & 0x10) && !t->status_latched) {
                    t->status_latched = 1;
                    t->status = (t->out ? 0x80 : 0) |
                                (t->null_count ? 0x40 : 0) |
                                (t->rw << 4) | (t->mode << 1) | t->bcd;
                }
            }
            return;
        }
        t = &v->tcu[n];
        if (((val >> 4) & 3) == 0) {            /* counter latch command */
            tcu_latch(t);
            return;
        }
        t->rw = (val >> 4) & 3;
        t->mode = (val >> 1) & 7;
        if (t->mode > 5) {
            t->mode -= 4;
        }
        t->bcd = val & 1;
        t->write_hi = 0;
        t->read_hi = 0;
        t->latched = 0;
        t->armed = 0;
        t->load_pending = 0;
        t->null_count = 1;
        tcu_out(v, n, t->mode == 0 ? 0 : 1);
        return;
    }

    t = &v->tcu[reg];
    switch (t->rw) {
    case 1:
        t->reload = val;
        break;
    case 2:
        t->reload = val << 8;
        break;
    default:
        if (!t->write_hi) {
            t->lo_byte = val;
            t->write_hi = 1;
            if (t->mode == 0) {
                t->armed = 0;
            }
            return;
        }
        t->reload = t->lo_byte | (val << 8);
        t->write_hi = 0;
        break;
    }
    t->null_count = 1;
    switch (t->mode) {
    case 2:
    case 3:
        if (!t->armed) {
            t->armed = 1;
            t->load_pending = 1;
        }
        break;
    case 0:
        tcu_out(v, reg, 0);
        QEMU_FALLTHROUGH;
    default:
        t->armed = 1;
        t->load_pending = 1;
        break;
    }
}

/* ---- SCU (8251 subset) ------------------------------------------------- */

static void scu_update(v50 *v)
{
    v50_scu *s = &v->scu;
    int txrdy = (s->cmd & 0x01) != 0;
    int sint = (s->rx_full && !(s->simk & 1)) || (txrdy && !(s->simk & 2));

    s->sint = sint;
    if (v->opcn & 0x04) {
        icu_line(v, 1, sint);
    }
}

static uint8_t scu_read(v50 *v, int reg)
{
    v50_scu *s = &v->scu;
    uint8_t r = 0;

    switch (reg) {
    case 0:
        r = s->rx;
        s->rx_full = 0;
        scu_update(v);
        break;
    case 1:                     /* status: TxRDY, RxRDY, TxEMPTY */
        r = 0x01 | 0x04 | (s->rx_full ? 0x02 : 0);
        break;
    case 3:
        r = s->simk;
        break;
    }
    return r;
}

static void scu_write(v50 *v, int reg, uint8_t val)
{
    v50_scu *s = &v->scu;

    switch (reg) {
    case 0:
        if ((s->cmd & 0x01) && v->board.scu_tx) {
            v->board.scu_tx(v->board.opaque, val);
        }
        break;
    case 1:
        if (val & 0x40) {                       /* internal reset */
            s->cmd = 0;
        } else {
            s->cmd = val;
        }
        break;
    case 2:
        s->mode = val;
        break;
    case 3:
        s->simk = val;
        break;
    }
    scu_update(v);
}

void v50_scu_rx(v50 *v, uint8_t byte)
{
    v->scu.rx = byte;
    v->scu.rx_full = 1;
    scu_update(v);
}

/* ---- DMAU (uPD71071 registers; the board moves the data) --------------- */

static uint8_t dmau_read(v50 *v, int reg)
{
    v50_dmau *d = &v->dmau;
    v50_dmau_chan *ch = &d->ch[d->chan_sel];
    uint16_t cnt = d->base_only ? ch->base_count : ch->cur_count;
    uint32_t adr = d->base_only ? ch->base_addr : ch->cur_addr;

    switch (reg) {
    case 0x0:
        return d->init;
    case 0x1:
        return (d->base_only ? 0x10 : 0) | (1 << d->chan_sel);
    case 0x2:
        return cnt & 0xff;
    case 0x3:
        return cnt >> 8;
    case 0x4:
        return adr & 0xff;
    case 0x5:
        return (adr >> 8) & 0xff;
    case 0x6:
        return (adr >> 16) & 0xff;
    case 0x8:
        return d->devctl_lo;
    case 0x9:
        return d->devctl_hi;
    case 0xa:
        return ch->mode;
    case 0xb: {
        uint8_t st = d->status;

        d->status &= 0xf0;              /* reading clears terminal count */
        return st;
    }
    case 0xc:
        return d->temp_lo;
    case 0xd:
        return d->temp_hi;
    case 0xe:
        return d->request;
    case 0xf:
        return d->mask;
    }
    return 0xff;
}

static void dmau_write(v50 *v, int reg, uint8_t val)
{
    v50_dmau *d = &v->dmau;
    v50_dmau_chan *ch = &d->ch[d->chan_sel];

    switch (reg) {
    case 0x0:
        d->init = val;
        if (val & 1) {                          /* reset */
            memset(d->ch, 0, sizeof(d->ch));
            d->mask = 0x0f;
            d->status = 0;
            d->request = 0;
        }
        break;
    case 0x1:
        d->chan_sel = val & 3;
        d->base_only = (val & 4) != 0;
        break;
    case 0x2:
        ch->base_count = (ch->base_count & 0xff00) | val;
        if (!d->base_only) {
            ch->cur_count = (ch->cur_count & 0xff00) | val;
        }
        break;
    case 0x3:
        ch->base_count = (ch->base_count & 0x00ff) | (val << 8);
        if (!d->base_only) {
            ch->cur_count = (ch->cur_count & 0x00ff) | (val << 8);
        }
        break;
    case 0x4:
    case 0x5:
    case 0x6: {
        int sh = (reg - 4) * 8;
        uint32_t mask = 0xffu << sh, bits = (uint32_t)val << sh;

        ch->base_addr = (ch->base_addr & ~mask) | bits;
        if (!d->base_only) {
            ch->cur_addr = (ch->cur_addr & ~mask) | bits;
        }
        break;
    }
    case 0x8:
        d->devctl_lo = val;
        break;
    case 0x9:
        d->devctl_hi = val;
        break;
    case 0xa:
        ch->mode = val;
        d->status &= ~(1 << d->chan_sel);
        break;
    case 0xc:
        d->temp_lo = val;
        break;
    case 0xd:
        d->temp_hi = val;
        break;
    case 0xe:
        d->request = val & 0x0f;
        break;
    case 0xf:
        d->mask = val & 0x0f;
        break;
    }
}

int v50_dma_cycle(v50 *v, int n, uint32_t *addr)
{
    v50_dmau *d = &v->dmau;
    v50_dmau_chan *ch = &d->ch[n];
    int kind, size;

    if ((d->mask & (1 << n)) || (d->devctl_lo & 0x04)) {
        return 0;                       /* masked, or the DMAU is disabled */
    }
    switch ((ch->mode >> 2) & 3) {
    case 1:
        kind = V50_DMA_TO_MEM;
        break;
    case 2:
        kind = V50_DMA_FROM_MEM;
        break;
    default:
        return 0;                       /* verify cycles move nothing */
    }
    size = (ch->mode & 1) ? 2 : 1;
    if (size == 2) {
        kind |= V50_DMA_WORD;
    }
    *addr = ch->cur_addr & 0xfffff;
    if (ch->mode & 0x20) {
        ch->cur_addr -= size;
    } else {
        ch->cur_addr += size;
    }
    if (ch->cur_count-- == 0) {         /* count + 1 cycles in all */
        kind |= V50_DMA_TC;
        d->status |= 1 << n;
        d->request &= ~(1 << n);
        if (ch->mode & 0x10) {          /* autoinitialize */
            ch->cur_addr = ch->base_addr;
            ch->cur_count = ch->base_count;
        } else {
            d->mask |= 1 << n;
        }
    }
    return kind;
}

/* ---- I/O decode -------------------------------------------------------- */

static int unit_reg(uint8_t base, uint8_t lo, uint8_t span)
{
    uint8_t start = base & ~(span - 1);

    if (lo < start || lo > (base | (span - 1))) {
        return -1;
    }
    if ((lo & 1) != (base & 1)) {
        return -1;                      /* registers are on every other byte */
    }
    return (lo - start) >> 1;
}

enum { UNIT_NONE, UNIT_DMAU, UNIT_ICU, UNIT_TCU, UNIT_SCU };

/* which on-chip unit owns the port, and which of its registers it is */
static int internal_unit(v50 *v, uint16_t port, int *reg)
{
    uint8_t lo = port & 0xff;

    if (!(v->opsel & 0x0f) || v->opha == 0xff || (port >> 8) != v->opha) {
        return UNIT_NONE;
    }
    if ((v->opsel & OPSEL_DS) && lo >= (v->dula & 0xf0) &&
        lo <= (v->dula | 0x0f)) {
        *reg = lo & 0x0f;
        return UNIT_DMAU;
    }
    if (v->opsel & OPSEL_IS) {
        *reg = unit_reg(v->iula, lo, 4);
        if (*reg >= 0) {
            *reg &= 1;
            return UNIT_ICU;
        }
    }
    if (v->opsel & OPSEL_TS) {
        *reg = unit_reg(v->tula, lo, 8);
        if (*reg >= 0) {
            *reg &= 3;
            return UNIT_TCU;
        }
    }
    if (v->opsel & OPSEL_SS) {
        *reg = unit_reg(v->sula, lo, 8);
        if (*reg >= 0) {
            *reg &= 3;
            return UNIT_SCU;
        }
    }
    return UNIT_NONE;
}

/* returns 1 and fills *val if an on-chip unit owns the port */
static int internal_read(v50 *v, uint16_t port, uint8_t *val)
{
    int reg = 0;

    switch (internal_unit(v, port, &reg)) {
    case UNIT_DMAU:
        *val = dmau_read(v, reg);
        return 1;
    case UNIT_ICU:
        *val = icu_read(v, reg);
        return 1;
    case UNIT_TCU:
        *val = tcu_read(v, reg);
        return 1;
    case UNIT_SCU:
        *val = scu_read(v, reg);
        return 1;
    }
    return 0;
}

static int internal_write(v50 *v, uint16_t port, uint8_t val)
{
    int reg = 0;

    switch (internal_unit(v, port, &reg)) {
    case UNIT_DMAU:
        dmau_write(v, reg, val);
        return 1;
    case UNIT_ICU:
        icu_write(v, reg, val);
        return 1;
    case UNIT_TCU:
        tcu_write(v, reg, val);
        return 1;
    case UNIT_SCU:
        scu_write(v, reg, val);
        return 1;
    }
    return 0;
}

static uint8_t ctl_read(v50 *v, uint16_t port)
{
    switch (port) {
    case 0xfff0:
        return v->tcks;
    case 0xfff8:
        return v->sula;
    case 0xfff9:
        return v->tula;
    case 0xfffa:
        return v->iula;
    case 0xfffb:
        return v->dula;
    case 0xfffc:
        return v->opha;
    case 0xfffd:
        return v->opsel;
    case 0xfffe:
        return v->opcn;
    }
    return 0xff;
}

static void ctl_write(v50 *v, uint16_t port, uint8_t val)
{
    switch (port) {
    case 0xfff0:
        v->tcks = val;
        break;
    case 0xfff2:
        v->rfc = val;
        break;
    case 0xfff4:
        v->wmb = val;
        break;
    case 0xfff5:
        v->wcy1 = val;
        break;
    case 0xfff6:
        v->wcy2 = val;
        break;
    case 0xfff8:
        v->sula = val;
        break;
    case 0xfff9:
        v->tula = val;
        break;
    case 0xfffa:
        v->iula = val;
        break;
    case 0xfffb:
        v->dula = val;
        break;
    case 0xfffc:
        v->opha = val;
        break;
    case 0xfffd:
        v->opsel = val & 0x0f;
        break;
    case 0xfffe:
        v->opcn = val & 0x0f;
        icu_line(v, 1, (val & 0x04) ? v->scu.sint : ((v->intp >> 1) & 1));
        icu_line(v, 2, (val & 0x08) ? v->tout1 : ((v->intp >> 2) & 1));
        break;
    default:
        vlog(v, "v50: write to unknown control register %04x = %02x",
             port, val);
        break;
    }
}

static uint8_t v50_io_read8(void *opaque, uint16_t port)
{
    v50 *v = opaque;
    uint8_t val;

    if (port >= 0xfff0) {
        return ctl_read(v, port);
    }
    if (internal_read(v, port, &val)) {
        return val;
    }
    return v->board.io_read8(v->board.opaque, port);
}

static void v50_io_write8(void *opaque, uint16_t port, uint8_t val)
{
    v50 *v = opaque;

    if (port >= 0xfff0) {
        ctl_write(v, port, val);
        return;
    }
    if (internal_write(v, port, val)) {
        return;
    }
    v->board.io_write8(v->board.opaque, port, val);
}

static int internal_port(v50 *v, uint16_t port)
{
    return port >= 0xfff0 ||
           ((v->opsel & 0x0f) && v->opha != 0xff && (port >> 8) == v->opha);
}

static uint16_t v50_io_read16(void *opaque, uint16_t port)
{
    v50 *v = opaque;

    if (internal_port(v, port) || internal_port(v, port + 1)) {
        return v50_io_read8(v, port) | (v50_io_read8(v, port + 1) << 8);
    }
    return v->board.io_read16(v->board.opaque, port);
}

static void v50_io_write16(void *opaque, uint16_t port, uint16_t val)
{
    v50 *v = opaque;

    if (internal_port(v, port) || internal_port(v, port + 1)) {
        v50_io_write8(v, port, val & 0xff);
        v50_io_write8(v, port + 1, val >> 8);
        return;
    }
    v->board.io_write16(v->board.opaque, port, val);
}

static uint8_t v50_mem_read8(void *opaque, uint32_t addr)
{
    v50 *v = opaque;
    return v->board.mem_read8(v->board.opaque, addr);
}

static void v50_mem_write8(void *opaque, uint32_t addr, uint8_t val)
{
    v50 *v = opaque;
    v->board.mem_write8(v->board.opaque, addr, val);
}

static void v50_cpu_log(void *opaque, const char *msg)
{
    v50 *v = opaque;
    vlog(v, "%s", msg);
}

/* ---- public interface -------------------------------------------------- */

void v50_init(v50 *v, const v50_board *board)
{
    v30_bus bus = {
        .opaque = v,
        .mem_read8 = v50_mem_read8,
        .mem_write8 = v50_mem_write8,
        .io_read8 = v50_io_read8,
        .io_write8 = v50_io_write8,
        .io_read16 = v50_io_read16,
        .io_write16 = v50_io_write16,
        .irq_ack = v50_irq_ack,
        .log = v50_cpu_log,
    };

    memset(v, 0, sizeof(*v));
    v->board = *board;
    v30_init(&v->cpu, &bus);
    v50_reset(v);
}

void v50_reset(v50 *v)
{
    int i;

    v30_reset(&v->cpu);
    v->tcks = v->rfc = v->wmb = v->wcy1 = v->wcy2 = 0;
    v->sula = v->tula = v->iula = v->dula = v->opha = 0;
    v->opsel = v->opcn = 0;
    memset(&v->icu, 0, sizeof(v->icu));
    v->icu.lowest = 7;
    memset(v->tcu, 0, sizeof(v->tcu));
    for (i = 0; i < 3; i++) {
        v->tcu[i].out = 1;
        v->tcu[i].rw = 3;
    }
    v->tout1 = v->tout2 = 1;
    v->tcu_phase = 0;
    memset(&v->scu, 0, sizeof(v->scu));
    memset(&v->dmau, 0, sizeof(v->dmau));
    v->dmau.mask = 0x0f;
    v->intp = 0;
    icu_update(v);
}

void v50_set_intp(v50 *v, int n, int level)
{
    uint8_t bit = 1 << n;

    if (n < 1 || n > 7) {
        return;
    }
    if (level) {
        v->intp |= bit;
    } else {
        v->intp &= ~bit;
    }
    if (n == 1 && (v->opcn & 0x04)) {
        return;                                 /* IR1 is wired to the SCU */
    }
    if (n == 2 && (v->opcn & 0x08)) {
        return;                                 /* IR2 is wired to TOUT1 */
    }
    icu_line(v, n, level);
}

int v50_step(v50 *v)
{
    int cyc = v30_step(&v->cpu);

    tcu_advance(v, cyc);
    return cyc;
}
