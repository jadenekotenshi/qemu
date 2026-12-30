#ifndef HW_I8259_H
#define HW_I8259_H

#include "hw/intc/intc.h"

/* i8259.c */

typedef struct I8259PICState I8259PICState;

extern I8259PICState *isa_pic;

/*
 * i8259_init()
 *
 * Create a i8259 device on an ISA @bus,
 * connect its output to @parent_irq_in,
 * return an (allocated) array of 16 input IRQs.
 */
qemu_irq *i8259_init(ISABus *bus, qemu_irq parent_irq_in);

/*
 * i8259_init_pair()
 *
 * As i8259_init(), but leave the isa_pic global alone, for a board with
 * more than one PIC pair.  If @pic is not NULL, return the pair through it,
 * for pic_read_irq() and pic_get_output().
 */
qemu_irq *i8259_init_pair(ISABus *bus, qemu_irq parent_irq_in,
                          I8259PICState **pic);
qemu_irq *kvm_i8259_init(ISABus *bus);
int pic_get_output(I8259PICState *s);
int pic_read_irq(I8259PICState *s);

/*
 * i8259_end_of_interrupt()
 *
 * End the in-service request that pic_read_irq() returned in @intno, as
 * a specific end of interrupt would.  For a cascaded request the slave
 * is cleared first, then the master's cascade input.
 */
void i8259_end_of_interrupt(I8259PICState *s, int intno);

/*
 * Drop the master's latched cascade request when the slave withdraws it
 * before it is serviced.
 */
void i8259_set_cascade_drop(I8259PICState *s, bool enabled);
void i8259_pic_print_info(InterruptStatsProvider *obj, GString *buf);

#endif
