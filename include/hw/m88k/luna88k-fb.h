/*
 * Frame buffer of the OMRON LUNA-88K
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_M88K_LUNA88K_FB_H
#define HW_M88K_LUNA88K_FB_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

/*
 * MMIO 0 is the board, from 0xb1000000 on, and MMIO 1 the palette chip, at
 * 0xc1000000. The property "planes" is 1, 4 or 8.
 */
#define TYPE_LUNA88K_FB "luna88k-fb"
OBJECT_DECLARE_SIMPLE_TYPE(Luna88kFBState, LUNA88K_FB)

#endif
