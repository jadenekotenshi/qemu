/*
 * Native sun4v hypervisor (the "sun4v-ldom" machine)
 *
 * QEMU is the hypervisor: the hypervisor API that a sun4v guest (firmware or
 * Solaris) calls with Tcc >= 0x80 is implemented here, not by a hypervisor
 * binary.  See target/sparc/hv_native.c for the CPU side.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_SPARC_SUN4V_HV_H
#define HW_SPARC_SUN4V_HV_H

#include "chardev/char-fe.h"
#include "target/sparc/cpu.h"

/* Status codes returned in %o0 (hypervisor API, "Error codes") */
#define HV_EOK            0
#define HV_ENOCPU         1
#define HV_ENORADDR       2
#define HV_ENOINTR        3
#define HV_EBADPGSZ       4
#define HV_EBADTSB        5
#define HV_EINVAL         6
#define HV_EBADTRAP       7
#define HV_EBADALIGN      8
#define HV_EWOULDBLOCK    9
#define HV_ENOACCESS     10
#define HV_EIO           11
#define HV_ECPUERROR     12
#define HV_ENOTSUPPORTED 13
#define HV_ENOMAP        14
#define HV_ETOOMANY      15
#define HV_ECHANNEL      16

/*
 * Software trap numbers, relative to 0x80: the Tcc number minus 0x80, which
 * is also trap type - 0x180.  CORE_TRAP is Tcc 0xff, FAST_TRAP is Tcc 0x80;
 * mmu_map_addr / mmu_unmap_addr / ttrace_addentry are the hyper-fast traps
 * Tcc 0x83 / 0x84 / 0x85.
 */
#define HV_FAST_TRAP        0x00
#define HV_MMU_MAP_ADDR     0x03
#define HV_MMU_UNMAP_ADDR   0x04
#define HV_TTRACE_ADDENTRY  0x05
#define HV_CORE_TRAP        0x7f

/* CORE_TRAP function numbers (in %o5) */
#define HV_API_SET_VERSION  0x00
#define HV_API_PUTCHAR      0x01    /* alias of FAST_TRAP cons_putchar */
#define HV_API_EXIT         0x02    /* alias of FAST_TRAP mach_exit */
#define HV_API_GET_VERSION  0x03

/* FAST_TRAP function numbers (in %o5) implemented so far */
#define HV_FN_MACH_EXIT         0x00
#define HV_FN_MACH_DESC         0x01
#define HV_FN_MACH_SIR          0x02
#define HV_FN_MACH_SET_WATCHDOG 0x05
#define HV_FN_CPU_START         0x10
#define HV_FN_CPU_STOP          0x11
#define HV_FN_CPU_YIELD         0x12
#define HV_FN_CPU_QCONF         0x14
#define HV_FN_CPU_QINFO         0x15
#define HV_FN_CPU_MYID          0x16
#define HV_FN_CPU_STATE         0x17
#define HV_FN_CPU_SET_RTBA      0x18
#define HV_FN_CPU_GET_RTBA      0x19
/* MMU services (CORE 1.0); map_addr / unmap_addr are the hyper-fast traps */
#define HV_FN_MMU_TSB_CTX0          0x20
#define HV_FN_MMU_TSB_CTXNON0       0x21
#define HV_FN_MMU_DEMAP_PAGE        0x22
#define HV_FN_MMU_DEMAP_CTX         0x23
#define HV_FN_MMU_DEMAP_ALL         0x24
/* Global demap (API group 0x20e, spec 14.8.15 - 14.8.18) */
#define HV_FN_MMU_GLOBAL_DEMAP_PAGE     0x1a2
#define HV_FN_MMU_GLOBAL_DEMAP_CTX      0x1a3
#define HV_FN_MMU_GLOBAL_DEMAP_ALL      0x1a4
#define HV_FN_MMU_GLOBAL_DEMAP_STATUS   0x1a5
#define HV_FN_MMU_MAP_PERM_ADDR     0x25
#define HV_FN_MMU_FAULT_AREA_CONF   0x26
#define HV_FN_MMU_ENABLE            0x27
#define HV_FN_MMU_UNMAP_PERM_ADDR   0x28
#define HV_FN_MMU_TSB_CTX0_INFO     0x29
#define HV_FN_MMU_TSB_CTXNON0_INFO  0x2a
#define HV_FN_MMU_FAULT_AREA_INFO   0x2b
#define HV_FN_MEM_SCRUB         0x31
#define HV_FN_MEM_SYNC          0x32
#define HV_FN_CPU_MONDO_SEND    0x42
#define HV_FN_TOD_GET           0x50
#define HV_FN_TOD_SET           0x51
#define HV_FN_CONS_GETCHAR      0x60
#define HV_FN_CONS_PUTCHAR      0x61
#define HV_FN_CONS_READ         0x62    /* CORE 1.1 */
#define HV_FN_CONS_WRITE        0x63    /* CORE 1.1 */
#define HV_FN_SOFT_STATE_SET    0x70
#define HV_FN_SOFT_STATE_GET    0x71
/* INTR 1.0: the sysino based device interrupt calls */
#define HV_FN_INTR_DEVINO2SYSINO 0xa0
#define HV_FN_INTR_GETENABLED   0xa1
#define HV_FN_INTR_SETENABLED   0xa2
#define HV_FN_INTR_GETSTATE     0xa3
#define HV_FN_INTR_SETSTATE     0xa4
#define HV_FN_INTR_GETTARGET    0xa5
#define HV_FN_INTR_SETTARGET    0xa6
/*
 * Cookie based interrupt calls (spec "vintr_*", registry INTR 2.0).  The real
 * hypervisor makes them available under INTR 1.0 too (workaround for Solaris
 * bug 6496266, see the T2 hcall_groups.s) and that is what U11's cnex needs:
 * it accepts INTR major 1 or 3, never 2.
 */
#define HV_FN_VINTR_GETCOOKIE   0xa7
#define HV_FN_VINTR_SETCOOKIE   0xa8
#define HV_FN_VINTR_GETENABLED  0xa9
#define HV_FN_VINTR_SETENABLED  0xaa
#define HV_FN_VINTR_GETSTATE    0xab
#define HV_FN_VINTR_SETSTATE    0xac
#define HV_FN_VINTR_GETTARGET   0xad
#define HV_FN_VINTR_SETTARGET   0xae
/* LDC 1.0 / 1.1 (API group 0x101): logical domain channels */
#define HV_FN_LDC_TX_QCONF      0xe0
#define HV_FN_LDC_TX_QINFO      0xe1
#define HV_FN_LDC_TX_GET_STATE  0xe2
#define HV_FN_LDC_TX_SET_QTAIL  0xe3
#define HV_FN_LDC_RX_QCONF      0xe4
#define HV_FN_LDC_RX_QINFO      0xe5
#define HV_FN_LDC_RX_GET_STATE  0xe6
#define HV_FN_LDC_RX_SET_QHEAD  0xe7
#define HV_FN_LDC_SET_MAP_TABLE 0xea
#define HV_FN_LDC_GET_MAP_TABLE 0xeb
#define HV_FN_LDC_COPY          0xec
#define HV_FN_LDC_MAPIN         0xed    /* LDC 1.1 */
#define HV_FN_LDC_UNMAP         0xee    /* LDC 1.1 */
#define HV_FN_LDC_REVOKE        0xef    /* LDC 1.1 */
#define HV_FN_MACH_SUSPEND      0x181   /* CORE 1.2 */
#define HV_FN_CPU_TICK_NPT      0x182
#define HV_FN_CPU_STICK_NPT     0x183
/* DIAG 1.0 (API group 0x300): for diagnostic partitions only */
#define HV_FN_DIAG_RA2PA        0x200
#define HV_FN_DIAG_HEXEC        0x201
/*
 * Test-only (machine property hv-debug=on, otherwise EBADTRAP): queue a
 * report of {%o1..%o4, 0, ...} on interrupt queue %o0 (0x3c..0x3f) of the
 * calling CPU, exercising the same delivery path as real producers.
 */
/*
 * Private firmware services (virtual disk).  Not part of the public
 * registry: the numbers live in the 0xf000 range, are not gated by an API
 * group and exist only for the firmware of this machine.
 *
 *   fw_disk_info(handle)                  -> status, block size, #blocks, flags
 *   fw_disk_read(handle, offset, len, ra) -> status, bytes read
 *   fw_disk_write(handle, offset, len, ra)-> status, bytes written
 *
 * handle is the MD cfg-handle of the disk; offset and len are in bytes and
 * must be multiples of the block size; len is at most SUN4V_VDISK_MAX_XFER.
 */
#define HV_FN_FW_DISK_INFO      0xf000
#define HV_FN_FW_DISK_READ      0xf001
#define HV_FN_FW_DISK_WRITE     0xf002
/*
 * OpenBoot variables changed at the firmware's ok prompt (setenv,
 * set-default) go to the machine's variable store (sun4v_vars.h):
 *
 *   fw_nvram_set(name_ra, name_len, value_ra, value_len) -> status, result
 *   fw_nvram_del(name_ra, name_len)                      -> status, result
 *
 * status is HV_EOK when the call was understood, and result then is the
 * var-config result code of the store (0 = done, 1 = no space, 2 = invalid
 * variable, 3 = invalid value, 4 = not present).  The real OpenBoot of a
 * logical domain does the same through the Domain Services "var-config"
 * service; the firmware here has no LDC client, so it calls the store directly.
 */
#define HV_FN_FW_NVRAM_SET      0xf010
#define HV_FN_FW_NVRAM_DEL      0xf011

#define HV_FN_TEST_QUEUE_PUSH   0xf0f0
/*
 * Test-only (hv-debug=on): feed %o0 into the console input FIFO as if the host
 * had sent it (a character 0..255, or -1 for a virtual BREAK).
 */
#define HV_FN_TEST_CONS_INJECT  0xf0f1
/*
 * Test-only (hv-debug=on): raise (%o0 = 1) or drop (%o0 = 0) the interrupt pin
 * of the test channel, a cookie-mode source (devhandle 0x200, devino 0).
 */
#define HV_FN_TEST_CHAN_PIN     0xf0f2

/* interrupt queue numbers (cpu_qconf / cpu_qinfo) */
#define HV_QUEUE_CPU_MONDO      0x3c
#define HV_QUEUE_DEV_MONDO      0x3d
#define HV_QUEUE_RESUMABLE      0x3e
#define HV_QUEUE_NONRESUMABLE   0x3f

/* log2 of the maximum number of entries of each queue (machine description
 * properties q-cpu-mondo-#bits, q-dev-mondo-#bits, q-resumable-#bits,
 * q-nonresumable-#bits) */
#define SUN4V_Q_BITS_CPU_MONDO      8
#define SUN4V_Q_BITS_DEV_MONDO      8
#define SUN4V_Q_BITS_RESUMABLE      6
#define SUN4V_Q_BITS_NONRESUMABLE   2

/* cpu_state values */
#define HV_CPU_STATE_STOPPED    1
#define HV_CPU_STATE_RUNNING    2
#define HV_CPU_STATE_ERROR      3
/* inside the hypervisor only: a start or a stop is under way (reported as running) */
#define HV_CPU_STATE_STARTING   0x10
#define HV_CPU_STATE_STOPPING   0x11

/* guest soft state (soft_state_set / soft_state_get) */
#define HV_SIS_NORMAL           1
#define HV_SIS_TRANSITION       2

/* API groups (hypervisor API versioning) */
#define HV_GRP_SUN4V        0x000
#define HV_GRP_CORE         0x001
#define HV_GRP_INTR         0x002
#define HV_GRP_LDC          0x101
#define HV_GRP_GLOBAL_DEMAP 0x20e
#define HV_GRP_DIAG         0x300

/* intr_state (INTR_IDLE ...) */
#define HV_INTR_IDLE        0
#define HV_INTR_RECEIVED    1   /* pending but not yet queued (queue full) */
#define HV_INTR_DELIVERED   2   /* report placed on the device mondo queue */

#define SUN4V_HV_RXQ_SIZE   256     /* console input FIFO (power of 2) */
#define SUN4V_HV_NGROUPS    6
#define SUN4V_HV_MAXCPUS    64
#define SUN4V_HV_MAXINTR    64      /* interrupt sources of the domain */
#define SUN4V_HV_MAXVDISK   16      /* virtual disks of the domain */

struct Sun4vHv;
struct Sun4vVdisk;
struct Sun4vLdc;

/*
 * One device interrupt source (a devhandle + devino pair).  Its sysino is
 * devhandle | devino, as on the real hypervisor, and must stay below 2048:
 * Solaris indexes a table of that size with it (spec 3.0 section 6.6.1).
 */
typedef struct Sun4vHvIntr {
    uint64_t devhandle;
    uint32_t devino;
    uint64_t sysino;                    /* devhandle | devino; ~0: none (>= 2048 or taken) */
    bool cookie_mode;                   /* can be addressed by (devhandle, devino) with cookies */
    bool sysino_mode;                   /* the guest uses the sysino calls on it (INTR 1.0 style) */
    uint64_t cookie;                    /* word 0 of the report; 0 = none */
    bool (*level)(struct Sun4vHv *hv, void *opaque); /* pin asserted? */
    void *opaque;                       /* handed to level() */
    bool valid;                         /* "enabled" */
    uint8_t state;                      /* HV_INTR_* */
    uint16_t target;                    /* cpuid, set with intr_settarget */
} Sun4vHvIntr;

typedef struct Sun4vHv {
    /* the CPUs of the domain, by cpu id (dev mondo queues live in them) */
    CPUSPARCState *cpu[SUN4V_HV_MAXCPUS];
    uint8_t cpu_state[SUN4V_HV_MAXCPUS];    /* HV_CPU_STATE_* */

    /* device interrupt sources; the console is the first */
    Sun4vHvIntr intr[SUN4V_HV_MAXINTR];
    unsigned int nintr;
    int console_intr;                   /* index of the console's source */
    int test_intr;                      /* hv-debug: cookie-mode test channel */
    bool test_level;

    /* console: cons_putchar/cons_getchar/... are bound to this chardev */
    CharFrontend console;
    int16_t rxq[SUN4V_HV_RXQ_SIZE];     /* received bytes; -1 = virtual BREAK */
    unsigned int rx_head, rx_tail;

    /* API versions negotiated with api_set_version, per supported group */
    struct {
        uint16_t major;                 /* 0 = not set */
        uint16_t minor;
    } api_ver[SUN4V_HV_NGROUPS];

    /* Set by mach_sir: the machine must restart at the SIR entry */
    bool sir_requested;

    /* partition RAM, set by the machine: real address range of the guest */
    uint64_t ra_base;
    uint64_t ram_size;
    unsigned int ncpus;

    int64_t tod_offset;                 /* seconds added to the host clock */
    uint64_t soft_state;                /* HV_SIS_* */
    char soft_desc[32];                 /* NUL-terminated description */

    /* machine description served by mach_desc (owned by the machine) */
    const uint8_t *md;
    size_t md_len;

    /* virtual disks served to the firmware (owned by the machine) */
    struct Sun4vVdisk *vdisk[SUN4V_HV_MAXVDISK];
    unsigned int nvdisk;

    /* OpenBoot variables (owned by the machine), for fw_nvram_* */
    struct Sun4vVars *vars;

    /* logical domain channels (sun4v_ldc.c); NULL until the first endpoint */
    struct Sun4vLdc *ldc;
    bool ldc_debug;                     /* trace the LDC traffic on stderr */
    /* back exported memory with a real address window (ldc_mapin) */
    bool ldc_mapin;

    bool debug;                         /* enable the test-only calls */

    /* mach_set_watchdog: the guest's countdown, on the virtual clock */
    bool watchdog;                      /* the service is offered */
    bool wd_armed;
    int64_t wd_expire_ns;               /* QEMU_CLOCK_VIRTUAL */
    struct QEMUTimer *wd_timer;
} Sun4vHv;

/* Is [ra, ra + len) inside the partition RAM? */
bool sun4v_hv_ra_ok(Sun4vHv *hv, uint64_t ra, uint64_t len);

/* Make a CPU known to the hypervisor under its cpu id (cpu_index) */
void sun4v_hv_add_cpu(Sun4vHv *hv, CPUSPARCState *env);

/*
 * Register a device interrupt source.  Returns its index, or -1 when the
 * table is full or the sysino would not fit Solaris' table.  @level reports
 * whether the device's interrupt pin is currently asserted; the device model
 * calls sun4v_hv_intr_update() whenever that may have changed to "asserted".
 */
int sun4v_hv_intr_register(Sun4vHv *hv, uint64_t devhandle, uint32_t devino,
                           bool (*level)(Sun4vHv *hv, void *opaque),
                           void *opaque);

/*
 * Register a cookie-mode source (LDC channel endpoints): the guest names it by
 * (devhandle, devino), sets the word 0 of its reports with vintr_setcookie,
 * and it has no sysino.
 */
int sun4v_hv_intr_register_cookie(Sun4vHv *hv, uint64_t devhandle,
                                  uint32_t devino,
                                  bool (*level)(Sun4vHv *hv, void *opaque),
                                  void *opaque);

/* hv-debug=on: enable the test-only calls and register the test channel */
void sun4v_hv_debug_enable(Sun4vHv *hv);

/* The pin of source @idx may have gone high: deliver if enabled and idle */
void sun4v_hv_intr_update(Sun4vHv *hv, int idx);

/* chr may be NULL: the console then discards output and has no input */
void sun4v_hv_init(Sun4vHv *hv, Chardev *chr);

/* The virtual disks reachable through fw_disk_*; the array is copied */
void sun4v_hv_set_vdisks(Sun4vHv *hv, struct Sun4vVdisk **disks,
                         unsigned int n);

/* The variable store behind fw_nvram_set / fw_nvram_del */
void sun4v_hv_set_vars(Sun4vHv *hv, struct Sun4vVars *vars);

/* The machine description handed out by mach_desc; the buffer must outlive hv */
void sun4v_hv_set_md(Sun4vHv *hv, const uint8_t *md, size_t len);

/* Domain reset: forget the negotiated API versions, empty the console FIFO */
void sun4v_hv_reset(Sun4vHv *hv);

/* CPUSPARCState::hv_hcall callback; opaque is the Sun4vHv */
void sun4v_hv_hcall(void *opaque, CPUSPARCState *env, unsigned int sw_trap);
void sun4v_hv_queue_freed(void *opaque, CPUSPARCState *env, unsigned int q);

#endif
