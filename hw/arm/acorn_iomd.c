/*
 * Acorn IOMD, the Risc PC's I/O and memory controller.
 *
 * IOC's interrupt registers (IRQ A, IRQ B, FIQ) with IRQ D and the DMA
 * interrupts added, timers 0 and 1 at 2 MHz, the I/O control register
 * whose bits 0 and 1 drive the I2C bus to the PCF8583, a PS/2 keyboard
 * port, the quadrature mouse counters, ROM and DRAM control, and the
 * DMA channels for video, cursor and sound.  The video and cursor DMA
 * registers are only kept here: VIDC20 reads them as it draws.
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * References: the ARM7500 and IOMD datasheets and RPCEmu (iomd.c).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/arm/acorn_riscpc.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "trace.h"

#define IOMD_CLOCK_HZ 2000000

/* PS/2 control register bits */
#define KBD_ENABLE   0x08
#define KBD_RX_FULL  0x20
#define KBD_TX_EMPTY 0x80

/* sound DMA status */
#define SND_BUFFER   0x01
#define SND_INT      0x02
#define SND_OVERRUN  0x04

static void acorn_iomd_update(AcornIOMDState *s)
{
    uint8_t b = s->irqb;

    if (s->kbd_enable) {
        b |= IOMD_IRQB_KBD_TX;
        if (s->kbd_rx) {
            b |= IOMD_IRQB_KBD_RX;
        }
    }
    s->irqb = b;
    qemu_set_irq(s->irq, ((s->irqa | IOMD_IRQA_FORCE) & s->mska) ||
                         (s->irqb & s->mskb) || (s->irqd & s->mskd) ||
                         (s->dma & s->mskdma));
    qemu_set_irq(s->fiq, ((s->fiqs | 0x80) & s->mskf) != 0);
}

/*
 * Inputs.  IRQ A bit 2 (floppy index) latches on a falling edge, bit 3
 * (flyback) on a rising one; the other sources are levels.
 */
static void acorn_iomd_set_input(void *opaque, int n, int level)
{
    AcornIOMDState *s = opaque;
    uint8_t bit = 1 << (n & 7);
    uint8_t *st, *in;

    switch (n >> 3) {
    case 0:
        st = &s->irqa;
        in = &s->irqa_in;
        break;
    case 1:
        st = &s->irqb;
        in = &s->irqb_in;
        break;
    case 2:
        st = &s->fiqs;
        in = &s->fiq_in;
        break;
    case 3:
        st = &s->irqd;
        in = &s->irqd_in;
        break;
    default:
        st = &s->dma;
        in = &s->dma_in;
        break;
    }
    if (n == IOMD_GPIO_IRQA(2)) {
        if ((*in & bit) && !level) {
            *st |= bit;
        }
    } else if (n == IOMD_GPIO_IRQA(3)) {
        s->flyback = level;
        if (!(*in & bit) && level) {
            *st |= bit;
        }
    } else {
        *st = level ? *st | bit : *st & ~bit;
    }
    *in = level ? *in | bit : *in & ~bit;
    acorn_iomd_update(s);
}

void acorn_iomd_set_flyback(AcornIOMDState *s, bool level)
{
    acorn_iomd_set_input(s, IOMD_GPIO_IRQA(3), level);
}

/* ---- timers ---- */

static int64_t acorn_iomd_period_ns(AcornIOMDState *s, int n)
{
    uint32_t count = s->latch[n] ? s->latch[n] + 1 : 0x10001;

    return muldiv64(count, NANOSECONDS_PER_SECOND, IOMD_CLOCK_HZ);
}

static uint16_t acorn_iomd_timer_value(AcornIOMDState *s, int n)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t count = s->latch[n] ? s->latch[n] + 1 : 0x10000;
    uint64_t ticks = muldiv64(now - s->t_start[n], IOMD_CLOCK_HZ,
                              NANOSECONDS_PER_SECOND);

    return s->latch[n] - (ticks % count);
}

static void acorn_iomd_timer_cb(AcornIOMDState *s, int n)
{
    s->irqa |= n ? IOMD_IRQA_TIMER1 : IOMD_IRQA_TIMER0;
    acorn_iomd_update(s);
    s->t_start[n] += acorn_iomd_period_ns(s, n);
    timer_mod(s->timer[n], s->t_start[n] + acorn_iomd_period_ns(s, n));
}

static void acorn_iomd_timer0_cb(void *opaque)
{
    acorn_iomd_timer_cb(opaque, 0);
}

static void acorn_iomd_timer1_cb(void *opaque)
{
    acorn_iomd_timer_cb(opaque, 1);
}

/* ---- sound DMA ---- */

/* The buffer in use (A or B): its address and length in bytes */
static uint32_t acorn_iomd_snd_len(AcornIOMDState *s, int b)
{
    uint32_t start = s->sndcur[b] & 0xff0;
    uint32_t end = (s->sndend[b] & 0xff0) + 16;

    return end > start ? end - start : 0;
}

static void acorn_iomd_snd_schedule(AcornIOMDState *s)
{
    AcornVIDC20State *v = s->vidc;
    /* the status names the buffer in use: the next one is the other */
    int b = (s->sndstat & SND_BUFFER) ^ 1;
    uint32_t len = acorn_iomd_snd_len(s, b);

    if (!len) {
        len = 16;
    }
    timer_mod(s->snd_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (v ? acorn_vidc20_sound_ns(v, len) :
                   muldiv64(len / 4, NANOSECONDS_PER_SECOND, 44100)));
}

/*
 * The DMA moves on to the next buffer: hand it to VIDC20, and interrupt
 * so that the OS sets up the other one.  The status names the buffer in
 * use; RISC OS programs the other one, and on an overrun the one in use
 * first.
 */
static void acorn_iomd_snd_cb(void *opaque)
{
    AcornIOMDState *s = opaque;
    int b = (s->sndstat & SND_BUFFER) ^ 1;

    if (!(s->sndcr & 0x20)) {
        return;
    }
    if (s->vidc) {
        acorn_vidc20_play(s->vidc,
                          (s->sndcur[b] & ~0xfffu) | (s->sndcur[b] & 0xff0),
                          acorn_iomd_snd_len(s, b));
    }
    /*
     * Overrun: buffer b was taken without being set up again since it was
     * last taken, so the OS was late.
     */
    {
        bool late = !(s->snd_ready & (1 << b));

        s->snd_ready &= ~(1 << b);
        s->sndstat = b | SND_INT | (late ? SND_OVERRUN : 0);
    }
    s->dma |= IOMD_DMA_SOUND0;
    acorn_iomd_update(s);
    acorn_iomd_snd_schedule(s);
}

/* ---- I2C ---- */

static void acorn_iomd_ctrl_write(AcornIOMDState *s, uint8_t val)
{
    int sda = val & 1, scl = (val >> 1) & 1;

    if (!scl) {
        bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SCL, scl);
        s->sda_out = bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SDA, sda);
    } else {
        s->sda_out = bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SDA, sda);
        s->sda_out = bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SCL, scl);
    }
    s->ctrl = val;
}

/* ---- PS/2 keyboard ---- */

/*
 * The keyboard's next byte goes into the receive register when that is
 * free: the status shows its parity before the OS reads it.
 */
static void acorn_iomd_kbd_fetch(AcornIOMDState *s)
{
    if (!s->kbd_rx && s->kbd_irq && !timer_pending(s->kbd_bat_timer)) {
        /*
         * Full first: reading the byte changes the keyboard's interrupt
         * line, which calls back here at once.
         */
        s->kbd_rx = true;
        s->kbd_data = ps2_read_data(PS2_DEVICE(s->kbd));
        trace_acorn_iomd_kbd_latch(s->kbd_data);
    }
    if (!s->kbd_rx) {
        s->irqb &= ~IOMD_IRQB_KBD_RX;
    }
    acorn_iomd_update(s);
}

static void acorn_iomd_kbd_bat_cb(void *opaque)
{
    acorn_iomd_kbd_fetch(opaque);
}

static void acorn_iomd_kbd_irq(void *opaque, int n, int level)
{
    AcornIOMDState *s = opaque;

    s->kbd_irq = level;
    acorn_iomd_kbd_fetch(s);
}

/* ---- mouse ---- */

static void acorn_iomd_mouse_event(DeviceState *dev, QemuConsole *src,
                                   QemuInputEvent *evt)
{
    AcornIOMDState *s = ACORN_IOMD(dev);
    InputMoveEvent *move;
    InputBtnEvent *btn;
    uint8_t bit;

    switch (evt->type) {
    case INPUT_EVENT_KIND_REL:
        move = &evt->rel;
        if (move->axis == INPUT_AXIS_X) {
            s->mousex += move->value;
        } else if (move->axis == INPUT_AXIS_Y) {
            /* the counter goes up as the mouse moves away */
            s->mousey -= move->value;
        }
        break;
    case INPUT_EVENT_KIND_BTN:
        btn = &evt->btn;
        switch (btn->button) {
        case INPUT_BUTTON_LEFT:
            bit = 0x40;
            break;
        case INPUT_BUTTON_MIDDLE:
            bit = 0x20;
            break;
        case INPUT_BUTTON_RIGHT:
            bit = 0x10;
            break;
        default:
            return;
        }
        s->buttons = btn->down ? s->buttons | bit : s->buttons & ~bit;
        break;
    default:
        break;
    }
}

static const QemuInputHandler acorn_iomd_mouse_handler = {
    .name  = "Acorn Risc PC mouse",
    .mask  = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_REL,
    .event = acorn_iomd_mouse_event,
};

/*
 * The buttons read low while pressed.  Bit 0 is the monitor ID (0: VGA);
 * bit 8 reads 0, which says the 16-bit sound hardware is there.
 */
uint8_t acorn_iomd_buttons(AcornIOMDState *s)
{
    return s->buttons ^ 0x70;
}

/* ---- registers ---- */

uint32_t acorn_iomd_read(AcornIOMDState *s, hwaddr addr)
{
    uint32_t v;
    int n;

    switch (addr & 0x1fc) {
    case 0x000:
        v = (s->ctrl & 0x7c) | (s->ctrl & 2) | ((s->ctrl & 1) & s->sda_out);
        v |= 0x04;              /* C2 reads high */
        if (s->flyback) {
            v |= 0x80;
        }
        return v;
    case 0x004:
        /*
         * The next byte comes down the wire about 1 ms later (11 bits at
         * about 10 kHz); reading again before then gives this one again.
         */
        v = s->kbd_data;
        trace_acorn_iomd_kbd_read(v, s->kbd_rx);
        if (s->kbd_rx) {
            s->kbd_rx = false;
            s->irqb &= ~IOMD_IRQB_KBD_RX;
            acorn_iomd_update(s);
            timer_mod(s->kbd_bat_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
        }
        return v;
    case 0x008:
        v = KBD_TX_EMPTY | (s->kbd_enable ? KBD_ENABLE : 0) | 0x03;
        if (s->kbd_rx) {
            v |= KBD_RX_FULL;
            /* odd parity: the bit is set for an even number of ones */
            if (!(ctpop8(s->kbd_data) & 1)) {
                v |= 0x04;
            }
        }
        return v;
    case 0x010:
        return s->irqa | IOMD_IRQA_FORCE;
    case 0x014:
        return (s->irqa | IOMD_IRQA_FORCE) & s->mska;
    case 0x018:
        return s->mska;
    case 0x020:
        return s->irqb;
    case 0x024:
        return s->irqb & s->mskb;
    case 0x028:
        return s->mskb;
    case 0x030:
        return s->fiqs | 0x80;
    case 0x034:
        return (s->fiqs | 0x80) & s->mskf;
    case 0x038:
        return s->mskf;
    case 0x040: case 0x050:
        n = (addr >> 4) & 1;
        return s->out[n] & 0xff;
    case 0x044: case 0x054:
        n = (addr >> 4) & 1;
        return s->out[n] >> 8;
    case 0x070:
        return s->irqd;
    case 0x074:
        return s->irqd & s->mskd;
    case 0x078:
        return s->mskd;
    case 0x080: case 0x084:
        return s->romcr[(addr >> 2) & 1];
    case 0x08c:
        return s->refcr;
    case 0x094:
        return 0xe7;            /* IOMD ID &D4E7 */
    case 0x098:
        return 0xd4;
    case 0x09c:
        return 0;
    case 0x0a0:
        return s->mousex;
    case 0x0a4:
        return s->mousey;
    case 0x0c4:
        return s->iotcr;
    case 0x0c8:
        return s->ectcr;
    case 0x0cc:
        return s->dmaext;
    case 0x180: case 0x188:
        return s->sndcur[(addr >> 3) & 1];
    case 0x184: case 0x18c:
        return s->sndend[(addr >> 3) & 1];
    case 0x190:
        return s->sndcr;
    case 0x194:
        return s->sndstat;
    case 0x1c4:
        return s->curinit;
    case 0x1d0:
        return s->vidcur;
    case 0x1d4:
        return s->vidend;
    case 0x1d8:
        return s->vidstart;
    case 0x1dc:
        return s->vidinit;
    case 0x1e0:
        return s->vidcr | 0x50;
    case 0x1f0:
        return s->dma;
    case 0x1f4:
        return s->dma & s->mskdma;
    case 0x1f8:
        return s->mskdma;
    default:
        qemu_log_mask(LOG_UNIMP, "acorn-iomd: read of register 0x%03x\n",
                      (unsigned)(addr & 0x1fc));
        return 0;
    }
}

void acorn_iomd_write(AcornIOMDState *s, hwaddr addr, uint32_t val)
{
    int n = (addr >> 4) & 1;

    switch (addr & 0x1fc) {
    case 0x000:
        acorn_iomd_ctrl_write(s, val);
        break;
    case 0x004:
        trace_acorn_iomd_kbd_write(val & 0xff);
        /*
         * After a reset (&FF) the keyboard answers &AA when its self test
         * is done, half a second later, as RPCEmu does; RISC OS 3.5
         * throws away what comes at once.  Its &FA is not sent.
         */
        if ((val & 0xff) == 0xff) {
            timer_mod(s->kbd_bat_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500 * SCALE_MS);
            ps2_write_keyboard(s->kbd, val & 0xff);
            if (ps2_read_data(PS2_DEVICE(s->kbd)) != 0xfa) {
                qemu_log_mask(LOG_UNIMP, "acorn-iomd: no ACK to reset\n");
            }
            break;
        }
        ps2_write_keyboard(s->kbd, val & 0xff);
        break;
    case 0x008:
        s->kbd_enable = val & KBD_ENABLE;
        if (!s->kbd_enable) {
            s->irqb &= ~(IOMD_IRQB_KBD_TX | IOMD_IRQB_KBD_RX);
        }
        acorn_iomd_update(s);
        break;
    case 0x014:
        s->irqa &= ~(val & (IOMD_IRQA_INDEX | IOMD_IRQA_FLYBACK |
                            IOMD_IRQA_POR | IOMD_IRQA_TIMER0 |
                            IOMD_IRQA_TIMER1));
        acorn_iomd_update(s);
        break;
    case 0x018:
        s->mska = val;
        acorn_iomd_update(s);
        break;
    case 0x028:
        s->mskb = val;
        acorn_iomd_update(s);
        break;
    case 0x038:
        s->mskf = val;
        acorn_iomd_update(s);
        break;
    case 0x078:
        s->mskd = val;
        acorn_iomd_update(s);
        break;
    case 0x040: case 0x050:
        s->latch[n] = (s->latch[n] & 0xff00) | (val & 0xff);
        break;
    case 0x044: case 0x054:
        s->latch[n] = (s->latch[n] & 0x00ff) | ((val & 0xff) << 8);
        break;
    case 0x048: case 0x058:
        s->t_start[n] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        timer_mod(s->timer[n], s->t_start[n] + acorn_iomd_period_ns(s, n));
        break;
    case 0x04c: case 0x05c:
        s->out[n] = acorn_iomd_timer_value(s, n);
        break;
    case 0x080: case 0x084:
        s->romcr[(addr >> 2) & 1] = val;
        break;
    case 0x088: case 0x090:
        break;
    case 0x08c:
        s->refcr = val;
        break;
    case 0x0a0:
        s->mousex = val;
        break;
    case 0x0a4:
        s->mousey = val;
        break;
    case 0x0c4:
        s->iotcr = val;
        break;
    case 0x0c8:
        s->ectcr = val;
        break;
    case 0x0cc:
        s->dmaext = val;
        break;
    case 0x180: case 0x188:
    case 0x184: case 0x18c:
        if (addr & 4) {
            /* the end address completes a buffer's set-up */
            s->sndend[(addr >> 3) & 1] = val;
            s->snd_ready |= 1 << ((addr >> 3) & 1);
        } else {
            s->sndcur[(addr >> 3) & 1] = val;
        }
        s->sndstat &= SND_BUFFER;
        s->dma &= ~IOMD_DMA_SOUND0;
        acorn_iomd_update(s);
        break;
    case 0x190:
        if (val & 0x80) {
            /* reset: both buffers want filling */
            s->sndstat = SND_INT | SND_OVERRUN;
            s->snd_ready = 0;
            s->dma |= IOMD_DMA_SOUND0;
            acorn_iomd_update(s);
        }
        if ((val & 0x20) && !(s->sndcr & 0x20)) {
            acorn_iomd_snd_schedule(s);
        } else if (!(val & 0x20)) {
            timer_del(s->snd_timer);
        }
        s->sndcr = val & 0x7f;
        break;
    case 0x1c0:
        break;
    case 0x1c4:
        s->curinit = val;
        break;
    case 0x1d0:
        s->vidcur = val & 0x1ffffff0;
        break;
    case 0x1d4:
        s->vidend = val & 0x1ffffff0;
        break;
    case 0x1d8:
        s->vidstart = val & 0x1ffffff0;
        break;
    case 0x1dc:
        s->vidinit = val & 0xfffffff0;
        break;
    case 0x1e0:
        s->vidcr = val;
        break;
    case 0x1f8:
        s->mskdma = val;
        acorn_iomd_update(s);
        break;
    case 0x024: case 0x034: case 0x074: case 0x1f0: case 0x1f4:
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "acorn-iomd: write of register 0x%03x = 0x%08x\n",
                      (unsigned)(addr & 0x1fc), val);
        break;
    }
}

static void acorn_iomd_reset(DeviceState *dev)
{
    AcornIOMDState *s = ACORN_IOMD(dev);

    s->irqa = IOMD_IRQA_POR | (s->irqa_in & IOMD_IRQA_PRINTER);
    s->irqb = s->irqb_in;
    s->fiqs = s->fiq_in;
    s->irqd = s->irqd_in | 0x18;     /* events 1 and 2 */
    s->dma = s->dma_in;
    s->mska = s->mskb = s->mskf = s->mskd = s->mskdma = 0;
    s->ctrl = 0xff;
    for (int i = 0; i < 2; i++) {
        s->latch[i] = s->out[i] = 0;
        s->t_start[i] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        timer_del(s->timer[i]);
    }
    timer_del(s->snd_timer);
    s->sndcr = 0;
    s->sndstat = 0;
    s->snd_ready = 0;
    s->sda_out = 1;
    s->kbd_enable = false;
    s->vidcr = 0;
    acorn_iomd_update(s);
}

static void acorn_iomd_realize(DeviceState *dev, Error **errp)
{
    AcornIOMDState *s = ACORN_IOMD(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    sysbus_init_irq(sbd, &s->irq);
    sysbus_init_irq(sbd, &s->fiq);
    qdev_init_gpio_in(dev, acorn_iomd_set_input, 40);
    qdev_init_gpio_in_named(dev, acorn_iomd_kbd_irq, "ps2-kbd-irq", 1);

    s->timer[0] = timer_new_ns(QEMU_CLOCK_VIRTUAL, acorn_iomd_timer0_cb, s);
    s->timer[1] = timer_new_ns(QEMU_CLOCK_VIRTUAL, acorn_iomd_timer1_cb, s);
    s->snd_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, acorn_iomd_snd_cb, s);
    s->kbd_bat_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                    acorn_iomd_kbd_bat_cb, s);

    s->i2c = i2c_init_bus(dev, "i2c");
    bitbang_i2c_init(&s->bitbang, s->i2c);

    s->kbd = PS2_KBD_DEVICE(qdev_new(TYPE_PS2_KBD_DEVICE));
    object_property_add_child(OBJECT(dev), "kbd", OBJECT(s->kbd));
    object_unref(OBJECT(s->kbd));
    if (!sysbus_realize(SYS_BUS_DEVICE(s->kbd), errp)) {
        return;
    }
    qdev_connect_gpio_out(DEVICE(s->kbd), PS2_DEVICE_IRQ,
                          qdev_get_gpio_in_named(dev, "ps2-kbd-irq", 0));

    s->mouse = qemu_input_handler_register(dev, &acorn_iomd_mouse_handler);
}

static const VMStateDescription vmstate_acorn_iomd = {
    .name = "acorn-iomd",
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(irqa, AcornIOMDState),
        VMSTATE_UINT8(irqb, AcornIOMDState),
        VMSTATE_UINT8(fiqs, AcornIOMDState),
        VMSTATE_UINT8(irqd, AcornIOMDState),
        VMSTATE_UINT8(dma, AcornIOMDState),
        VMSTATE_UINT8(irqa_in, AcornIOMDState),
        VMSTATE_UINT8(irqb_in, AcornIOMDState),
        VMSTATE_UINT8(fiq_in, AcornIOMDState),
        VMSTATE_UINT8(irqd_in, AcornIOMDState),
        VMSTATE_UINT8(dma_in, AcornIOMDState),
        VMSTATE_UINT8(mska, AcornIOMDState),
        VMSTATE_UINT8(mskb, AcornIOMDState),
        VMSTATE_UINT8(mskf, AcornIOMDState),
        VMSTATE_UINT8(mskd, AcornIOMDState),
        VMSTATE_UINT8(mskdma, AcornIOMDState),
        VMSTATE_UINT16_ARRAY(latch, AcornIOMDState, 2),
        VMSTATE_UINT16_ARRAY(out, AcornIOMDState, 2),
        VMSTATE_INT64_ARRAY(t_start, AcornIOMDState, 2),
        VMSTATE_TIMER_PTR(timer[0], AcornIOMDState),
        VMSTATE_TIMER_PTR(timer[1], AcornIOMDState),
        VMSTATE_UINT8(ctrl, AcornIOMDState),
        VMSTATE_BOOL(flyback, AcornIOMDState),
        VMSTATE_INT32(sda_out, AcornIOMDState),
        VMSTATE_BOOL(kbd_enable, AcornIOMDState),
        VMSTATE_BOOL(kbd_rx, AcornIOMDState),
        VMSTATE_BOOL(kbd_irq, AcornIOMDState),
        VMSTATE_UINT8(kbd_data, AcornIOMDState),
        VMSTATE_UINT16(mousex, AcornIOMDState),
        VMSTATE_UINT16(mousey, AcornIOMDState),
        VMSTATE_UINT8(buttons, AcornIOMDState),
        VMSTATE_UINT32_ARRAY(romcr, AcornIOMDState, 2),
        VMSTATE_UINT32(refcr, AcornIOMDState),
        VMSTATE_UINT32(iotcr, AcornIOMDState),
        VMSTATE_UINT32(ectcr, AcornIOMDState),
        VMSTATE_UINT32(dmaext, AcornIOMDState),
        VMSTATE_UINT32(vidcur, AcornIOMDState),
        VMSTATE_UINT32(vidend, AcornIOMDState),
        VMSTATE_UINT32(vidstart, AcornIOMDState),
        VMSTATE_UINT32(vidinit, AcornIOMDState),
        VMSTATE_UINT32(vidcr, AcornIOMDState),
        VMSTATE_UINT32(curinit, AcornIOMDState),
        VMSTATE_UINT32_ARRAY(sndcur, AcornIOMDState, 2),
        VMSTATE_UINT32_ARRAY(sndend, AcornIOMDState, 2),
        VMSTATE_UINT8(sndcr, AcornIOMDState),
        VMSTATE_UINT8(sndstat, AcornIOMDState),
        VMSTATE_TIMER_PTR(snd_timer, AcornIOMDState),
        /* the keyboard's self-test answer, and which sound buffers are set */
        VMSTATE_TIMER_PTR_V(kbd_bat_timer, AcornIOMDState, 2),
        VMSTATE_UINT8_V(snd_ready, AcornIOMDState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static void acorn_iomd_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = acorn_iomd_realize;
    device_class_set_legacy_reset(dc, acorn_iomd_reset);
    dc->vmsd = &vmstate_acorn_iomd;
    dc->user_creatable = false;
}

static const TypeInfo acorn_iomd_info = {
    .name = TYPE_ACORN_IOMD,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AcornIOMDState),
    .class_init = acorn_iomd_class_init,
};

static void acorn_iomd_register_types(void)
{
    type_register_static(&acorn_iomd_info);
}

type_init(acorn_iomd_register_types)
