/*
 * NeXT NBIC, the NeXTbus interface of the 68040 cube's CPU board
 *
 * Based on the Previous emulator's nbic.c (GPL-2.0-or-later).
 *
 * The CPU writes the board's ID and the control register at 0x02020000;
 * the bus sees the ID, a byte in each long, at the end of the slot's
 * space, with the interrupt status and mask before it. Nothing on the bus
 * interrupts through this one: the boards have their own.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "hw/core/resettable.h"
#include "hw/m68k/next-nbic.h"
#include "migration/vmstate.h"

static MemTxResult next_nbic_regs_read(void *opaque, hwaddr addr,
                                       uint64_t *data, unsigned size,
                                       MemTxAttrs attrs)
{
    NeXTNBICState *s = opaque;

    /* the ID is write only here */
    if (addr >= 4) {
        *data = 0;
        return MEMTX_DECODE_ERROR;
    }
    *data = extract32(s->control, 24 - addr * 8, 8);
    return MEMTX_OK;
}

static MemTxResult next_nbic_regs_write(void *opaque, hwaddr addr,
                                        uint64_t val, unsigned size,
                                        MemTxAttrs attrs)
{
    NeXTNBICState *s = opaque;
    uint32_t *reg = addr < 4 ? &s->control : &s->id;

    *reg = deposit32(*reg, 24 - (addr & 3) * 8, 8, val);
    return MEMTX_OK;
}

static const MemoryRegionOps next_nbic_regs_ops = {
    .read_with_attrs = next_nbic_regs_read,
    .write_with_attrs = next_nbic_regs_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
    .endianness = DEVICE_BIG_ENDIAN,
};

static MemTxResult next_nbic_slot_read(void *opaque, hwaddr addr,
                                       uint64_t *data, unsigned size,
                                       MemTxAttrs attrs)
{
    NeXTNBICState *s = opaque;

    *data = 0;
    if (addr == 4) {
        *data = s->int_mask;
    } else if (addr >= 8 && !(addr & 3)) {
        *data = extract32(s->id, 24 - (addr - 8) * 2, 8);
    }
    return MEMTX_OK;
}

static MemTxResult next_nbic_slot_write(void *opaque, hwaddr addr,
                                        uint64_t val, unsigned size,
                                        MemTxAttrs attrs)
{
    NeXTNBICState *s = opaque;

    if (addr < 4 || addr > 7) {
        return MEMTX_DECODE_ERROR;
    }
    if (addr == 4) {
        s->int_mask = val;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps next_nbic_slot_ops = {
    .read_with_attrs = next_nbic_slot_read,
    .write_with_attrs = next_nbic_slot_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
    .endianness = DEVICE_BIG_ENDIAN,
};

static void next_nbic_reset_hold(Object *obj, ResetType type)
{
    NeXTNBICState *s = NEXT_NBIC(obj);

    s->control = 0;
    s->id = 0;
    s->int_mask = 0;
}

static void next_nbic_init(Object *obj)
{
    NeXTNBICState *s = NEXT_NBIC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->regs, obj, &next_nbic_regs_ops, s,
                          "next.nbic", NEXT_NBIC_REGS_SIZE);
    sysbus_init_mmio(sbd, &s->regs);
    memory_region_init_io(&s->slot, obj, &next_nbic_slot_ops, s,
                          "next.nbic.slot", NEXT_NBIC_SLOT_SIZE);
    sysbus_init_mmio(sbd, &s->slot);
}

static const VMStateDescription vmstate_next_nbic = {
    .name = "next-nbic",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(control, NeXTNBICState),
        VMSTATE_UINT32(id, NeXTNBICState),
        VMSTATE_UINT8(int_mask, NeXTNBICState),
        VMSTATE_END_OF_LIST()
    }
};

static void next_nbic_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "NeXTbus interface of the NeXTcube";
    dc->vmsd = &vmstate_next_nbic;
    dc->user_creatable = false;
    rc->phases.hold = next_nbic_reset_hold;
}

static const TypeInfo next_nbic_info = {
    .name = TYPE_NEXT_NBIC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(NeXTNBICState),
    .instance_init = next_nbic_init,
    .class_init = next_nbic_class_init,
};

static void next_nbic_register_types(void)
{
    type_register_static(&next_nbic_info);
}

type_init(next_nbic_register_types)
