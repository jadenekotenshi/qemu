/*
 * Motorola MC88200 cache and memory management unit (CMMU)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifndef HW_M88K_MC88200_H
#define HW_M88K_MC88200_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_MC88200 "mc88200"
OBJECT_DECLARE_SIMPLE_TYPE(MC88200State, MC88200)

/* Eight entries for software, and two that are hard-wired */
#define MC88200_NR_BATC         10

#define MC88200_CACHE_SETS      256
#define MC88200_CACHE_LINES     4
#define MC88200_CACHE_WORDS     4

/* P bus fault status register: the fault code */
#define PFSR_SUCCESS            (0 << 16)
#define PFSR_BUS_ERROR          (3 << 16)
#define PFSR_SEGMENT_FAULT      (4 << 16)
#define PFSR_PAGE_FAULT         (5 << 16)
#define PFSR_SUPERVISOR         (6 << 16)
#define PFSR_WRITE              (7 << 16)
#define PFSR_MASK               (7 << 16)

struct MC88200State {
    SysBusDevice parent_obj;

    MemoryRegion iomem;

    /* The CPU on the P bus; its TLB is the page address translation cache */
    CPUState *cpu;
    MMUIdxMap user_idx;
    MMUIdxMap super_idx;

    uint8_t reset_id;           /* from pins of the chip */

    uint32_t idr;
    uint32_t scr;
    uint32_t ssr;
    uint32_t sar;
    uint32_t sctr;
    uint32_t pfsr;
    uint32_t pfar;
    uint32_t sapr;
    uint32_t uapr;
    uint32_t batc[MC88200_NR_BATC];

    /*
     * The cache itself is not modelled. These are only what the diagnostic
     * ports have written to it.
     */
    uint32_t cssp[MC88200_CACHE_SETS];
    uint32_t tag[MC88200_CACHE_SETS * MC88200_CACHE_LINES];
    uint32_t data[MC88200_CACHE_SETS * MC88200_CACHE_LINES *
                  MC88200_CACHE_WORDS];
};

typedef struct MC88200Result {
    hwaddr phys;
    bool writable;              /* without another translation */
    uint32_t status;            /* like SSR */
    uint32_t pfsr;              /* why the translation failed */
    uint32_t pfar;
} MC88200Result;

/* Connect a CMMU to the P bus of a CPU, before the CMMU is realized */
void mc88200_set_cpu(MC88200State *s, CPUState *cpu,
                     MMUIdxMap user_idx, MMUIdxMap super_idx);

/*
 * Translate a logical address. With "debug", nothing in the page tables is
 * changed.
 */
bool mc88200_translate(MC88200State *s, uint32_t addr, bool super, bool write,
                       bool debug, MC88200Result *res);

/* Record a fault for the exception handler */
void mc88200_set_fault(MC88200State *s, uint32_t pfsr, uint32_t pfar);

#endif
