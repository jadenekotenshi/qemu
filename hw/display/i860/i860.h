/*
 * Intel i860XR interpreter
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (C) 1995-present Jason Eckhardt (jle@rice.edu)
 *
 * Derived from the i860 emulator in MAME (src/devices/cpu/i860), reworked
 * in C for QEMU: see i860.c.
 */

#ifndef HW_DISPLAY_I860_H
#define HW_DISPLAY_I860_H

#include "fpu/softfloat-types.h"

#define I860_PAGE_BITS      12
#define I860_PAGE_SIZE      (1u << I860_PAGE_BITS)
#define I860_PAGE_MASK      (~(I860_PAGE_SIZE - 1))
#define I860_TLB_SIZE       256

/* PSR */
#define I860_PSR_BR         0x00000001u
#define I860_PSR_BW         0x00000002u
#define I860_PSR_CC         0x00000004u
#define I860_PSR_LCC        0x00000008u
#define I860_PSR_IM         0x00000010u
#define I860_PSR_PIM        0x00000020u
#define I860_PSR_U          0x00000040u
#define I860_PSR_PU         0x00000080u
#define I860_PSR_IT         0x00000100u
#define I860_PSR_IN         0x00000200u
#define I860_PSR_IAT        0x00000400u
#define I860_PSR_DAT        0x00000800u
#define I860_PSR_FT         0x00001000u
#define I860_PSR_DS         0x00002000u
#define I860_PSR_DIM        0x00004000u
#define I860_PSR_TRAPS      0x00001f00u

/* EPSR */
#define I860_EPSR_IL        0x00002000u
#define I860_EPSR_WP        0x00004000u
#define I860_EPSR_INT       0x00020000u
#define I860_EPSR_BE        0x00800000u
#define I860_EPSR_OF        0x01000000u

/* Where traps go, and reset */
#define I860_TRAP_VECTOR    0xffffff00u

/* DIRBASE */
#define I860_DIRBASE_ATE    0x00000001u
#define I860_DIRBASE_ITI    0x00000020u
#define I860_DIRBASE_CS8    0x00000080u

/* FSR */
#define I860_FSR_FZ         0x00000001u
#define I860_FSR_RM         0x0000000cu
#define I860_FSR_SE         0x00000100u
#define I860_FSR_LRP        0x04000000u
#define I860_FSR_IRP        0x08000000u
#define I860_FSR_MRP        0x10000000u
#define I860_FSR_ARP        0x20000000u

/* Control registers, by number */
enum {
    I860_CR_FIR,
    I860_CR_PSR,
    I860_CR_DIRBASE,
    I860_CR_DB,
    I860_CR_FSR,
    I860_CR_EPSR,
    I860_NUM_CR,
};

/*
 * The board around the processor. Addresses are those of a big-endian
 * 64-bit bus: the processor's low byte lane is at address 7.
 */
typedef struct I860BusOps {
    /*
     * The host memory behind a page of 4 kB, or NULL if it is not plain
     * memory. *dirty is set to a byte that writes set to 1, or to NULL.
     */
    uint8_t *(*map)(void *opaque, uint32_t addr, uint8_t **dirty);
    /* accesses of 1, 2 or 4 bytes to everything else */
    uint32_t (*read)(void *opaque, uint32_t addr, unsigned size);
    void (*write)(void *opaque, uint32_t addr, uint32_t val, unsigned size);
    /* an instruction byte in CS8 mode, from the 8-bit boot ROM */
    uint8_t (*fetch8)(void *opaque, uint32_t addr);
} I860BusOps;

/* A pipeline stage; prec is 1 if the value is double */
typedef struct I860Stage {
    uint64_t val;
    uint8_t prec;
} I860Stage;

typedef struct I860TLBEntry {
    uint32_t rtag;
    uint32_t wtag;
    uint32_t pa;
    uint8_t *host;
    uint8_t *dirty;
} I860TLBEntry;

typedef struct I860State {
    uint32_t r[32];
    /* f[n + 1]:f[n] is the double fn, n even */
    uint32_t f[32];
    uint32_t cr[I860_NUM_CR];
    uint32_t pc;
    /* the ROM's cache line that has left CS8 mode, plus 1, or 0 */
    uint32_t cs8_line;

    uint64_t kr;
    uint64_t ki;
    uint64_t t;
    uint64_t merge;
    I860Stage a[3];
    I860Stage m[3];
    I860Stage l[3];
    I860Stage g;

    /* dual-instruction mode, and that it changes after this instruction */
    bool dim;
    bool ds;
    /* the next instruction is in the delay slot of a branch */
    bool delay;
    uint32_t delay_target;
    /* what the branch still does once the delay slot is through */
    bool delay_bla;
    bool delay_lcc;
    bool delay_rte;
    /* the next ld.c of fir gives the trap's address */
    bool fir_trap;
    /* between lock and unlock */
    bool locked;

    /* set from any thread: the INT pin, and that i860_run() should return */
    int pins;

    /* what follows is not part of the processor's state */
    uint32_t trap;
    int jump;
    uint32_t jump_target;
    uint32_t tag_mode;
    /* the same loop came round with nothing changed: see i860_run() */
    bool spinning;
    bool touched;
    uint32_t loop_pc;
    uint32_t loop_count;
    uint32_t loop_r[32];

    uint32_t code_tag;
    uint8_t *code_host;
    I860TLBEntry tlb[I860_TLB_SIZE];

    float_status fp;

    const I860BusOps *ops;
    void *opaque;
} I860State;

void i860_init(I860State *s, const I860BusOps *ops, void *opaque);

/* The RESET pin; with cs8, the processor boots from an 8-bit ROM */
void i860_reset(I860State *s, bool cs8);

/* Bring what is derived from the registers up to date, after a migration */
void i860_post_load(I860State *s);

/* The INT pin, from any thread */
void i860_set_irq(I860State *s, bool level);

/* Make i860_run() return soon, or not start until i860_unkick() */
void i860_kick(I860State *s);
void i860_unkick(I860State *s);

/*
 * Run for about that many clocks, and return how many were used. It
 * returns early with s->spinning set when the program is in a loop that
 * only waits for memory, a register or an interrupt to change.
 */
int i860_run(I860State *s, int clocks);

#endif /* HW_DISPLAY_I860_H */
