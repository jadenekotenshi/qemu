/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sequent Symmetry (up to 30 i486 processors), for DYNIX/ptx.
 *
 * DYNIX/ptx comes with two kernels: eisa_unix for the small EISA machine
 * (sequent.c), and sb8000_unix for the Symmetry, whose boards are all
 * Sequent's own. This is the machine for the second one:
 *
 *   0x00000000  RAM, up to 2 GB
 *   0xc8000000  SLIC of the processor that looks (sequent_slicbus.c)
 *   0xcc000000  activity light of that processor
 *   0xcc002000  microsecond counter
 *
 *   SLIC node 1 and up     processor boards ("SGS2", i486)
 *   SLIC node 60           SSM2: console, clock, SCSI (sequent_ssm.c), and
 *                          the VME bus (sequent_vme.c), with the network
 *
 * No firmware dump of the machine is known, so this file does what the
 * firmware and the /boot program do: it reads the kernel from the root
 * file system (or takes the file given with -kernel), loads it, leaves a
 * struct config_desc at 0x2000 (Sequent's sys/cfg.h) with the list of the
 * boards, and enters the kernel on the first processor. The kernel starts
 * the others through the SSM.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-visit.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "chardev/char.h"
#include "hw/core/boards.h"
#include "hw/core/hotplug.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/i386/x86.h"
#include "hw/misc/sequent_slicbus.h"
#include "hw/misc/vme.h"
#include "hw/scsi/scsi.h"
#include "net/net.h"
#include "scsi/constants.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/system.h"
#include "target/i386/cpu.h"
#include "sequent_boot.h"

#define TYPE_SYMMETRY_MACHINE MACHINE_TYPE_NAME("sequent-symmetry")
OBJECT_DECLARE_SIMPLE_TYPE(SymmetryMachineState, SYMMETRY_MACHINE)

#define SLIC_BASE       0xc8000000
#define LED_BASE        0xcc000000
#define ETC_BASE        0xcc002000
#define IDLE_PORT       0x80            /* ours: see symmetry_patch_idle() */

#define CPU_NODE        1               /* of the first processor */
#define SSM_NODE        60
#define SSM_SCSI_ID     7
#define SYMMETRY_CPUS   30

#define SYSTYP_S81              3

/* Low memory, below the kernel */
#define BOOT_GDT        0x0700
#define BOOT_STACK      0x3ff0
#define CD_LOC          SEQUENT_CD_LOC
#define CD_BOOTNAME     0x2100
#define CD_MMAP         0x2200          /* 4096 bits: 512 bytes */
#define CD_TOC          0x2400
#define CD_CTLRS        0x2500
#define CD_TYPES        0x2e00
#define CD_NAMES        0x2f00
#define CD_LIMIT        0x3000

#define CTF_ISPROC      0x01
#define CFG_SSM_PRINT   0x00020000      /* no printer port */
#define CFG_SSM_BIFF    0x40000000      /* no VME bus */

/* Where the kernel looks for the Eagle Ethernet cards */
#define EAGLE_ADDR(n)   (0x5000 + (n) * 0x800)
#define EAGLE_MEM(n)    (0x900000 + (n) * 0x80000)
#define EAGLES          4

#define TOC_SIZE        0x20
#define CTLR_SIZE       64
#define TYPE_SIZE       0x60
#define MC_CLICK        (512 * KiB)     /* a bit of the memory map */

struct SymmetryMachineState {
    X86MachineState parent;

    SequentSLICBus *slic;
    DeviceState *ssm;
    DeviceState *vme;
    MemoryRegion led;
    MemoryRegion etc;
    MemoryRegion idle;
    int32_t root_slice;         /* -1: look for it */
    uint32_t boot_flag;         /* c_boot_flag, the RB_* bits */
    char *boot_string;          /* the whole c_boot_name */
    bool idle_sleep;
    bool has_vme;
};

static uint64_t etc_read(void *opaque, hwaddr addr, unsigned size)
{
    return (uint32_t)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000);
}

static void etc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
}

static const MemoryRegionOps etc_ops = {
    .read = etc_read,
    .write = etc_write,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static uint64_t led_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static const MemoryRegionOps led_ops = {
    .read = led_read,
    .write = etc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/*
 * The kernel's idle loop reads its struct engine again and again and never
 * halts the processor. Change the loop in the copy in memory, so that an
 * idle processor of the guest does not use a whole one of the host: after
 * each look, an out to a port that no Symmetry has tells the SLIC bus that
 * this processor may sleep.
 */
static void symmetry_patch_idle(uint8_t *img, uint32_t size)
{
    static const uint8_t old[] = {
        0x8b, 0x43, 0x3c,               /* mov eax, [ebx + 0x3c] */
        0x83, 0xf8, 0xff,               /* cmp eax, -1 */
        0x75, 0x12,                     /* jne out */
        0x8b, 0x43, 0x08,               /* mov eax, [ebx + 0x08] */
        0x85, 0xc6,                     /* test esi, eax */
        0x75, 0x0b,                     /* jne out */
        0x8a, 0x43, 0x0d,               /* mov al, [ebx + 0x0d] */
        0x3c, 0x7f,                     /* cmp al, 0x7f */
        0x0f, 0x84, 0x73, 0xff, 0xff, 0xff,     /* je loop */
    };
    static const uint8_t new[] = {
        0x83, 0x7b, 0x3c, 0xff,         /* cmp dword [ebx + 0x3c], -1 */
        0x75, 0x14,                     /* jne out */
        0x85, 0x73, 0x08,               /* test [ebx + 0x08], esi */
        0x75, 0x0f,                     /* jne out */
        0x80, 0x7b, 0x0d, 0x7f,         /* cmp byte [ebx + 0x0d], 0x7f */
        0x75, 0x09,                     /* jne out */
        0xe6, IDLE_PORT,                /* out IDLE_PORT, al */
        0xe9, 0x75, 0xff, 0xff, 0xff,   /* jmp loop */
        0x90, 0x90,
    };
    uint32_t i;

    QEMU_BUILD_BUG_ON(sizeof(old) != sizeof(new));
    for (i = 0; i + sizeof(old) <= size; i++) {
        if (img[i] == old[0] && !memcmp(img + i, old, sizeof(old))) {
            memcpy(img + i, new, sizeof(new));
            break;
        }
    }
}

static uint64_t idle_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0xff;
}

static void idle_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SymmetryMachineState *sms = opaque;

    if (sms->idle_sleep && current_cpu) {
        CPUX86State *env = cpu_env(current_cpu);

        sequent_slicbus_idle(sms->slic, env->segs[R_DS].base +
                                        env->regs[R_EBX]);
    }
}

static const MemoryRegionOps idle_ops = {
    .read = idle_read,
    .write = idle_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* A struct ctlr_type_desc */
static uint32_t symmetry_board_type(unsigned n, uint8_t type,
                                    const char *name, uint32_t flags)
{
    uint32_t p = CD_TYPES + n * TYPE_SIZE, str = CD_NAMES + n * 16;

    sequent_put_bytes(str, name, strlen(name) + 1);
    sequent_put32(p, str);
    sequent_put8(p + 0x04, type);
    sequent_put8(p + 0x05, n);
    sequent_put32(p + 0x1c, flags);
    return p;
}

/* A struct ctlr_desc for a board, and its line in the table of contents */
static uint32_t symmetry_board(unsigned *n, uint8_t type, uint32_t type_desc,
                               uint8_t node, unsigned i)
{
    uint32_t p = CD_CTLRS + (*n)++ * CTLR_SIZE;

    sequent_put8(p + 0x04, node);
    sequent_put8(p + 0x05, type);
    sequent_put8(p + 0x07, 1);          /* hardware and software revision */
    sequent_put8(p + 0x08, 1);
    sequent_put8(p + 0x09, i);
    sequent_put32(p + 0x0c, type_desc);
    if (i == 0) {
        sequent_put8(CD_TOC + type * 2, *n - 1);
    }
    sequent_put8(CD_TOC + type * 2 + 1, i + 1);
    return p;
}

static void symmetry_config_desc(SymmetryMachineState *sms,
                                 const char *bootname)
{
    MachineState *ms = MACHINE(sms);
    uint32_t clicks = ms->ram_size / MC_CLICK, p, type;
    unsigned n = 0, i;

    address_space_set(&address_space_memory, CD_LOC, 0, CD_LIMIT - CD_LOC,
                      MEMTXATTRS_UNSPECIFIED);
    type = symmetry_board_type(0, SEQUENT_SLB_SGS2PROC, "SGS2", CTF_ISPROC);
    for (i = 0; i < ms->smp.cpus; i++) {
        p = symmetry_board(&n, SEQUENT_SLB_SGS2PROC, type, CPU_NODE + i, i);
        sequent_put8(p + 0x18, 25);     /* MHz */
        sequent_put8(p + 0x19, 1);      /* an i387 in the i486 */
        sequent_put8(p + 0x1a, 64);     /* bus width */
        sequent_put8(p + 0x1b, 2);      /* cache sets */
        sequent_put8(p + 0x1c, 8);      /* a set is 128 KB: log2 - 9 */
        sequent_put8(p + 0x1f, 32);     /* cache block */
    }
    type = symmetry_board_type(1, SEQUENT_SLB_SSM2, "SSM2", 0);
    p = symmetry_board(&n, SEQUENT_SLB_SSM2, type, SSM_NODE, 0);
    sequent_put32(p, CFG_SSM_PRINT | (sms->has_vme ? 0 : CFG_SSM_BIFF));
    sequent_put8(p + 0x1d, 1);          /* SCSI buses */
    sequent_put8(p + 0x1e, 1);          /* the console is here */
    sequent_put8(p + 0x1f, SSM_SCSI_ID);
    sequent_put8(p + 0x20, 4);          /* firmware 4.8.0: has time limits */
    sequent_put8(p + 0x21, 8);
    sequent_put8(p + 0x23, sms->has_vme);   /* the VME option board */

    sequent_put8(CD_LOC + 0x00, 1);     /* c_version */
    sequent_put8(CD_LOC + 0x04, SYSTYP_S81);
    sequent_put8(CD_LOC + 0x15, 32);    /* c_sys_mode.sm_tsize */
    sequent_put8(CD_LOC + 0x16, 32);    /* c_sys_mode.sm_bsize */
    sequent_put8(CD_LOC + 0x18, 1);     /* c_sys_mode.sm_cache */
    sequent_put32(CD_LOC + 0x1c, sms->boot_flag);
    sequent_put32(CD_LOC + 0x20, CD_BOOTNAME);
    sequent_put8(CD_LOC + 0x24, strlen(bootname) + 1);
    sequent_put8(CD_LOC + 0x26, 10);    /* c_clock_rate, MHz: the bus */
    sequent_put8(CD_LOC + 0x27, 0x15);  /* c_kill, ^U */
    sequent_put8(CD_LOC + 0x28, 0x08);  /* c_erase, ^H */
    sequent_put8(CD_LOC + 0x29, 0x7f);  /* c_interrupt, DEL */
    sequent_put32(CD_LOC + 0x2c, ms->ram_size / KiB);   /* c_memsize */
    sequent_put32(CD_LOC + 0x30, ms->ram_size);         /* c_maxmem */
    sequent_put32(CD_LOC + 0x34, SEQUENT_CD_BOTTOM);
    sequent_put32(CD_LOC + 0x38, clicks);               /* c_mmap_size */
    sequent_put32(CD_LOC + 0x40, CD_MMAP);
    sequent_put32(CD_LOC + 0x44, CD_TOC);
    sequent_put32(CD_LOC + 0x48, TOC_SIZE);
    sequent_put32(CD_LOC + 0x4c, CD_CTLRS);
    sequent_put32(CD_LOC + 0x50, CD_CTLRS + n * CTLR_SIZE);
    sequent_put32(CD_LOC + 0x54, p);                    /* c_cons */
    sequent_put_bytes(CD_BOOTNAME, bootname, strlen(bootname) + 1);
    for (i = 0; i < clicks; i += 8) {
        sequent_put8(CD_MMAP + i / 8, MAKE_64BIT_MASK(0, MIN(clicks - i, 8)));
    }
}

static BlockBackend *symmetry_disk(SymmetryMachineState *sms)
{
    BusState *bus = QLIST_FIRST(&sms->ssm->child_bus);
    SCSIDevice *d = scsi_device_find(SCSI_BUS(bus), 0, 0, 0);

    if (!d || d->type != TYPE_DISK || !d->conf.blk ||
        !blk_is_available(d->conf.blk)) {
        return NULL;
    }
    return d->conf.blk;
}

/* Flat 32-bit protected mode, as /boot leaves it */
static void symmetry_enter(X86CPU *cpu, uint32_t entry)
{
    static const uint8_t gdt[24] = {
        [8] = 0xff, 0xff, 0x00, 0x00, 0x00, 0x9a, 0xcf, 0x00,
        0xff, 0xff, 0x00, 0x00, 0x00, 0x92, 0xcf, 0x00,
    };
    CPUX86State *env = &cpu->env;
    int seg;

    sequent_put_bytes(BOOT_GDT, gdt, sizeof(gdt));
    env->gdt.base = BOOT_GDT;
    env->gdt.limit = sizeof(gdt) - 1;
    cpu_x86_update_cr0(env, (env->cr[0] & ~(CR0_CD_MASK | CR0_NW_MASK)) |
                            CR0_PE_MASK);
    cpu_x86_load_seg_cache(env, R_CS, 0x08, 0, 0xffffffff,
                           DESC_G_MASK | DESC_B_MASK | DESC_P_MASK |
                           DESC_S_MASK | DESC_CS_MASK | DESC_R_MASK |
                           DESC_A_MASK);
    for (seg = R_ES; seg <= R_GS; seg++) {
        if (seg != R_CS) {
            cpu_x86_load_seg_cache(env, seg, 0x10, 0, 0xffffffff,
                                   DESC_G_MASK | DESC_B_MASK | DESC_P_MASK |
                                   DESC_S_MASK | DESC_W_MASK | DESC_A_MASK);
        }
    }
    env->regs[R_ESP] = BOOT_STACK;
    env->eip = entry;
}

static void symmetry_boot(SymmetryMachineState *sms)
{
    MachineState *ms = MACHINE(sms);
    BlockBackend *blk = symmetry_disk(sms);
    g_autofree uint8_t *kernel = NULL;
    g_autofree char *bootname = NULL;
    const char *why = NULL, *name = "unix";
    uint32_t size = 0, entry = 0;
    SequentFS fs;
    int root = -1;

    if (blk) {
        root = sequent_find_root(blk, sms->root_slice, &fs);
    }
    if (ms->kernel_filename) {
        gsize len;

        if (g_file_get_contents(ms->kernel_filename, (char **)&kernel, &len,
                                NULL)) {
            size = len;
        } else {
            why = "cannot read the -kernel file";
        }
    } else if (!blk) {
        why = "no disk at SCSI ID 0";
    } else if (root < 0) {
        why = "no root file system on the disk";
    } else {
        kernel = sequent_fs_load(&fs, name, &size);
        if (!kernel) {
            name = "sb8000_unix";
            kernel = sequent_fs_load(&fs, name, &size);
        }
        if (!kernel) {
            why = "no /unix in the root file system";
        }
    }
    if (kernel && sms->idle_sleep) {
        symmetry_patch_idle(kernel, size);
    }
    if (kernel && !sequent_load_elf(kernel, size, ms->ram_size, &entry)) {
        why = "the kernel is not an i386 ELF file, or too large for the RAM";
    }
    if (why) {
        warn_report("Sequent boot: %s", why);
        CPU(first_cpu)->halted = 1;
        return;
    }
    bootname = sms->boot_string ? g_strdup(sms->boot_string) :
               g_strdup_printf("wd(0,%d)%s -v", MAX(root, 0), name);
    bootname[MIN(strlen(bootname), SEQUENT_BNAMESIZE - 1)] = '\0';
    symmetry_config_desc(sms, bootname);
    sequent_ssm_booted(sms->ssm, bootname);
    symmetry_enter(X86_CPU(first_cpu), entry);
}

static void symmetry_reset(MachineState *ms, ResetType type)
{
    CPUState *cs;

    qemu_devices_reset(type);
    CPU_FOREACH(cs) {
        x86_cpu_after_reset(X86_CPU(cs));
    }
    if (type != RESET_TYPE_SNAPSHOT_LOAD) {
        symmetry_boot(SYMMETRY_MACHINE(ms));
    }
}

static void symmetry_init(MachineState *machine)
{
    SymmetryMachineState *sms = SYMMETRY_MACHINE(machine);
    X86MachineState *x86ms = X86_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    CPUState *cs;
    SysBusDevice *slic;
    int i;

    if (machine->ram_size < 8 * MiB || machine->ram_size > 2 * GiB ||
        machine->ram_size % MC_CLICK) {
        error_report("sequent-symmetry: the memory must be 8 MB to 2 GB");
        exit(1);
    }
    x86ms->above_4g_mem_size = 0;
    x86ms->below_4g_mem_size = machine->ram_size;
    x86_cpus_init(x86ms, CPU_VERSION_LATEST);
    memory_region_add_subregion(sysmem, 0, machine->ram);

    slic = SYS_BUS_DEVICE(qdev_new(TYPE_SEQUENT_SLICBUS));
    sms->slic = SEQUENT_SLICBUS(slic);
    CPU_FOREACH(cs) {
        sequent_slicbus_add_cpu(sms->slic, CPU_NODE + cs->cpu_index,
                                SEQUENT_SLB_SGS2PROC, cs);
    }
    sequent_slicbus_boot_cpu(sms->slic, CPU_NODE);
    sysbus_realize_and_unref(slic, &error_fatal);
    sysbus_mmio_map(slic, 0, SLIC_BASE);

    memory_region_init_io(&sms->led, OBJECT(sms), &led_ops, sms,
                          "sequent.light", 4);
    memory_region_add_subregion(sysmem, LED_BASE, &sms->led);
    memory_region_init_io(&sms->etc, OBJECT(sms), &etc_ops, sms,
                          "sequent.etc", 4);
    memory_region_add_subregion(sysmem, ETC_BASE, &sms->etc);

    memory_region_init_io(&sms->idle, OBJECT(sms), &idle_ops, sms,
                          "sequent.idle", 1);
    memory_region_add_subregion(get_system_io(), IDLE_PORT, &sms->idle);

    if (sms->has_vme) {
        sms->vme = qdev_new(TYPE_SEQUENT_VME);
        object_property_set_link(OBJECT(sms->vme), "slic", OBJECT(sms->slic),
                                 &error_abort);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sms->vme), &error_fatal);
    }

    sms->ssm = qdev_new(TYPE_SEQUENT_SSM);
    if (sms->has_vme) {
        object_property_set_link(OBJECT(sms->ssm), "vme", OBJECT(sms->vme),
                                 &error_abort);
    }
    object_property_set_link(OBJECT(sms->ssm), "slic", OBJECT(sms->slic),
                             &error_abort);
    qdev_prop_set_uint32(sms->ssm, "node", SSM_NODE);
    qdev_prop_set_uint32(sms->ssm, "scsi-id", SSM_SCSI_ID);
    qdev_prop_set_chr(sms->ssm, "local", serial_hd(0));
    qdev_prop_set_chr(sms->ssm, "remote", serial_hd(1));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sms->ssm), &error_fatal);
    scsi_bus_legacy_handle_cmdline(
        SCSI_BUS(QLIST_FIRST(&sms->ssm->child_bus)));

    for (i = 0; sms->has_vme && i < EAGLES; i++) {
        DeviceState *dev = qemu_create_nic_device("eagle", true, NULL);

        if (!dev) {
            break;
        }
        qdev_prop_set_uint32(dev, "addr", EAGLE_ADDR(i));
        qdev_prop_set_uint32(dev, "memaddr", EAGLE_MEM(i));
        qdev_realize_and_unref(dev, QLIST_FIRST(&sms->vme->child_bus),
                               &error_fatal);
    }
}

/* The processors are made with -smp only, but by way of the plug hooks */
static void symmetry_pre_plug(const HotplugHandler *hotplug_dev,
                              DeviceState *dev, Error **errp)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_CPU)) {
        x86_cpu_pre_plug(hotplug_dev, dev, errp);
    }
}

static void symmetry_plug(const HotplugHandler *hotplug_dev,
                          DeviceState *dev, Error **errp)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_CPU)) {
        x86_cpu_plug(hotplug_dev, dev, errp);
    }
}

static const HotplugHandler *symmetry_hotplug_handler(MachineState *machine,
                                                      DeviceState *dev)
{
    return object_dynamic_cast(OBJECT(dev), TYPE_CPU) ?
           HOTPLUG_HANDLER(machine) : NULL;
}

static char *symmetry_get_boot(Object *obj, Error **errp)
{
    return g_strdup(SYMMETRY_MACHINE(obj)->boot_string);
}

static void symmetry_set_boot(Object *obj, const char *value, Error **errp)
{
    SymmetryMachineState *sms = SYMMETRY_MACHINE(obj);

    g_free(sms->boot_string);
    sms->boot_string = g_strdup(value);
}

static bool symmetry_get_idle(Object *obj, Error **errp)
{
    return SYMMETRY_MACHINE(obj)->idle_sleep;
}

static void symmetry_set_idle(Object *obj, bool value, Error **errp)
{
    SYMMETRY_MACHINE(obj)->idle_sleep = value;
}

static bool symmetry_get_vme(Object *obj, Error **errp)
{
    return SYMMETRY_MACHINE(obj)->has_vme;
}

static void symmetry_set_vme(Object *obj, bool value, Error **errp)
{
    SYMMETRY_MACHINE(obj)->has_vme = value;
}

static void symmetry_get_slice(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    visit_type_int32(v, name, &SYMMETRY_MACHINE(obj)->root_slice, errp);
}

static void symmetry_set_slice(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    int32_t val;

    if (!visit_type_int32(v, name, &val, errp)) {
        return;
    }
    if (val < -1 || val >= VTOC_NPARTS) {
        error_setg(errp, "root-slice must be 0 to 15, or -1 to look for it");
        return;
    }
    SYMMETRY_MACHINE(obj)->root_slice = val;
}

static void symmetry_instance_init(Object *obj)
{
    SymmetryMachineState *sms = SYMMETRY_MACHINE(obj);

    sms->root_slice = -1;
    sms->idle_sleep = true;
    sms->has_vme = true;
    object_property_add_uint32_ptr(obj, "boot-flag", &sms->boot_flag,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "boot-flag",
        "The kernel's boot flags: 1 asks for names, 2 is single user");
}

static void symmetry_instance_finalize(Object *obj)
{
    g_free(SYMMETRY_MACHINE(obj)->boot_string);
}

static void symmetry_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = {
        X86_CPU_TYPE_NAME("486"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(oc);

    mc->desc = "Sequent Symmetry (DYNIX/ptx)";
    mc->init = symmetry_init;
    mc->reset = symmetry_reset;
    mc->max_cpus = SYMMETRY_CPUS;
    mc->default_cpu_type = X86_CPU_TYPE_NAME("486");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 64 * MiB;
    mc->default_ram_id = "sequent.ram";
    mc->block_default_type = IF_SCSI;
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;
    mc->default_nic = "eagle";
    mc->get_hotplug_handler = symmetry_hotplug_handler;
    hc->pre_plug = symmetry_pre_plug;
    hc->plug = symmetry_plug;

    object_class_property_add_str(oc, "boot-string", symmetry_get_boot,
                                  symmetry_set_boot);
    object_class_property_set_description(oc, "boot-string",
        "What the kernel gets as its boot string (default: wd(0,ROOT)unix -v)");
    object_class_property_add_bool(oc, "idle-sleep", symmetry_get_idle,
                                   symmetry_set_idle);
    object_class_property_set_description(oc, "idle-sleep",
        "Let a processor sleep in the kernel's idle loop (default: on)");
    object_class_property_add_bool(oc, "vme", symmetry_get_vme,
                                   symmetry_set_vme);
    object_class_property_set_description(oc, "vme",
        "The VME bus, for the network (default: on)");
    object_class_property_add(oc, "root-slice", "int32",
                              &int32_type_info, symmetry_get_slice,
                              symmetry_set_slice, NULL, NULL);
    object_class_property_set_description(oc, "root-slice",
        "The disk slice to boot from (default: -1, look for it)");
}

static const TypeInfo symmetry_types[] = {
    {
        .name = TYPE_SYMMETRY_MACHINE,
        .parent = TYPE_X86_MACHINE,
        .instance_size = sizeof(SymmetryMachineState),
        .instance_init = symmetry_instance_init,
        .instance_finalize = symmetry_instance_finalize,
        .class_init = symmetry_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { TYPE_HOTPLUG_HANDLER },
            { }
        },
    },
};

DEFINE_TYPES(symmetry_types)
