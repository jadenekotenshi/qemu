/*
 * HP nereid colour map, on the 98543 topcat and 98550 catseye cards
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * After MAME's nereid.cpp (BSD-3-Clause, Sven Schnelle). 256 colours,
 * then the overlay colours from 0x100. Its registers are the low bytes
 * of 16-bit words; the numbers here count words.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_M68K_HP300_NEREID_H
#define HW_M68K_HP300_NEREID_H

#include "migration/vmstate.h"
#include "ui/pixel_ops.h"

#define NEREID_COLOURS  0x200

typedef struct HPNereid {
    uint8_t cmap[NEREID_COLOURS][3];
    uint8_t red, green, blue;
    uint8_t index, plane_mask, overlay_ctl, overlay_index, a0;
    bool changed;           /* the colours shown changed */
} HPNereid;

enum {
    NEREID_BUSY = 0x01,
    NEREID_A0 = 0x50,
    NEREID_OVERLAY_CTL = 0x51,
    NEREID_INDEX0 = 0x58,
    NEREID_RED = 0x59,
    NEREID_GREEN = 0x5a,
    NEREID_BLUE = 0x5b,
    NEREID_INDEX = 0x5c,
    NEREID_PLANE_MASK = 0x5d,
    NEREID_OVERLAY_INDEX = 0x5e,
    NEREID_REV = 0x5f,
    NEREID_WRITE_STROBE = 0x78,
    NEREID_READ_STROBE = 0x7c,
};

static inline void nereid_reset(HPNereid *n)
{
    memset(n, 0, sizeof(*n));
    n->changed = true;
}

static inline uint16_t nereid_read(HPNereid *n, int reg)
{
    switch (reg & 0x7f) {
    case NEREID_BUSY:
        return 0;
    case NEREID_RED:
        return 0xff00 | n->red;
    case NEREID_GREEN:
        return 0xff00 | n->green;
    case NEREID_BLUE:
        return 0xff00 | n->blue;
    case NEREID_INDEX:
        return 0xff00 | (uint8_t)~n->index;
    case NEREID_INDEX0:
        return 0xff00 | n->index;
    case NEREID_OVERLAY_CTL:
        return 0xff00 | n->overlay_ctl;
    case NEREID_PLANE_MASK:
        return 0xff00 | n->plane_mask;
    case NEREID_A0:
        return 0xff00 | n->a0;
    case NEREID_OVERLAY_INDEX:
        return 0xff00 | n->overlay_index;
    case NEREID_REV:
        return 0xff01;
    }
    return 0xffff;
}

static inline void nereid_write(HPNereid *n, int reg, uint8_t data)
{
    int idx;

    switch (reg & 0x7f) {
    case NEREID_RED:
        n->red = data;
        break;
    case NEREID_GREEN:
        n->green = data;
        break;
    case NEREID_BLUE:
        n->blue = data;
        break;
    case NEREID_INDEX:
        n->index = ~data;
        break;
    case NEREID_INDEX0:
        n->index = data;
        break;
    case NEREID_WRITE_STROBE:
        idx = (n->overlay_index & 8) ?
              0x100 | ((n->overlay_index >> 1) & 3) : n->index;
        n->cmap[idx][0] = n->red;
        n->cmap[idx][1] = n->green;
        n->cmap[idx][2] = n->blue;
        n->changed = true;
        break;
    case NEREID_READ_STROBE:
        n->red = n->cmap[n->index][0];
        n->green = n->cmap[n->index][1];
        n->blue = n->cmap[n->index][2];
        break;
    case NEREID_PLANE_MASK:
        n->plane_mask = data;
        n->changed = true;
        break;
    case NEREID_OVERLAY_CTL:
        n->overlay_ctl = data;
        n->changed = true;
        break;
    case NEREID_A0:
        n->a0 = data;
        break;
    case NEREID_OVERLAY_INDEX:
        n->overlay_index = data;
        break;
    }
}

/* the colour of a pixel, from the video and the overlay planes */
static inline uint32_t nereid_colour(HPNereid *n, uint8_t video, uint8_t ovl)
{
    const uint8_t *rgb;

    ovl &= n->overlay_ctl;
    rgb = ovl ? n->cmap[0x100 | (ovl & n->plane_mask)] :
                n->cmap[video & n->plane_mask];
    return rgb_to_pixel32(rgb[0], rgb[1], rgb[2]);
}

static const VMStateDescription vmstate_hp_nereid = {
    .name = "hp-nereid",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_2DARRAY(cmap, HPNereid, NEREID_COLOURS, 3),
        VMSTATE_UINT8(red, HPNereid),
        VMSTATE_UINT8(green, HPNereid),
        VMSTATE_UINT8(blue, HPNereid),
        VMSTATE_UINT8(index, HPNereid),
        VMSTATE_UINT8(plane_mask, HPNereid),
        VMSTATE_UINT8(overlay_ctl, HPNereid),
        VMSTATE_UINT8(overlay_index, HPNereid),
        VMSTATE_UINT8(a0, HPNereid),
        VMSTATE_END_OF_LIST()
    }
};

#endif
