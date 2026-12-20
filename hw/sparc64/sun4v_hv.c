/*
 * Native sun4v hypervisor (the "sun4v-ldom" machine): hypercall dispatcher
 *
 * Implements, so far, the CORE_TRAP calls (api_set_version, api_get_version,
 * api_putchar, api_exit), mach_exit, mach_desc, mach_sir, mach_set_watchdog,
 * the console calls (cons_getchar/putchar and the bulk cons_read/cons_write),
 * the CPU calls of a single-CPU domain (cpu_yield, cpu_qconf/qinfo, cpu_myid,
 * cpu_state, cpu_set/get_rtba, cpu_mondo_send, tick/stick NPT), mem_scrub/
 * mem_sync, tod_get/tod_set, soft_state_set/get, the MMU services (TSBs, fault
 * status area, permanent and temporary mappings, demap, mmu_enable) and the
 * the private firmware disk services (fw_disk_*) and the device interrupt
 * calls of API group INTR 1.0 (intr_devino_to_sysino ...
 * intr_settarget).  Every
 * FAST_TRAP call answers EBADTRAP until its API group is negotiated, as on the
 * real hypervisor; other numbers return EBADTRAP in %o0 as the API specifies.
 *
 * Register convention (hypervisor API "Calling convention"): the function
 * number of a FAST_TRAP or CORE_TRAP call is in %o5, arguments are in
 * %o0..%o4, the status is returned in %o0 and further return values in
 * %o1..%o4.  The hyper-fast traps carry their function in the trap number.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "exec/cpu-common.h"
#include "hw/core/cpu.h"
#include "system/memory.h"
#include "system/runstate.h"
#include "system/watchdog.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qemu/thread.h"
#include "hw/sparc/sparc64.h"
#include "hw/sparc/sun4v_hv.h"
#include "hw/sparc/sun4v_md.h"
#include "hw/sparc/sun4v_ldc.h"
#include "hw/sparc/sun4v_vars.h"
#include "hw/block/sun4v_vdisk.h"

#define ARG(env, n)     ((env)->regwptr[WREG_O0 + (n)])
#define RET(env, n, v)  ((env)->regwptr[WREG_O0 + (n)] = (v))

/* API groups offered, with the highest version of each */
static const struct {
    uint32_t group;
    uint16_t major;
    uint16_t minor;
} hv_groups[SUN4V_HV_NGROUPS] = {
    { HV_GRP_SUN4V, 1, 0 },
    { HV_GRP_CORE,  1, 2 },     /* Solaris 10 1/13 asks for CORE 1.2 */
    { HV_GRP_INTR,  1, 0 },     /* 2.0 (cookies) comes with the LDC work */
    { HV_GRP_LDC,   1, 1 },
    { HV_GRP_GLOBAL_DEMAP, 1, 0 },
    { HV_GRP_DIAG,  1, 0 },
};

static int hv_group_index(uint64_t group)
{
    int i;

    for (i = 0; i < SUN4V_HV_NGROUPS; i++) {
        if (hv_groups[i].group == group) {
            return i;
        }
    }
    return -1;
}

/*
 * Which FAST_TRAP functions belong to which API group and from which minor
 * version on (hypervisor API registry, spec 3.0 appendix A.5).  As on the real
 * hypervisor every one of them answers EBADTRAP until its group has been
 * negotiated with api_set_version; the CORE_TRAP calls are always there.
 * Functions that are not listed (the private and test calls) are never gated.
 * mach_suspend, tick_set_npt and stick_set_npt are CORE 1.2 and the diag calls
 * DIAG 1.0 (registry rows 0x181-0x183, 0x200, 0x201).
 */
static const struct {
    uint16_t fn;
    uint32_t group;
    uint8_t major;
    uint8_t minor;
} hv_fn_group[] = {
    { HV_FN_MACH_EXIT,          HV_GRP_CORE, 1, 0 },
    { HV_FN_MACH_DESC,          HV_GRP_CORE, 1, 0 },
    { HV_FN_MACH_SIR,           HV_GRP_CORE, 1, 0 },
    { HV_FN_MACH_SET_WATCHDOG,  HV_GRP_CORE, 1, 1 },
    { HV_FN_MACH_SUSPEND,       HV_GRP_CORE, 1, 2 },
    { HV_FN_CPU_TICK_NPT,       HV_GRP_CORE, 1, 2 },
    { HV_FN_CPU_STICK_NPT,      HV_GRP_CORE, 1, 2 },
    { HV_FN_DIAG_RA2PA,         HV_GRP_DIAG, 1, 0 },
    { HV_FN_DIAG_HEXEC,         HV_GRP_DIAG, 1, 0 },
    { HV_FN_CPU_START,          HV_GRP_CORE, 1, 0 },
    { HV_FN_CPU_STOP,           HV_GRP_CORE, 1, 1 },
    { HV_FN_CPU_YIELD,          HV_GRP_CORE, 1, 0 },
    { HV_FN_CPU_QCONF,          HV_GRP_CORE, 1, 0 },
    { HV_FN_CPU_QINFO,          HV_GRP_CORE, 1, 0 },
    { HV_FN_CPU_MYID,           HV_GRP_CORE, 1, 0 },
    { HV_FN_CPU_STATE,          HV_GRP_CORE, 1, 0 },
    { HV_FN_CPU_SET_RTBA,       HV_GRP_CORE, 1, 0 },
    { HV_FN_CPU_GET_RTBA,       HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_TSB_CTX0,       HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_TSB_CTXNON0,    HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_DEMAP_PAGE,     HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_DEMAP_CTX,      HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_DEMAP_ALL,      HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_GLOBAL_DEMAP_PAGE,   HV_GRP_GLOBAL_DEMAP, 1, 0 },
    { HV_FN_MMU_GLOBAL_DEMAP_CTX,    HV_GRP_GLOBAL_DEMAP, 1, 0 },
    { HV_FN_MMU_GLOBAL_DEMAP_ALL,    HV_GRP_GLOBAL_DEMAP, 1, 0 },
    { HV_FN_MMU_GLOBAL_DEMAP_STATUS, HV_GRP_GLOBAL_DEMAP, 1, 0 },
    { HV_FN_MMU_MAP_PERM_ADDR,  HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_FAULT_AREA_CONF, HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_ENABLE,         HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_UNMAP_PERM_ADDR, HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_TSB_CTX0_INFO,  HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_TSB_CTXNON0_INFO, HV_GRP_CORE, 1, 0 },
    { HV_FN_MMU_FAULT_AREA_INFO, HV_GRP_CORE, 1, 0 },
    { HV_FN_MEM_SCRUB,          HV_GRP_CORE, 1, 0 },
    { HV_FN_MEM_SYNC,           HV_GRP_CORE, 1, 0 },
    { HV_FN_CPU_MONDO_SEND,     HV_GRP_CORE, 1, 0 },
    { HV_FN_TOD_GET,            HV_GRP_CORE, 1, 0 },
    { HV_FN_TOD_SET,            HV_GRP_CORE, 1, 0 },
    { HV_FN_CONS_GETCHAR,       HV_GRP_CORE, 1, 0 },
    { HV_FN_CONS_PUTCHAR,       HV_GRP_CORE, 1, 0 },
    { HV_FN_CONS_READ,          HV_GRP_CORE, 1, 1 },
    { HV_FN_CONS_WRITE,         HV_GRP_CORE, 1, 1 },
    { HV_FN_SOFT_STATE_SET,     HV_GRP_CORE, 1, 0 },
    { HV_FN_SOFT_STATE_GET,     HV_GRP_CORE, 1, 0 },
    { HV_FN_INTR_DEVINO2SYSINO, HV_GRP_INTR, 1, 0 },
    { HV_FN_INTR_GETENABLED,    HV_GRP_INTR, 1, 0 },
    { HV_FN_INTR_SETENABLED,    HV_GRP_INTR, 1, 0 },
    { HV_FN_INTR_GETSTATE,      HV_GRP_INTR, 1, 0 },
    { HV_FN_INTR_SETSTATE,      HV_GRP_INTR, 1, 0 },
    { HV_FN_INTR_GETTARGET,     HV_GRP_INTR, 1, 0 },
    { HV_FN_INTR_SETTARGET,     HV_GRP_INTR, 1, 0 },
    { HV_FN_VINTR_GETCOOKIE,    HV_GRP_INTR, 1, 0 },
    { HV_FN_VINTR_SETCOOKIE,    HV_GRP_INTR, 1, 0 },
    { HV_FN_VINTR_GETENABLED,   HV_GRP_INTR, 1, 0 },
    { HV_FN_VINTR_SETENABLED,   HV_GRP_INTR, 1, 0 },
    { HV_FN_VINTR_GETSTATE,     HV_GRP_INTR, 1, 0 },
    { HV_FN_VINTR_SETSTATE,     HV_GRP_INTR, 1, 0 },
    { HV_FN_VINTR_GETTARGET,    HV_GRP_INTR, 1, 0 },
    { HV_FN_VINTR_SETTARGET,    HV_GRP_INTR, 1, 0 },
    { HV_FN_LDC_TX_QCONF,       HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_TX_QINFO,       HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_TX_GET_STATE,   HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_TX_SET_QTAIL,   HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_RX_QCONF,       HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_RX_QINFO,       HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_RX_GET_STATE,   HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_RX_SET_QHEAD,   HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_SET_MAP_TABLE,  HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_GET_MAP_TABLE,  HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_COPY,           HV_GRP_LDC, 1, 0 },
    { HV_FN_LDC_MAPIN,          HV_GRP_LDC, 1, 1 },
    { HV_FN_LDC_UNMAP,          HV_GRP_LDC, 1, 1 },
    { HV_FN_LDC_REVOKE,         HV_GRP_LDC, 1, 1 },
};

static bool hv_group_ok(Sun4vHv *hv, uint32_t group, unsigned int major,
                        unsigned int minor)
{
    int g = hv_group_index(group);

    return hv->api_ver[g].major == major && hv->api_ver[g].minor >= minor;
}

static bool hv_fn_enabled(Sun4vHv *hv, uint64_t fn)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(hv_fn_group); i++) {
        if (hv_fn_group[i].fn == fn) {
            return hv_group_ok(hv, hv_fn_group[i].group, hv_fn_group[i].major,
                               hv_fn_group[i].minor);
        }
    }
    return true;
}

/* ---- device interrupts (INTR group) ------------------------------------ */

static Sun4vHvIntr *hv_intr_by_sysino(Sun4vHv *hv, uint64_t sysino)
{
    unsigned int i;

    for (i = 0; i < hv->nintr; i++) {
        if (sysino != ~0ULL && hv->intr[i].sysino == sysino) {
            return &hv->intr[i];
        }
    }
    return NULL;
}

static Sun4vHvIntr *hv_intr_by_handle(Sun4vHv *hv, uint64_t devhandle,
                                      uint64_t devino)
{
    unsigned int i;

    for (i = 0; i < hv->nintr; i++) {
        if (hv->intr[i].devhandle == devhandle &&
            hv->intr[i].devino == devino) {
            return &hv->intr[i];
        }
    }
    return NULL;
}

/*
 * Put the report of @s on the dev mondo queue of its target CPU.  Mirrors the
 * real hypervisor's virtual-device nexus: a source that is enabled and idle
 * becomes DELIVERED; if the target has no dev mondo queue configured the
 * report is dropped but the source stays DELIVERED (the guest's enable
 * sequence, setstate(IDLE) then setvalid(1), recovers it); a full queue leaves
 * the source RECEIVED (pending), to be retried when a slot may have freed.
 */
static void hv_intr_generate(Sun4vHv *hv, Sun4vHvIntr *s)
{
    const unsigned int q = HV_QUEUE_DEV_MONDO - HV_QUEUE_CPU_MONDO;
    /* word 0: the guest's cookie, else the sysino (devhandle | devino) */
    uint64_t report[8] = { s->cookie ? s->cookie : s->sysino };
    CPUSPARCState *env = hv->cpu[s->target];

    if (!env) {
        return;
    }
    if (!env->hv_queue[q].entries) {
        s->state = HV_INTR_DELIVERED;
        return;
    }
    s->state = sparc_hv_queue_push(env, q, report) ? HV_INTR_DELIVERED
                                                   : HV_INTR_RECEIVED;
    if (s->state == HV_INTR_RECEIVED && hv->ldc_debug) {
        fprintf(stderr, "intr: dev mondo queue full, source 0x%" PRIx64
                "/%" PRIu64 " waits (RECEIVED)\n",
                (uint64_t)s->devhandle, (uint64_t)s->devino);
    }
}

/* Deliver @s if it is enabled, not already delivered and its pin is high */
static void hv_intr_update(Sun4vHv *hv, Sun4vHvIntr *s)
{
    if (s->state == HV_INTR_DELIVERED || !s->valid ||
        (s->cookie_mode && !s->cookie && !s->sysino_mode)) {
        return;     /* a cookie source with neither a cookie nor sysino use is silent */
    }
    if (s->level(hv, s->opaque)) {
        hv_intr_generate(hv, s);
    } else {
        s->state = HV_INTR_IDLE;        /* nothing left to deliver */
    }
}

static void hv_intr_retry_pending(Sun4vHv *hv)
{
    unsigned int i;

    for (i = 0; i < hv->nintr; i++) {
        if (hv->intr[i].state == HV_INTR_RECEIVED) {
            hv_intr_update(hv, &hv->intr[i]);
        }
    }
}

int sun4v_hv_intr_register(Sun4vHv *hv, uint64_t devhandle, uint32_t devino,
                           bool (*level)(Sun4vHv *hv, void *opaque),
                           void *opaque)
{
    Sun4vHvIntr *s;
    uint64_t sysino = devhandle | devino;

    if (hv->nintr >= SUN4V_HV_MAXINTR || sysino >= 2048 ||
        hv_intr_by_sysino(hv, sysino)) {
        return -1;
    }
    s = &hv->intr[hv->nintr];
    s->devhandle = devhandle;
    s->devino = devino;
    s->sysino = sysino;
    s->level = level;
    s->opaque = opaque;
    return hv->nintr++;
}

int sun4v_hv_intr_register_cookie(Sun4vHv *hv, uint64_t devhandle,
                                  uint32_t devino,
                                  bool (*level)(Sun4vHv *hv, void *opaque),
                                  void *opaque)
{
    Sun4vHvIntr *s;

    if (hv->nintr >= SUN4V_HV_MAXINTR || hv_intr_by_handle(hv, devhandle, devino)) {
        return -1;
    }
    s = &hv->intr[hv->nintr];
    s->devhandle = devhandle;
    s->devino = devino;
    /*
     * Also reachable with the sysino calls, as every virtual device of the
     * real hypervisor is (vdev_devino2vino: devhandle | devino): the Solaris
     * 10 11/06 kernel has no cookies.  Solaris indexes a table of 2048
     * entries with it (spec 6.6.1).
     */
    s->sysino = devhandle | devino;
    if (s->sysino >= 2048 || hv_intr_by_sysino(hv, s->sysino)) {
        s->sysino = ~0ULL;
    }
    s->cookie_mode = true;
    s->level = level;
    s->opaque = opaque;
    return hv->nintr++;
}

void sun4v_hv_intr_update(Sun4vHv *hv, int idx)
{
    hv_intr_update(hv, &hv->intr[idx]);
}

/* intr_devino_to_sysino(devhandle, devino) -> status, sysino */
static void hv_intr_devino2sysino(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t devhandle = ARG(env, 0);
    uint64_t devino = ARG(env, 1);
    unsigned int i;

    for (i = 0; i < hv->nintr; i++) {
        if (hv->intr[i].sysino != ~0ULL && hv->intr[i].devhandle == devhandle &&
            hv->intr[i].devino == devino) {
            RET(env, 0, HV_EOK);
            RET(env, 1, hv->intr[i].sysino);
            return;
        }
    }
    RET(env, 0, HV_EINVAL);
}

/* intr_getenabled(sysino) -> status, enabled */
static void hv_intr_getenabled(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_intr_by_sysino(hv, ARG(env, 0));

    if (!s) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    RET(env, 0, HV_EOK);
    RET(env, 1, s->valid);
}

/* intr_setenabled(sysino, enabled): enabling an idle, asserted source fires */
static void hv_intr_setenabled(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_intr_by_sysino(hv, ARG(env, 0));

    if (!s || ARG(env, 1) > 1) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    s->sysino_mode = true;
    s->valid = ARG(env, 1);
    hv_intr_update(hv, s);
    hv_intr_retry_pending(hv);
    RET(env, 0, HV_EOK);
}

/* intr_getstate(sysino) -> status, state */
static void hv_intr_getstate(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_intr_by_sysino(hv, ARG(env, 0));

    if (!s) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    RET(env, 0, HV_EOK);
    RET(env, 1, s->state);
}

/*
 * intr_setstate(sysino, state): the guest acknowledges with IDLE after its
 * handler ran; if the device still asserts the interrupt it fires again.
 */
static void hv_intr_setstate(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_intr_by_sysino(hv, ARG(env, 0));

    if (!s || ARG(env, 1) > HV_INTR_DELIVERED) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    s->state = ARG(env, 1);
    if (s->state == HV_INTR_IDLE) {
        hv_intr_update(hv, s);
    }
    hv_intr_retry_pending(hv);
    RET(env, 0, HV_EOK);
}

/* intr_gettarget(sysino) -> status, cpuid */
static void hv_intr_gettarget(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_intr_by_sysino(hv, ARG(env, 0));

    if (!s) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    RET(env, 0, HV_EOK);
    RET(env, 1, s->target);
}

/* intr_settarget(sysino, cpuid) */
static void hv_intr_settarget(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_intr_by_sysino(hv, ARG(env, 0));

    if (!s) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    if (ARG(env, 1) >= hv->ncpus || !hv->cpu[ARG(env, 1)]) {
        RET(env, 0, HV_ENOCPU);
        return;
    }
    s->target = ARG(env, 1);
    RET(env, 0, HV_EOK);
}

/*
 * ---- cookie based calls (vintr_*): (devhandle, devino) name the source ----
 * Unknown source => EINVAL; a source that is addressed by sysino (the
 * console) => ENOTSUPPORTED ("(virtual) device does not support cookies").
 */
static Sun4vHvIntr *hv_vintr_lookup(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_intr_by_handle(hv, ARG(env, 0), ARG(env, 1));

    if (!s) {
        RET(env, 0, HV_EINVAL);
    } else if (!s->cookie_mode) {
        RET(env, 0, HV_ENOTSUPPORTED);
        s = NULL;
    }
    return s;
}

static void hv_vintr_getcookie(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_vintr_lookup(hv, env);

    if (s) {
        RET(env, 0, HV_EOK);
        RET(env, 1, s->cookie);
    }
}

/*
 * cookie 0: no cookie and the interrupt is disabled.  Any other value is
 * stored: the spec (16.2.2) lists 1..2047 as EINVAL, but the real
 * hypervisor does not check (OpenSPARC T2 ldc.s ldc_vintr_setcookie: only the
 * ino is validated) and the patched Solaris 10 11/06 kernel (Generic_118833-33)
 * sets cookie = devhandle | devino, a sysino-looking value, to keep its table
 * indexed interrupt code (spec 6.6.2 "backwards compatible manner").
 */
static void hv_vintr_setcookie(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_vintr_lookup(hv, env);
    uint64_t cookie = ARG(env, 2);

    if (!s) {
        return;
    }
    s->cookie = cookie;
    s->sysino_mode = false;             /* the guest speaks cookies */
    if (!cookie) {
        s->valid = false;
    }
    RET(env, 0, HV_EOK);
}

static void hv_vintr_getenabled(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_vintr_lookup(hv, env);

    if (s) {
        RET(env, 0, HV_EOK);
        RET(env, 1, s->valid);
    }
}

static void hv_vintr_setenabled(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_vintr_lookup(hv, env);

    if (!s) {
        return;
    }
    if (ARG(env, 2) > 1) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    s->valid = ARG(env, 2);
    hv_intr_update(hv, s);
    hv_intr_retry_pending(hv);
    RET(env, 0, HV_EOK);
}

static void hv_vintr_getstate(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_vintr_lookup(hv, env);

    if (s) {
        RET(env, 0, HV_EOK);
        RET(env, 1, s->state);
    }
}

static void hv_vintr_setstate(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_vintr_lookup(hv, env);

    if (!s) {
        return;
    }
    if (ARG(env, 2) > HV_INTR_DELIVERED) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    s->state = ARG(env, 2);
    if (s->state == HV_INTR_IDLE) {
        hv_intr_update(hv, s);
    }
    hv_intr_retry_pending(hv);
    RET(env, 0, HV_EOK);
}

static void hv_vintr_gettarget(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_vintr_lookup(hv, env);

    if (s) {
        RET(env, 0, HV_EOK);
        RET(env, 1, s->target);
    }
}

static void hv_vintr_settarget(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vHvIntr *s = hv_vintr_lookup(hv, env);

    if (!s) {
        return;
    }
    if (ARG(env, 2) >= hv->ncpus || !hv->cpu[ARG(env, 2)]) {
        RET(env, 0, HV_ENOCPU);
        return;
    }
    s->target = ARG(env, 2);
    RET(env, 0, HV_EOK);
}

/* ---- console ----------------------------------------------------------- */

static int hv_rx_can_read(void *opaque)
{
    Sun4vHv *hv = opaque;

    return SUN4V_HV_RXQ_SIZE - 1 - ((hv->rx_tail - hv->rx_head) &
                                    (SUN4V_HV_RXQ_SIZE - 1));
}

static void hv_rx_push(Sun4vHv *hv, int16_t c)
{
    if (((hv->rx_tail + 1) & (SUN4V_HV_RXQ_SIZE - 1)) == hv->rx_head) {
        return;                         /* full: drop */
    }
    hv->rxq[hv->rx_tail] = c;
    hv->rx_tail = (hv->rx_tail + 1) & (SUN4V_HV_RXQ_SIZE - 1);
}

/* The console's interrupt pin: input is waiting */
static bool hv_console_level(Sun4vHv *hv, void *opaque)
{
    return hv->rx_head != hv->rx_tail;
}

static void hv_console_input(Sun4vHv *hv)
{
    if (hv->console_intr >= 0) {
        sun4v_hv_intr_update(hv, hv->console_intr);
    }
}

static void hv_rx_read(void *opaque, const uint8_t *buf, int size)
{
    Sun4vHv *hv = opaque;
    int i;

    for (i = 0; i < size; i++) {
        hv_rx_push(hv, buf[i]);
    }
    hv_console_input(hv);
}

static void hv_rx_event(void *opaque, QEMUChrEvent event)
{
    Sun4vHv *hv = opaque;

    if (event == CHR_EVENT_BREAK) {
        hv_rx_push(hv, -1);             /* virtual BREAK */
        hv_console_input(hv);
    }
}

void sun4v_hv_add_cpu(Sun4vHv *hv, CPUSPARCState *env)
{
    unsigned int id = env_cpu(env)->cpu_index;

    g_assert(id < SUN4V_HV_MAXCPUS);
    hv->cpu[id] = env;
    hv->cpu_state[id] = id == 0 ? HV_CPU_STATE_RUNNING : HV_CPU_STATE_STOPPED;
}

/*
 * mach_set_watchdog(timeout_ms) -> status, time_remaining_ms  (CORE 1.1).
 * What the real hypervisor does (T2 hcall_core.s hcall_set_watchdog, spec
 * 12.1.4): 0 disables; the timeout is rounded up to the 1 s resolution; more
 * than the maximum is EINVAL and leaves the timer alone; the previous
 * remaining time is returned either way, rounded up to the resolution.  When
 * the countdown reaches zero the guest is reported to the platform; here
 * that is QEMU's watchdog action (-action watchdog=, reset by default).
 * The countdown runs on the virtual clock, so it stops while the VM does.
 */
static uint64_t hv_wd_remaining_ms(Sun4vHv *hv)
{
    int64_t left;

    if (!hv->wd_armed) {
        return 0;
    }
    left = hv->wd_expire_ns - qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (left <= 0) {
        return 0;
    }
    return DIV_ROUND_UP(left, SUN4V_WATCHDOG_RESOLUTION_MS * SCALE_MS)
           * SUN4V_WATCHDOG_RESOLUTION_MS;
}

static void hv_wd_expire(void *opaque)
{
    Sun4vHv *hv = opaque;

    hv->wd_armed = false;               /* a zero counter is a disabled one */
    warn_report("sun4v-ldom: the guest watchdog expired");
    watchdog_perform_action();
}

static void hv_set_watchdog(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t ms = ARG(env, 0);
    uint64_t left;

    if (!hv->watchdog) {
        RET(env, 0, HV_ENOTSUPPORTED);  /* the MD does not advertise it */
        return;
    }
    left = hv_wd_remaining_ms(hv);
    if (ms > SUN4V_WATCHDOG_MAX_TIMEOUT_MS) {
        RET(env, 0, HV_EINVAL);
        RET(env, 1, left);
        return;
    }
    if (ms == 0) {
        timer_del(hv->wd_timer);
        hv->wd_armed = false;
    } else {
        hv->wd_expire_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
            DIV_ROUND_UP(ms, SUN4V_WATCHDOG_RESOLUTION_MS) *
            SUN4V_WATCHDOG_RESOLUTION_MS * SCALE_MS;
        hv->wd_armed = true;
        timer_mod_ns(hv->wd_timer, hv->wd_expire_ns);
    }
    RET(env, 0, HV_EOK);
    RET(env, 1, left);
}

void sun4v_hv_init(Sun4vHv *hv, Chardev *chr)
{
    hv->wd_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hv_wd_expire, hv);
    hv->console_intr = sun4v_hv_intr_register(hv, SUN4V_MD_VDEVS_CFG,
                                              SUN4V_MD_CONSOLE_INO,
                                              hv_console_level, NULL);
    g_assert(hv->console_intr >= 0);

    if (chr) {
        qemu_chr_fe_init(&hv->console, chr, &error_abort);
        qemu_chr_fe_set_handlers(&hv->console, hv_rx_can_read, hv_rx_read,
                                 hv_rx_event, NULL, hv, NULL, true);
    }
}

void sun4v_hv_set_md(Sun4vHv *hv, const uint8_t *md, size_t len)
{
    hv->md = md;
    hv->md_len = len;
}

void sun4v_hv_reset(Sun4vHv *hv)
{
    unsigned int i;

    memset(hv->api_ver, 0, sizeof(hv->api_ver));
    /* a new guest: CPU 0 runs, every other CPU is stopped (API 3.4) */
    for (i = 0; i < SUN4V_HV_MAXCPUS; i++) {
        hv->cpu_state[i] = i == 0 ? HV_CPU_STATE_RUNNING : HV_CPU_STATE_STOPPED;
    }
    hv->rx_head = hv->rx_tail = 0;
    for (i = 0; i < hv->nintr; i++) {
        hv->intr[i].valid = false;
        hv->intr[i].state = HV_INTR_IDLE;
        hv->intr[i].target = 0;
        hv->intr[i].cookie = 0;
        hv->intr[i].sysino_mode = false;    /* the next guest picks its API */
    }
    hv->soft_state = HV_SIS_TRANSITION;
    memset(hv->soft_desc, 0, sizeof(hv->soft_desc));
    timer_del(hv->wd_timer);            /* the new guest starts unwatched */
    hv->wd_armed = false;
    sun4v_ldc_reset(hv);
}

/* cons_getchar: -> status, character (-1 = BREAK) */
static void hv_cons_getchar(Sun4vHv *hv, CPUSPARCState *env)
{
    if (hv->rx_head == hv->rx_tail) {
        RET(env, 0, HV_EWOULDBLOCK);
        return;
    }
    RET(env, 1, (int64_t)hv->rxq[hv->rx_head]);
    hv->rx_head = (hv->rx_head + 1) & (SUN4V_HV_RXQ_SIZE - 1);
    RET(env, 0, HV_EOK);
}

/* cons_putchar(char): characters 0..255 are valid, -1 is a virtual BREAK */
static void hv_cons_putchar(Sun4vHv *hv, CPUSPARCState *env)
{
    int64_t c = ARG(env, 0);
    uint8_t ch;
    int ret;

    if (c == -1) {
        RET(env, 0, HV_EOK);            /* no BREAK to send to a chardev */
        return;
    }
    if (c < 0 || c > 255) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    if (!qemu_chr_fe_backend_connected(&hv->console)) {
        RET(env, 0, HV_EOK);            /* no console: discard */
        return;
    }
    ch = c;
    ret = qemu_chr_fe_write(&hv->console, &ch, 1);
    /*
     * Only a full backend is worth a retry.  A backend that failed for
     * good (a socket with no client: EIO) never takes the character, and
     * a guest that retries on EWOULDBLOCK, as the firmware does, would
     * spin on it for ever: drop the character, as a UART would.
     */
    if (ret < 0 && errno != EAGAIN) {
        ret = 1;
    }
    RET(env, 0, ret == 1 ? HV_EOK : HV_EWOULDBLOCK);
}

/* ---- core ------------------------------------------------------------- */

/* api_set_version(group, major, minor) -> status, actual minor */
static void hv_api_set_version(Sun4vHv *hv, CPUSPARCState *env)
{
    int i = hv_group_index(ARG(env, 0));
    uint64_t major = ARG(env, 1);
    uint64_t minor = ARG(env, 2);

    if (i < 0 || (hv_groups[i].group == HV_GRP_GLOBAL_DEMAP && hv->ncpus > 1)) {
        /*
         * An unknown group.  The global demap group is not offered to a
         * domain with more than one CPU: the demaps would have to reach
         * the other CPUs' MMU state from this thread (register item D3b);
         * the group is optional and a guest falls back to demaps by
         * cross-call, which is what Solaris does.
         */
        RET(env, 0, HV_EINVAL);
        return;
    }
    if (major == 0) {                   /* return the group to "not set" */
        hv->api_ver[i].major = 0;
        hv->api_ver[i].minor = 0;
        RET(env, 0, HV_EOK);
        RET(env, 1, 0);
        return;
    }
    if (major != hv_groups[i].major) {
        RET(env, 0, HV_ENOTSUPPORTED);  /* known group, unsupported major */
        return;
    }
    /* Emulate exactly the version asked for when it is not newer than ours */
    hv->api_ver[i].major = major;
    hv->api_ver[i].minor = MIN(minor, hv_groups[i].minor);
    RET(env, 0, HV_EOK);
    RET(env, 1, hv->api_ver[i].minor);
}

/* api_get_version(group) -> status, major, minor */
static void hv_api_get_version(Sun4vHv *hv, CPUSPARCState *env)
{
    int i = hv_group_index(ARG(env, 0));

    if (i < 0 || hv->api_ver[i].major == 0) {
        RET(env, 0, HV_EINVAL);         /* no version set (or no such group) */
        RET(env, 1, 0);
        RET(env, 2, 0);
        return;
    }
    RET(env, 0, HV_EOK);
    RET(env, 1, hv->api_ver[i].major);
    RET(env, 2, hv->api_ver[i].minor);
}

/* mach_exit(exit_code): stops the domain; there is no service entity here */
static void hv_mach_exit(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t code = ARG(env, 0);

    if (code) {
        info_report("sun4v-ldom: mach_exit(0x%" PRIx64 ")", code);
    }
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
}

/* mach_sir: software initiated reset, memory preserved */
static void hv_mach_sir(Sun4vHv *hv, CPUSPARCState *env)
{
    hv->sir_requested = true;
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

/* ---- CPU, memory, time, soft state ------------------------------------- */

/* Is [ra, ra + len) inside the partition RAM? */
bool sun4v_hv_ra_ok(Sun4vHv *hv, uint64_t ra, uint64_t len)
{
    return ra >= hv->ra_base && len <= hv->ram_size &&
           ra - hv->ra_base <= hv->ram_size - len;
}

static bool hv_ra_ok(Sun4vHv *hv, uint64_t ra, uint64_t len)
{
    return sun4v_hv_ra_ok(hv, ra, len);
}

/*
 * mach_desc(buffer, length) -> status, actual length: copy the machine
 * description; EINVAL (with the real size in ret1) when length is too small,
 * so that a call with length 0 sizes the buffer.
 */
static void hv_mach_desc(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t buf = ARG(env, 0);
    uint64_t len = ARG(env, 1);

    RET(env, 1, hv->md_len);
    if (buf & 15) {
        RET(env, 0, HV_EBADALIGN);
        return;
    }
    if (len < hv->md_len) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    if (!hv_ra_ok(hv, buf, hv->md_len)) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    address_space_write(env_cpu(env)->as, buf, MEMTXATTRS_UNSPECIFIED,
                        hv->md, hv->md_len);
    RET(env, 0, HV_EOK);
}

/*
 * cons_read(raddr, size) -> status, count | -1 (BREAK).  Moves the waiting
 * input characters, up to @size and up to the next BREAK, into guest memory.
 * A BREAK is reported alone in ret1 (the binary's hv_cnread wrapper and
 * FWARC 2006/323 agree; BREAK and HUP never go in the status).
 */
static void hv_cons_read(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t raddr = ARG(env, 0);
    uint64_t size = ARG(env, 1);
    uint8_t buf[256];
    uint64_t n = 0;

    if (size > sizeof(buf)) {
        size = sizeof(buf);             /* partial reads are allowed */
    }
    if (!hv_ra_ok(hv, raddr, size)) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    if (hv->rx_head == hv->rx_tail) {
        RET(env, 0, HV_EWOULDBLOCK);
        return;
    }
    if (hv->rxq[hv->rx_head] < 0) {     /* BREAK first: report just that */
        hv->rx_head = (hv->rx_head + 1) & (SUN4V_HV_RXQ_SIZE - 1);
        RET(env, 0, HV_EOK);
        RET(env, 1, -1);
        return;
    }
    while (n < size && hv->rx_head != hv->rx_tail &&
           hv->rxq[hv->rx_head] >= 0) {
        buf[n++] = hv->rxq[hv->rx_head];
        hv->rx_head = (hv->rx_head + 1) & (SUN4V_HV_RXQ_SIZE - 1);
    }
    if (n) {
        address_space_write(env_cpu(env)->as, raddr, MEMTXATTRS_UNSPECIFIED,
                            buf, n);
    }
    RET(env, 0, HV_EOK);
    RET(env, 1, n);
}

/* cons_write(raddr, size) -> status, count written (may be fewer) */
static void hv_cons_write(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t raddr = ARG(env, 0);
    uint64_t size = ARG(env, 1);
    uint8_t buf[256];
    int ret;

    if (size > sizeof(buf)) {
        size = sizeof(buf);
    }
    if (!hv_ra_ok(hv, raddr, size)) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    if (!size) {
        RET(env, 0, HV_EOK);
        RET(env, 1, 0);
        return;
    }
    if (!qemu_chr_fe_backend_connected(&hv->console)) {
        RET(env, 0, HV_EOK);            /* no console: discard */
        RET(env, 1, size);
        return;
    }
    address_space_read(env_cpu(env)->as, raddr, MEMTXATTRS_UNSPECIFIED,
                       buf, size);
    ret = qemu_chr_fe_write(&hv->console, buf, size);
    if (ret < 0 && errno != EAGAIN) {
        ret = size;                     /* backend failed for good: drop */
    }
    if (ret <= 0) {
        RET(env, 0, HV_EWOULDBLOCK);    /* nothing was written */
        return;
    }
    RET(env, 0, HV_EOK);
    RET(env, 1, ret);
}

static bool hv_test_level(Sun4vHv *hv, void *opaque)
{
    return hv->test_level;
}

void sun4v_hv_debug_enable(Sun4vHv *hv)
{
    hv->debug = true;
    hv->test_intr = sun4v_hv_intr_register_cookie(hv, SUN4V_MD_CHANNEL_DEVICES_CFG,
                                                  0, hv_test_level, NULL);
}

/* test-only: raise / drop the pin of the test channel */
static void hv_test_chan_pin(Sun4vHv *hv, CPUSPARCState *env)
{
    if (!hv->debug) {
        RET(env, 0, HV_EBADTRAP);
        return;
    }
    hv->test_level = ARG(env, 0) != 0;
    if (hv->test_intr >= 0) {
        sun4v_hv_intr_update(hv, hv->test_intr);
    }
    RET(env, 0, HV_EOK);
}

/* test-only: act as if the host had typed @o0 (0..255) or sent a BREAK (-1) */
static void hv_test_cons_inject(Sun4vHv *hv, CPUSPARCState *env)
{
    int64_t c = ARG(env, 0);

    if (!hv->debug) {
        RET(env, 0, HV_EBADTRAP);
        return;
    }
    if (c < -1 || c > 255) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    hv_rx_push(hv, c);
    hv_console_input(hv);
    RET(env, 0, HV_EOK);
}

static const uint8_t hv_q_max_bits[SPARC_HV_NQUEUES] = {
    SUN4V_Q_BITS_CPU_MONDO, SUN4V_Q_BITS_DEV_MONDO,
    SUN4V_Q_BITS_RESUMABLE, SUN4V_Q_BITS_NONRESUMABLE,
};

/* cpu_qconf(queue, base_raddr, nentries) -> status */
static void hv_cpu_qconf(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t q = ARG(env, 0);
    uint64_t base = ARG(env, 1);
    uint64_t n = ARG(env, 2);

    if (q < HV_QUEUE_CPU_MONDO || q > HV_QUEUE_NONRESUMABLE) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    q -= HV_QUEUE_CPU_MONDO;
    if (n == 0) {                       /* unconfigure */
        sparc_hv_queue_config(env, q, 0, 0);
        RET(env, 0, HV_EOK);
        return;
    }
    if (n < 2 || (n & (n - 1)) || n > (1ULL << hv_q_max_bits[q])) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    if (!hv_ra_ok(hv, base, n * 64)) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    if (base & (n * 64 - 1)) {          /* aligned to the queue size */
        RET(env, 0, HV_EBADALIGN);
        return;
    }
    sparc_hv_queue_config(env, q, base, n);
    RET(env, 0, HV_EOK);
}

/* cpu_qinfo(queue) -> status, base_raddr, nentries */
static void hv_cpu_qinfo(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t q = ARG(env, 0);

    if (q < HV_QUEUE_CPU_MONDO || q > HV_QUEUE_NONRESUMABLE) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    q -= HV_QUEUE_CPU_MONDO;
    RET(env, 0, HV_EOK);
    RET(env, 1, env->hv_queue[q].base);
    RET(env, 2, env->hv_queue[q].entries);
}

/* cpu_set_rtba(rtba) -> status, previous rtba */
static void hv_cpu_set_rtba(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t rtba = ARG(env, 0);

    if (rtba & 0xff) {                  /* 256-byte aligned */
        RET(env, 0, HV_EBADALIGN);
        return;
    }
    if (!hv_ra_ok(hv, rtba, 1)) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    RET(env, 1, env->hv_rtba);
    env->hv_rtba = rtba;
    RET(env, 0, HV_EOK);
}

/* cpu_yield: suspend until an event that would raise a disrupting trap */
static void hv_cpu_yield(Sun4vHv *hv, CPUSPARCState *env)
{
    CPUState *cs = env_cpu(env);

    RET(env, 0, HV_EOK);
    if (sparc_hv_irq_pending(env)) {
        return;                         /* something is pending: no wait */
    }
    /* sparc64_cpu_set_ivec_irq(), the timers and queue producers clear it */
    cs->halted = 1;
    cpu_exit(cs);
}

/*
 * cpu_start(cpuid, pc, rtba, arg) / cpu_stop(cpuid)  (API 13.2.1, 13.2.2).
 * The target CPU is set up in its own context (async_run_on_cpu, the way QEMU
 * powers on an Arm CPU): the hypercall only checks, marks the state and queues
 * the work.  A start or a stop that is under way reads as "running".
 */
typedef struct HvCpuStart {
    Sun4vHv *hv;
    uint64_t pc, rtba, arg;
} HvCpuStart;

static void hv_cpu_start_work(CPUState *cs, run_on_cpu_data data)
{
    HvCpuStart *a = data.host_ptr;
    CPUSPARCState *env = cpu_env(cs);

    cpu_reset(cs);
    sparc_hv_native_start(env, a->hv->ra_base, a->hv->ram_size, a->pc,
                          a->rtba, a->arg);
    a->hv->cpu_state[cs->cpu_index] = HV_CPU_STATE_RUNNING;
    cs->halted = 0;
    g_free(a);
}

static void hv_cpu_stop_work(CPUState *cs, run_on_cpu_data data)
{
    Sun4vHv *hv = data.host_ptr;

    cpu_reset(cs);
    sparc64_cpu_stop_timers(SPARC_CPU(cs));
    sparc_hv_native_stop(cpu_env(cs), hv->ra_base, hv->ram_size);
    hv->cpu_state[cs->cpu_index] = HV_CPU_STATE_STOPPED;
}

static void hv_cpu_start(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t id = ARG(env, 0), pc = ARG(env, 1), rtba = ARG(env, 2);
    HvCpuStart *a;

    if (id >= hv->ncpus) {
        RET(env, 0, HV_ENOCPU);
    } else if (!hv_ra_ok(hv, pc, 4) || !hv_ra_ok(hv, rtba, 1)) {
        RET(env, 0, HV_ENORADDR);
    } else if ((pc & 3) || (rtba & 0xff)) {
        RET(env, 0, HV_EBADALIGN);
    } else if (!hv->cpu[id]) {
        RET(env, 0, HV_ENOCPU);
    } else if (hv->cpu_state[id] != HV_CPU_STATE_STOPPED) {
        RET(env, 0, HV_EINVAL);         /* the target must be stopped */
    } else {
        a = g_new0(HvCpuStart, 1);
        a->hv = hv;
        a->pc = pc;
        a->rtba = rtba;
        a->arg = ARG(env, 3);
        hv->cpu_state[id] = HV_CPU_STATE_STARTING;
        async_run_on_cpu(env_cpu(hv->cpu[id]), hv_cpu_start_work,
                         RUN_ON_CPU_HOST_PTR(a));
        RET(env, 0, HV_EOK);
    }
}

static void hv_cpu_stop(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t id = ARG(env, 0);

    if (id >= hv->ncpus) {
        RET(env, 0, HV_ENOCPU);
    } else if (id == env_cpu(env)->cpu_index) {
        RET(env, 0, HV_EINVAL);         /* not the current CPU */
    } else if (!hv->cpu[id]) {
        RET(env, 0, HV_ENOCPU);
    } else if (hv->cpu_state[id] == HV_CPU_STATE_STARTING ||
               hv->cpu_state[id] == HV_CPU_STATE_STOPPING) {
        RET(env, 0, HV_EWOULDBLOCK);    /* in transition: try again */
    } else if (hv->cpu_state[id] != HV_CPU_STATE_RUNNING) {
        RET(env, 0, HV_EINVAL);
    } else {
        hv->cpu_state[id] = HV_CPU_STATE_STOPPING;
        async_run_on_cpu(env_cpu(hv->cpu[id]), hv_cpu_stop_work,
                         RUN_ON_CPU_HOST_PTR(hv));
        RET(env, 0, HV_EOK);
    }
}

/* cpu_mondo_send(cpulist, data): a one-CPU domain has nobody to send to */
/*
 * cpu_mondo_send(ncpus, cpulist, data)  (API 13.2.8; T2 hcall_core.s).
 * Walks the list in order, as the real hypervisor does, so an error leaves the
 * entries before it delivered: 0xffff entries are skipped, an unknown CPU is
 * ENOCPU, the caller itself EINVAL, a CPU in error ECPUERROR.  A delivered
 * entry is overwritten with 0xffff in the guest's list.  A target that cannot
 * take the mondo right now (its CPU mondo queue is not configured, or full)
 * keeps its entry and makes the call return EWOULDBLOCK at the end, so the
 * guest retries with the same list (Solaris send_one_mondo()).
 */
static void hv_cpu_mondo_send(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t ncpus = ARG(env, 0);
    uint64_t list = ARG(env, 1);
    uint64_t data = ARG(env, 2);
    CPUState *cs = env_cpu(env);
    uint64_t report[8];
    uint64_t i;
    bool blocked = false;
    int k;

    if ((data & 63) || (list & 1)) {
        RET(env, 0, HV_EBADALIGN);
        return;
    }
    if (!hv_ra_ok(hv, data, 64) || ncpus > hv->ram_size / 2 ||
        !hv_ra_ok(hv, list, ncpus * 2)) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    for (k = 0; k < 8; k++) {
        uint64_t w;

        address_space_read(cs->as, data + k * 8,
                           MEMTXATTRS_UNSPECIFIED, &w, sizeof(w));
        report[k] = be64_to_cpu(w);
    }
    for (i = 0; i < ncpus; i++) {
        uint16_t id;
        CPUSPARCState *tenv;

        address_space_read(cs->as, list + i * 2,
                           MEMTXATTRS_UNSPECIFIED, &id, sizeof(id));
        id = be16_to_cpu(id);
        if (id == 0xffff) {
            continue;                   /* already delivered */
        }
        tenv = id < hv->ncpus ? hv->cpu[id] : NULL;
        if (!tenv) {
            RET(env, 0, HV_ENOCPU);
            return;
        }
        if (id == cs->cpu_index) {
            RET(env, 0, HV_EINVAL);     /* the list includes the caller */
            return;
        }
        if (hv->cpu_state[id] == HV_CPU_STATE_ERROR) {
            RET(env, 0, HV_ECPUERROR);
            return;
        }
        if (sparc_hv_queue_push(tenv, 0,
                                report)) {
            uint16_t done = cpu_to_be16(0xffff);

            address_space_write(cs->as, list + i * 2,
                                MEMTXATTRS_UNSPECIFIED, &done, sizeof(done));
        } else {
            blocked = true;
        }
    }
    RET(env, 0, blocked ? HV_EWOULDBLOCK : HV_EOK);
}

/* mem_scrub / mem_sync (raddr, length) -> status, length done */
static void hv_mem_range(Sun4vHv *hv, CPUSPARCState *env, bool scrub)
{
    uint64_t raddr = ARG(env, 0);
    uint64_t len = ARG(env, 1);

    if (len == 0) {
        RET(env, 0, HV_EINVAL);
    } else if ((raddr | len) & 0x1fff) {        /* 8K pages */
        RET(env, 0, HV_EBADALIGN);
    } else if (!hv_ra_ok(hv, raddr, len)) {
        RET(env, 0, HV_ENORADDR);
    } else {
        if (scrub) {
            address_space_set(env_cpu(env)->as, raddr, 0, len,
                              MEMTXATTRS_UNSPECIFIED);
        }
        RET(env, 0, HV_EOK);
        RET(env, 1, len);
    }
}

static int64_t hv_host_seconds(void)
{
    return g_get_real_time() / G_USEC_PER_SEC;
}

/* tick_set_npt / stick_set_npt (CORE 1.2): 1 sets %tick/%stick.NPT */
static void hv_set_npt(CPUTimer *timer, CPUSPARCState *env)
{
    if (ARG(env, 0) > 1) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    timer->npt = ARG(env, 0);
    RET(env, 0, HV_EOK);
}

/* soft_state_set(state, description_ptr) -> status */
static void hv_soft_state_set(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t state = ARG(env, 0);
    uint64_t ptr = ARG(env, 1);
    char desc[32];

    if (state != HV_SIS_NORMAL && state != HV_SIS_TRANSITION) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    if (ptr & 31) {
        RET(env, 0, HV_EBADALIGN);
        return;
    }
    if (!hv_ra_ok(hv, ptr, sizeof(desc))) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    address_space_read(env_cpu(env)->as, ptr, MEMTXATTRS_UNSPECIFIED,
                       desc, sizeof(desc));
    if (!memchr(desc, 0, sizeof(desc))) {
        RET(env, 0, HV_EINVAL);         /* not NUL-terminated */
        return;
    }
    hv->soft_state = state;
    memcpy(hv->soft_desc, desc, sizeof(desc));
    RET(env, 0, HV_EOK);
}

/* soft_state_get(description_ptr) -> status, state */
static void hv_soft_state_get(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t ptr = ARG(env, 0);

    if (ptr & 31) {
        RET(env, 0, HV_EBADALIGN);
        return;
    }
    if (!hv_ra_ok(hv, ptr, sizeof(hv->soft_desc))) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    address_space_write(env_cpu(env)->as, ptr, MEMTXATTRS_UNSPECIFIED,
                        hv->soft_desc, sizeof(hv->soft_desc));
    RET(env, 0, HV_EOK);
    RET(env, 1, hv->soft_state);
}

/* test-only: queue a report on one of this CPU's interrupt queues */
static void hv_test_queue_push(Sun4vHv *hv, CPUSPARCState *env)
{
    uint64_t q = ARG(env, 0);
    uint64_t report[8] = { ARG(env, 1), ARG(env, 2), ARG(env, 3), ARG(env, 4) };

    if (!hv->debug) {
        RET(env, 0, HV_EBADTRAP);
        return;
    }
    if (q < HV_QUEUE_CPU_MONDO || q > HV_QUEUE_NONRESUMABLE) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    q -= HV_QUEUE_CPU_MONDO;
    if (!env->hv_queue[q].entries) {
        RET(env, 0, HV_EINVAL);
    } else {
        RET(env, 0, sparc_hv_queue_push(env, q, report) ? HV_EOK
                                                         : HV_EWOULDBLOCK);
    }
}

/* ---- MMU services ------------------------------------------------------ */

QEMU_BUILD_BUG_ON(HV_ENORADDR != SPARC_HV_ENORADDR ||
                  HV_EBADPGSZ != SPARC_HV_EBADPGSZ ||
                  HV_EBADTSB != SPARC_HV_EBADTSB ||
                  HV_EINVAL != SPARC_HV_EINVAL ||
                  HV_EBADALIGN != SPARC_HV_EBADALIGN ||
                  HV_ENOTSUPPORTED != SPARC_HV_ENOTSUPPORTED ||
                  HV_ENOMAP != SPARC_HV_ENOMAP ||
                  HV_ETOOMANY != SPARC_HV_ETOOMANY);

/* mmu_tsb_ctx0 / mmu_tsb_ctxnon0 (ntsbs, tsbdptr) */
static void hv_mmu_tsb(CPUSPARCState *env, int cls)
{
    RET(env, 0, sparc_hv_mmu_set_tsbs(env, cls, ARG(env, 0), ARG(env, 1)));
}

/* mmu_tsb_ctx0_info / mmu_tsb_ctxnon0_info (maxtsbs, buffer) -> ntsbs */
static void hv_mmu_tsb_info(CPUSPARCState *env, int cls)
{
    uint64_t n = 0;

    RET(env, 0, sparc_hv_mmu_get_tsbs(env, cls, ARG(env, 0), ARG(env, 1), &n));
    RET(env, 1, n);
}

/* mmu_demap_page(0, 0, vaddr, ctx, flags) */
static void hv_mmu_demap_page(CPUSPARCState *env)
{
    if (ARG(env, 0) | ARG(env, 1)) {
        RET(env, 0, HV_ENOTSUPPORTED);      /* no cpu list yet */
        return;
    }
    RET(env, 0, sparc_hv_mmu_unmap_addr(env, ARG(env, 2), ARG(env, 3),
                                        ARG(env, 4)));
}

/* mmu_demap_ctx(0, 0, ctx, flags) */
static void hv_mmu_demap_ctx(CPUSPARCState *env)
{
    if (ARG(env, 0) | ARG(env, 1)) {
        RET(env, 0, HV_ENOTSUPPORTED);
        return;
    }
    RET(env, 0, sparc_hv_mmu_demap_ctx(env, ARG(env, 2), ARG(env, 3)));
}

/* mmu_demap_all(0, 0, flags) */
static void hv_mmu_demap_all(CPUSPARCState *env)
{
    if (ARG(env, 0) | ARG(env, 1)) {
        RET(env, 0, HV_ENOTSUPPORTED);
        return;
    }
    RET(env, 0, sparc_hv_mmu_demap_all(env, ARG(env, 2)));
}

/*
 * mmu_global_demap_page(vaddr, ctx, flags) / _ctx(ctx, flags) / _all(flags)
 * -> status, cookie   (API group 0x20e, spec 14.8.15 - 14.8.17)
 *
 * The same demap as the local calls, on every CPU of the domain.  The spec
 * lets a demap that has finished by the time the call returns answer EOK, and
 * only a demap still under way answer EPENDING with a cookie for
 * mmu_global_demap_status.  Ours is always finished: the CPUs are demapped
 * here and now.  That is only safe while the domain has one CPU, so the
 * group is not offered (hv_api_set_version) when there are more: with SMP
 * the remote demaps would have to run on their own threads -
 * async_safe_run_on_cpu - and this call then return EPENDING until they have.
 * Register item D3b.
 */
static void hv_mmu_global_demap(Sun4vHv *hv, CPUSPARCState *env,
                                unsigned int fn)
{
    uint64_t a0 = ARG(env, 0), a1 = ARG(env, 1), a2 = ARG(env, 2);
    int status = HV_EOK;
    unsigned int i;

    for (i = 0; i < SUN4V_HV_MAXCPUS && status == HV_EOK; i++) {
        CPUSPARCState *c = hv->cpu[i];

        if (!c) {
            continue;
        }
        switch (fn) {
        case HV_FN_MMU_GLOBAL_DEMAP_PAGE:
            status = sparc_hv_mmu_unmap_addr(c, a0, a1, a2);
            break;
        case HV_FN_MMU_GLOBAL_DEMAP_CTX:
            status = sparc_hv_mmu_demap_ctx(c, a0, a1);
            break;
        default:
            status = sparc_hv_mmu_demap_all(c, a0);
            break;
        }
    }
    RET(env, 0, status);
    if (status == HV_EOK) {
        RET(env, 1, 0);                 /* nothing to wait for: no cookie */
    }
}

/* mmu_fault_area_conf(raddr) -> status, previous raddr */
static void hv_mmu_fault_area_conf(CPUSPARCState *env)
{
    uint64_t old = 0;
    int ret = sparc_hv_mmu_fault_area_conf(env, ARG(env, 0), &old);

    RET(env, 0, ret);
    if (ret == HV_EOK) {
        RET(env, 1, old);
    }
}

/*
 * Hyper-fast traps (Tcc 0x83 / 0x84, CORE 1.0):
 *   mmu_map_addr(vaddr, ctx, tte, flags), mmu_unmap_addr(vaddr, ctx, flags)
 */
static void hv_hyperfast(Sun4vHv *hv, CPUSPARCState *env, unsigned int sw_trap)
{
    if (!hv_group_ok(hv, HV_GRP_CORE, 1, 0)) {
        RET(env, 0, HV_EBADTRAP);
    } else if (sw_trap == HV_MMU_MAP_ADDR) {
        RET(env, 0, sparc_hv_mmu_map_addr(env, ARG(env, 0), ARG(env, 1),
                                          ARG(env, 2), ARG(env, 3)));
    } else {
        RET(env, 0, sparc_hv_mmu_unmap_addr(env, ARG(env, 0), ARG(env, 1),
                                            ARG(env, 2)));
    }
}

/* ---- private firmware services: virtual disk --------------------------- */

void sun4v_hv_set_vdisks(Sun4vHv *hv, Sun4vVdisk **disks, unsigned int n)
{
    n = MIN(n, SUN4V_HV_MAXVDISK);
    memcpy(hv->vdisk, disks, n * sizeof(disks[0]));
    hv->nvdisk = n;
}

void sun4v_hv_set_vars(Sun4vHv *hv, Sun4vVars *vars)
{
    hv->vars = vars;
}

static Sun4vVdisk *hv_vdisk_by_handle(Sun4vHv *hv, uint64_t handle)
{
    unsigned int i;

    for (i = 0; i < hv->nvdisk; i++) {
        if (hv->vdisk[i]->cfg_handle == handle) {
            return hv->vdisk[i];
        }
    }
    return NULL;
}

/* a string of @len bytes at real address @ra, as a NUL-terminated copy */
static char *hv_fw_string(Sun4vHv *hv, CPUSPARCState *env, uint64_t ra,
                          uint64_t len, uint64_t max)
{
    char *s;

    if (len > max || (len && !hv_ra_ok(hv, ra, len))) {
        return NULL;
    }
    s = g_malloc(len + 1);
    if (len) {
        address_space_read(env_cpu(env)->as, ra, MEMTXATTRS_UNSPECIFIED, s,
                           len);
    }
    s[len] = 0;
    return s;
}

/*
 * fw_nvram_set(name_ra, name_len, value_ra, value_len) and
 * fw_nvram_del(name_ra, name_len) -> status, result of the variable store.
 * The lengths are allowed one byte over the store's limits so that a name or
 * value that is too long is answered by the store (INVALID_VAR/VAL) and not
 * mistaken for a bad call.
 */
static void hv_fw_nvram(Sun4vHv *hv, CPUSPARCState *env, bool set)
{
    /* the arguments first: the result registers %o0/%o1 are arguments too */
    uint64_t name_ra = ARG(env, 0), name_len = ARG(env, 1);
    uint64_t value_ra = ARG(env, 2), value_len = ARG(env, 3);
    g_autofree char *name = NULL;
    g_autofree char *value = NULL;

    RET(env, 1, 0);
    if (!hv->vars) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    name = hv_fw_string(hv, env, name_ra, name_len, SUN4V_VARS_NAME_MAX + 1);
    if (set) {
        value = hv_fw_string(hv, env, value_ra, value_len,
                             SUN4V_VARS_VALUE_MAX + 1);
    }
    if (!name || (set && !value)) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    RET(env, 1, set ? sun4v_vars_set(hv->vars, name, value)
                    : sun4v_vars_delete(hv->vars, name));
    RET(env, 0, HV_EOK);
}

/* fw_disk_info(handle) -> status, block size, #blocks, flags */
static void hv_fw_disk_info(Sun4vHv *hv, CPUSPARCState *env)
{
    Sun4vVdisk *d = hv_vdisk_by_handle(hv, ARG(env, 0));

    if (!d) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    RET(env, 1, sun4v_vdisk_block_size(d));
    RET(env, 2, sun4v_vdisk_nblocks(d));
    RET(env, 3, sun4v_vdisk_flags(d));
    RET(env, 0, HV_EOK);
}

typedef struct FwDiskWait {
    QemuEvent done;
    int ret;
} FwDiskWait;

/* runs in the main loop when the block layer finished the transfer */
static void hv_fw_disk_done(void *opaque, int ret)
{
    FwDiskWait *w = opaque;

    w->ret = ret;
    qemu_event_set(&w->done);
}

/*
 * fw_disk_read / fw_disk_write (handle, offset, len, ra) -> status, bytes.
 * The transfer goes through a bounce buffer: the guest memory is not mapped
 * for the block layer, and a call moves at most SUN4V_VDISK_MAX_XFER bytes.
 *
 * The call does not return before the transfer is over, but it waits with
 * the BQL released: blk_pread() from here would poll the main AioContext
 * with the BQL held, and the main loop (monitor, timers, every other
 * device) would stand still for the whole host I/O.  The request is handed
 * to the block layer, whose completion runs in the main loop, and this
 * thread sleeps on an event until then.
 */
static void hv_fw_disk_xfer(Sun4vHv *hv, CPUSPARCState *env, bool write)
{
    Sun4vVdisk *d = hv_vdisk_by_handle(hv, ARG(env, 0));
    uint64_t offset = ARG(env, 1), len = ARG(env, 2), ra = ARG(env, 3);
    uint64_t bs, size;
    g_autofree uint8_t *buf = NULL;
    FwDiskWait w;
    int ret;

    RET(env, 1, 0);
    if (!d) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    bs = sun4v_vdisk_block_size(d);
    size = sun4v_vdisk_nblocks(d) * bs;
    if (!len || len > SUN4V_VDISK_MAX_XFER || offset % bs || len % bs ||
        offset > size || len > size - offset) {
        RET(env, 0, HV_EINVAL);
        return;
    }
    if (!hv_ra_ok(hv, ra, len)) {
        RET(env, 0, HV_ENORADDR);
        return;
    }
    if (write && (sun4v_vdisk_flags(d) & SUN4V_VDISK_F_READONLY)) {
        RET(env, 0, HV_ENOACCESS);
        return;
    }

    buf = g_malloc(len);
    if (write) {
        address_space_read(env_cpu(env)->as, ra, MEMTXATTRS_UNSPECIFIED,
                           buf, len);
    }
    qemu_event_init(&w.done, false);
    sun4v_vdisk_aio_rw(d, write, offset, buf, len, hv_fw_disk_done, &w);
    bql_unlock();
    qemu_event_wait(&w.done);
    bql_lock();
    qemu_event_destroy(&w.done);
    ret = w.ret;
    if (!write && ret >= 0) {
        address_space_write(env_cpu(env)->as, ra, MEMTXATTRS_UNSPECIFIED,
                            buf, len);
    }
    if (ret < 0) {
        RET(env, 0, HV_EIO);
        return;
    }
    RET(env, 1, len);
    RET(env, 0, HV_EOK);
}

static void hv_core_trap(Sun4vHv *hv, CPUSPARCState *env)
{
    switch (ARG(env, 5)) {
    case HV_API_SET_VERSION:
        hv_api_set_version(hv, env);
        break;
    case HV_API_PUTCHAR:
        hv_cons_putchar(hv, env);
        break;
    case HV_API_EXIT:
        hv_mach_exit(hv, env);
        break;
    case HV_API_GET_VERSION:
        hv_api_get_version(hv, env);
        break;
    default:
        RET(env, 0, HV_EBADTRAP);
    }
}

static void hv_fast_trap(Sun4vHv *hv, CPUSPARCState *env)
{
    if (!hv_fn_enabled(hv, ARG(env, 5))) {
        RET(env, 0, HV_EBADTRAP);       /* its API group is not negotiated */
        return;
    }
    switch (ARG(env, 5)) {
    case HV_FN_MACH_EXIT:
        hv_mach_exit(hv, env);
        break;
    case HV_FN_MACH_DESC:
        hv_mach_desc(hv, env);
        break;
    case HV_FN_MACH_SIR:
        hv_mach_sir(hv, env);
        break;
    case HV_FN_MACH_SET_WATCHDOG:
        hv_set_watchdog(hv, env);
        break;
    case HV_FN_CPU_YIELD:
        hv_cpu_yield(hv, env);
        break;
    case HV_FN_CPU_QCONF:
        hv_cpu_qconf(hv, env);
        break;
    case HV_FN_CPU_QINFO:
        hv_cpu_qinfo(hv, env);
        break;
    case HV_FN_CPU_MYID:
        RET(env, 0, HV_EOK);
        RET(env, 1, env_cpu(env)->cpu_index);
        break;
    case HV_FN_CPU_START:
        hv_cpu_start(hv, env);
        break;
    case HV_FN_CPU_STOP:
        hv_cpu_stop(hv, env);
        break;
    case HV_FN_CPU_STATE:
        if (ARG(env, 0) < hv->ncpus && hv->cpu[ARG(env, 0)]) {
            uint8_t st = hv->cpu_state[ARG(env, 0)];

            RET(env, 0, HV_EOK);
            /* a transition under way is still "running" to the guest */
            RET(env, 1, st >= HV_CPU_STATE_STARTING ? HV_CPU_STATE_RUNNING : st);
        } else {
            RET(env, 0, HV_ENOCPU);
        }
        break;
    case HV_FN_CPU_SET_RTBA:
        hv_cpu_set_rtba(hv, env);
        break;
    case HV_FN_CPU_GET_RTBA:
        RET(env, 0, HV_EOK);
        RET(env, 1, env->hv_rtba);
        break;
    case HV_FN_CPU_MONDO_SEND:
        hv_cpu_mondo_send(hv, env);
        break;
    case HV_FN_MMU_TSB_CTX0:
        hv_mmu_tsb(env, 0);
        break;
    case HV_FN_MMU_TSB_CTXNON0:
        hv_mmu_tsb(env, 1);
        break;
    case HV_FN_MMU_DEMAP_PAGE:
        hv_mmu_demap_page(env);
        break;
    case HV_FN_MMU_DEMAP_CTX:
        hv_mmu_demap_ctx(env);
        break;
    case HV_FN_MMU_DEMAP_ALL:
        hv_mmu_demap_all(env);
        break;
    case HV_FN_MMU_GLOBAL_DEMAP_PAGE:
    case HV_FN_MMU_GLOBAL_DEMAP_CTX:
    case HV_FN_MMU_GLOBAL_DEMAP_ALL:
        hv_mmu_global_demap(hv, env, ARG(env, 5));
        break;
    case HV_FN_MMU_GLOBAL_DEMAP_STATUS:
        RET(env, 0, HV_EINVAL);         /* no demap is ever left pending */
        break;
    case HV_FN_MMU_MAP_PERM_ADDR:
        RET(env, 0, sparc_hv_mmu_map_perm(env, ARG(env, 0), ARG(env, 1),
                                          ARG(env, 2), ARG(env, 3)));
        break;
    case HV_FN_MMU_FAULT_AREA_CONF:
        hv_mmu_fault_area_conf(env);
        break;
    case HV_FN_MMU_ENABLE:
        RET(env, 0, sparc_hv_mmu_enable(env, ARG(env, 0), ARG(env, 1)));
        break;
    case HV_FN_MMU_UNMAP_PERM_ADDR:
        RET(env, 0, sparc_hv_mmu_unmap_perm(env, ARG(env, 0), ARG(env, 1),
                                            ARG(env, 2)));
        break;
    case HV_FN_MMU_TSB_CTX0_INFO:
        hv_mmu_tsb_info(env, 0);
        break;
    case HV_FN_MMU_TSB_CTXNON0_INFO:
        hv_mmu_tsb_info(env, 1);
        break;
    case HV_FN_MMU_FAULT_AREA_INFO:
        RET(env, 0, HV_EOK);
        RET(env, 1, env->hv_mmu.fault_area);
        break;
    case HV_FN_MEM_SCRUB:
        hv_mem_range(hv, env, true);
        break;
    case HV_FN_MEM_SYNC:
        hv_mem_range(hv, env, false);
        break;
    case HV_FN_TOD_GET:
        RET(env, 0, HV_EOK);
        RET(env, 1, hv_host_seconds() + hv->tod_offset);
        break;
    case HV_FN_TOD_SET:
        hv->tod_offset = (int64_t)ARG(env, 0) - hv_host_seconds();
        RET(env, 0, HV_EOK);
        break;
    case HV_FN_CONS_GETCHAR:
        hv_cons_getchar(hv, env);
        break;
    case HV_FN_CONS_PUTCHAR:
        hv_cons_putchar(hv, env);
        break;
    case HV_FN_CONS_READ:
        hv_cons_read(hv, env);
        break;
    case HV_FN_CONS_WRITE:
        hv_cons_write(hv, env);
        break;
    case HV_FN_INTR_DEVINO2SYSINO:
        hv_intr_devino2sysino(hv, env);
        break;
    case HV_FN_INTR_GETENABLED:
        hv_intr_getenabled(hv, env);
        break;
    case HV_FN_INTR_SETENABLED:
        hv_intr_setenabled(hv, env);
        break;
    case HV_FN_INTR_GETSTATE:
        hv_intr_getstate(hv, env);
        break;
    case HV_FN_INTR_SETSTATE:
        hv_intr_setstate(hv, env);
        break;
    case HV_FN_INTR_GETTARGET:
        hv_intr_gettarget(hv, env);
        break;
    case HV_FN_INTR_SETTARGET:
        hv_intr_settarget(hv, env);
        break;
    case HV_FN_VINTR_GETCOOKIE:
        hv_vintr_getcookie(hv, env);
        break;
    case HV_FN_VINTR_SETCOOKIE:
        hv_vintr_setcookie(hv, env);
        break;
    case HV_FN_VINTR_GETENABLED:
        hv_vintr_getenabled(hv, env);
        break;
    case HV_FN_VINTR_SETENABLED:
        hv_vintr_setenabled(hv, env);
        break;
    case HV_FN_VINTR_GETSTATE:
        hv_vintr_getstate(hv, env);
        break;
    case HV_FN_VINTR_SETSTATE:
        hv_vintr_setstate(hv, env);
        break;
    case HV_FN_VINTR_GETTARGET:
        hv_vintr_gettarget(hv, env);
        break;
    case HV_FN_VINTR_SETTARGET:
        hv_vintr_settarget(hv, env);
        break;
    case HV_FN_LDC_TX_QCONF ... HV_FN_LDC_RX_SET_QHEAD:
    case HV_FN_LDC_SET_MAP_TABLE ... HV_FN_LDC_REVOKE:
        sun4v_ldc_hcall(hv, env, ARG(env, 5));
        break;
    case HV_FN_SOFT_STATE_SET:
        hv_soft_state_set(hv, env);
        break;
    case HV_FN_SOFT_STATE_GET:
        hv_soft_state_get(hv, env);
        break;
    case HV_FN_MACH_SUSPEND:
        /*
         * A domain can only be suspended by its domain manager's request
         * (the DS "domain-suspend" service, never sent here), and no suspend
         * state exists to resume from: "cannot be performed on this domain"
         * (spec 12.1.5.1).
         */
        RET(env, 0, HV_ENOTSUPPORTED);
        break;
    case HV_FN_DIAG_RA2PA:
    case HV_FN_DIAG_HEXEC:
        /*
         * "The hypervisor will disallow the services defined here unless
         * explicitly configured otherwise" (spec chapter 31): this guest is
         * not a diagnostic partition.
         */
        RET(env, 0, HV_ENOACCESS);
        break;
    case HV_FN_CPU_TICK_NPT:
        hv_set_npt(env->tick, env);
        break;
    case HV_FN_CPU_STICK_NPT:
        hv_set_npt(env->stick, env);
        break;
    case HV_FN_FW_DISK_INFO:
        hv_fw_disk_info(hv, env);
        break;
    case HV_FN_FW_DISK_READ:
        hv_fw_disk_xfer(hv, env, false);
        break;
    case HV_FN_FW_DISK_WRITE:
        hv_fw_disk_xfer(hv, env, true);
        break;
    case HV_FN_FW_NVRAM_SET:
        hv_fw_nvram(hv, env, true);
        break;
    case HV_FN_FW_NVRAM_DEL:
        hv_fw_nvram(hv, env, false);
        break;
    case HV_FN_TEST_QUEUE_PUSH:
        hv_test_queue_push(hv, env);
        break;
    case HV_FN_TEST_CONS_INJECT:
        hv_test_cons_inject(hv, env);
        break;
    case HV_FN_TEST_CHAN_PIN:
        hv_test_chan_pin(hv, env);
        break;
    default:
        RET(env, 0, HV_EBADTRAP);
    }
}

/*
 * The guest moved the head of one of its interrupt queues (ASI_QUEUE).  The
 * dev mondo queue now has room that a source left RECEIVED may be waiting
 * for; the INTR hypercalls retry too, but a guest that pops entries without
 * making one would leave the source pending for good.
 */
void sun4v_hv_queue_freed(void *opaque, CPUSPARCState *env, unsigned int q)
{
    Sun4vHv *hv = opaque;

    if (q == HV_QUEUE_DEV_MONDO - HV_QUEUE_CPU_MONDO) {
        if (hv->ldc_debug) {
            unsigned int i, n = 0;

            for (i = 0; i < hv->nintr; i++) {
                n += hv->intr[i].state == HV_INTR_RECEIVED;
            }
            if (n) {
                fprintf(stderr, "intr: head write, retrying %u waiting "
                        "source(s)\n", n);
            }
        }
        hv_intr_retry_pending(hv);
    }
}

void sun4v_hv_hcall(void *opaque, CPUSPARCState *env, unsigned int sw_trap)
{
    Sun4vHv *hv = opaque;

    switch (sw_trap) {
    case HV_FAST_TRAP:
        hv_fast_trap(hv, env);
        break;
    case HV_CORE_TRAP:
        hv_core_trap(hv, env);
        break;
    case HV_MMU_MAP_ADDR:
    case HV_MMU_UNMAP_ADDR:
        hv_hyperfast(hv, env, sw_trap);
        break;
    default:
        /* ttrace_addentry and unassigned trap numbers */
        RET(env, 0, HV_EBADTRAP);
    }
}
