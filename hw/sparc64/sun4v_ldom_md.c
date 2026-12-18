/*
 * Machine description of the "sun4v-ldom" machine
 *
 * The shape follows what the Solaris 10 kernel reads from a guest MD (cpus,
 * caches, memory, platform, virtual-devices) and what a real Logical Domain
 * publishes: CPU nodes with the MMU and interrupt-queue sizing properties,
 * a cache hierarchy (private L1s per vCPU, one shared L2) reached through
 * exec-unit nodes, one mblock for the
 * partition RAM, a platform node, the openboot/variables nodes the firmware
 * takes its aliases and NVRAM overrides from, and the virtual-devices tree
 * (console now, channel devices later).
 *
 * Optional: platform "domaining-enabled", see Sun4vMdParams.domaining.  The
 * machine publishes it as 1 unless asked otherwise (domaining=off leaves it
 * out, and the kernel then keeps using the firmware client interface for the
 * whole uptime).  Deliberately absent: "mmu-#ra-bits" (inferred from the
 * mblock), and the watchdog properties (mach_set_watchdog does not arm
 * anything yet).
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hw/sparc/sun4v_hv.h"
#include "hw/sparc/sun4v_md.h"

/*
 * CPU properties.  hwcap-list is ORed into cpu_hwcap_flags by the kernel's
 * get_hwcaps(), which accepts exactly the tokens of its names2bits table
 * (mul32 div32 fsmuld v8plus popc vis vis2 ASIBlkInit fmaf ...).  Only "vis"
 * is published: it matches the "sparcv9+vis" isalist that the generic sun4v
 * CPU module sets regardless, and the VIS 1 subset UltraSPARC T1 implements.
 * mul32/div32/v8plus are added by the kernel itself for 32-bit programs
 * (bind_hwcap ORs 0xb), and the real S7 LDom does not list fsmuld either.
 * popc and vis2 are executed by QEMU but are emulated on a real T1, so they
 * stay unpublished: userland keeps to the code paths a T1 guest always used.
 */
static const char *const cpu_isalist[] = {
    "sparcv9+vis", "sparcv9", "sparcv8plus+vis", "sparcv8plus", "sparcv8",
    "sparcv8-fsmuld", "sparcv7", "sparc",
};
static const char *const cpu_memory_models[] = { "tso" };
static const char *const cpu_compatible[] = { "SUNW,sun4v-cpu", "sun4v" };
static const char *const cpu_hwcaps[] = { "vis" };

/* MMU of the machine: the numbers the native hypervisor implements (cpu.h) */
#define MD_MMU_CONTEXT_BITS     13      /* = SPARC_HV_CTX_MASK + 1 */
#define MD_MMU_VA_BITS          SPARC_HV_VA_BITS
#define MD_MMU_PAGE_SIZE_LIST   SPARC_HV_PGSZ_MASK
#define MD_MMU_MAX_TSBS         SPARC_HV_MAXTSB
#define MD_NWINS                8

/*
 * TLBs.  The kernel builds its MMU context domains from the "tlb" nodes
 * (load_tlb_cpu_mappings: every tlb node reachable from the root through
 * "fwd" arcs, and the cpus that reach it through "back" arcs); without one
 * hat_init panics in sfmmu_cpu_init.  Each vCPU has its own pair, sized like
 * the UltraSPARC T1's (64 entries, fully associative).
 */
#define MD_TLB_ENTRIES          64

QEMU_BUILD_BUG_ON(SPARC_HV_CTX_MASK + 1 != (1 << MD_MMU_CONTEXT_BITS));

/*
 * inter-cpu-latency (ns): generous, vCPUs are host threads that may be
 * descheduled.  recalc_xc_timeouts() scales xc_tick_limit by it and only ever
 * raises the limit, so a larger value just makes cross-call timeouts patient.
 */
#define MD_INTER_CPU_LATENCY_NS 10000000ULL

/*
 * platform "max-cpus" is what the kernel sizes per-cpu tables and its
 * interrupt queues with (get_q_sizes limits a queue to max-cpus * 8 entries
 * and warns when its default is larger); it is the most cpus the domain can
 * ever have, not the current number, so it does not drop below this.
 */
#define MD_MAX_CPUS_MIN         32

static MdNode *md_cache(MdBuilder *b, unsigned int level,
                        const char *const *types, unsigned int ntypes,
                        uint64_t line, uint64_t size, uint64_t assoc)
{
    MdNode *c = md_node_new(b, "cache");

    md_prop_val(c, "level", level);
    md_prop_strlist(c, "type", types, ntypes);
    md_prop_val(c, "line-size", line);
    md_prop_val(c, "size", size);
    md_prop_val(c, "associativity", assoc);
    return c;
}

static MdNode *md_tlb(MdBuilder *b, const char *const *types)
{
    MdNode *t = md_node_new(b, "tlb");

    md_prop_val(t, "level", 1);
    md_prop_strlist(t, "type", types, 1);
    md_prop_val(t, "entries", MD_TLB_ENTRIES);
    md_prop_val(t, "associativity", 0);
    md_prop_val(t, "page-size-list", MD_MMU_PAGE_SIZE_LIST);
    return t;
}

static MdNode *md_exec_unit(MdBuilder *b, const char *const *types,
                            unsigned int ntypes)
{
    MdNode *eu = md_node_new(b, "exec-unit");

    md_prop_strlist(eu, "type", types, ntypes);
    return eu;
}

static void md_cpu_props(MdNode *cpu, const Sun4vMdParams *p, unsigned int id)
{
    md_prop_val(cpu, "id", id);
    md_prop_strlist(cpu, "isalist", cpu_isalist, ARRAY_SIZE(cpu_isalist));
    md_prop_strlist(cpu, "memory-model-list", cpu_memory_models,
                    ARRAY_SIZE(cpu_memory_models));
    md_prop_val(cpu, "clock-frequency", p->cpu_hz);
    md_prop_val(cpu, "nwins", MD_NWINS);
    md_prop_str(cpu, "mmu-type", "sun4v");
    md_prop_val(cpu, "mmu-#context-bits", MD_MMU_CONTEXT_BITS);
    md_prop_val(cpu, "mmu-max-#tsbs", MD_MMU_MAX_TSBS);
    md_prop_val(cpu, "mmu-page-size-list", MD_MMU_PAGE_SIZE_LIST);
    md_prop_val(cpu, "mmu-#va-bits", MD_MMU_VA_BITS);
    md_prop_val(cpu, "q-cpu-mondo-#bits", SUN4V_Q_BITS_CPU_MONDO);
    md_prop_val(cpu, "q-dev-mondo-#bits", SUN4V_Q_BITS_DEV_MONDO);
    md_prop_val(cpu, "q-resumable-#bits", SUN4V_Q_BITS_RESUMABLE);
    md_prop_val(cpu, "q-nonresumable-#bits", SUN4V_Q_BITS_NONRESUMABLE);
    md_prop_strlist(cpu, "compatible", cpu_compatible,
                    ARRAY_SIZE(cpu_compatible));
    md_prop_strlist(cpu, "hwcap-list", cpu_hwcaps, ARRAY_SIZE(cpu_hwcaps));
}

uint8_t *sun4v_ldom_build_md(const Sun4vMdParams *p, size_t *len)
{
    static const char *const t_instn[] = { "instn" };
    static const char *const t_data[] = { "data" };
    static const char *const t_unified[] = { "instn", "data" };
    static const char *const t_ifetch[] = { "ifetch" };
    static const char *const t_exec[] = {
        "integer", "integer-load", "integer-store", "fp-load", "fp-store",
    };
    static const char *const t_fp[] = { "fp" };
    static const char *const t_console[] = { "SUNW,sun4v-console" };
    static const char *const t_virtual_devices[] = {
        "SUNW,sun4v-virtual-devices",
    };
    static const char *const t_disk[] = { "SUNW,sun4v-disk" };
    static const char *const t_network[] = { "SUNW,sun4v-network" };
    static const char *const t_channel_devices[] = {
        "SUNW,sun4v-channel-devices",
    };
    MdBuilder *b = md_builder_new();
    MdNode *root, *cpus, *memory, *mblock, *platform, *openboot, *devalias;
    MdNode *variables, *vdevs, *console, *chan_dev, *chan_eps;
    MdNode *l2;
    unsigned int i;

    root = md_node_new(b, "root");
    md_prop_str(root, "content-version", "1.0");
    md_prop_val(root, "reset-reason", 0);
    md_prop_val(root, "md-generation#", 1);

    /*
     * Every vCPU is its own core with its own FPU and private L1 caches; all
     * share the L2 (the last level, which the kernel turns into one "chip").
     * The kernel builds core/FPU ids from the exec-unit nodes whose first
     * type is "integer" / "fp" and the cpus that point back at them (verified
     * in setup_exec_unit_mappings), and the chip from the last-level cache.
     */
    l2 = md_cache(b, 2, t_unified, 2, 64, 3 * MiB, 12);

    cpus = md_node_new(b, "cpus");
    md_link(root, cpus);
    for (i = 0; i < p->ncpus; i++) {
        MdNode *cpu = md_node_new(b, "cpu");
        MdNode *l1i = md_cache(b, 1, t_instn, 1, 32, 16 * KiB, 4);
        MdNode *l1d = md_cache(b, 1, t_data, 1, 16, 8 * KiB, 4);
        MdNode *eu_ifetch = md_exec_unit(b, t_ifetch, 1);
        MdNode *eu_exec = md_exec_unit(b, t_exec, ARRAY_SIZE(t_exec));
        MdNode *eu_fp = md_exec_unit(b, t_fp, 1);

        md_cpu_props(cpu, p, i);
        md_link(cpus, cpu);
        md_link(cpu, eu_ifetch);
        md_link(cpu, eu_exec);
        md_link(cpu, eu_fp);
        md_link(eu_ifetch, l1i);
        md_link(eu_exec, l1d);
        md_link(eu_ifetch, md_tlb(b, t_instn));
        md_link(eu_exec, md_tlb(b, t_data));
        md_link(l1i, l2);
        md_link(l1d, l2);
    }

    memory = md_node_new(b, "memory");
    md_link(root, memory);
    mblock = md_node_new(b, "mblock");
    md_prop_val(mblock, "base", p->ra_base);
    md_prop_val(mblock, "size", p->ram_size);
    md_prop_val(mblock, "address-congruence-offset", 0);
    md_link(memory, mblock);

    platform = md_node_new(b, "platform");
    md_link(root, platform);
    md_prop_val(platform, "mac-address", p->mac);
    md_prop_val(platform, "hostid", p->hostid);
    md_prop_val(platform, "serial#", p->serial);
    md_prop_str(platform, "product-name", p->banner);
    md_prop_str(platform, "banner-name", p->banner);
    md_prop_str(platform, "name", p->model);
    md_prop_val(platform, "stick-frequency", p->stick_hz);
    md_prop_val(platform, "max-cpus", MAX(p->ncpus, MD_MAX_CPUS_MIN));
    md_prop_val(platform, "inter-cpu-latency", MD_INTER_CPU_LATENCY_NS);
    if (p->domaining >= 0) {
        md_prop_val(platform, "domaining-enabled", p->domaining);
    }
    if (p->watchdog) {
        md_prop_val(platform, "watchdog-resolution",
                    SUN4V_WATCHDOG_RESOLUTION_MS);
        md_prop_val(platform, "watchdog-max-timeout",
                    SUN4V_WATCHDOG_MAX_TIMEOUT_MS);
    }

    /* firmware settings: aliases and NVRAM variable defaults */
    openboot = md_node_new(b, "openboot");
    md_link(root, openboot);
    devalias = md_node_new(b, "devalias");
    md_prop_str(devalias, "virtual-console", "/virtual-devices/console@1");
    md_link(openboot, devalias);

    /*
     * NVRAM variable overrides: the variable store (see sun4v_vars.h).  The
     * firmware keeps the OpenBIOS defaults (auto-boot? true, boot-device
     * disk) and only a property placed here changes one.
     */
    variables = md_node_new(b, "variables");
    md_link(root, variables);
    for (i = 0; i < p->nvars; i++) {
        md_prop_str(variables, p->var_names[i], p->var_values[i]);
    }

    /* virtual devices */
    vdevs = md_node_new(b, "virtual-devices");
    md_link(root, vdevs);
    md_prop_str(vdevs, "name", "virtual-devices");
    md_prop_val(vdevs, "cfg-handle", SUN4V_MD_VDEVS_CFG);
    md_prop_str(vdevs, "device-type", "virtual-devices");
    md_prop_strlist(vdevs, "compatible", t_virtual_devices, 1);

    console = md_node_new(b, "virtual-device");
    md_link(vdevs, console);
    md_prop_str(console, "name", "console");
    md_prop_str(console, "device-type", "serial");
    md_prop_val(console, "intr", 1);
    md_prop_val(console, "ino", SUN4V_MD_CONSOLE_INO);
    md_prop_val(console, "channel#", 0);
    md_prop_val(console, "cfg-handle", SUN4V_MD_CONSOLE_CFG);
    md_prop_strlist(console, "compatible", t_console, 1);

    chan_dev = md_node_new(b, "virtual-device");
    md_link(vdevs, chan_dev);
    md_prop_str(chan_dev, "name", "channel-devices");
    md_prop_str(chan_dev, "device-type", "channel-devices");
    md_prop_val(chan_dev, "cfg-handle", SUN4V_MD_CHANNEL_DEVICES_CFG);
    md_prop_strlist(chan_dev, "compatible", t_channel_devices, 1);

    /*
     * The flat list of every channel endpoint: cnex finds the endpoint of a
     * channel by scanning down from the root for "channel-endpoint" nodes.
     */
    chan_eps = md_node_new(b, "channel-endpoints");
    md_link(root, chan_eps);

    /*
     * Virtual disks.  The shape is the real LDom's disk node (name, device-type
     * "block", cfg-handle, compatible, devalias) with a virtual-device-port
     * whose channel-endpoint names the LDC channel to the disk server and its
     * two interrupts; vdc follows these arcs to open the channel.
     */
    for (i = 0; i < p->ndisks; i++) {
        MdNode *vd = md_node_new(b, "virtual-device");
        MdNode *port = md_node_new(b, "virtual-device-port");
        MdNode *ep = md_node_new(b, "channel-endpoint");

        md_link(chan_dev, vd);
        md_prop_str(vd, "name", "disk");
        md_prop_str(vd, "device-type", "block");
        md_prop_val(vd, "cfg-handle", p->disks[i].cfg_handle);
        md_prop_strlist(vd, "compatible", t_disk, 1);
        md_prop_str(vd, "devalias", p->disks[i].alias);

        md_link(vd, port);
        md_prop_str(port, "name", "vdc-port");
        md_prop_val(port, "id", 0);

        md_link(port, ep);
        md_prop_val(ep, "id", p->disks[i].ldc_id);
        md_prop_val(ep, "tx-ino", p->disks[i].tx_ino);
        md_prop_val(ep, "rx-ino", p->disks[i].rx_ino);
        md_link(chan_eps, ep);
    }

    /*
     * Virtual network devices.  The "network" node carries the guest's MAC
     * address (and the MTU unless it is the default); its port is the
     * virtual switch ("switch-port" 0 marks the port that leads to the
     * physical network), reached through one channel.
     */
    for (i = 0; i < p->nvnets; i++) {
        const Sun4vMdVnet *n = &p->vnets[i];
        MdNode *vn = md_node_new(b, "virtual-device");
        MdNode *port = md_node_new(b, "virtual-device-port");
        MdNode *ep = md_node_new(b, "channel-endpoint");
        uint8_t rmac[8] = { 0, 0 };
        int k;

        md_link(chan_dev, vn);
        md_prop_str(vn, "name", "network");
        md_prop_str(vn, "device-type", "network");
        md_prop_val(vn, "cfg-handle", n->cfg_handle);
        md_prop_strlist(vn, "compatible", t_network, 1);
        md_prop_val(vn, "local-mac-address", n->mac);
        if (n->mtu != 1500) {
            md_prop_val(vn, "mtu", n->mtu);
        }
        if (n->linkprop) {
            /* FWARC 2009/195: the guest asks for link state updates */
            md_prop_val(vn, "linkprop", 1);
        }
        md_prop_str(vn, "devalias", n->alias);

        for (k = 0; k < 6; k++) {
            rmac[2 + k] = n->switch_mac >> (8 * (5 - k));
        }
        md_link(vn, port);
        md_prop_str(port, "name", "vnet-port");
        md_prop_val(port, "id", 0);
        md_prop_data(port, "remote-mac-address", rmac, sizeof(rmac));
        md_prop_val(port, "switch-port", 0);

        md_link(port, ep);
        md_prop_val(ep, "id", n->ldc_id);
        md_prop_val(ep, "tx-ino", n->tx_ino);
        md_prop_val(ep, "rx-ino", n->rx_ino);
        md_link(chan_eps, ep);
    }

    /*
     * Domain Services: the root's "domain-services" node, its ports and their
     * channel endpoints (the ds driver walks these arcs and opens one reliable
     * channel per port to the control domain).
     */
    if (p->ds_ldc_id) {
        MdNode *ds = md_node_new(b, "domain-services");
        MdNode *port = md_node_new(b, "domain-services-port");
        MdNode *ep = md_node_new(b, "channel-endpoint");

        md_link(root, ds);
        md_prop_str(ds, "name", "domain-services");
        md_link(ds, port);
        md_prop_str(port, "name", "domain-services-port");
        md_prop_val(port, "id", 0);
        md_link(port, ep);
        md_prop_val(ep, "id", p->ds_ldc_id);
        md_prop_val(ep, "tx-ino", p->ds_tx_ino);
        md_prop_val(ep, "rx-ino", p->ds_rx_ino);
        md_link(chan_eps, ep);
    }

    return md_builder_finish(b, len);
}
