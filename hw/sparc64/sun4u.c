/*
 * QEMU Sun4u/Sun4v System Emulator
 *
 * Copyright (c) 2005 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qemu/datadir.h"
#include "target/sparc/cpu.h"
#include "exec/target_page.h"
#include "hw/core/irq.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_host.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci-host/sabre.h"
#include "hw/pci-bridge/simba.h"
#include "hw/char/serial-isa.h"
#include "hw/char/serial-mm.h"
#include "hw/char/parallel-isa.h"
#include "hw/char/sab82532.h"
#include "qemu/log.h"
#include "hw/rtc/m48t59.h"
#include "migration/vmstate.h"
#include "hw/input/i8042.h"
#include "chardev/char.h"
#include "chardev/sunkbd.h"
#include "hw/block/fdc.h"
#include "net/net.h"
#include "qemu/timer.h"
#include "system/runstate.h"
#include "system/system.h"
#include "hw/core/boards.h"
#include "hw/nvram/sun_nvram.h"
#include "hw/sparc/sun_obp_nvram.h"
#include "hw/nvram/chrp_nvram.h"
#include "hw/sparc/sparc64.h"
#include "hw/sparc/sun4u_ebus.h"
#include "hw/nvram/fw_cfg.h"
#include "hw/core/sysbus.h"
#include "hw/ide/pci.h"
#include "hw/core/loader.h"
#include "hw/core/fw-path-provider.h"
#include "elf.h"
#include "trace.h"
#include "qom/object.h"
#include "qom/compat-properties.h"

#define KERNEL_LOAD_ADDR     0x00404000
#define CMDLINE_ADDR         0x003ff000
#define PROM_SIZE_MAX        (4 * MiB)
#define PROM_VADDR           0x000ffd00000ULL
#define PBM_SPECIAL_BASE     0x1fe00000000ULL
/* A UPA port's space; 0x1f is the PCI host, 0x1e the graphics slot */
#define UPA_PORT_BASE(port)  (0x1c000000000ULL + ((uint64_t)(port) << 33))
#define PBM_MEM_BASE         0x1ff00000000ULL
#define PBM_PCI_IO_BASE      (PBM_SPECIAL_BASE + 0x02000000ULL)
#define PROM_FILENAME        "openbios-sparc64"
/* Sun's OpenBoot for the Ultra 5/10: the sun4u machine's default */
#define OBP_FILENAME         "ultra5-obp-3.31.bin"
#define HME_ROM_FILENAME     "QEMU,hme.bin"
#define NVRAM_SIZE           0x2000
#define BIOS_CFG_IOPORT      0x510
#define FW_CFG_SPARC64_WIDTH (FW_CFG_ARCH_LOCAL + 0x00)
#define FW_CFG_SPARC64_HEIGHT (FW_CFG_ARCH_LOCAL + 0x01)
#define FW_CFG_SPARC64_DEPTH (FW_CFG_ARCH_LOCAL + 0x02)
/* 1: a Sun keyboard and mouse on the ebus, see ebus_su_input() (LEMU) */
#define FW_CFG_SPARC64_SUN_KEYBOARD (FW_CFG_ARCH_LOCAL + 0x03)

#define IVEC_MAX             0x40

enum {
    sun4u_id = 0,
    sun4v_id = 64,
};

struct hwdef {
    uint16_t machine_id;
    uint64_t prom_addr;
    uint64_t console_serial_base;
};

struct EbusState {
    /*< private >*/
    PCIDevice parent_obj;

    ISABus *isa_bus;
    qemu_irq *isa_irqs_in;
    qemu_irq isa_irqs_out[ISA_NUM_IRQS];
    uint64_t console_serial_base;
    bool sun_keyboard;
    MemoryRegion bar0;
    MemoryRegion bar1;

    /* ultra5: the ebus of a real Ultra 5/10, for Sun's OpenBoot */
    bool ultra5;
    uint32_t bar0_addr;
    MemoryRegion *prom;
    MemoryRegion bar0_flash;
    MemoryRegion bar1_boot;
    MemoryRegion superio_win[8];
    MemoryRegion misc;
    GHashTable *misc_regs;
    MemoryRegion pc87332;
    uint8_t pc87332_index;
    uint8_t pc87332_ident;
    uint8_t pc87332_reg[0x40];
    /* the four ebus DMA engines, see ebus_dma_ops */
    MemoryRegion dma_mr;
    uint32_t dma_csr[4];
    uint32_t dma_addr[4];
    uint32_t dma_count[4];
    bool fdc_irq;
};

OBJECT_DECLARE_SIMPLE_TYPE(EbusState, EBUS)

const char *fw_cfg_arch_key_name(uint16_t key)
{
    static const struct {
        uint16_t key;
        const char *name;
    } fw_cfg_arch_wellknown_keys[] = {
        {FW_CFG_SPARC64_WIDTH, "width"},
        {FW_CFG_SPARC64_HEIGHT, "height"},
        {FW_CFG_SPARC64_DEPTH, "depth"},
        {FW_CFG_SPARC64_SUN_KEYBOARD, "sun-keyboard"},
    };

    for (size_t i = 0; i < ARRAY_SIZE(fw_cfg_arch_wellknown_keys); i++) {
        if (fw_cfg_arch_wellknown_keys[i].key == key) {
            return fw_cfg_arch_wellknown_keys[i].name;
        }
    }
    return NULL;
}

static void fw_cfg_boot_set(void *opaque, const char *boot_device,
                            Error **errp)
{
    fw_cfg_modify_i16(opaque, FW_CFG_BOOT_DEVICE, boot_device[0]);
}

/*
 * OpenBIOS copies this list to the cpu node's qemu,hwcap-list property
 * for Linux, which gets it from the machine description on sun4v.
 */
static void fw_cfg_build_hwcap_list(FWCfgState *fw_cfg, SPARCCPU *cpu)
{
    static const struct {
        uint32_t mask;
        const char *name;
    } capabilities[] = {
        { 0, "popc" },
        { CPU_FEATURE_FSMULD, "fsmuld" },
        { CPU_FEATURE_VIS1, "vis" },
        { CPU_FEATURE_VIS2, "vis2" },
        { CPU_FEATURE_FMAF, "fmaf" },
        { CPU_FEATURE_VIS3, "vis3" },
        { CPU_FEATURE_IMA, "ima" },
        /* The groups in the CFR value, see CFR_* in target/sparc/translate.c */
        { CPU_FEATURE_CRYPTO, "aes" },
        { CPU_FEATURE_CRYPTO, "sha1" },
        { CPU_FEATURE_CRYPTO, "sha256" },
        { CPU_FEATURE_CRYPTO, "sha512" },
        { CPU_FEATURE_CRYPTO, "crc32c" },
    };
    uint32_t features = cpu->env.def.features;
    GByteArray *array;
    size_t len;

    if (!(features & CPU_FEATURE_CRYPTO)) {
        return;
    }

    array = g_byte_array_new();
    for (size_t i = 0; i < ARRAY_SIZE(capabilities); i++) {
        if ((features & capabilities[i].mask) == capabilities[i].mask) {
            const char *name = capabilities[i].name;

            g_byte_array_append(array, (const guint8 *)name, strlen(name) + 1);
        }
    }

    len = array->len;
    fw_cfg_add_file(fw_cfg, "etc/sparc64/hwcap-list",
                    g_byte_array_free(array, FALSE), len);
}

static int sun4u_NVRAM_set_params(Nvram *nvram, uint16_t NVRAM_size,
                                  const char *arch, ram_addr_t RAM_size,
                                  const char *boot_devices,
                                  uint32_t kernel_image, uint32_t kernel_size,
                                  const char *cmdline,
                                  uint32_t initrd_image, uint32_t initrd_size,
                                  uint32_t NVRAM_image,
                                  int width, int height, int depth,
                                  const uint8_t *macaddr)
{
    unsigned int i;
    int sysp_end;
    uint8_t image[0x1ff0];
    NvramClass *k = NVRAM_GET_CLASS(nvram);

    memset(image, '\0', sizeof(image));

    /* OpenBIOS nvram variables partition */
    sysp_end = chrp_nvram_create_system_partition(image, 0, 0x1fd0, "system");

    /* Free space partition */
    chrp_nvram_create_free_partition(&image[sysp_end], 0x1fd0 - sysp_end);

    Sun_init_header((struct Sun_nvram *)&image[0x1fd8], macaddr, 0x80);

    for (i = 0; i < sizeof(image); i++) {
        (k->write)(nvram, i, image[i]);
    }

    return 0;
}

/*
 * Without an onboard NIC the IDPROM's MAC address is filled in once the
 * machine is complete, from the NICs added with -device (see below).
 */
typedef struct Sun4uIdprom {
    Notifier machine_done;
    Nvram *nvram;
    const char *nic_model;
    /* the board's NIC that sun4u_init() added with no netdev, or NULL */
    NICState *spare_nic;
} Sun4uIdprom;

typedef struct Sun4uNicSearch {
    const char *model;
    NICState *skip;
    NICState *nic;
} Sun4uNicSearch;

static void sun4u_find_nic(NICState *nic, void *opaque)
{
    Sun4uNicSearch *search = opaque;

    if (nic == search->skip) {
        return;
    }
    if (!search->nic && (!search->model ||
                         !strcmp(qemu_get_queue(nic)->model, search->model))) {
        search->nic = nic;
    }
}

/* The NIC created last */
static void sun4u_last_nic(NICState *nic, void *opaque)
{
    *(NICState **)opaque = nic;
}

static void sun4u_idprom_machine_done(Notifier *notifier, void *data)
{
    Sun4uIdprom *idprom = container_of(notifier, Sun4uIdprom, machine_done);
    NvramClass *k = NVRAM_GET_CLASS(idprom->nvram);
    Sun4uNicSearch search = { .model = idprom->nic_model,
                              .skip = idprom->spare_nic };
    struct Sun_nvram header;
    unsigned int i;

    /*
     * The first NIC of the machine's own model (sunhme, the onboard NIC of
     * a real Ultra 5/10, whose MAC address is the one in its IDPROM), else
     * the first NIC of any model.
     */
    qemu_foreach_nic(sun4u_find_nic, &search);
    if (!search.nic) {
        search.model = NULL;
        qemu_foreach_nic(sun4u_find_nic, &search);
    }
    if (!search.nic) {
        return;
    }

    memset(&header, 0, sizeof(header));
    Sun_init_header(&header, search.nic->conf->macaddr.a, 0x80);
    for (i = 0; i < sizeof(header); i++) {
        (k->write)(idprom->nvram, 0x1fd8 + i, ((uint8_t *)&header)[i]);
    }
}

static uint64_t sun4u_load_kernel(const char *kernel_filename,
                                  const char *initrd_filename,
                                  ram_addr_t RAM_size, uint64_t *initrd_size,
                                  uint64_t *initrd_addr, uint64_t *kernel_addr,
                                  uint64_t *kernel_entry)
{
    int linux_boot;
    unsigned int i;
    long kernel_size;
    uint8_t *ptr;
    uint64_t kernel_top = 0;

    linux_boot = (kernel_filename != NULL);

    kernel_size = 0;
    if (linux_boot) {
        kernel_size = load_elf(kernel_filename, NULL, NULL, NULL, kernel_entry,
                               kernel_addr, &kernel_top, NULL,
                               ELFDATA2MSB, EM_SPARCV9, 0, 0);
        if (kernel_size < 0) {
            *kernel_addr = KERNEL_LOAD_ADDR;
            *kernel_entry = KERNEL_LOAD_ADDR;
            kernel_size = load_aout(kernel_filename, KERNEL_LOAD_ADDR,
                                    RAM_size - KERNEL_LOAD_ADDR, true,
                                    TARGET_PAGE_SIZE);
        }
        if (kernel_size < 0) {
            kernel_size = load_image_targphys(kernel_filename,
                                              KERNEL_LOAD_ADDR,
                                              RAM_size - KERNEL_LOAD_ADDR,
                                              NULL);
        }
        if (kernel_size < 0) {
            error_report("could not load kernel '%s'", kernel_filename);
            exit(1);
        }
        /* load initrd above kernel */
        *initrd_size = 0;
        if (initrd_filename && kernel_top) {
            *initrd_addr = TARGET_PAGE_ALIGN(kernel_top);

            *initrd_size = load_image_targphys(initrd_filename,
                                               *initrd_addr,
                                               RAM_size - *initrd_addr, NULL);
            if ((int)*initrd_size < 0) {
                error_report("could not load initial ram disk '%s'",
                             initrd_filename);
                exit(1);
            }
        }
        if (*initrd_size > 0) {
            for (i = 0; i < 64 * TARGET_PAGE_SIZE; i += TARGET_PAGE_SIZE) {
                ptr = rom_ptr(*kernel_addr + i, 32);
                if (ptr && ldl_be_p(ptr + 8) == 0x48647253) { /* HdrS */
                    stl_be_p(ptr + 24, *initrd_addr + *kernel_addr);
                    stl_be_p(ptr + 28, *initrd_size);
                    break;
                }
            }
        }
    }
    return kernel_size;
}

typedef struct ResetData {
    SPARCCPU *cpu;
    uint64_t prom_addr;
} ResetData;

#define TYPE_SUN4U_POWER "power"
OBJECT_DECLARE_SIMPLE_TYPE(PowerDevice, SUN4U_POWER)

struct PowerDevice {
    SysBusDevice parent_obj;

    MemoryRegion power_mmio;
};

/* Power */
static uint64_t power_mem_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void power_mem_write(void *opaque, hwaddr addr,
                            uint64_t val, unsigned size)
{
    /* According to a real Ultra 5, bit 24 controls the power */
    if (val & 0x1000000) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    }
}

static const MemoryRegionOps power_mem_ops = {
    .read = power_mem_read,
    .write = power_mem_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void power_realize(DeviceState *dev, Error **errp)
{
    PowerDevice *d = SUN4U_POWER(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&d->power_mmio, OBJECT(dev), &power_mem_ops, d,
                          "power", sizeof(uint32_t));

    sysbus_init_mmio(sbd, &d->power_mmio);
}

static void power_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = power_realize;
}

static const TypeInfo power_info = {
    .name          = TYPE_SUN4U_POWER,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(PowerDevice),
    .class_init    = power_class_init,
};

static void ebus_fdc_irq_update(EbusState *s);

static void ebus_isa_irq_handler(void *opaque, int n, int level)
{
    EbusState *s = EBUS(opaque);
    qemu_irq irq = s->isa_irqs_out[n];

    /* Pass ISA bus IRQs onto their gpio equivalent */
    trace_ebus_isa_irq_handler(n, level);
    if (s->ultra5 && n == 6) {
        /* the floppy's goes through its DMA engine */
        s->fdc_irq = level;
        ebus_fdc_irq_update(s);
        return;
    }
    if (irq) {
        qemu_set_irq(irq, level);
    }
}

/* EBUS (Eight bit bus) bridge */
/*
 * sun-keyboard: a Sun type 5 keyboard and a Sun mouse on two 16550s of
 * the ebus, "su" ports, as on an Ultra 5/10, instead of the PS/2 8042.
 * Solaris takes them as its console keyboard and mouse: its su driver
 * drives a port with a "keyboard" or "mouse" property, and Solaris 8 has
 * no driver for the 8042. They take ttyc's and ttyd's ports, and the
 * 8042's interrupts (the sabre's INOs 0x29 and 0x2a, those of the
 * keyboard and the mouse on an Ultra 5/10). fw_cfg tells OpenBIOS.
 */
#define SUN4U_SU_KBD 2  /* ISA serial index: ttya and ttyb come first */

/* chr_type NULL: the port with nothing plugged in */
static void ebus_su_input(ISABus *bus, int index, uint32_t iobase,
                          uint32_t irq, const char *chr_type)
{
    ISADevice *isa = isa_new(TYPE_ISA_SERIAL);

    qdev_prop_set_uint32(DEVICE(isa), "index", index);
    qdev_prop_set_uint32(DEVICE(isa), "iobase", iobase);
    qdev_prop_set_uint32(DEVICE(isa), "irq", irq);
    if (chr_type) {
        qdev_prop_set_chr(DEVICE(isa), "chardev",
                          qemu_chardev_new(NULL, chr_type, NULL, NULL,
                                           &error_fatal));
    }
    isa_realize_and_unref(isa, bus, &error_fatal);
}

/*
 * The Ultra 5/10's ebus, as its OpenBoot sees it (prtconf of a real one):
 *
 *   BAR0 (ebus space 0x10, PCI memory 0xf0000000, 16 MB): the flash PROM
 *   BAR1 (ebus space 0x14, PCI memory 0xf1000000, 8 MB):
 *     0x000000  eeprom (MK48T59 NVRAM and clock)
 *     0x200000  SUNW,CS4231 (audio)
 *     0x300000  the PC87332 SuperI/O, one 0x2000 window per chip select:
 *               config 0x30015c, fdthree 0x3023f0, ecpp 0x3043bc,
 *               su (mouse) 0x3062f8, su (keyboard) 0x3083f8
 *     0x400000  se (SAB 82532: ttya, ttyb)
 *     0x504000  SUNW,pll
 *     0x700000  DMA engines, 0x720000 aux registers
 *     0x724000  power, 0x726000 auxio
 *
 * The SuperI/O windows show the ebus' ISA I/O ports, where the 16550s,
 * the floppy and the parallel port are. What has no model yet keeps the
 * values written to it and logs the access (-d unimp).
 */
static uint64_t ebus_misc_read(void *opaque, hwaddr addr, unsigned size)
{
    EbusState *s = opaque;
    uint64_t val = GPOINTER_TO_UINT(g_hash_table_lookup(s->misc_regs,
                                                        GUINT_TO_POINTER(addr)));

    qemu_log_mask(LOG_UNIMP, "ebus: read %u at 0x%06" HWADDR_PRIx
                  " -> 0x%" PRIx64 "\n", size, addr, val);
    return val;
}

static void ebus_misc_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    EbusState *s = opaque;

    qemu_log_mask(LOG_UNIMP, "ebus: write %u at 0x%06" HWADDR_PRIx
                  " <- 0x%" PRIx64 "\n", size, addr, val);
    g_hash_table_insert(s->misc_regs, GUINT_TO_POINTER(addr),
                        GUINT_TO_POINTER((guint)val));
}

static const MemoryRegionOps ebus_misc_ops = {
    .read = ebus_misc_read,
    .write = ebus_misc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
};

/*
 * PC87332 SuperI/O configuration: an index and a data register. After a
 * reset the index reads 0x88 and then 0x00, which is how OpenBoot finds
 * the chip; it then writes each register twice.
 */
#define PC87332_SID 8

static uint64_t pc87332_read(void *opaque, hwaddr addr, unsigned size)
{
    EbusState *s = opaque;
    uint8_t val;

    if (addr == 0) {
        if (s->pc87332_ident < 2) {
            val = s->pc87332_ident++ ? 0x00 : 0x88;
        } else {
            val = s->pc87332_index;
        }
    } else {
        val = s->pc87332_reg[s->pc87332_index & 0x3f];
    }
    trace_ebus_pc87332_read(addr, s->pc87332_index, val);
    return val;
}

static void pc87332_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    EbusState *s = opaque;

    trace_ebus_pc87332_write(addr, s->pc87332_index, val);
    if (addr == 0) {
        s->pc87332_index = val;
        s->pc87332_ident = 2;
    } else if ((s->pc87332_index & 0x3f) != PC87332_SID) {
        s->pc87332_reg[s->pc87332_index & 0x3f] = val;
    }
}

static const MemoryRegionOps pc87332_ops = {
    .read = pc87332_read,
    .write = pc87332_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/*
 * The ebus DMA engines of the Ultra 5/10 (Linux: ebus_dma, Solaris: the
 * ecpp, audiocs and fd drivers): ecpp at 0x700000, audio playback at
 * 0x702000, audio record at 0x704000, the floppy at 0x706000. Each has a
 * control and status register (CSR), an address and a count, little
 * endian. The drivers reset an engine and wait for its pending cycles
 * to drain; Solaris's fd spun forever on a register that kept what it
 * wrote. The device's interrupt shows in INT_PEND, and goes on to the
 * sabre only with INT_EN: the floppy's (INO 0x27) does so here, so a
 * controller reset with the engine's interrupt off no longer reaches
 * Solaris ("pcipsy0: spurious interrupt from ino 0x27"). The engines move
 * no data: no floppy or parallel transfers, and no audio.
 */
#define EBDMA_CSR_INT_PEND  0x00000001
#define EBDMA_CSR_ERR_PEND  0x00000002
#define EBDMA_CSR_DRAIN     0x00000004
#define EBDMA_CSR_INT_EN    0x00000010
#define EBDMA_CSR_RESET     0x00000080
#define EBDMA_CSR_CYC_PEND  0x00000400
#define EBDMA_CSR_TC        0x00004000
#define EBDMA_CSR_DMA_ON    0x02000000
#define EBDMA_CSR_A_LOADED  0x04000000
#define EBDMA_CSR_NA_LOADED 0x08000000
#define EBDMA_CSR_STATUS    (EBDMA_CSR_INT_PEND | EBDMA_CSR_ERR_PEND | \
                             EBDMA_CSR_DRAIN | EBDMA_CSR_CYC_PEND | \
                             EBDMA_CSR_TC | EBDMA_CSR_DMA_ON | \
                             EBDMA_CSR_A_LOADED | EBDMA_CSR_NA_LOADED)
#define EBUS_DMA_FDC        3

static void ebus_fdc_irq_update(EbusState *s)
{
    qemu_set_irq(s->isa_irqs_out[6], s->fdc_irq &&
                 (s->dma_csr[EBUS_DMA_FDC] & EBDMA_CSR_INT_EN));
}

static uint64_t ebus_dma_read(void *opaque, hwaddr addr, unsigned size)
{
    EbusState *s = opaque;
    int n = addr >> 13;
    uint32_t val = 0;

    switch (addr & 0x1fff) {
    case 0x0:
        val = s->dma_csr[n] & ~EBDMA_CSR_STATUS;
        if (n == EBUS_DMA_FDC && s->fdc_irq) {
            val |= EBDMA_CSR_INT_PEND;
        }
        break;
    case 0x4:
        val = s->dma_addr[n];
        break;
    case 0x8:
        val = s->dma_count[n];
        break;
    }
    trace_ebus_dma_read(n, addr & 0x1fff, val);
    return val;
}

static void ebus_dma_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    EbusState *s = opaque;
    int n = addr >> 13;

    trace_ebus_dma_write(n, addr & 0x1fff, val);
    switch (addr & 0x1fff) {
    case 0x0:
        s->dma_csr[n] = val & ~EBDMA_CSR_STATUS;
        if (n == EBUS_DMA_FDC) {
            ebus_fdc_irq_update(s);
        }
        break;
    case 0x4:
        s->dma_addr[n] = val;
        break;
    case 0x8:
        s->dma_count[n] = val;
        break;
    }
}

static const MemoryRegionOps ebus_dma_ops = {
    .read = ebus_dma_read,
    .write = ebus_dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void ebus_reset(DeviceState *dev)
{
    EbusState *s = EBUS(dev);

    memset(s->dma_csr, 0, sizeof(s->dma_csr));
    memset(s->dma_addr, 0, sizeof(s->dma_addr));
    memset(s->dma_count, 0, sizeof(s->dma_count));
    if (s->ultra5) {
        ebus_fdc_irq_update(s);
    }
    s->pc87332_ident = 0;
    s->pc87332_index = 0;
    memset(s->pc87332_reg, 0, sizeof(s->pc87332_reg));
    s->pc87332_reg[PC87332_SID] = 0x10;
    if (s->misc_regs) {
        g_hash_table_remove_all(s->misc_regs);
    }
}

/*
 * The Ultra 5/10's ebus (PCIO) answers in BAR0 at PCI memory 0xf0000000 from
 * reset: the CPU fetches its first instructions from the flash PROM there,
 * before OpenBoot sets up PCI. OpenBoot never writes or sizes BAR0 and puts
 * 0xf0000000 in the ebus' ranges; FreeBSD's ebus driver compares the two and
 * didn't attach with BAR0 at 0 ("mismatch in start of range 0"), which left
 * it without the se ports (its console), the eeprom (its clock) and the rest
 * of the ebus. The exit phase runs after the PCI bus has reset the BARs.
 */
#define ULTRA5_EBUS_BAR0 0xf0000000

static void ebus_reset_exit(Object *obj, ResetType type)
{
    EbusState *s = EBUS(obj);
    PCIDevice *pci_dev = PCI_DEVICE(obj);

    if (s->ultra5) {
        pci_default_write_config(pci_dev, PCI_BASE_ADDRESS_0,
                                 s->bar0_addr, 4);
    }
}

MemoryRegion *sun4u_ebus_bar1(PCIDevice *ebus)
{
    return &EBUS(ebus)->bar1;
}

MemoryRegion *sun4u_ebus_bar1_boot(PCIDevice *ebus)
{
    return &EBUS(ebus)->bar1_boot;
}

static void ebus_realize_ultra5(EbusState *s, PCIDevice *pci_dev)
{
    MemoryRegion *io = pci_address_space_io(pci_dev);
    DeviceState *dev;
    SysBusDevice *sbd;
    ISADevice *isa_dev;
    DriveInfo *fd[MAX_FD];
    int i;

    /* BAR1: 8 MB of PCI memory */
    memory_region_init(&s->bar1, OBJECT(s), "ebus-bar1", 8 * MiB);
    s->misc_regs = g_hash_table_new(g_direct_hash, g_direct_equal);
    memory_region_init_io(&s->misc, OBJECT(s), &ebus_misc_ops, s,
                          "ebus-misc", 8 * MiB);
    memory_region_add_subregion_overlap(&s->bar1, 0, &s->misc, -1);
    /* the DMA engines, one each 0x2000: the engine is addr >> 13 */
    memory_region_init_io(&s->dma_mr, OBJECT(s), &ebus_dma_ops, s,
                          "ebus-dma", 4 * 0x2000);
    memory_region_add_subregion(&s->bar1, 0x700000, &s->dma_mr);
    for (i = 0; i < ARRAY_SIZE(s->superio_win); i++) {
        g_autofree char *name = g_strdup_printf("ebus-superio-cs%d", i);

        memory_region_init_alias(&s->superio_win[i], OBJECT(s), name, io,
                                 0, 0x2000);
        memory_region_add_subregion(&s->bar1, 0x300000 + i * 0x2000,
                                    &s->superio_win[i]);
    }
    /* the alias that OpenBoot reaches before it has set up PCI */
    memory_region_init_alias(&s->bar1_boot, OBJECT(s), "ebus-bar1-boot",
                             &s->bar1, 0, 8 * MiB);

    /* BAR0: 16 MB, the flash PROM at its start */
    memory_region_init(&s->bar0, OBJECT(s), "ebus-bar0", 16 * MiB);
    if (s->prom) {
        memory_region_init_alias(&s->bar0_flash, OBJECT(s), "ebus-flash",
                                 s->prom, 0, MIN(memory_region_size(s->prom),
                                                 16 * MiB));
        memory_region_add_subregion(&s->bar0, 0, &s->bar0_flash);
    }

    /* PC87332 configuration registers */
    memory_region_init_io(&s->pc87332, OBJECT(s), &pc87332_ops, s,
                          "pc87332", 2);
    memory_region_add_subregion(io, 0x15c, &s->pc87332);

    /* se: ttya and ttyb, on the SAB 82532 (the sabre's INO 0x2b) */
    dev = qdev_new(TYPE_SAB82532);
    qdev_prop_set_chr(dev, "chrA", serial_hd(0));
    qdev_prop_set_chr(dev, "chrB", serial_hd(1));
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    memory_region_add_subregion(&s->bar1, 0x400000,
                                sysbus_mmio_get_region(sbd, 0));
    sysbus_connect_irq(sbd, 0, s->isa_irqs_in[4]);

    /*
     * su: the Sun keyboard and mouse, on the SuperI/O's 16550s. With no
     * keyboard OpenBoot and Solaris take their input from ttya, as their
     * output with no screen (sun-keyboard, see sun4u_init()).
     */
    ebus_su_input(s->isa_bus, 0, 0x3f8, 1,
                  s->sun_keyboard ? TYPE_CHARDEV_SUNKBD : NULL);
    ebus_su_input(s->isa_bus, 1, 0x2f8, 12,
                  s->sun_keyboard ? TYPE_CHARDEV_SUNMOUSE : NULL);

    /* ecpp: the parallel port */
    if (parallel_hds[0]) {
        isa_dev = isa_new(TYPE_ISA_PARALLEL);
        qdev_prop_set_uint32(DEVICE(isa_dev), "index", 0);
        qdev_prop_set_uint32(DEVICE(isa_dev), "iobase", 0x3bc);
        qdev_prop_set_uint32(DEVICE(isa_dev), "irq", 7);
        qdev_prop_set_chr(DEVICE(isa_dev), "chardev", parallel_hds[0]);
        isa_realize_and_unref(isa_dev, s->isa_bus, &error_fatal);
    }

    /* fdthree: the floppy */
    for (i = 0; i < MAX_FD; i++) {
        fd[i] = drive_get(IF_FLOPPY, 0, i);
    }
    isa_dev = isa_new(TYPE_ISA_FDC);
    qdev_prop_set_uint32(DEVICE(isa_dev), "dma", -1);
    isa_realize_and_unref(isa_dev, s->isa_bus, &error_fatal);
    isa_fdc_init_drives(isa_dev, fd);

    /* power */
    dev = qdev_new(TYPE_SUN4U_POWER);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    memory_region_add_subregion(&s->bar1, 0x724000,
                                sysbus_mmio_get_region(sbd, 0));

    pci_dev->config[0x04] = 0x06; /* command = bus master, pci mem */
    pci_dev->config[0x06] = 0xa0; /* status = fast back-to-back, 66MHz */
    pci_dev->config[0x07] = 0x03; /* status = medium devsel */
    pci_dev->config[0x0D] = 0x0a; /* latency_timer */
    pci_register_bar(pci_dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar0);
    pci_register_bar(pci_dev, 1, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar1);
}

static void ebus_realize(PCIDevice *pci_dev, Error **errp)
{
    EbusState *s = EBUS(pci_dev);
    ISADevice *isa_dev;
    SysBusDevice *sbd;
    DeviceState *dev;
    DriveInfo *fd[MAX_FD];
    int i;

    s->isa_bus = isa_bus_new(DEVICE(pci_dev), get_system_memory(),
                             pci_address_space_io(pci_dev), errp);
    if (!s->isa_bus) {
        error_setg(errp, "unable to instantiate EBUS ISA bus");
        return;
    }

    /* ISA bus */
    s->isa_irqs_in = qemu_allocate_irqs(ebus_isa_irq_handler, s, ISA_NUM_IRQS);
    isa_bus_register_input_irqs(s->isa_bus, s->isa_irqs_in);
    qdev_init_gpio_out_named(DEVICE(s), s->isa_irqs_out, "isa-irq",
                             ISA_NUM_IRQS);

    if (s->ultra5) {
        ebus_realize_ultra5(s, pci_dev);
        return;
    }

    /* Serial ports */
    i = 0;
    if (s->console_serial_base) {
        serial_mm_init(pci_address_space(pci_dev), s->console_serial_base,
                       0, NULL, 115200, serial_hd(i), DEVICE_BIG_ENDIAN);
        i++;
    }
    serial_hds_isa_init(s->isa_bus, i,
                        s->sun_keyboard ? SUN4U_SU_KBD : MAX_ISA_SERIAL_PORTS);

    /* Parallel ports */
    parallel_hds_isa_init(s->isa_bus, MAX_PARALLEL_PORTS);

    /* Keyboard */
    if (s->sun_keyboard) {
        ebus_su_input(s->isa_bus, SUN4U_SU_KBD, 0x3e8, 1, TYPE_CHARDEV_SUNKBD);
        ebus_su_input(s->isa_bus, SUN4U_SU_KBD + 1, 0x2e8, 12,
                      TYPE_CHARDEV_SUNMOUSE);
    } else {
        isa_create_simple(s->isa_bus, TYPE_I8042);
    }

    /* Floppy */
    for (i = 0; i < MAX_FD; i++) {
        fd[i] = drive_get(IF_FLOPPY, 0, i);
    }
    isa_dev = isa_new(TYPE_ISA_FDC);
    dev = DEVICE(isa_dev);
    qdev_prop_set_uint32(dev, "dma", -1);
    isa_realize_and_unref(isa_dev, s->isa_bus, &error_fatal);
    isa_fdc_init_drives(isa_dev, fd);

    /* Power */
    dev = qdev_new(TYPE_SUN4U_POWER);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    memory_region_add_subregion(pci_address_space_io(pci_dev), 0x7240,
                                sysbus_mmio_get_region(sbd, 0));

    /* PCI */
    pci_dev->config[0x04] = 0x06; // command = bus master, pci mem
    pci_dev->config[0x05] = 0x00;
    pci_dev->config[0x06] = 0xa0; // status = fast back-to-back, 66MHz, no error
    pci_dev->config[0x07] = 0x03; // status = medium devsel
    pci_dev->config[0x09] = 0x00; // programming i/f
    pci_dev->config[0x0D] = 0x0a; // latency_timer

    /*
     * BAR0 is accessed by OpenBSD but not for ebus device access: allow any
     * memory access to this region to succeed which allows the OpenBSD kernel
     * to boot.
     */
    memory_region_init_io(&s->bar0, OBJECT(s), &unassigned_io_ops, s,
                          "bar0", 0x1000000);
    pci_register_bar(pci_dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar0);
    memory_region_init_alias(&s->bar1, OBJECT(s), "bar1",
                             pci_address_space_io(pci_dev), 0, 0x8000);
    pci_register_bar(pci_dev, 1, PCI_BASE_ADDRESS_SPACE_IO, &s->bar1);
}

static const Property ebus_properties[] = {
    DEFINE_PROP_UINT64("console-serial-base", EbusState,
                       console_serial_base, 0),
    DEFINE_PROP_BOOL("sun-keyboard", EbusState, sun_keyboard, false),
    DEFINE_PROP_BOOL("ultra5", EbusState, ultra5, false),
    DEFINE_PROP_UINT32("bar0", EbusState, bar0_addr, ULTRA5_EBUS_BAR0),
    DEFINE_PROP_LINK("prom", EbusState, prom, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void ebus_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    k->realize = ebus_realize;
    device_class_set_legacy_reset(dc, ebus_reset);
    rc->phases.exit = ebus_reset_exit;
    k->vendor_id = PCI_VENDOR_ID_SUN;
    k->device_id = PCI_DEVICE_ID_SUN_EBUS;
    k->revision = 0x01;
    k->class_id = PCI_CLASS_BRIDGE_OTHER;
    device_class_set_props(dc, ebus_properties);
    /*
     * Its PCI configuration space: without it a migrated machine had the
     * command register and BAR0 (which OpenBSD reads) back at their reset
     * values, BAR0 unmapped.
     */
    dc->vmsd = &vmstate_pci_device;
}

static const TypeInfo ebus_info = {
    .name          = TYPE_EBUS,
    .parent        = TYPE_PCI_DEVICE,
    .class_init    = ebus_class_init,
    .instance_size = sizeof(EbusState),
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

#define TYPE_OPENPROM "openprom"
typedef struct PROMState PROMState;
DECLARE_INSTANCE_CHECKER(PROMState, OPENPROM,
                         TYPE_OPENPROM)

struct PROMState {
    SysBusDevice parent_obj;

    MemoryRegion prom;
};

static uint64_t translate_prom_address(void *opaque, uint64_t addr)
{
    hwaddr *base_addr = (hwaddr *)opaque;
    return addr + *base_addr - PROM_VADDR;
}

/*
 * OpenBoot's variables as it saved them after "setenv diag-switch? false"
 * on an NVRAM it had set to its defaults: auto-boot? true, boot-device
 * "disk net". Without them (no NVRAM file, or a new empty one) it sets
 * diag-switch? to true and boots from the network.
 */
static const SunOBPNvramChunk sun4u_obp_nvram[] = {
    { 0x000, 3, (const uint8_t[]) { 0xe4, 0x00, 0x40 } },
    { 0x00b, 1, (const uint8_t[]) { 0x01 } },
    { 0x2c3, 16, (const uint8_t[]) {
        0x22, 0x00, 0x00, 0x00, 0x50, 0xff, 0x00, 0x08, 0x64, 0x69, 0x73,
        0x6b, 0x20, 0x6e, 0x65, 0x74 } },
    { 0x44e, 4, (const uint8_t[]) { 0x03, 0x6e, 0x65, 0x74 } },
    { 0x5d3, 6, (const uint8_t[]) { 0xff, 0x04, 0x62, 0x6f, 0x6f, 0x74 } },
    { 0x618, 11, (const uint8_t[]) {
        0x40, 0x00, 0x08, 0x6b, 0x65, 0x79, 0x62, 0x6f, 0x61, 0x72, 0x64 } },
    { 0x63c, 7, (const uint8_t[]) {
        0x06, 0x73, 0x63, 0x72, 0x65, 0x65, 0x6e } },
    { 0x65f, 6, (const uint8_t[]) { 0x05, 0x31, 0x2c, 0x32, 0x2c, 0x33 } },
    { 0x671, 8, (const uint8_t[]) {
        0x07, 0x31, 0x2c, 0x32, 0x2c, 0x33, 0x2c, 0x34 } },
    { 0x683, 39, (const uint8_t[]) {
        0x0c, 0x39, 0x36, 0x30, 0x30, 0x2c, 0x38, 0x2c, 0x6e, 0x2c, 0x31,
        0x2c, 0x2d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x39, 0x36, 0x30,
        0x30, 0x2c, 0x38, 0x2c, 0x6e, 0x2c, 0x31, 0x2c, 0x2d, 0x00, 0x00,
        0x00, 0x00, 0x00, 0xff, 0x00, 0xff } },
    { 0x832, 2, (const uint8_t[]) { 0x07, 0xff } },
};

/*
 * Sun's own OpenBoot for the Ultra 5/10 comes as the image of its 1 MB
 * flash: OBP in the first half, POST in the second, each with an "OBMD"
 * header at its start. OpenBIOS is an ELF file.
 */
static bool prom_is_sun_obp(const char *filename)
{
    FILE *f = fopen(filename, "rb");
    char magic[4];
    bool obp;

    if (!f) {
        return false;
    }
    obp = fread(magic, 1, 4, f) == 4 && !memcmp(magic, "OBMD", 4);
    fclose(f);
    return obp;
}

/* Boot PROM: OpenBIOS, or Sun's OpenBoot (returns true for it) */
static bool prom_init(hwaddr addr, const char *bios_name, bool obp_default,
                      MemoryRegion **mr)
{
    DeviceState *dev;
    SysBusDevice *s;
    char *filename = NULL;
    bool obp = false;
    int ret;

    dev = qdev_new(TYPE_OPENPROM);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    sysbus_mmio_map(s, 0, addr);
    *mr = sysbus_mmio_get_region(s, 0);

    /* load boot prom */
    if (bios_name == NULL && obp_default) {
        filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, OBP_FILENAME);
        if (filename) {
            bios_name = OBP_FILENAME;
        } else {
            warn_report("no %s, the machine starts OpenBIOS", OBP_FILENAME);
        }
    }
    if (bios_name == NULL) {
        bios_name = PROM_FILENAME;
    }
    if (!filename) {
        filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, bios_name);
    }
    if (filename) {
        obp = prom_is_sun_obp(filename);
        ret = load_elf(filename, NULL, translate_prom_address, &addr,
                       NULL, NULL, NULL, NULL, ELFDATA2MSB, EM_SPARCV9, 0, 0);
        if (ret < 0 || ret > PROM_SIZE_MAX) {
            ret = load_image_targphys(filename, addr, PROM_SIZE_MAX, NULL);
        }
        g_free(filename);
    } else {
        ret = -1;
    }
    if (ret < 0 || ret > PROM_SIZE_MAX) {
        error_report("could not load prom '%s'", bios_name);
        exit(1);
    }
    return obp;
}

static void prom_realize(DeviceState *ds, Error **errp)
{
    PROMState *s = OPENPROM(ds);
    SysBusDevice *dev = SYS_BUS_DEVICE(ds);

    if (!memory_region_init_rom(&s->prom, OBJECT(ds), "sun4u.prom",
                                PROM_SIZE_MAX, errp)) {
        return;
    }
    sysbus_init_mmio(dev, &s->prom);
}

static void prom_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = prom_realize;
}

static const TypeInfo prom_info = {
    .name          = TYPE_OPENPROM,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(PROMState),
    .class_init    = prom_class_init,
};


#define TYPE_SUN4U_MEMORY "memory"
typedef struct RamDevice RamDevice;
DECLARE_INSTANCE_CHECKER(RamDevice, SUN4U_RAM,
                         TYPE_SUN4U_MEMORY)

struct RamDevice {
    SysBusDevice parent_obj;

    MemoryRegion ram;
    uint64_t size;
};

/* System RAM */
static void ram_realize(DeviceState *dev, Error **errp)
{
    RamDevice *d = SUN4U_RAM(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_ram(&d->ram, OBJECT(d), "sun4u.ram", d->size,
                           &error_fatal);
    sysbus_init_mmio(sbd, &d->ram);
}

static void ram_init(hwaddr addr, ram_addr_t RAM_size)
{
    DeviceState *dev;
    SysBusDevice *s;
    RamDevice *d;

    /* allocate RAM */
    dev = qdev_new(TYPE_SUN4U_MEMORY);
    s = SYS_BUS_DEVICE(dev);

    d = SUN4U_RAM(dev);
    d->size = RAM_size;
    sysbus_realize_and_unref(s, &error_fatal);

    sysbus_mmio_map(s, 0, addr);
}

/*
 * The UltraSPARC-IIi's memory controller, as Sun's OpenBoot sizes it on
 * the Ultra 5/10: two DIMM pairs, each with two sides (banks) of up to
 * 256 MB. Pair 0 has its sides at 0 and 0x20000000, pair 1 at 0x10000000
 * and 0x30000000, so 256, 512, 768 or 1024 MB lie flat from 0. OpenBoot
 * finds a side by writing and reading a pattern there, and its size by
 * aliasing (none here: the largest DIMMs). An empty side reads 0, with no
 * error.
 */
#define ULTRA5_SIDE_SIZE (256 * MiB)

static uint64_t ultra5_no_memory_read(void *opaque, hwaddr addr,
                                      unsigned size)
{
    return 0;
}

static void ultra5_no_memory_write(void *opaque, hwaddr addr, uint64_t val,
                                   unsigned size)
{
}

static const MemoryRegionOps ultra5_no_memory_ops = {
    .read = ultra5_no_memory_read,
    .write = ultra5_no_memory_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
};

static void ram_init_ultra5(ram_addr_t ram_size)
{
    MemoryRegion *no_mem = g_new(MemoryRegion, 1);

    if (ram_size % ULTRA5_SIDE_SIZE || ram_size > 4 * ULTRA5_SIDE_SIZE) {
        error_report("Sun's OpenBoot on the Ultra 5/10 takes 256, 512, 768 "
                     "or 1024 MB of memory (-m), as the board's DIMMs; "
                     "-bios openbios-sparc64 takes other sizes");
        exit(1);
    }
    ram_init(0, ram_size);
    memory_region_init_io(no_mem, NULL, &ultra5_no_memory_ops, NULL,
                          "ultra5.no-memory", 4 * ULTRA5_SIDE_SIZE);
    memory_region_add_subregion_overlap(get_system_memory(), 0, no_mem, -1);
}

static const Property ram_properties[] = {
    DEFINE_PROP_UINT64("size", RamDevice, size, 0),
};

static void ram_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ram_realize;
    device_class_set_props(dc, ram_properties);
}

static const TypeInfo ram_info = {
    .name          = TYPE_SUN4U_MEMORY,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RamDevice),
    .class_init    = ram_class_init,
};

/* A Sun keyboard and mouse instead of the 8042, see ebus_su_input() */
static bool sun4u_sun_keyboard;

static bool sun4u_get_sun_keyboard(Object *obj, Error **errp)
{
    return sun4u_sun_keyboard;
}

static void sun4u_set_sun_keyboard(Object *obj, bool value, Error **errp)
{
    sun4u_sun_keyboard = value;
}

/* Halt the CPU in the guest's idle loop, see target/sparc/sparc64_idle.c */
static bool sun4u_idle_halt = true;

static bool sun4u_get_idle_halt(Object *obj, Error **errp)
{
    return sun4u_idle_halt;
}

static void sun4u_set_idle_halt(Object *obj, bool value, Error **errp)
{
    sun4u_idle_halt = value;
}

/*
 * Sun's OpenBoot names a PCI node after its subsystem IDs when it has them,
 * and then its built-in drivers (ebus, hme) do not take the node. The real
 * onboard devices have none, except the cmd646 (1095:0646). QEMU gives every
 * device its own default subsystem IDs: take those away.
 */
typedef struct Sun4uObpPci {
    Notifier machine_done;
    PCIBus *bus;
} Sun4uObpPci;

static void sun4u_obp_pci_dev(PCIBus *bus, PCIDevice *d, void *opaque)
{
    uint8_t *c = d->config;

    if (pci_get_word(c + PCI_VENDOR_ID) == PCI_VENDOR_ID_LSI_LOGIC &&
        pci_get_word(c + PCI_DEVICE_ID) == PCI_DEVICE_ID_LSI_53C875 &&
        !pci_get_word(c + PCI_SUBSYSTEM_VENDOR_ID)) {
        /* its driver in OpenBoot is only for the 53C875 without one */
        pci_set_word(c + PCI_SUBSYSTEM_ID, 0);
        return;
    }
    if (object_dynamic_cast(OBJECT(d), "sunhme") && !d->romfile) {
        /* romfile= and the board's hme have an empty one */
        warn_report("no %s, OpenBoot does not know the sunhme in slot %d",
                    HME_ROM_FILENAME, PCI_SLOT(d->devfn));
    }

    if ((c[PCI_HEADER_TYPE] & ~PCI_HEADER_TYPE_MULTI_FUNCTION) !=
        PCI_HEADER_TYPE_NORMAL ||
        pci_get_word(c + PCI_SUBSYSTEM_VENDOR_ID) !=
        PCI_SUBVENDOR_ID_REDHAT_QUMRANET ||
        pci_get_word(c + PCI_SUBSYSTEM_ID) != PCI_SUBDEVICE_ID_QEMU) {
        return;
    }
    if (pci_get_word(c + PCI_VENDOR_ID) == PCI_VENDOR_ID_CMD &&
        pci_get_word(c + PCI_DEVICE_ID) == PCI_DEVICE_ID_CMD_646) {
        pci_set_word(c + PCI_SUBSYSTEM_VENDOR_ID, PCI_VENDOR_ID_CMD);
        pci_set_word(c + PCI_SUBSYSTEM_ID, PCI_DEVICE_ID_CMD_646);
    } else {
        pci_set_word(c + PCI_SUBSYSTEM_VENDOR_ID, 0);
        pci_set_word(c + PCI_SUBSYSTEM_ID, 0);
    }
}

static void sun4u_obp_pci_bus(PCIBus *bus, void *opaque)
{
    pci_for_each_device_under_bus(bus, sun4u_obp_pci_dev, NULL);
}

static void sun4u_obp_pci_machine_done(Notifier *notifier, void *data)
{
    Sun4uObpPci *s = container_of(notifier, Sun4uObpPci, machine_done);

    pci_for_each_bus(s->bus, sun4u_obp_pci_bus, NULL);
}

/*
 * OpenBoot has a driver for the board's hme only: a sunhme in a PCI slot
 * (-device, -nic) brings its own FCode, in its expansion ROM, as Sun's
 * cards do. OpenBIOS doesn't need it, and there the cards stay as they
 * were, without the ROM. It is 64 KiB, as on the cards, whatever the size
 * of the file: a migration needs the same size.
 */
static void sun4u_obp_hme_rom(void)
{
    g_autofree char *rom = qemu_find_file(QEMU_FILE_TYPE_BIOS,
                                          HME_ROM_FILENAME);

    /* without the file, see sun4u_obp_pci_dev() */
    if (rom) {
        object_register_sugar_prop("sunhme", "romfile", HME_ROM_FILENAME,
                                   false);
        object_register_sugar_prop("sunhme", "romsize", "65536", false);
    }
}

void sun4u_obp_pci_ids(PCIBus *bus)
{
    Sun4uObpPci *s = g_new0(Sun4uObpPci, 1);

    s->bus = bus;
    s->machine_done.notify = sun4u_obp_pci_machine_done;
    qemu_add_machine_init_done_notifier(&s->machine_done);
    sun4u_obp_hme_rom();
}

/*
 * The power button. On an Ultra 5/10 a press raises the sabre's power fail
 * ino (0x25), where the ebus "power" node's interrupt goes in OpenBoot's
 * interrupt-map (and OpenBIOS's); the node has no register that tells of
 * the press. Solaris's power driver asks init to shut down and power off
 * ("Power off requested from power button or SC"), as does Linux's sparc
 * power driver. system_powerdown (QMP, Proxmox's qm shutdown) presses it:
 * before, sun4u had nothing for it and the request did nothing.
 */
typedef struct Sun4uPowerButton {
    Notifier powerdown;
    qemu_irq irq;
} Sun4uPowerButton;

static void sun4u_powerdown_req(Notifier *n, void *opaque)
{
    Sun4uPowerButton *b = container_of(n, Sun4uPowerButton, powerdown);

    qemu_irq_pulse(b->irq);
}

static void sun4uv_init(MemoryRegion *address_space_mem,
                        MachineState *machine,
                        const struct hwdef *hwdef)
{
    MachineClass *mc = MACHINE_GET_CLASS(machine);
    SPARCCPU *cpu;
    Nvram *nvram;
    unsigned int i;
    uint64_t initrd_addr, initrd_size, kernel_addr, kernel_size, kernel_entry;
    SabreState *sabre;
    PCIBus *pci_bus, *pci_busA, *pci_busB;
    PCIDevice *ebus, *pci_dev;
    SysBusDevice *s;
    DeviceState *iommu, *dev;
    FWCfgState *fw_cfg;
    NICInfo *nd;
    MACAddr macaddr;
    bool onboard_nic;
    NICState *spare_nic;
    MemoryRegion *prom;
    bool obp;

    /* init CPUs */
    cpu = sparc64_cpu_devinit(machine->cpu_type, hwdef->prom_addr);

    /* IOMMU */
    iommu = qdev_new(TYPE_SUN4U_IOMMU);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(iommu), &error_fatal);

    /* set up devices */
    /* OpenBoot can't start a kernel that -kernel loaded: OpenBIOS does */
    obp = prom_init(hwdef->prom_addr, machine->firmware,
                    hwdef->machine_id == sun4u_id &&
                    !machine->kernel_filename, &prom);
    if (obp) {
        /*
         * OpenBoot measures the CPU clock with %tick and looks it up in a
         * table of the speeds Sun sold: 359 to 363 MHz is a 360 MHz part, an
         * Ultra 5 with 256 KB of E-cache, as SPARC64_ECACHE_SIZE. Its
         * clock-frequency, 360000000, is what Solaris times %tick by.
         */
        cpu->env.tick->frequency = 360 * 1000 * 1000;
        ram_init_ultra5(machine->ram_size);
    } else {
        ram_init(0, machine->ram_size);
    }

    /* Init sabre (PCI host bridge) */
    sabre = SABRE(qdev_new(TYPE_SABRE));
    qdev_prop_set_uint64(DEVICE(sabre), "special-base", PBM_SPECIAL_BASE);
    qdev_prop_set_uint64(DEVICE(sabre), "mem-base", PBM_MEM_BASE);
    qdev_prop_set_bit(DEVICE(sabre), "ultra5-irqs", obp);
    object_property_set_link(OBJECT(sabre), "iommu", OBJECT(iommu),
                             &error_abort);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sabre), &error_fatal);

    /* sabre_config */
    sysbus_mmio_map(SYS_BUS_DEVICE(sabre), 0, PBM_SPECIAL_BASE);
    /* PCI configuration space */
    sysbus_mmio_map(SYS_BUS_DEVICE(sabre), 1, PBM_SPECIAL_BASE + 0x1000000ULL);
    /* pci_ioport */
    sysbus_mmio_map(SYS_BUS_DEVICE(sabre), 2, PBM_SPECIAL_BASE + 0x2000000ULL);

    /* Wire up PCI interrupts to CPU */
    for (i = 0; i < IVEC_MAX; i++) {
        qdev_connect_gpio_out_named(DEVICE(sabre), "ivec-irq", i,
            qdev_get_gpio_in_named(DEVICE(cpu), "ivec-irq", i));
    }
    /* The guest took the vector: the sabre may send the next one */
    qdev_connect_gpio_out_named(DEVICE(cpu), "ivec-taken", 0,
        qdev_get_gpio_in_named(DEVICE(sabre), "ivec-taken", 0));

    pci_bus = PCI_HOST_BRIDGE(sabre)->bus;
    if (obp) {
        sun4u_obp_pci_ids(pci_bus);
    }
    pci_busA = pci_bridge_get_sec_bus(sabre->bridgeA);
    pci_busB = pci_bridge_get_sec_bus(sabre->bridgeB);
    if (obp) {
        simba_set_irq_due(SIMBA_PCI_BRIDGE(sabre->bridgeA),
                          sparc64_cpu_tick_irq_due, cpu);
        simba_set_irq_due(SIMBA_PCI_BRIDGE(sabre->bridgeB),
                          sparc64_cpu_tick_irq_due, cpu);
    }

    /* Only in-built Simba APBs can exist on the root bus, slot 0 on busA is
       reserved (leaving no slots free after on-board devices) however slots
       0-3 are free on busB */
    pci_bus_set_slot_reserved_mask(pci_bus, 0xfffffffc);
    pci_bus_set_slot_reserved_mask(pci_busA, 0xfffffff1);
    /*
     * The Ultra 5/10's cards on busB are devices 1 to 4, and OpenBoot's
     * interrupt-map gives them INOs from 0x10 (see sabre's ultra5-irqs)
     */
    pci_bus_set_slot_reserved_mask(pci_busB, obp ? 0xffffffe1 : 0xfffffff0);

    ebus = pci_new_multifunction(PCI_DEVFN(1, 0), TYPE_EBUS);
    qdev_prop_set_uint64(DEVICE(ebus), "console-serial-base",
                         hwdef->console_serial_base);
    /*
     * Under OpenBoot the keyboard is always a Sun one, and it is there
     * with a screen: without one (-vga none) the console is ttya, input
     * and output, as on an Ultra 5 with nothing plugged in
     */
    qdev_prop_set_bit(DEVICE(ebus), "sun-keyboard", sun4u_sun_keyboard ||
                      (obp && vga_interface_type != VGA_NONE));
    qdev_prop_set_bit(DEVICE(ebus), "ultra5", obp);
    object_property_set_link(OBJECT(ebus), "prom", OBJECT(prom), &error_abort);
    pci_realize_and_unref(ebus, pci_busA, &error_fatal);
    if (obp) {
        /*
         * At reset OpenBoot reaches its console (the se) through the ebus'
         * BAR1 at PCI memory 0xf1000000 before it has set up PCI, as the
         * PROM at 0xf0000000; it assigns the BARs there later.
         */
        memory_region_add_subregion_overlap(get_system_memory(),
                                            PBM_MEM_BASE + 0xf1000000ULL,
                                            &EBUS(ebus)->bar1_boot, 1);
    }

    /* Wire up "well-known" ISA IRQs to PBM legacy obio IRQs */
    qdev_connect_gpio_out_named(DEVICE(ebus), "isa-irq", 7,
        qdev_get_gpio_in_named(DEVICE(sabre), "pbm-irq", OBIO_LPT_IRQ));
    qdev_connect_gpio_out_named(DEVICE(ebus), "isa-irq", 6,
        qdev_get_gpio_in_named(DEVICE(sabre), "pbm-irq", OBIO_FDD_IRQ));
    qdev_connect_gpio_out_named(DEVICE(ebus), "isa-irq", 1,
        qdev_get_gpio_in_named(DEVICE(sabre), "pbm-irq", OBIO_KBD_IRQ));
    qdev_connect_gpio_out_named(DEVICE(ebus), "isa-irq", 12,
        qdev_get_gpio_in_named(DEVICE(sabre), "pbm-irq", OBIO_MSE_IRQ));
    qdev_connect_gpio_out_named(DEVICE(ebus), "isa-irq", 4,
        qdev_get_gpio_in_named(DEVICE(sabre), "pbm-irq", OBIO_SER_IRQ));

    if (hwdef->machine_id == sun4u_id) {
        Sun4uPowerButton *button = g_new0(Sun4uPowerButton, 1);

        button->irq = qdev_get_gpio_in_named(DEVICE(sabre), "pbm-irq",
                                             OBIO_POWER_IRQ);
        button->powerdown.notify = sun4u_powerdown_req;
        qemu_register_powerdown_notifier(&button->powerdown);
    }

    switch (vga_interface_type) {
    case VGA_STD:
        if (obp) {
            /* OpenBoot has no driver for the std VGA: the Ultra 5's own */
            pci_create_simple(pci_busA, PCI_DEVFN(2, 0), "ati-rage-pro");
            vga_interface_created = true;
            break;
        }
        pci_create_simple(pci_busA, PCI_DEVFN(2, 0), "VGA");
        vga_interface_created = true;
        break;
    case VGA_ATI:
        /*
         * -vga ati: the Ultra 5/10's own graphics, an ATI Rage Pro at the
         * place it has there (/pci@1f,0/pci@1,1/SUNW,m64B@2). Its FCode
         * comes in its expansion ROM.
         */
        pci_create_simple(pci_busA, PCI_DEVFN(2, 0), "ati-rage-pro");
        vga_interface_created = true;
        break;
    case VGA_FFB:
        /*
         * -vga ffb: a Creator3D in the UPA graphics slot, port 0x1e, whose
         * FCode OpenBoot finds at the start of the port's space
         */
        if (hwdef->machine_id != sun4u_id) {
            error_report("-vga ffb needs the sun4u machine (a UPA slot)");
            exit(1);
        }
        dev = qdev_new("sun-ffb");
        if (graphic_width || graphic_height) {
            qdev_prop_set_uint16(dev, "width", graphic_width);
            qdev_prop_set_uint16(dev, "height", graphic_height);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, UPA_PORT_BASE(0x1e));
        /* its vertical retrace: the Sabre's UPA64S graphics ino */
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                           qdev_get_gpio_in_named(DEVICE(sabre), "pbm-irq",
                                                  0x33));
        vga_interface_created = true;
        break;
    case VGA_NONE:
        break;
    default:
        abort();   /* Should not happen - types are checked in vl.c already */
    }

    memset(&macaddr, 0, sizeof(MACAddr));
    onboard_nic = false;
    spare_nic = NULL;

    nd = qemu_find_nic_info(mc->default_nic, true, NULL);
    if (nd) {
        pci_dev = pci_new_multifunction(PCI_DEVFN(1, 1), mc->default_nic);
        dev = &pci_dev->qdev;
        /* the board's hme has no ROM of its own */
        qdev_prop_set_string(dev, "romfile", "");
        qdev_set_nic_properties(dev, nd);
        pci_realize_and_unref(pci_dev, pci_busA, &error_fatal);

        memcpy(&macaddr, &nd->macaddr.a, sizeof(MACAddr));
        onboard_nic = true;
    } else if (obp) {
        /*
         * The Ultra 5/10's hme is the second function of its PCIO, the
         * ebus' chip: OpenBoot's net alias always names it
         * (/pci@1f,0/pci@1,1/network@1,1), and FreeBSD's loader gives
         * OpenBoot back the -1 of its finddevice as a phandle, which ends in
         * "Memory Address not Aligned". Without a -net nic of the board's
         * model the board gets one with no netdev (no cable), on the
         * IDPROM's address; that address still comes from the first NIC
         * of the machine (see sun4u_idprom_machine_done()).
         */
        qemu_macaddr_default_if_unset(&macaddr);
        pci_dev = pci_new_multifunction(PCI_DEVFN(1, 1), mc->default_nic);
        dev = &pci_dev->qdev;
        qdev_prop_set_string(dev, "romfile", "");
        qdev_prop_set_macaddr(dev, "mac", macaddr.a);
        pci_realize_and_unref(pci_dev, pci_busA, &error_fatal);
        qemu_foreach_nic(sun4u_last_nic, &spare_nic);
    }
    pci_init_nic_devices(pci_busB, mc->default_nic);

    /* If we don't have an onboard NIC, grab a default MAC address so that
     * we have a valid machine id */
    if (!onboard_nic) {
        qemu_macaddr_default_if_unset(&macaddr);
    }

    pci_dev = pci_new(PCI_DEVFN(3, 0), "cmd646-ide");
    qdev_prop_set_uint32(&pci_dev->qdev, "secondary", 1);
    if (obp) {
        /* OpenBoot finds the drives by their BSY while SRST is held */
        qdev_prop_set_bit(&pci_dev->qdev, "srst-busy", true);
        /* and its disk reads wait 1 ms each time they find it busy */
        qdev_prop_set_bit(&pci_dev->qdev, "sync-pio", true);
    }
    pci_realize_and_unref(pci_dev, pci_busA, &error_fatal);
    pci_ide_create_devs(pci_dev);

    /* Map NVRAM into I/O (ebus) space */
    dev = qdev_new("sysbus-m48t59");
    qdev_prop_set_int32(dev, "base-year", 1968);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    if (obp) {
        /* eeprom@14,0 */
        memory_region_add_subregion(&EBUS(ebus)->bar1, 0,
                                    sysbus_mmio_get_region(s, 0));
    } else {
        memory_region_add_subregion(pci_address_space_io(ebus), 0x2000,
                                    sysbus_mmio_get_region(s, 0));
    }
    nvram = NVRAM(dev);
 
    if (!graphic_width) {
        graphic_width = 1024;
    }
    if (!graphic_height) {
        graphic_height = 768;
    }
    if (!graphic_depth) {
        graphic_depth = 8;
    }

    initrd_size = 0;
    initrd_addr = 0;
    kernel_size = sun4u_load_kernel(machine->kernel_filename,
                                    machine->initrd_filename,
                                    machine->ram_size, &initrd_size, &initrd_addr,
                                    &kernel_addr, &kernel_entry);

    if (obp) {
        /*
         * OpenBoot keeps its own variables in the NVRAM and sets them to
         * their defaults when their checksum is wrong. It needs the IDPROM
         * (machine type 0x80, the MAC address) at its end.
         */
        NvramClass *k = NVRAM_GET_CLASS(nvram);
        struct Sun_nvram header;

        if (!m48t59_nvram_restored(nvram)) {
            sun_obp_nvram_init(nvram, sun4u_obp_nvram,
                               ARRAY_SIZE(sun4u_obp_nvram));
        }
        sun_obp_nvram_env(nvram, machine->boot_config.order);
        Sun_init_header(&header, (uint8_t *)&macaddr, 0x80);
        for (i = 0; i < sizeof(header); i++) {
            (k->write)(nvram, 0x1fd8 + i, ((uint8_t *)&header)[i]);
        }
    } else
    sun4u_NVRAM_set_params(nvram, NVRAM_SIZE, "Sun4u", machine->ram_size,
                           machine->boot_config.order,
                           kernel_addr, kernel_size,
                           machine->kernel_cmdline,
                           initrd_addr, initrd_size,
                           /* XXX: need an option to load a NVRAM image */
                           0,
                           graphic_width, graphic_height, graphic_depth,
                           (uint8_t *)&macaddr);

    /*
     * OpenBIOS gives the guest the IDPROM's MAC address as the system's,
     * and the sunhme has no other: NetBSD and Solaris use it for hme0. A
     * NIC added with -device (as most management tools do) doesn't exist
     * yet, so without an onboard NIC the IDPROM has a default address that
     * is the same for every machine. Take the address from the NICs once
     * they are all there, before the firmware reads it.
     */
    if (!onboard_nic) {
        Sun4uIdprom *idprom = g_new0(Sun4uIdprom, 1);

        idprom->nvram = nvram;
        idprom->nic_model = mc->default_nic;
        idprom->spare_nic = spare_nic;
        idprom->machine_done.notify = sun4u_idprom_machine_done;
        qemu_add_machine_init_done_notifier(&idprom->machine_done);
    }

    dev = qdev_new(TYPE_FW_CFG_IO);
    qdev_prop_set_bit(dev, "dma_enabled", false);
    object_property_add_child(OBJECT(ebus), TYPE_FW_CFG, OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion(pci_address_space_io(ebus), BIOS_CFG_IOPORT,
                                &FW_CFG_IO(dev)->comb_iomem);

    fw_cfg = FW_CFG(dev);
    fw_cfg_add_i16(fw_cfg, FW_CFG_NB_CPUS, (uint16_t)machine->smp.cpus);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MAX_CPUS, (uint16_t)machine->smp.max_cpus);
    fw_cfg_add_i64(fw_cfg, FW_CFG_RAM_SIZE, (uint64_t)machine->ram_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MACHINE_ID, hwdef->machine_id);
    fw_cfg_add_i64(fw_cfg, FW_CFG_KERNEL_ADDR, kernel_entry);
    fw_cfg_add_i64(fw_cfg, FW_CFG_KERNEL_SIZE, kernel_size);
    if (machine->kernel_cmdline) {
        fw_cfg_add_i32(fw_cfg, FW_CFG_CMDLINE_SIZE,
                       strlen(machine->kernel_cmdline) + 1);
        fw_cfg_add_string(fw_cfg, FW_CFG_CMDLINE_DATA, machine->kernel_cmdline);
    } else {
        fw_cfg_add_i32(fw_cfg, FW_CFG_CMDLINE_SIZE, 0);
    }
    fw_cfg_add_i64(fw_cfg, FW_CFG_INITRD_ADDR, initrd_addr);
    fw_cfg_add_i64(fw_cfg, FW_CFG_INITRD_SIZE, initrd_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_BOOT_DEVICE, machine->boot_config.order[0]);

    fw_cfg_add_i16(fw_cfg, FW_CFG_SPARC64_WIDTH, graphic_width);
    fw_cfg_add_i16(fw_cfg, FW_CFG_SPARC64_HEIGHT, graphic_height);
    fw_cfg_add_i16(fw_cfg, FW_CFG_SPARC64_DEPTH, graphic_depth);
    fw_cfg_add_i16(fw_cfg, FW_CFG_SPARC64_SUN_KEYBOARD, sun4u_sun_keyboard);
    fw_cfg_build_hwcap_list(fw_cfg, cpu);

    qemu_register_boot_set(fw_cfg_boot_set, fw_cfg);

    /*
     * Mark internal PCI busses as full so that the plugging of additional
     * PCI devices happens on the right bus that still has free slots:
     */
    qbus_mark_full(&pci_bus->qbus);
    qbus_mark_full(&pci_busA->qbus);
}

/*
 * Implementation of an interface to adjust firmware path
 * for the bootindex property handling.
 */
static char *sun4u_fw_dev_path(FWPathProvider *p, BusState *bus,
                               DeviceState *dev)
{
    PCIDevice *pci;

    if (!strcmp(object_get_typename(OBJECT(dev)), "pbm-bridge")) {
        pci = PCI_DEVICE(dev);

        if (PCI_FUNC(pci->devfn)) {
            return g_strdup_printf("pci@%x,%x", PCI_SLOT(pci->devfn),
                                   PCI_FUNC(pci->devfn));
        } else {
            return g_strdup_printf("pci@%x", PCI_SLOT(pci->devfn));
        }
    }

    if (!strcmp(object_get_typename(OBJECT(dev)), "ide-hd")) {
        return g_strdup("disk");
    }

    if (!strcmp(object_get_typename(OBJECT(dev)), "ide-cd")) {
        return g_strdup("cdrom");
    }

    if (!strcmp(object_get_typename(OBJECT(dev)), "virtio-blk-device")) {
        return g_strdup("disk");
    }

    return NULL;
}

static const struct hwdef hwdefs[] = {
    /* Sun4u generic PC-like machine */
    {
        .machine_id = sun4u_id,
        .prom_addr = 0x1fff0000000ULL,
        .console_serial_base = 0,
    },
    /* Sun4v generic PC-like machine */
    {
        .machine_id = sun4v_id,
        .prom_addr = 0x1fff0000000ULL,
        .console_serial_base = 0,
    },
};

/* Sun4u hardware initialisation */
static void sun4u_init(MachineState *machine)
{
    sun4uv_init(get_system_memory(), machine, &hwdefs[0]);
    SPARC_CPU(first_cpu)->env.idle_halt = sun4u_idle_halt;
}

/* Sun4v hardware initialisation */
static void sun4v_init(MachineState *machine)
{
    sun4uv_init(get_system_memory(), machine, &hwdefs[1]);
}

static GlobalProperty hw_compat_sparc64[] = {
    { "virtio-pci", "disable-legacy", "on", .optional = true },
    { "virtio-device", "iommu_platform", "on" },
};
static const size_t hw_compat_sparc64_len = G_N_ELEMENTS(hw_compat_sparc64);

/*
 * Solaris 7's ata driver (sun4u, cmd646) sends IDENTIFY, reads the status
 * but not the data, and then sends SET FEATURES or READ DMA. A real drive
 * ends the PIO transfer and takes the command; QEMU ignored it, and every
 * boot spent minutes in "timeout: abort request, target=0" and "Interrupt
 * not seen after set_features" before a reset of the bus cleared DRQ.
 */
static GlobalProperty sun4u_ide_props[] = {
    { "ide-hd", "cmd-during-drq", "on" },
};

static void sun4u_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    FWPathProviderClass *fwc = FW_PATH_PROVIDER_CLASS(oc);

    mc->desc = "Sun4u platform";
    mc->init = sun4u_init;
    mc->block_default_type = IF_IDE;
    mc->max_cpus = 1; /* XXX for now */
    mc->is_default = true;
    mc->default_boot_order = "c";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-UltraSparc-IIi");
    mc->ignore_boot_device_suffixes = true;
    mc->default_display = "std";
    mc->default_nic = "sunhme";
    /*
     * OpenBoot takes memory in 256 MB sides, at most four: 1 GB, as an
     * Ultra 10 with four 256 MB DIMMs. See ram_init_ultra5().
     */
    mc->default_ram_size = 1 * GiB;
    mc->no_parallel = !module_object_class_by_name(TYPE_ISA_PARALLEL);
    fwc->get_dev_path = sun4u_fw_dev_path;
    compat_props_add(mc->compat_props, hw_compat_sparc64, hw_compat_sparc64_len);
    compat_props_add(mc->compat_props, sun4u_ide_props,
                     G_N_ELEMENTS(sun4u_ide_props));

    object_class_property_add_bool(oc, "idle-halt", sun4u_get_idle_halt,
                                   sun4u_set_idle_halt);
    object_class_property_set_description(oc, "idle-halt",
        "Halt the CPU while a known guest kernel (NetBSD, OpenBSD, Solaris, "
        "illumos, Linux 3.2 and later) is idle, instead of spinning "
        "(default: on)");

    object_class_property_add_bool(oc, "sun-keyboard", sun4u_get_sun_keyboard,
                                   sun4u_set_sun_keyboard);
    object_class_property_set_description(oc, "sun-keyboard",
        "A Sun type 5 keyboard and a Sun mouse on two serial ports of the "
        "ebus, as on an Ultra 5/10, instead of the PS/2 8042: the console "
        "keyboard of Solaris (default: off)");
}

static const TypeInfo sun4u_type = {
    .name = MACHINE_TYPE_NAME("sun4u"),
    .parent = TYPE_MACHINE,
    .class_init = sun4u_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_FW_PATH_PROVIDER },
        { }
    },
};

static void sun4v_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Sun4v platform";
    mc->init = sun4v_init;
    mc->block_default_type = IF_IDE;
    mc->max_cpus = 1; /* XXX for now */
    mc->default_boot_order = "c";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("Sun-UltraSparc-T1");
    mc->default_display = "std";
    mc->default_nic = "sunhme";
    mc->no_parallel = !module_object_class_by_name(TYPE_ISA_PARALLEL);
}

static const TypeInfo sun4v_type = {
    .name = MACHINE_TYPE_NAME("sun4v"),
    .parent = TYPE_MACHINE,
    .class_init = sun4v_class_init,
};

static void sun4u_register_types(void)
{
    type_register_static(&power_info);
    type_register_static(&ebus_info);
    type_register_static(&prom_info);
    type_register_static(&ram_info);

    type_register_static(&sun4u_type);
    type_register_static(&sun4v_type);
}

type_init(sun4u_register_types)
