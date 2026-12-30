/*
 * A plug-in SBus card: its slot, its FCode PROM, its DMA and its interrupts
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SBUS_SBUS_CARD_H
#define HW_SBUS_SBUS_CARD_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_SBUS_CARD "sbus-card"
OBJECT_DECLARE_TYPE(SBusCard, SBusCardClass, SBUS_CARD)

#define SBUS_SLOT_SIZE      0x10000000
#define SBUS_SLOT_AUTO      UINT32_MAX
#define SBUS_LEVELS         7

/*
 * MMIO region 0 is the slot. The interrupt outputs 0 to 6 are the SBus
 * levels 1 to 7. The machine sets "slot" and "dma-mr" before the realize.
 */
struct SBusCard {
    SysBusDevice parent_obj;

    MemoryRegion slot_mr;
    MemoryRegion prom;
    MemoryRegion *dma_mr;       /* what DMA addresses refer to */
    AddressSpace dma_as;
    uint32_t slot;
    bool obp2_intr;             /* "intr" properties, for sun4m */
    const char *bus_path;       /* the bus in OpenBoot's device tree */

    qemu_irq irq[SBUS_LEVELS];
    uint32_t lines[SBUS_LEVELS + 1];    /* by level, a bit for each source */
    GByteArray *fcode;
};

struct SBusCardClass {
    SysBusDeviceClass parent_class;

    /* map the chips into slot_mr and describe them in the FCode */
    void (*card_realize)(SBusCard *card, Error **errp);
};

/* SOURCE (0 to 31) of the card pulls the interrupt line LEVEL (1 to 7) */
void sbus_card_set_irq(SBusCard *card, unsigned source, unsigned level,
                       bool on);
/* the same as an input to connect a chip to */
qemu_irq sbus_card_irq_in(SBusCard *card, unsigned source, unsigned level);

/*
 * The FCode: the first node is open from the start. A sibling closes the
 * open node and opens another one, a child opens one in it.
 */
void sbus_fcode_sibling(SBusCard *card);
void sbus_fcode_child(SBusCard *card);
void sbus_fcode_end_child(SBusCard *card);
void sbus_fcode_name(SBusCard *card, const char *name);
void sbus_fcode_int(SBusCard *card, const char *prop, uint32_t val);
void sbus_fcode_str(SBusCard *card, const char *prop, const char *val);
void sbus_fcode_bytes(SBusCard *card, const char *prop, const uint8_t *val,
                      unsigned len);
void sbus_fcode_flag(SBusCard *card, const char *prop);
/* "reg" out of N (offset, size) pairs */
void sbus_fcode_reg(SBusCard *card, const uint32_t (*regs)[2], unsigned n);
/* the children's "reg" are addresses in the slot too */
void sbus_fcode_ranges(SBusCard *card);
void sbus_fcode_interrupts(SBusCard *card, unsigned level);
/*
 * Make BYTES the smallest burst for 64 bit transfers in "burst-sizes" of the
 * bus itself, its upper half. Solaris on sun4m aligns DMA memory to that, and
 * looks at the lower half only if the upper one is 0. The lower half stays:
 * Solaris refuses drivers whose sizes are not in there.
 * Comes before the card's own "burst-sizes".
 */
void sbus_fcode_bus_min_burst(SBusCard *card, unsigned bytes);
/*
 * Have OpenBoot run a line of Forth when it probes the card. Returns where the
 * text is, for sbus_prom_patch() with one of the same length later on.
 */
unsigned sbus_fcode_evaluate(SBusCard *card, const char *text);
void sbus_prom_patch(SBusCard *card, unsigned pos, const char *text);

#endif
