/*
 * National Semiconductor PC87303 Super I/O ("Sidewinder Lite")
 *
 * A floppy disk controller, two 16550 UARTs, an IEEE 1284 parallel
 * port, an 8042 keyboard and mouse controller, a real time clock and an
 * IDE interface in one chip. The configuration registers are accessed
 * through an index and a data register at 0x398/0x399, or at 0x26e,
 * 0x15c or 0x2e/0x2f depending on the BADDR0-1 strapping pins.
 *
 *   0x00 FER  Function Enable: parallel, UART1, UART2, FDC, IDE
 *   0x01 FAR  Function Address: parallel, UART1, UART2 base selection
 *   0x02 PTR  Power and Test: parallel IRQ, level interrupts, LOCK
 *   0x03 FCR  Function Control: four drive encoding, zero wait state
 *   0x04 PCR  Printer Control: EPP/ECP modes, interrupt polarity
 *   0x05 KRR  Keyboard and RTC Control
 *   0x06 PMC  Power Management Control
 *   0x07 TUP  Tape, UARTs and Parallel Port configuration
 *   0x08 SID  SuperI/O Identification, read only, 0x40 for a PC87303
 *   0x09 ASC  Advanced SuperI/O Configuration: AT/PS/2 mode
 *   0x0a-0x0d chip select 0 and 1 configuration
 *
 * Each configuration write has to be repeated before it takes effect,
 * and the index register answers the first two reads with its
 * identification sequence, as the datasheet describes.
 *
 * The IDE interface is not modelled: it is only a pair of chip selects
 * and a buffer, and the boards this chip is used on here have their
 * disks elsewhere. The chip select registers are kept but do nothing.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/isa/isa.h"
#include "hw/isa/superio.h"
#include "hw/block/fdc.h"
#include "hw/char/parallel-isa.h"
#include "hw/char/serial-isa.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"

#define TYPE_PC87303 "pc87303"
OBJECT_DECLARE_SIMPLE_TYPE(PC87303State, PC87303)

enum {
    PC87303_FER = 0x00,
    PC87303_FAR = 0x01,
    PC87303_PTR = 0x02,
    PC87303_FCR = 0x03,
    PC87303_PCR = 0x04,
    PC87303_KRR = 0x05,
    PC87303_PMC = 0x06,
    PC87303_TUP = 0x07,
    PC87303_SID = 0x08,
    PC87303_ASC = 0x09,
    PC87303_CS0CF0 = 0x0a,
    PC87303_CS0CF1 = 0x0b,
    PC87303_CS1CF0 = 0x0c,
    PC87303_CS1CF1 = 0x0d,
    PC87303_NUM_REGS = 0x0e,
};

/* Function Enable Register */
#define FER_PARALLEL    0x01
#define FER_UART1       0x02
#define FER_UART2       0x04
#define FER_FDC         0x08
#define FER_FDC_4DRIVE  0x10
#define FER_FDC_ADDR    0x20    /* 0x370 instead of 0x3f0 */
#define FER_IDE         0x40
#define FER_IDE_ADDR    0x80    /* 0x170 instead of 0x1f0 */

/* Power and Test Register */
#define PTR_LPTB_IRQ7   0x08
#define PTR_LOCK        0x40

/* Advanced SuperI/O Configuration Register: PC-AT mode */
#define ASC_DEFAULT     0xc0

/* SuperI/O Identification Register of the PC87303 */
#define SID_PC87303     0x40

struct PC87303State {
    ISASuperIODevice parent;

    uint16_t iobase;
    uint8_t fer_default;
    uint8_t far_default;

    MemoryRegion io;

    uint8_t read_id_step;
    uint8_t selected_index;
    bool data_write_pending;

    uint8_t regs[PC87303_NUM_REGS];
};

static uint8_t pc87303_fer(PC87303State *s)
{
    return s->regs[PC87303_FER];
}

static uint8_t pc87303_far(PC87303State *s)
{
    return s->regs[PC87303_FAR];
}

/* Parallel port: LPTB at 0x378, LPTA at 0x3bc, LPTC at 0x278 */
static uint16_t pc87303_parallel_iobase(ISASuperIODevice *sio, uint8_t index)
{
    static const uint16_t base[] = { 0x378, 0x3bc, 0x278, 0x378 };

    return base[pc87303_far(PC87303(sio)) & 0x03];
}

static unsigned pc87303_parallel_irq(ISASuperIODevice *sio, uint8_t index)
{
    PC87303State *s = PC87303(sio);
    unsigned sel = pc87303_far(s) & 0x03;

    if (sel == 1) {
        return 7;   /* LPTA carries IRQ7 */
    }
    if (sel == 0) {
        return s->regs[PC87303_PTR] & PTR_LPTB_IRQ7 ? 7 : 5;
    }
    return 5;
}

static bool pc87303_parallel_enabled(ISASuperIODevice *sio, uint8_t index)
{
    return pc87303_fer(PC87303(sio)) & FER_PARALLEL;
}

/* UART1 and UART2: COM1 to COM4, at 0x3f8, 0x2f8, 0x3e8 and 0x2e8 */
static uint16_t pc87303_serial_iobase(ISASuperIODevice *sio, uint8_t index)
{
    static const uint16_t base[] = { 0x3f8, 0x2f8, 0x3e8, 0x2e8 };
    uint8_t far_reg = pc87303_far(PC87303(sio));

    return base[(far_reg >> (2 * index + 2)) & 0x03];
}

static unsigned pc87303_serial_irq(ISASuperIODevice *sio, uint8_t index)
{
    uint8_t far_reg = pc87303_far(PC87303(sio));

    /* COM1 and COM3 share IRQ4, COM2 and COM4 share IRQ3 */
    return (far_reg >> (2 * index + 2)) & 0x01 ? 3 : 4;
}

static bool pc87303_serial_enabled(ISASuperIODevice *sio, uint8_t index)
{
    return pc87303_fer(PC87303(sio)) & (FER_UART1 << index);
}

static uint16_t pc87303_fdc_iobase(ISASuperIODevice *sio, uint8_t index)
{
    return pc87303_fer(PC87303(sio)) & FER_FDC_ADDR ? 0x370 : 0x3f0;
}

static unsigned pc87303_fdc_irq(ISASuperIODevice *sio, uint8_t index)
{
    return 6;
}

static bool pc87303_fdc_enabled(ISASuperIODevice *sio, uint8_t index)
{
    return pc87303_fer(PC87303(sio)) & FER_FDC;
}

static void pc87303_reconfigure(PC87303State *s)
{
    ISASuperIODevice *sio = ISA_SUPERIO(s);
    int i;

    if (sio->parallel[0]) {
        isa_parallel_set_enabled(sio->parallel[0],
                                 pc87303_parallel_enabled(sio, 0));
        isa_parallel_set_iobase(sio->parallel[0],
                                pc87303_parallel_iobase(sio, 0));
    }
    for (i = 0; i < 2; i++) {
        if (sio->serial[i]) {
            isa_serial_set_enabled(sio->serial[i],
                                   pc87303_serial_enabled(sio, i));
            isa_serial_set_iobase(sio->serial[i],
                                  pc87303_serial_iobase(sio, i));
        }
    }
    if (sio->floppy) {
        isa_fdc_set_enabled(sio->floppy, pc87303_fdc_enabled(sio, 0));
        isa_fdc_set_iobase(sio->floppy, pc87303_fdc_iobase(sio, 0));
    }
}

static void pc87303_reset_regs(PC87303State *s)
{
    s->regs[PC87303_FER] = s->fer_default;
    s->regs[PC87303_FAR] = s->far_default;
    s->regs[PC87303_PTR] = 0x00;
    s->regs[PC87303_FCR] = 0x00;
    s->regs[PC87303_PCR] = 0x00;
    s->regs[PC87303_KRR] = 0x00;
    s->regs[PC87303_PMC] = 0x00;
    s->regs[PC87303_TUP] = 0x00;
    s->regs[PC87303_SID] = SID_PC87303;
    s->regs[PC87303_ASC] = ASC_DEFAULT;
    memset(&s->regs[PC87303_CS0CF0], 0, 4);

    s->read_id_step = 0;
    s->selected_index = 0;
    s->data_write_pending = false;
}

static void pc87303_reset(DeviceState *dev)
{
    PC87303State *s = PC87303(dev);

    pc87303_reset_regs(s);
    if (dev->realized) {
        pc87303_reconfigure(s);
    }
}

static void pc87303_io_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    PC87303State *s = opaque;
    uint8_t index = s->selected_index;

    if ((addr & 1) == 0) {
        /* Index register */
        s->selected_index = val;
        s->read_id_step = 2;
        s->data_write_pending = false;
        return;
    }

    /* The configuration registers are locked once PTR bit 6 is set */
    if (s->regs[PC87303_PTR] & PTR_LOCK) {
        return;
    }

    /*
     * A configuration write has to be repeated before it is taken, as
     * the datasheet's software configuration procedure says.
     */
    if (!s->data_write_pending) {
        s->data_write_pending = true;
        return;
    }
    s->data_write_pending = false;

    if (index >= PC87303_NUM_REGS || index == PC87303_SID) {
        /* Reserved, or the read-only identification register */
        return;
    }
    s->regs[index] = val;

    if (index == PC87303_FER || index == PC87303_FAR ||
        index == PC87303_PTR) {
        pc87303_reconfigure(s);
    }
}

static uint64_t pc87303_io_read(void *opaque, hwaddr addr, unsigned size)
{
    PC87303State *s = opaque;

    if ((addr & 1) == 0) {
        /* Index register: the identification sequence, then the index */
        if (s->read_id_step++ == 0) {
            return 0x88;
        } else if (s->read_id_step++ == 1) {
            return 0x00;
        }
        return s->selected_index & 0x1f;
    }

    if (s->selected_index < PC87303_NUM_REGS) {
        return s->regs[s->selected_index];
    }
    return 0;
}

static const MemoryRegionOps pc87303_io_ops = {
    .read = pc87303_io_read,
    .write = pc87303_io_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void pc87303_realize(DeviceState *dev, Error **errp)
{
    PC87303State *s = PC87303(dev);
    ISASuperIOClass *sc = ISA_SUPERIO_GET_CLASS(dev);

    memory_region_init_io(&s->io, OBJECT(dev), &pc87303_io_ops, s,
                          "pc87303", 2);
    isa_register_ioport(ISA_DEVICE(dev), &s->io, s->iobase);
    pc87303_reset_regs(s);

    sc->parent_realize(dev, errp);

    /*
     * Nothing is plugged into the parallel connector. The five status
     * inputs read low and the spare bits high, so the status register
     * reads 0x07, which is what the firmware's test expects.
     */
    if (ISA_SUPERIO(s)->parallel[0]) {
        isa_parallel_set_no_printer(ISA_SUPERIO(s)->parallel[0], true);
    }
}

static const VMStateDescription vmstate_pc87303 = {
    .name = "pc87303",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(read_id_step, PC87303State),
        VMSTATE_UINT8(selected_index, PC87303State),
        VMSTATE_BOOL(data_write_pending, PC87303State),
        VMSTATE_UINT8_ARRAY(regs, PC87303State, PC87303_NUM_REGS),
        VMSTATE_END_OF_LIST()
    },
};

static const Property pc87303_properties[] = {
    DEFINE_PROP_UINT16("iobase", PC87303State, iobase, 0x398),
    /* Defaults loaded from the CFG0-4 strapping pins at reset */
    DEFINE_PROP_UINT8("fer", PC87303State, fer_default, 0x4f),
    DEFINE_PROP_UINT8("far", PC87303State, far_default, 0x10),
};

static void pc87303_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ISASuperIOClass *sc = ISA_SUPERIO_CLASS(klass);

    device_class_set_legacy_reset(dc, pc87303_reset);
    device_class_set_parent_realize(dc, pc87303_realize,
                                    &sc->parent_realize);
    device_class_set_props(dc, pc87303_properties);
    dc->vmsd = &vmstate_pc87303;
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    dc->desc = "National Semiconductor PC87303 Super I/O";

    sc->parallel = (ISASuperIOFuncs){
        .count = 1,
        .is_enabled = pc87303_parallel_enabled,
        .get_iobase = pc87303_parallel_iobase,
        .get_irq = pc87303_parallel_irq,
    };
    sc->serial = (ISASuperIOFuncs){
        .count = 2,
        .is_enabled = pc87303_serial_enabled,
        .get_iobase = pc87303_serial_iobase,
        .get_irq = pc87303_serial_irq,
    };
    sc->floppy = (ISASuperIOFuncs){
        .count = 1,
        .is_enabled = pc87303_fdc_enabled,
        .get_iobase = pc87303_fdc_iobase,
        .get_irq = pc87303_fdc_irq,
    };
    /* The IDE interface is a buffer and two chip selects: not modelled */
    sc->ide.count = 0;
}

static const TypeInfo pc87303_type_info = {
    .name = TYPE_PC87303,
    .parent = TYPE_ISA_SUPERIO,
    .instance_size = sizeof(PC87303State),
    .class_init = pc87303_class_init,
};

static void pc87303_register_types(void)
{
    type_register_static(&pc87303_type_info);
}

type_init(pc87303_register_types)
