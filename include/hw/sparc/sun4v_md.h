/*
 * sun4v machine description (MD): binary writer and the "sun4v-ldom" content
 *
 * The MD is a graph of typed nodes with properties (values, strings, byte
 * data) and arcs to other nodes.  The guest fetches it with the mach_desc
 * hypercall; the firmware builds the OpenBoot device tree from it and the
 * Solaris kernel reads it directly (cpus, caches, memory, platform ...).
 *
 * Wire format (public sun4v hypervisor API, "Machine description"): a 16-byte
 * header {transport version 0x10000, node block size, name block size, data
 * block size}, then 16-byte big-endian elements ('N' node, 'E' node end,
 * 'v' value, 's' string, 'd' data, 'a' arc, 0 list end), the name block
 * (NUL terminated names, deduplicated) and the data block (8-byte aligned).
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_SPARC_SUN4V_MD_H
#define HW_SPARC_SUN4V_MD_H

#include "qemu/osdep.h"

typedef struct MdNode MdNode;
typedef struct MdBuilder MdBuilder;

MdBuilder *md_builder_new(void);

/* The first node added must be the "root" node (md_get_root() takes node 0) */
MdNode *md_node_new(MdBuilder *b, const char *type);

void md_prop_val(MdNode *n, const char *name, uint64_t val);
void md_prop_str(MdNode *n, const char *name, const char *str);
void md_prop_strlist(MdNode *n, const char *name, const char *const *strs,
                     unsigned int count);
void md_prop_data(MdNode *n, const char *name, const void *buf, size_t len);

/* parent --fwd--> child and child --back--> parent, as the MD links nodes */
void md_link(MdNode *parent, MdNode *child);

/* an extra arc named @name from @from to @to (e.g. a second "back" arc) */
void md_arc(MdNode *from, const char *name, MdNode *to);

/*
 * Serialise and free the builder.  Returns a g_malloc'd buffer (g_free it) and
 * stores its size in *len.
 */
uint8_t *md_builder_finish(MdBuilder *b, size_t *len);

/* ---- the sun4v-ldom machine description --------------------------------- */

/*
 * One virtual disk: a "disk" node under channel-devices, with its
 * virtual-device-port and the channel-endpoint of the LDC channel to the
 * disk server.
 */
typedef struct Sun4vMdDisk {
    uint32_t cfg_handle;
    const char *alias;          /* devalias: the OpenBoot name of the disk */
    uint32_t ldc_id;            /* the channel */
    uint32_t tx_ino, rx_ino;    /* its interrupts (devino of channel-devices) */
} Sun4vMdDisk;

/*
 * One virtual network device: a "network" node under channel-devices with its
 * virtual-device-port (the switch) and the channel-endpoint of the LDC channel
 * to the virtual switch.
 */
typedef struct Sun4vMdVnet {
    uint32_t cfg_handle;
    const char *alias;          /* devalias: the OpenBoot name of the device */
    uint64_t mac;               /* local-mac-address, as a 48-bit number */
    uint64_t switch_mac;        /* remote-mac-address of the switch port */
    uint32_t mtu;               /* payload bytes */
    bool linkprop;              /* "linkprop": negotiate link state updates */
    uint32_t ldc_id;
    uint32_t tx_ino, rx_ino;
} Sun4vMdVnet;

/*
 * Everything sun4v_ldom_build_md() needs.  The arrays and strings are the
 * caller's: they only have to stay valid while the description is built.
 */
typedef struct Sun4vMdParams {
    unsigned int ncpus;
    uint64_t ra_base;           /* real address of the start of the RAM */
    uint64_t ram_size;          /* bytes */
    uint64_t cpu_hz;            /* cpu clock-frequency */
    uint64_t stick_hz;          /* platform stick-frequency */
    const char *model;          /* platform/root name, e.g. QEMU,sun4v-ldom */
    const char *banner;         /* banner-name */
    uint64_t hostid;            /* platform hostid */
    uint64_t mac;               /* 48-bit mac-address of the domain */
    uint64_t serial;            /* platform serial# */

    /* the cpus' hwcap-list (what the CPU model has in hardware) */
    const char *const *hwcaps;
    unsigned int nhwcaps;

    const Sun4vMdDisk *disks;   /* the virtual disks, in cfg-handle order */
    unsigned int ndisks;
    const Sun4vMdVnet *vnets;   /* the virtual network devices */
    unsigned int nvnets;

    /*
     * The OpenBoot variables (see sun4v_vars.h), as parallel arrays of
     * @nvars names and values: the properties of the "variables" node, which
     * the firmware applies on top of its own defaults.
     */
    const char *const *var_names;
    const char *const *var_values;
    unsigned int nvars;

    /*
     * Platform "domaining-enabled", which tells the Solaris kernel whether it
     * runs in a logical domain: -1 leaves the property out (not a domain), 0
     * publishes it as 0 (the fault-isolation and DR service modules load), 1
     * as 1 (a full guest domain: also dr-cpu, var-config and the kernel's own
     * firmware interface).
     */
    int domaining;

    /*
     * The mach_set_watchdog service exists: publish the platform properties
     * watchdog-resolution and watchdog-max-timeout (the Solaris kernel only
     * uses the watchdog when both are there).
     */
    bool watchdog;

    /*
     * The Domain Services channel (0 = none): LDC endpoint id and the two
     * interrupts (devino of channel-devices, as for the disks).
     */
    uint32_t ds_ldc_id;
    uint32_t ds_tx_ino, ds_rx_ino;
} Sun4vMdParams;

/*
 * /virtual-devices: its cfg-handle is the devhandle of every interrupt of its
 * children (the 28-bit hi cell of its "reg"); the console is child 1 and its
 * interrupt is ino 0x11 (the firmware maps "interrupts" 1 to it through the
 * interrupt-map, as OpenBoot does).
 */
#define SUN4V_MD_VDEVS_CFG          0x100
/* /virtual-devices/channel-devices: devhandle of the LDC channel interrupts */
#define SUN4V_MD_CHANNEL_DEVICES_CFG 0x200
#define SUN4V_MD_CONSOLE_INO        0x11
/* Watchdog: the values of the real hypervisor (1 s granularity, one year) */
#define SUN4V_WATCHDOG_RESOLUTION_MS  1000ULL
#define SUN4V_WATCHDOG_MAX_TIMEOUT_MS (365ULL * 24 * 60 * 60 * 1000)
#define SUN4V_MD_CONSOLE_CFG        1

uint8_t *sun4v_ldom_build_md(const Sun4vMdParams *p, size_t *len);

#endif
