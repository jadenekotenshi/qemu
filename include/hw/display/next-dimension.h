/*
 * NeXTdimension colour graphics board
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_NEXT_DIMENSION_H
#define HW_DISPLAY_NEXT_DIMENSION_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_NEXT_DIMENSION "next-dimension"
OBJECT_DECLARE_SIMPLE_TYPE(NeXTDimensionState, NEXT_DIMENSION)

/*
 * Memory regions: 0 is the board's space, 256 MB at the slot's number times
 * 256 MB; 1 is the slot's space, 16 MB at 0xf0000000 plus the slot's number
 * times 16 MB. IRQ 0 is the NeXTbus interrupt.
 */

#endif /* HW_DISPLAY_NEXT_DIMENSION_H */
