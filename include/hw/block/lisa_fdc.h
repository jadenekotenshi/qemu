/*
 * Apple Lisa floppy disk controller: a 6504 running the I/O ROM
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_BLOCK_LISA_FDC_H
#define HW_BLOCK_LISA_FDC_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"
#include "hw/misc/m6502.h"
#include "system/block-backend.h"
#include "qom/object.h"

#define TYPE_LISA_FDC "lisa-fdc"
OBJECT_DECLARE_SIMPLE_TYPE(LisaFDCState, LISA_FDC)

enum {
    LISA_DRIVE_NONE = 0,
    LISA_DRIVE_TWIGGY = 1,
    LISA_DRIVE_SONY = 2,    /* 400K, single sided */
};

/*
 * A device that never answers leaves the 68000 waiting until the board's
 * bus timeout gives it a bus error: 30-300 us, the hardware manual says,
 * and LisaTest's CPUERR measures it in that range.
 */
#define LISA_BUS_TIMEOUT_NS (250 * SCALE_US)

#define LISA_FDC_DRIVES 2
#define LISA_FDC_RAM    1024
#define LISA_FDC_ROM    4096

typedef struct LisaFDCState LisaFDCState;

typedef struct LisaFloppy {
    LisaFDCState *fdc;
    BlockBackend *blk;
    uint32_t type;

    /* the medium: data and 12-byte tags of every sector, in memory */
    bool inserted;
    bool wprot;
    bool dc42;              /* the image is a DiskCopy 4.2 file */
    bool tagged;            /* the image keeps each sector's tag (.aif) */
    uint8_t format;         /* the DC42 format byte, also in the headers */
    uint32_t sectors;
    uint8_t *data;
    uint8_t *tags;
    bool tags_present;      /* the image file holds the tags */

    /* the drive */
    int cyl;
    bool side;
    bool dir_down;          /* step towards track 0 */
    bool motor;
    bool dskchg;            /* set when a disk was inserted */
    bool tray_open;         /* no disk in the slot: one can go in */
    bool eject_button;      /* a Twiggy's eject button is held */

    /* a Twiggy: its head carriage, spindle speed and turning */
    int hstep;              /* the carriage, in half steps of the stepper */
    uint8_t speed;          /* the speed code shifted in */
    double turns;           /* how far the spindle has turned... */
    int64_t turns_cycles;   /* ...at this 6504 cycle */

    /* the track under the head, as nibbles */
    uint8_t *track;
    uint32_t track_len;
    int track_cyl, track_side;
    bool track_dirty;

    /* for the saved state */
    uint64_t turns_bits;
    uint32_t track_saved_len;
    bool reload;            /* read the medium again before running */
} LisaFloppy;

struct LisaFDCState {
    SysBusDevice parent_obj;

    MemoryRegion ram_io;    /* the shared RAM as the 68000 sees it */
    qemu_irq fdir;          /* the interrupt to the 68000 */
    qemu_irq diag;          /* DSKDIAG: the self test passed */
    qemu_irq bus_timeout;   /* the 68000's access timed out */

    /* properties */
    char *romfile;
    char *pramfile;         /* the parameter memory, kept across runs */
    QEMUTimer *pram_timer;
    uint32_t drive_type;

    M6502 cpu;
    uint8_t ram[LISA_FDC_RAM];
    uint8_t rom[LISA_FDC_ROM];
    int64_t epoch_ns;       /* virtual time of the 6504's cycle 0 */
    QEMUTimer *timer;
    VMChangeStateEntry *vmsentry;

    /* the latches */
    uint16_t latch;
    uint8_t phases;         /* PH0..PH3 */
    bool hds;
    bool q6, q7;
    uint8_t sel;            /* DR1 | DR2 << 1 */
    uint8_t speed;          /* the Sony motor speed, shifted in on MT1 */

    /* the Lisa 2/10's IWM */
    bool iwm;
    bool iwm_enable, iwm_select;
    uint8_t iwm_mode;

    /* the data path */
    int64_t last_read_pos;
    int64_t write_pos;
    uint8_t data_latch;

    LisaFloppy drive[LISA_FDC_DRIVES];
};

#endif
