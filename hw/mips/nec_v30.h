/*
 * nec_v30.h - NEC V30 CPU core: 8086/80186 instructions plus NEC extensions
 *
 * Plain C, no dependencies. The core knows nothing about the machine: all
 * memory, I/O and interrupt-acknowledge traffic goes through v30_bus.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef NEC_V30_H
#define NEC_V30_H

#include <stdint.h>

enum { V30_AX, V30_CX, V30_DX, V30_BX, V30_SP, V30_BP, V30_SI, V30_DI };
enum { V30_ES, V30_CS, V30_SS, V30_DS };

#define V30_CF 0x0001
#define V30_PF 0x0004
#define V30_AF 0x0010
#define V30_ZF 0x0040
#define V30_SF 0x0080
#define V30_TF 0x0100
#define V30_IF 0x0200
#define V30_DF 0x0400
#define V30_OF 0x0800

typedef struct v30_bus {
    void *opaque;
    uint8_t  (*mem_read8)(void *opaque, uint32_t addr);
    void     (*mem_write8)(void *opaque, uint32_t addr, uint8_t val);
    uint8_t  (*io_read8)(void *opaque, uint16_t port);
    void     (*io_write8)(void *opaque, uint16_t port, uint8_t val);
    uint16_t (*io_read16)(void *opaque, uint16_t port);   /* even ports only */
    void     (*io_write16)(void *opaque, uint16_t port, uint16_t val);
    int      (*irq_ack)(void *opaque);                     /* gives a vector */
    void     (*log)(void *opaque, const char *msg);        /* may be NULL */
} v30_bus;

typedef struct v30 {
    uint16_t r[8];          /* AX CX DX BX SP BP SI DI */
    uint16_t s[4];          /* ES CS SS DS */
    uint16_t ip;
    uint16_t flags;         /* without the bits that always read as one */

    int irq;                /* level of the INT input */
    int nmi_pending;
    int halted;
    int inhibit;            /* no interrupt before the next instruction */
    int stop;               /* set when the core meets something it cannot do */

    uint64_t insns;
    uint64_t cycles;
    v30_bus bus;

    /* address of the instruction being executed, for messages */
    uint16_t op_cs, op_ip;

    /* decoder state, valid during one instruction */
    int seg_ovr;
    int rep;
    int cyc;
    uint8_t modrm;
    int ea_reg;
    int ea_seg;
    uint16_t ea_off;
} v30;

void v30_init(v30 *c, const v30_bus *bus);
void v30_reset(v30 *c);
int  v30_step(v30 *c);              /* one step; returns the cycles used */
void v30_set_irq(v30 *c, int level);
void v30_nmi(v30 *c);
uint16_t v30_flags(const v30 *c);   /* flags as PUSHF would store them */

#endif
