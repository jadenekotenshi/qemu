/*
 * Apple Lisa video
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_LISA_VIDEO_H
#define HW_DISPLAY_LISA_VIDEO_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_LISA_VIDEO "lisa-video"
OBJECT_DECLARE_SIMPLE_TYPE(LisaVideoState, LISA_VIDEO)

/* One state of the video state machine: 16 pixel clocks */
typedef struct LisaVideoStep {
    uint16_t address;   /* word address in the frame */
    uint8_t counter;    /* horizontal counter, 0..55 on the Lisa */
    uint8_t value;      /* the video state ROM byte */
} LisaVideoStep;

struct LisaVideoState {
    SysBusDevice parent_obj;

    QemuConsole *con;
    qemu_irq vint;

    /* the RAM and where it starts in the 2 MB physical space */
    MemoryRegion *ram;
    uint32_t ram_base;
    uint64_t phys_window;
    uint32_t pixel_clock;

    uint8_t vprom[256];
    LisaVideoStep *steps;
    uint32_t nsteps;
    uint32_t vsint_start;   /* step at which the retrace interrupt starts */
    uint32_t width, height;
    uint8_t sn[2][56];      /* the two halves of the serial number */
    bool sn_valid;

    uint8_t base;           /* video latch: frame at base << 15, LED bit 7 */
    bool vint_raw;
    bool vtmsk;             /* retrace interrupt enabled */
    bool vint_masked;       /* the retrace interrupt line */
    QEMUTimer *timer;

    /* the serial number reader, see lisa_video_sn() */
    int sn_index;
    uint32_t sn_step;

    MemoryRegionSection fbsection;
    bool invalidate;
};

/* Give the video state ROM (256 bytes) before realize */
void lisa_video_set_rom(LisaVideoState *s, const uint8_t *rom);
void lisa_video_set_base(LisaVideoState *s, uint8_t val);
uint8_t lisa_video_get_base(LisaVideoState *s);
void lisa_video_set_vtmsk(LisaVideoState *s, bool enable);
/* bits 2, 4, 5, 6 and 7 of the status register */
uint16_t lisa_video_status(LisaVideoState *s);
/* the serial number bit read in bit 15 of the MMU registers */
bool lisa_video_sn(LisaVideoState *s);

#endif
