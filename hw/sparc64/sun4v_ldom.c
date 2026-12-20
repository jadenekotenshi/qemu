/*
 * QEMU sun4v "LDom" machine: OpenBIOS firmware on a native hypervisor
 *
 * A purpose-built sun4v virtual platform.  There is no hypervisor binary and
 * no concrete device: QEMU implements the sun4v hypervisor API itself
 * (sun4v_hv.c, target/sparc/hv_native.c) and the guest sees only what a real
 * Logical Domain sees - CPUs, RAM, a hypercall console and (in later
 * milestones) virtual devices over LDC.  The firmware (OpenBIOS, "sun4v"
 * architecture) is loaded at the start of the partition RAM and entered the
 * way the hypervisor enters a guest: at RTBA + 32 * tt with TL = 2, GL = 2,
 * MMU off, %i0 = RAM base and %i1 = RAM size.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "hw/core/boards.h"
#include "hw/core/qdev.h"
#include "hw/core/loader.h"
#include "elf.h"
#include "hw/core/nmi.h"
#include "hw/sparc/sparc64.h"
#include "hw/sparc/sun4v_hv.h"
#include "hw/sparc/sun4v_md.h"
#include "hw/sparc/sun4v_vds.h"
#include "hw/sparc/sun4v_vnet.h"
#include "hw/sparc/sun4v_ds.h"
#include "hw/sparc/sun4v_vars.h"
#include "hw/block/sun4v_vdisk.h"
#include "system/qtest.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/sparc/cpu.h"

#define TYPE_SUN4V_LDOM_MACHINE MACHINE_TYPE_NAME("sun4v-ldom")
OBJECT_DECLARE_SIMPLE_TYPE(Sun4vLdomMachineState, SUN4V_LDOM_MACHINE)

#define SUN4V_LDOM_FIRMWARE "openbios-sun4v"
/*
 * The firmware is an ELF image linked at FW_VA (OpenBIOS arch/sun4v/sun4v.h),
 * where it maps itself, but it is loaded and entered at the start of the
 * partition RAM: it is relocated by that difference, as sun4u does with its
 * PROM, and must fit in its 4 MB window.
 */
#define SUN4V_LDOM_FW_VADDR     0xffc00000ULL
#define SUN4V_LDOM_FW_MAX       (4 * MiB)

/* Identity published in the machine description */
#define SUN4V_LDOM_MODEL        "QEMU,sun4v-ldom"
#define SUN4V_LDOM_BANNER       "QEMU sun4v LDom"
/*
 * %tick and %stick both run at 100 MHz in this CPU model.  The kernel takes
 * its time base from the platform stick-frequency (cpu_init_tick_freq reads
 * it when the MD is not "broken"); the cpu clock-frequency is informational
 * (psrinfo, cpu info) and is set to the counter rate so it does not claim
 * more than the emulation provides.
 */
#define SUN4V_LDOM_CPU_HZ       100000000ULL
#define SUN4V_LDOM_STICK_HZ     100000000ULL
#define SUN4V_LDOM_HOSTID       0x84000001ULL
#define SUN4V_LDOM_MAC          0x525400123456ULL
#define SUN4V_LDOM_SERIAL       1
#define SUN4V_LDOM_MAXVNET      4       /* virtual network devices */

/* Trap types the boot CPU is entered with */
#define SUN4V_TT_POR 1      /* power-on reset */
#define SUN4V_TT_SIR 4      /* software initiated reset (mach_sir) */

struct Sun4vLdomMachineState {
    MachineState parent_obj;

    uint64_t ra_base;       /* real address of the start of the partition RAM */
    bool hv_debug;          /* enable the test-only hypercalls */
    bool watchdog;          /* offer the mach_set_watchdog service */
    bool ldc_mapin;         /* ldc_mapin of exported memory (else copy only) */
    char *domaining;        /* "off" | "supported" | "on", see the property */
    SPARCCPU *cpu;          /* the boot CPU, cpus[0] */
    SPARCCPU *cpus[SUN4V_HV_MAXCPUS];
    Sun4vHv hv;
    Sun4vMdParams md_params;
    uint8_t *md;            /* machine description served by mach_desc */
    size_t md_len;
    Sun4vVds *vds[SUN4V_HV_MAXVDISK];   /* disk servers, by vdisk */
    Sun4vVdisk *vds_disk[SUN4V_HV_MAXVDISK];
    unsigned int nvds;
    Sun4vVnet *vnet_att[SUN4V_LDOM_MAXVNET];   /* vnets with their channel */
    unsigned int nvnet_att;
    Sun4vDs *ds;                        /* the Domain Services channel */
    Sun4vVars *vars;                    /* the OpenBoot variables */
    char *nvram;                        /* file behind them, or NULL */
    Notifier powerdown_notifier;        /* system_powerdown: domain-shutdown */
    QEMUTimer *heartbeat;               /* see sun4v_ldom_heartbeat() */
    uint32_t heartbeat_ms;
};

/*
 * LDC channel of a virtual disk: the id is its cfg-handle plus one, the two
 * interrupts follow from it.
 */
#define SUN4V_LDOM_LDC_ID(handle)       ((handle) + 1)
#define SUN4V_LDOM_VNET_LDC_ID(handle)  (0x41 + (handle))
#define SUN4V_LDOM_DS_LDC_ID            0x81
#define SUN4V_LDOM_LDC_TX_INO(id)       (0x10 + 2 * (id))
#define SUN4V_LDOM_LDC_RX_INO(id)       (0x11 + 2 * (id))

/* ---- virtual disks and the machine description -------------------------- */

typedef struct VdiskScan {
    Sun4vVdisk *disk[SUN4V_HV_MAXVDISK];
    unsigned int n;
} VdiskScan;

static int sun4v_ldom_scan_vdisk(Object *child, void *opaque)
{
    VdiskScan *scan = opaque;

    if (object_dynamic_cast(child, TYPE_SUN4V_VDISK)) {
        if (scan->n < SUN4V_HV_MAXVDISK) {
            scan->disk[scan->n++] = SUN4V_VDISK(child);
        } else {
            warn_report("sun4v-ldom: at most %d virtual disks, ignoring %s",
                        SUN4V_HV_MAXVDISK, object_get_canonical_path(child));
        }
    }
    return 0;
}

static int sun4v_ldom_vdisk_cmp(const void *a, const void *b)
{
    Sun4vVdisk *da = *(Sun4vVdisk * const *)a, *db = *(Sun4vVdisk * const *)b;
    g_autofree char *pa = object_get_canonical_path(OBJECT(da));
    g_autofree char *pb = object_get_canonical_path(OBJECT(db));

    return strcmp(pa, pb);
}

static bool sun4v_ldom_handle_taken(VdiskScan *scan, uint32_t handle)
{
    unsigned int i;

    for (i = 0; i < scan->n; i++) {
        if (scan->disk[i]->cfg_handle == handle) {
            return true;
        }
    }
    return false;
}

typedef struct VnetScan {
    Sun4vVnet *v[SUN4V_LDOM_MAXVNET];
    unsigned int n;
} VnetScan;

static int sun4v_ldom_scan_vnet(Object *child, void *opaque)
{
    VnetScan *scan = opaque;

    if (object_dynamic_cast(child, TYPE_SUN4V_VNET)) {
        if (scan->n < SUN4V_LDOM_MAXVNET) {
            scan->v[scan->n++] = SUN4V_VNET(child);
        } else {
            warn_report("sun4v-ldom: at most %d virtual network devices, "
                        "ignoring %s", SUN4V_LDOM_MAXVNET,
                        object_get_canonical_path(child));
        }
    }
    return 0;
}

static int sun4v_ldom_vnet_cmp(const void *a, const void *b)
{
    Sun4vVnet *va = *(Sun4vVnet * const *)a, *vb = *(Sun4vVnet * const *)b;
    g_autofree char *pa = object_get_canonical_path(OBJECT(va));
    g_autofree char *pb = object_get_canonical_path(OBJECT(vb));

    return strcmp(pa, pb);
}

/*
 * The virtual network devices: handles in path order, one LDC channel each
 * (attached on first sight), and their MD entries.
 */
static void sun4v_ldom_setup_vnets(Sun4vLdomMachineState *s, Sun4vMdVnet *md,
                                   char **aliases, unsigned int *n)
{
    VnetScan scan = { .n = 0 };
    unsigned int i, j, next = 0;

    object_child_foreach_recursive(qdev_get_machine(), sun4v_ldom_scan_vnet,
                                   &scan);
    qsort(scan.v, scan.n, sizeof(scan.v[0]), sun4v_ldom_vnet_cmp);
    for (i = 0; i < scan.n; i++) {
        if (sun4v_vnet_cfg_handle(scan.v[i]) == SUN4V_VNET_AUTO_HANDLE) {
            bool taken;

            do {
                taken = false;
                for (j = 0; j < scan.n; j++) {
                    taken |= sun4v_vnet_cfg_handle(scan.v[j]) == next;
                }
            } while (taken && ++next);
            sun4v_vnet_set_cfg_handle(scan.v[i], next++);
        }
    }
    for (i = 0; i < scan.n; i++) {
        uint32_t h = sun4v_vnet_cfg_handle(scan.v[i]);
        uint32_t id = SUN4V_LDOM_VNET_LDC_ID(h);

        aliases[i] = i ? g_strdup_printf("net%u", h) : g_strdup("net");
        md[i] = (Sun4vMdVnet) {
            .cfg_handle = h,
            .alias = aliases[i],
            .mac = sun4v_vnet_mac(scan.v[i]),
            .switch_mac = SUN4V_VNET_SWITCH_MAC,
            .mtu = sun4v_vnet_mtu(scan.v[i]),
            .linkprop = sun4v_vnet_linkprop(scan.v[i]),
            .ldc_id = id,
            .tx_ino = SUN4V_LDOM_LDC_TX_INO(id),
            .rx_ino = SUN4V_LDOM_LDC_RX_INO(id),
        };
        for (j = 0; j < s->nvnet_att && s->vnet_att[j] != scan.v[i]; j++) {
        }
        if (j == s->nvnet_att && s->nvnet_att < SUN4V_LDOM_MAXVNET) {
            if (sun4v_vnet_attach(scan.v[i], &s->hv, id, md[i].tx_ino,
                                  md[i].rx_ino)) {
                s->vnet_att[s->nvnet_att++] = scan.v[i];
            } else {
                warn_report("sun4v-ldom: no LDC channel for the virtual "
                            "network device %u", h);
            }
        }
    }
    *n = scan.n;
}

/* the disk server of @d, created on first sight (the channel lives on) */
static void sun4v_ldom_ensure_vds(Sun4vLdomMachineState *s, Sun4vVdisk *d,
                                  const Sun4vMdDisk *md)
{
    unsigned int i;

    for (i = 0; i < s->nvds; i++) {
        if (s->vds_disk[i] == d) {
            return;
        }
    }
    if (s->nvds >= SUN4V_HV_MAXVDISK) {
        return;
    }
    s->vds[s->nvds] = sun4v_vds_new(&s->hv, d, md->ldc_id, md->tx_ino,
                                    md->rx_ino, SUN4V_LDOM_HOSTID);
    if (!s->vds[s->nvds]) {
        warn_report("sun4v-ldom: no LDC channel for the virtual disk %u",
                    d->cfg_handle);
        return;
    }
    s->vds_disk[s->nvds++] = d;
}

/*
 * Collect the virtual disks (devices are all realized by the time of the
 * first reset), give the ones without an explicit cfg-handle the lowest free
 * numbers in QOM path order, and rebuild the machine description with them.
 * The first hard disk is the OpenBoot alias "disk", the first CD/DVD "cdrom".
 * The OpenBoot variables go into the description too; at a reset (@consume)
 * the one-shot "reboot-command" is taken out of the store once the firmware
 * is about to receive it, the way OpenBoot clears it after running it.
 */
static void sun4v_ldom_setup_vdisks(Sun4vLdomMachineState *s, bool consume)
{
    const char **var_names, **var_values;
    unsigned int nvars;
    VdiskScan scan = { .n = 0 };
    g_autofree Sun4vMdDisk *mddisks = NULL;
    g_autofree char **aliases = NULL;
    unsigned int i, next = 0, nvnets = 0;
    Sun4vMdVnet mdvnets[SUN4V_LDOM_MAXVNET];
    char *vnet_aliases[SUN4V_LDOM_MAXVNET] = { NULL };
    bool have_disk = false, have_cdrom = false;

    object_child_foreach_recursive(qdev_get_machine(), sun4v_ldom_scan_vdisk,
                                   &scan);
    qsort(scan.disk, scan.n, sizeof(scan.disk[0]), sun4v_ldom_vdisk_cmp);

    for (i = 0; i < scan.n; i++) {
        Sun4vVdisk *d = scan.disk[i];

        if (d->cfg_handle == SUN4V_VDISK_AUTO_HANDLE) {
            while (sun4v_ldom_handle_taken(&scan, next)) {
                next++;
            }
            d->cfg_handle = next++;
        }
    }

    mddisks = g_new0(Sun4vMdDisk, scan.n + 1);
    aliases = g_new0(char *, scan.n + 1);
    for (i = 0; i < scan.n; i++) {
        Sun4vVdisk *d = scan.disk[i];
        bool *have = d->cdrom ? &have_cdrom : &have_disk;
        const char *base = d->cdrom ? "cdrom" : "disk";

        aliases[i] = *have ? g_strdup_printf("%s%u", base, d->cfg_handle)
                           : g_strdup(base);
        *have = true;
        mddisks[i] = (Sun4vMdDisk) {
            .cfg_handle = d->cfg_handle,
            .alias = aliases[i],
            .ldc_id = SUN4V_LDOM_LDC_ID(d->cfg_handle),
            .tx_ino = SUN4V_LDOM_LDC_TX_INO(SUN4V_LDOM_LDC_ID(d->cfg_handle)),
            .rx_ino = SUN4V_LDOM_LDC_RX_INO(SUN4V_LDOM_LDC_ID(d->cfg_handle)),
        };
        sun4v_ldom_ensure_vds(s, d, &mddisks[i]);
    }

    sun4v_ldom_setup_vnets(s, mdvnets, vnet_aliases, &nvnets);
    s->md_params.vnets = mdvnets;
    s->md_params.nvnets = nvnets;
    s->md_params.disks = mddisks;
    s->md_params.ndisks = scan.n;
    if (!s->ds) {
        s->ds = sun4v_ds_new(&s->hv, SUN4V_LDOM_DS_LDC_ID,
                             SUN4V_LDOM_LDC_TX_INO(SUN4V_LDOM_DS_LDC_ID),
                             SUN4V_LDOM_LDC_RX_INO(SUN4V_LDOM_DS_LDC_ID),
                             s->vars);
    }
    if (s->ds) {
        s->md_params.ds_ldc_id = SUN4V_LDOM_DS_LDC_ID;
        s->md_params.ds_tx_ino = SUN4V_LDOM_LDC_TX_INO(SUN4V_LDOM_DS_LDC_ID);
        s->md_params.ds_rx_ino = SUN4V_LDOM_LDC_RX_INO(SUN4V_LDOM_DS_LDC_ID);
    }
    sun4v_vars_list(s->vars, &var_names, &var_values, &nvars);
    s->md_params.var_names = var_names;
    s->md_params.var_values = var_values;
    s->md_params.nvars = nvars;
    g_free(s->md);
    s->md = sun4v_ldom_build_md(&s->md_params, &s->md_len);
    s->md_params.var_names = NULL;
    s->md_params.var_values = NULL;
    s->md_params.nvars = 0;
    g_free(var_names);
    g_free(var_values);
    if (consume) {
        sun4v_vars_delete(s->vars, "reboot-command");
    }
    s->md_params.disks = NULL;
    s->md_params.ndisks = 0;
    s->md_params.vnets = NULL;
    s->md_params.nvnets = 0;
    sun4v_hv_set_md(&s->hv, s->md, s->md_len);
    sun4v_hv_set_vdisks(&s->hv, scan.disk, scan.n);

    for (i = 0; i < scan.n; i++) {
        g_free(aliases[i]);
    }
    for (i = 0; i < nvnets; i++) {
        g_free(vnet_aliases[i]);
    }
}

static void sun4v_ldom_reset(void *opaque)
{
    Sun4vLdomMachineState *s = opaque;
    int tt = s->hv.sir_requested ? SUN4V_TT_SIR : SUN4V_TT_POR;
    unsigned int i;

    s->hv.sir_requested = false;

    sun4v_ldom_setup_vdisks(s, true);
    for (i = 0; i < current_machine->smp.cpus; i++) {
        cpu_reset(CPU(s->cpus[i]));
        sparc64_cpu_reset_timers(s->cpus[i]);
    }
    sun4v_hv_reset(&s->hv);
    /* the boot CPU runs; every other CPU is stopped until cpu_start */
    sparc_hv_native_reset(&s->cpu->env, s->ra_base,
                          current_machine->ram_size, tt);
    for (i = 1; i < current_machine->smp.cpus; i++) {
        sparc_hv_native_stop(&s->cpus[i]->env, s->ra_base,
                             current_machine->ram_size);
    }
}

/*
 * system_powerdown (monitor/QMP) asks the guest to shut down and power off,
 * through the Domain Services "domain-shutdown" service, the way the logical
 * domain manager does.  Before the guest has registered it there is nobody to
 * ask.
 */
static void sun4v_ldom_powerdown(Notifier *n, void *data)
{
    Sun4vLdomMachineState *s =
        container_of(n, Sun4vLdomMachineState, powerdown_notifier);

    if (!s->ds || !sun4v_ds_request_shutdown(s->ds, 0)) {
        warn_report("sun4v-ldom: system_powerdown ignored, the guest has not "
                    "registered the domain-shutdown service");
    }
}

/* inject-nmi: ask the guest to panic (and dump) through "domain-panic" */
static void sun4v_ldom_nmi(NMIState *n)
{
    Sun4vLdomMachineState *s = SUN4V_LDOM_MACHINE(n);

    if (!s->ds || !sun4v_ds_request_panic(s->ds)) {
        warn_report("sun4v-ldom: inject-nmi ignored, the guest has not "
                    "registered the domain-panic service");
    }
}

/*
 * A heartbeat for the main loop.  Work for the main loop that the virtual CPU
 * thread schedules (the disk server's bottom half, a frame for the network
 * backend) normally wakes it through the AioContext's event notifier.  On
 * hosts where QEMU watches that notifier through io_uring (WSL2's 5.15 kernel
 * was seen) the wakeup can be lost, and the loop then sleeps in ppoll() with
 * no timeout until something else (a keystroke on the console) wakes it.  A
 * timer that is always armed gives ppoll() a timeout, so such a stall lasts at
 * most one interval.  Two wakeups a second when idle; heartbeat-ms=0 turns it
 * off.
 */
static void sun4v_ldom_heartbeat(void *opaque)
{
    Sun4vLdomMachineState *s = opaque;

    timer_mod(s->heartbeat,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + s->heartbeat_ms);
}

static uint64_t sun4v_ldom_fw_translate(void *opaque, uint64_t addr)
{
    uint64_t ra_base = *(uint64_t *)opaque;

    return addr - SUN4V_LDOM_FW_VADDR + ra_base;
}

/*
 * Load the firmware at the start of the partition RAM.  Its segments become
 * ROM blobs, which the loader copies back at every reset; the uninitialised
 * data is zeroed then as well.
 */
static void sun4v_ldom_load_firmware(Sun4vLdomMachineState *s,
                                     const char *fw_name)
{
    g_autofree char *path = qemu_find_file(QEMU_FILE_TYPE_BIOS, fw_name);
    uint64_t low = 0, high = 0;
    ssize_t size;

    if (!path) {
        error_report("Unable to find firmware '%s' for -M sun4v-ldom", fw_name);
        exit(1);
    }

    size = load_elf(path, NULL, sun4v_ldom_fw_translate, &s->ra_base, NULL,
                    &low, &high, NULL, ELFDATA2MSB, EM_SPARCV9, 0, 0);
    if (size < 0) {
        error_report("Unable to load firmware '%s' for -M sun4v-ldom: %s",
                     fw_name, load_elf_strerror(size));
        exit(1);
    }
    if (low != s->ra_base || high > s->ra_base + SUN4V_LDOM_FW_MAX) {
        error_report("Firmware '%s' must be linked at 0x%llx and fit in "
                     "%llu MB", fw_name, SUN4V_LDOM_FW_VADDR,
                     (unsigned long long)SUN4V_LDOM_FW_MAX / MiB);
        exit(1);
    }
}

/*
 * The hwcap-list of the CPU model: what it does in hardware.  UltraSPARC T1
 * has VIS 1 only (popc and VIS 2 are emulated by the kernel on a real T1),
 * so Solaris 10 userland keeps to the code paths a T1 guest always used.
 * UltraSPARC T2 adds popc and VIS 2, which Solaris 11.4 userland needs
 * (gdb, and the VIS 2 code GCC emits for -mcpu=ultrasparc3, the default).
 * QEMU executes both on either CPU.
 */
static const char *const sun4v_ldom_t1_hwcaps[] = { "vis" };
static const char *const sun4v_ldom_t2_hwcaps[] = { "popc", "vis", "vis2" };

static void sun4v_ldom_init(MachineState *machine)
{
    Sun4vLdomMachineState *s = SUN4V_LDOM_MACHINE(machine);
    const char *fw_name = machine->firmware ?: SUN4V_LDOM_FIRMWARE;
    CPUSPARCState *env;
    unsigned int i;
    bool t2 = !strcmp(machine->cpu_type,
                      SPARC_CPU_TYPE_NAME("Sun-UltraSparc-T2"));

    sun4v_hv_init(&s->hv, serial_hd(0));
    for (i = 0; i < machine->smp.cpus; i++) {
        s->cpus[i] = sparc64_cpu_create(machine->cpu_type);
        env = &s->cpus[i]->env;
        if (!cpu_has_hypervisor(env)) {
            error_report("sun4v-ldom needs a sun4v CPU "
                         "(e.g. Sun-UltraSparc-T1)");
            exit(1);
        }
        /* only the boot CPU runs at power on: cpu_start brings up the rest */
        CPU(s->cpus[i])->start_powered_off = i != 0;
        env->hv_native = true;
        env->hv_hcall = sun4v_hv_hcall;
        env->hv_queue_freed = sun4v_hv_queue_freed;
        env->hv_opaque = &s->hv;
        env->hv_ra_extra = sun4v_ldc_ra_extra;
        sun4v_hv_add_cpu(&s->hv, env);
    }
    s->cpu = s->cpus[0];
    env = &s->cpu->env;
    s->hv.ra_base = s->ra_base;
    s->hv.ram_size = machine->ram_size;
    s->hv.ncpus = machine->smp.cpus;

    s->md_params = (Sun4vMdParams) {
        .ncpus = machine->smp.cpus,
        .ra_base = s->ra_base,
        .ram_size = machine->ram_size,
        .cpu_hz = SUN4V_LDOM_CPU_HZ,
        .stick_hz = SUN4V_LDOM_STICK_HZ,
        .model = SUN4V_LDOM_MODEL,
        .banner = SUN4V_LDOM_BANNER,
        .hostid = SUN4V_LDOM_HOSTID,
        .mac = SUN4V_LDOM_MAC,
        .serial = SUN4V_LDOM_SERIAL,
        .hwcaps = t2 ? sun4v_ldom_t2_hwcaps : sun4v_ldom_t1_hwcaps,
        .nhwcaps = t2 ? ARRAY_SIZE(sun4v_ldom_t2_hwcaps)
                      : ARRAY_SIZE(sun4v_ldom_t1_hwcaps),
        .domaining = !strcmp(s->domaining, "on") ? 1 :
                     !strcmp(s->domaining, "supported") ? 0 : -1,
        .watchdog = s->watchdog,
    };
    s->hv.watchdog = s->watchdog;
    s->hv.ldc_mapin = s->ldc_mapin;
    /* the machine description is (re)built at reset, once the virtual disks
     * given on the command line exist */
    s->vars = sun4v_vars_new(s->nvram);
    sun4v_hv_set_vars(&s->hv, s->vars);
    sun4v_ldom_setup_vdisks(s, false);
    if (s->hv_debug) {
        sun4v_hv_debug_enable(&s->hv);
    }

    /* Partition RAM: real address == physical address */
    memory_region_add_subregion(get_system_memory(), s->ra_base, machine->ram);

    if (!qtest_enabled()) {
        sun4v_ldom_load_firmware(s, fw_name);
    }

    qemu_register_reset(sun4v_ldom_reset, s);

    s->powerdown_notifier.notify = sun4v_ldom_powerdown;
    qemu_register_powerdown_notifier(&s->powerdown_notifier);

    if (s->heartbeat_ms) {
        s->heartbeat = timer_new_ms(QEMU_CLOCK_REALTIME, sun4v_ldom_heartbeat,
                                    s);
        timer_mod(s->heartbeat,
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + s->heartbeat_ms);
    }
}

static bool sun4v_ldom_get_ldc_mapin(Object *obj, Error **errp)
{
    return SUN4V_LDOM_MACHINE(obj)->ldc_mapin;
}

static void sun4v_ldom_set_ldc_mapin(Object *obj, bool value, Error **errp)
{
    SUN4V_LDOM_MACHINE(obj)->ldc_mapin = value;
}

static bool sun4v_ldom_get_watchdog(Object *obj, Error **errp)
{
    return SUN4V_LDOM_MACHINE(obj)->watchdog;
}

static void sun4v_ldom_set_watchdog(Object *obj, bool value, Error **errp)
{
    SUN4V_LDOM_MACHINE(obj)->watchdog = value;
}

static bool sun4v_ldom_get_hv_debug(Object *obj, Error **errp)
{
    return SUN4V_LDOM_MACHINE(obj)->hv_debug;
}

static void sun4v_ldom_set_hv_debug(Object *obj, bool value, Error **errp)
{
    SUN4V_LDOM_MACHINE(obj)->hv_debug = value;
}

static bool sun4v_ldom_get_ldc_debug(Object *obj, Error **errp)
{
    return SUN4V_LDOM_MACHINE(obj)->hv.ldc_debug;
}

static void sun4v_ldom_set_ldc_debug(Object *obj, bool value, Error **errp)
{
    SUN4V_LDOM_MACHINE(obj)->hv.ldc_debug = value;
}

static char *sun4v_ldom_get_nvram(Object *obj, Error **errp)
{
    return g_strdup(SUN4V_LDOM_MACHINE(obj)->nvram);
}

static void sun4v_ldom_set_nvram(Object *obj, const char *value, Error **errp)
{
    Sun4vLdomMachineState *s = SUN4V_LDOM_MACHINE(obj);

    g_free(s->nvram);
    s->nvram = g_strdup(value);
}

static char *sun4v_ldom_get_domaining(Object *obj, Error **errp)
{
    return g_strdup(SUN4V_LDOM_MACHINE(obj)->domaining);
}

static void sun4v_ldom_set_domaining(Object *obj, const char *value,
                                     Error **errp)
{
    Sun4vLdomMachineState *s = SUN4V_LDOM_MACHINE(obj);

    if (strcmp(value, "off") && strcmp(value, "supported") &&
        strcmp(value, "on")) {
        error_setg(errp, "domaining must be off, supported or on");
        return;
    }
    g_free(s->domaining);
    s->domaining = g_strdup(value);
}

static void sun4v_ldom_instance_init(Object *obj)
{
    Sun4vLdomMachineState *s = SUN4V_LDOM_MACHINE(obj);

    s->heartbeat_ms = 500;
    object_property_add_uint32_ptr(obj, "heartbeat-ms", &s->heartbeat_ms,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "heartbeat-ms",
        "Period of a timer that keeps the main loop from sleeping forever "
        "when a wakeup is lost (default 500, 0 = off)");
    object_property_add_str(obj, "nvram", sun4v_ldom_get_nvram,
                            sun4v_ldom_set_nvram);
    object_property_set_description(obj, "nvram",
        "File that keeps the OpenBoot variables (eeprom, boot-device, ...) "
        "across QEMU runs; without it they live as long as QEMU does");
    s->domaining = g_strdup("on");
    object_property_add_str(obj, "domaining", sun4v_ldom_get_domaining,
                            sun4v_ldom_set_domaining);
    object_property_set_description(obj, "domaining",
        "Logical-domain mode of the guest kernel: on (platform "
        "domaining-enabled 1, the default: the kernel takes over the firmware "
        "client interface and registers var-config, so eeprom(1) works), "
        "supported (property 0: only loads the DR and FMA service modules) "
        "or off (no property, the kernel keeps using the firmware)");
    object_property_add_uint64_ptr(obj, "ra-base", &s->ra_base,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "ra-base",
        "Real address of the start of the partition RAM (default 0)");
    s->ldc_mapin = true;
    object_property_add_bool(obj, "ldc-mapin", sun4v_ldom_get_ldc_mapin,
                             sun4v_ldom_set_ldc_mapin);
    object_property_set_description(obj, "ldc-mapin",
        "Let the guest map memory that a peer exports (the virtual switch's "
        "descriptor ring) into its address space with ldc_mapin (default "
        "on). off makes ldc_mapin answer ENOTSUPPORTED, and the guest copies "
        "with ldc_copy instead");
    s->watchdog = true;
    object_property_add_bool(obj, "watchdog", sun4v_ldom_get_watchdog,
                             sun4v_ldom_set_watchdog);
    object_property_set_description(obj, "watchdog",
        "Offer the hypervisor watchdog (mach_set_watchdog) to the guest "
        "(default on). The Solaris kernel then arms it and pats it; if the "
        "guest stops patting for the timeout (10 s) the action of "
        "-action watchdog= is taken (reset by default). off leaves the "
        "platform properties out and the kernel runs without a watchdog");
    object_property_add_bool(obj, "hv-debug", sun4v_ldom_get_hv_debug,
                             sun4v_ldom_set_hv_debug);
    object_property_set_description(obj, "hv-debug",
        "Enable the test-only hypervisor calls (default off)");
    object_property_add_bool(obj, "ldc-debug", sun4v_ldom_get_ldc_debug,
                            sun4v_ldom_set_ldc_debug);
    object_property_set_description(obj, "ldc-debug",
        "Trace the LDC channels and the virtual disk servers on stderr "
        "(default off)");
}

static void sun4v_ldom_instance_finalize(Object *obj)
{
    Sun4vLdomMachineState *s = SUN4V_LDOM_MACHINE(obj);

    g_free(s->nvram);
    g_free(s->domaining);
}

static void sun4v_ldom_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    NMIClass *nc = NMI_CLASS(oc);

    nc->raise_nmi = sun4v_ldom_nmi;
    mc->desc = "Sun4v LDom: OpenBIOS on a native hypervisor, virtual devices";
    mc->init = sun4v_ldom_init;
    mc->max_cpus = SUN4V_HV_MAXCPUS;    /* the others start with cpu_start */
    mc->default_cpus = 1;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("Sun-UltraSparc-T1");
    mc->default_ram_size = 512 * MiB;
    mc->default_ram_id = "sun4v-ldom.ram";
    mc->block_default_type = IF_NONE;   /* no concrete disk controller */
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;
}

static const TypeInfo sun4v_ldom_type = {
    .name = TYPE_SUN4V_LDOM_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(Sun4vLdomMachineState),
    .instance_init = sun4v_ldom_instance_init,
    .instance_finalize = sun4v_ldom_instance_finalize,
    .class_init = sun4v_ldom_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_NMI },
        { }
    },
};

static void sun4v_ldom_register_types(void)
{
    type_register_static(&sun4v_ldom_type);
}

type_init(sun4v_ldom_register_types)
