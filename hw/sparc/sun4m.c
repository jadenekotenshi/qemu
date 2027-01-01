/*
 * QEMU Sun4m & Sun4d & Sun4c System Emulator
 *
 * Copyright (c) 2003-2005 Fabrice Bellard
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
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/datadir.h"
#include "target/sparc/cpu.h"
#include "exec/target_page.h"
#include "exec/translation-block.h"
#include "hw/core/sysbus.h"
#include "hw/sbus/sbus_card.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/sparc/sun4m_iommu.h"
#include "hw/sparc/sun4m_hostcall.h"
#include "hw/display/cg14.h"
#include "hw/display/hostgl.h"
#include "hw/rtc/m48t59.h"
#include "migration/vmstate.h"
#include "hw/sparc/sparc32_dma.h"
#include "hw/block/fdc.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "net/net.h"
#include "hw/core/boards.h"
#include "hw/core/hotplug.h"
#include "hw/scsi/esp.h"
#include "hw/nvram/sun_nvram.h"
#include "hw/core/qdev-properties.h"
#include "hw/nvram/chrp_nvram.h"
#include "hw/nvram/fw_cfg.h"
#include "hw/char/escc.h"
#include "hw/misc/empty_slot.h"
#include "hw/misc/unimp.h"
#include "system/address-spaces.h"
#include "hw/core/irq.h"
#include "system/tcg.h"
#include "hw/core/or-irq.h"
#include "hw/core/split-irq.h"
#include "hw/core/loader.h"
#include "elf.h"
#include "trace.h"
#include "qom/object.h"

/*
 * Sun4m architecture was used in the following machines:
 *
 * SPARCserver 6xxMP/xx
 * SPARCclassic (SPARCclassic Server)(SPARCstation LC) (4/15),
 * SPARCclassic X (4/10)
 * SPARCstation LX/ZX (4/30)
 * SPARCstation Voyager
 * SPARCstation 10/xx, SPARCserver 10/xx
 * SPARCstation 5, SPARCserver 5
 * SPARCstation 20/xx, SPARCserver 20
 * SPARCstation 4
 *
 * See for example: http://www.sunhelp.org/faq/sunref1.html
 */

#define KERNEL_LOAD_ADDR     0x00004000
#define CMDLINE_ADDR         0x007ff000
#define INITRD_LOAD_ADDR     0x00800000
#define PROM_SIZE_MAX        (1 * MiB)
#define PROM_VADDR           0xffd00000
#define PROM_FILENAME        "openbios-sparc32"
#define CFG_ADDR             0xd00000510ULL
#define FW_CFG_SUN4M_DEPTH   (FW_CFG_ARCH_LOCAL + 0x00)
#define FW_CFG_SUN4M_WIDTH   (FW_CFG_ARCH_LOCAL + 0x01)
#define FW_CFG_SUN4M_HEIGHT  (FW_CFG_ARCH_LOCAL + 0x02)

#define MAX_CPUS 16
#define MAX_PILS 16
#define MAX_VSIMMS 4
/* the SPARCserver 600MP's on-board lance buffer: 128 KB below the lance */
#define SUN4M_LEBUFFER_SIZE 0x20000

/* A real cg3 has 1 MB of video RAM; its SBus slot has room for 8 MB */
#define CG3_VRAM_SIZE        (1 * MiB)
#define CG3_MAX_VRAM_SIZE    (8 * MiB)

#define ESCC_CLOCK 4915200

struct sun4m_hwdef {
    hwaddr iommu_base, iommu_pad_base, iommu_pad_len, slavio_base;
    hwaddr intctl_base, counter_base, nvram_base, ms_kb_base;
    hwaddr serial_base, fd_base;
    hwaddr afx_base, idreg_base, dma_base, esp_base, le_base;
    hwaddr tcx_base, cs_base, apc_base, aux1_base, aux2_base;
    hwaddr bpp_base, dbri_base, sx_base, cg6_base, mctl_base;
    bool dbri_speakerbox;   /* the DBRI's codec is in the SpeakerBox */
    bool dbri_prom_at_0;    /* its FCode PROM at offset 0, not 0x1000 */
    hwaddr vme_base, lebuffer_base;
    hwaddr amd_audio_base;      /* if set: the AMD 79C30's 8 registers */
    struct {
        hwaddr reg_base, vram_base;
    } vsimm[MAX_VSIMMS];
    hwaddr ecc_base;
    uint64_t max_mem;
    uint64_t max_ram;   /* if set: the RAM the memory controller takes */
    uint32_t ecc_version;
    uint32_t iommu_version;
    uint32_t iommu_base_mask;   /* if set: the bits the base register keeps */
    uint32_t iommu_sbcfg_mask;  /* if set: the bits the slot registers keep */
    uint32_t iommu_tlb_data_mask; /* if set: the bits its TLB data keeps */
    bool iommu_enable_bit;      /* the IOMMU's enable bit turns it off */
    uint32_t le_rap_mask;       /* if set: the bits the lance's RAP keeps */
    bool le_am7990;             /* the lance receives as the Am7990 */
    uint16_t machine_id;
    uint8_t nvram_machine_id;
    bool timer_read_ahead;      /* a counter read moves on (slavio_timer) */
    bool sbus_bus_errors;       /* buserr-trap, SBus write errors (M-to-S) */
    bool esp_dma_esc;           /* the SCSI DMA is the ESC gate array */
    uint8_t esp_cfg2_mask;      /* if set: the bits the ESP's config 2 keeps */
    bool esp_cdb_lun;           /* no IDENTIFY: the ESP's LUN from the CDB */
    bool mbus_mxcc;             /* an MXCC's registers in its MBus space */
    bool prom_smp;              /* Sun's PROM starts all the CPUs */
    bool prom_config;           /* Sun's PROM: its configuration area */
};

struct Sun4mMachineClass {
    /*< private >*/
    MachineClass parent_obj;
    /*< public >*/
    const struct sun4m_hwdef *hwdef;
};
typedef struct Sun4mMachineClass Sun4mMachineClass;

#define TYPE_SUN4M_MACHINE MACHINE_TYPE_NAME("sun4m-common")
DECLARE_CLASS_CHECKERS(Sun4mMachineClass, SUN4M_MACHINE, TYPE_SUN4M_MACHINE)

const char *fw_cfg_arch_key_name(uint16_t key)
{
    static const struct {
        uint16_t key;
        const char *name;
    } fw_cfg_arch_wellknown_keys[] = {
        {FW_CFG_SUN4M_DEPTH, "depth"},
        {FW_CFG_SUN4M_WIDTH, "width"},
        {FW_CFG_SUN4M_HEIGHT, "height"},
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
 * The configuration area Sun's SPARCserver 600MP boot PROM (ROM Rev. 2.14)
 * keeps in the first 6 KB of the M48T08, worked out in the lab from the
 * bytes its "setenv" changes. Bytes 1-4 are flags its power-on self test
 * reads (diag-switch?, mfg-switch?, skip-vme-loopback?), outside the
 * checksum. Byte 0 is the checksum: the XOR of bytes 0x20-0x17ff and 0xd2.
 * A boolean is 0xff (true) or 0, a number a byte, a string a length byte,
 * the characters and a NUL. Anything not set here is 0: false, empty or
 * none. Above 0x1800 the PROM keeps scratch data of its self test.
 */
#define SS600MP_CFG_CKSUM       0x000
#define SS600MP_CFG_DIAG        0x001   /* diag-switch? */
#define SS600MP_CFG_SKIP_VME    0x004   /* skip-vme-loopback? */
#define SS600MP_CFG_START       0x020   /* the checksummed bytes */
#define SS600MP_CFG_END         0x1800
#define SS600MP_CFG_SEED        0xd2
#define SS600MP_CFG_BOOT_DEV    0x29f   /* boot-device */
#define SS600MP_CFG_DIAG_DEV    0x423   /* diag-device */
#define SS600MP_CFG_AUTO_BOOT   0x5a8   /* auto-boot? */
#define SS600MP_CFG_SBUS_PROBE  0x5a9   /* sbus-probe-list */
#define SS600MP_CFG_SCSI_ID     0x5b3   /* scsi-initiator-id */
#define SS600MP_CFG_SELFTEST    0x5b7   /* selftest-#megs */
#define SS600MP_CFG_ROWS        0x5b8   /* screen-#rows */
#define SS600MP_CFG_COLUMNS     0x5b9   /* screen-#columns */
#define SS600MP_CFG_TTYA_MODE   0x5bc   /* ttya-mode */
#define SS600MP_CFG_TTYB_MODE   0x5ce   /* ttyb-mode */
#define SS600MP_CFG_TTYA_CD     0x5e0   /* ttya-ignore-cd */
#define SS600MP_CFG_TTYB_CD     0x5e2   /* ttyb-ignore-cd */
#define SS600MP_CFG_INPUT       0x769   /* input-device */
#define SS600MP_CFG_OUTPUT      0x78b   /* output-device */

static void ss600mp_cfg_string(uint8_t *image, unsigned int offset,
                               const char *value)
{
    size_t len = strlen(value);

    image[offset] = len;
    memcpy(&image[offset + 1], value, len);
    image[offset + 1 + len] = '\0';
}

/*
 * The PROM's own defaults, with three exceptions. With a configuration
 * that fails its checksum (OpenBIOS's layout, which QEMU writes otherwise)
 * the PROM sets its defaults and diag-switch? true, then boots from the
 * network and retries forever. Here diag-switch? and auto-boot? are false,
 * so it stops at "ok". skip-vme-loopback? is true: QEMU has no VMEbus, and
 * the self test's VME loopback test, which runs once the configuration is
 * valid, loops on its failure without a word.
 */
static void ss600mp_prom_config(uint8_t *image)
{
    uint8_t sum = SS600MP_CFG_SEED;
    unsigned int i;

    memset(image, 0, SS600MP_CFG_END);
    image[SS600MP_CFG_DIAG] = 0x00;
    image[SS600MP_CFG_SKIP_VME] = 0xff;
    ss600mp_cfg_string(image, SS600MP_CFG_BOOT_DEV, "ipi disk net");
    ss600mp_cfg_string(image, SS600MP_CFG_DIAG_DEV, "net");
    image[SS600MP_CFG_AUTO_BOOT] = 0x00;
    ss600mp_cfg_string(image, SS600MP_CFG_SBUS_PROBE, "f0123");
    image[SS600MP_CFG_SCSI_ID] = 7;
    image[SS600MP_CFG_SELFTEST] = 1;
    image[SS600MP_CFG_ROWS] = 34;
    image[SS600MP_CFG_COLUMNS] = 80;
    ss600mp_cfg_string(image, SS600MP_CFG_TTYA_MODE, "9600,8,n,1,-");
    ss600mp_cfg_string(image, SS600MP_CFG_TTYB_MODE, "9600,8,n,1,-");
    image[SS600MP_CFG_TTYA_CD] = 0xff;
    image[SS600MP_CFG_TTYB_CD] = 0xff;
    ss600mp_cfg_string(image, SS600MP_CFG_INPUT, "keyboard");
    ss600mp_cfg_string(image, SS600MP_CFG_OUTPUT, "screen");

    for (i = SS600MP_CFG_START; i < SS600MP_CFG_END; i++) {
        sum ^= image[i];
    }
    image[SS600MP_CFG_CKSUM] = sum;
}

static void nvram_init(Nvram *nvram, uint8_t *macaddr,
                       const char *cmdline, const char *boot_devices,
                       ram_addr_t RAM_size, uint32_t kernel_size,
                       int width, int height, int depth,
                       int nvram_machine_id, const char *arch,
                       bool prom_config)
{
    unsigned int i, start;
    int sysp_end;
    uint8_t image[0x1ff0];
    NvramClass *k = NVRAM_GET_CLASS(nvram);

    /*
     * An NVRAM kept in an image (the M48T08's "drive") that isn't blank
     * holds what the firmware left there: a Sun PROM's own configuration,
     * or OpenBIOS's variables. Leave it, and write only the IDPROM, the
     * machine's identity, which comes from the command line (machine type,
     * MAC address) on every start. With -prom-env the OpenBIOS partitions
     * are written on every start too, as without an image (not for the
     * SS-600MP's own PROM, whose configuration is never OpenBIOS's).
     */
    start = 0;
    if (m48t59_nvram_restored(nvram) && (nb_prom_envs == 0 || prom_config)) {
        start = 0x1fd8;
    }

    memset(image, '\0', sizeof(image));

    if (prom_config) {
        if (nb_prom_envs > 0) {
            warn_report("-prom-env is for OpenBIOS: the SS-600MP boot PROM "
                        "keeps its own configuration in the NVRAM");
        }
        ss600mp_prom_config(image);
    } else {
        /* OpenBIOS nvram variables partition */
        sysp_end = chrp_nvram_create_system_partition(image, 0, 0x1fd0,
                                                      "system");

        /* Free space partition */
        chrp_nvram_create_free_partition(&image[sysp_end],
                                         0x1fd0 - sysp_end);
    }

    Sun_init_header((struct Sun_nvram *)&image[0x1fd8], macaddr,
                    nvram_machine_id);

    for (i = start; i < sizeof(image); i++) {
        (k->write)(nvram, i, image[i]);
    }
}

static void cpu_kick_irq(SPARCCPU *cpu)
{
    CPUSPARCState *env = &cpu->env;
    CPUState *cs = CPU(cpu);

    if (!env->mbus_stalled) {
        cs->halted = 0;
    }
    cpu_check_irqs(env);
    qemu_cpu_kick(cs);
}

/*
 * The M-to-S chip's arbiter enable register has a bit for each MBus module.
 * A CPU whose bit is clear doesn't get the bus and stands still, wherever
 * it is, until the bit is set. The boot PROM's first CPU holds the others
 * that way while it prepares what they read next, then lets them go one by
 * one.
 *
 * It doesn't wait for them, it only runs some thousand words of Forth and
 * then looks for the answer or goes on. That takes a SuperSPARC much longer
 * than the other CPU needs for its part, but QEMU only about 1 ms, in which
 * the other CPU's thread may not even have run. So the first CPU stands
 * still itself until the others have had some time on the host: when it
 * writes the register with other CPUs' bits set, and when it asks them for
 * a sign of life in the NVRAM. After that it runs slowly for its next few
 * ms of work, as that includes the command for the CPU it let go.
 *
 * A kernel also calls the PROM to start CPUs, and it is the same there, but
 * any CPU that runs already may do it. It waits only for the one it let go,
 * as the others may be idle and use no time, and until that one is in the
 * kernel. Solaris also parks the other CPUs in the PROM while it prints with
 * it, or for a break, and wakes them the same way. A CPU that isn't parked yet
 * by then would stay there for good, so wait for that, too.
 *
 * At the PROM's start the CPU then measures its delay loop with a 1 ms timer
 * interrupt, and the first to finish masks the interrupts of all. So the
 * others stand still from when the PROM sets a CPU's timer until it stops
 * it, and get their time afterwards.
 *
 * After a reset the first CPU also has to stop the others before they get
 * far. All start at once there, but here a CPU's thread may start late, so
 * the others wait until the PROM has stopped them once.
 */
#define MBUS_STALL_ARBITER  1   /* its bit in the arbiter is clear */
#define MBUS_STALL_HANDOVER 2   /* it has let another CPU go */
#define MBUS_STALL_RESET    4   /* the PROM hasn't stopped it since a reset */
#define MBUS_STALL_TIMER    8   /* another CPU measures its delay loop */

/* host CPU time the others get while that CPU stands still */
#define MBUS_HANDOVER_NS    (10 * SCALE_MS)
#define MBUS_HANDOVER_TURNS 30      /* then it gets so many turns */
#define MBUS_HANDOVER_TURN_US 1000  /* of this length */
#define MBUS_HANDOVER_GAP_NS SCALE_MS   /* and the others this between them */
#define MBUS_HANDOVER_POLL_US 500
/* seen in the kernel for this long, it is out of the PROM */
#define MBUS_HANDOVER_LEFT_NS (100 * SCALE_US)
/* it goes on after this anyway: at first, and between its turns */
#define MBUS_HANDOVER_MAX_US 2000000
#define MBUS_HANDOVER_GAP_MAX_US 200000

static QEMUTimer *mbus_handover_timer;
static SPARCCPU *mbus_handover_cpu;     /* the one that lets others go */
static int mbus_handover_turns;
static int64_t mbus_handover_need;      /* host CPU time to wait for */
static int64_t mbus_handover_deadline;
static uint32_t mbus_handover_for;      /* the CPUs it waits for */
static bool mbus_handover_leaves;       /* it still has to leave the PROM */
static bool mbus_handover_parks;        /* the others go into the PROM */
static struct {
    int64_t first, last;                /* host CPU time of its thread */
    bool asked;
    bool in_kernel;
} mbus_time[MAX_CPUS];

/* at the latest, the others go on after this */
#define PROM_TIMER_US       100000
static QEMUTimer *prom_timer_timer;
static bool prom_timer_in_handover;

static void cpu_mbus_stall(SPARCCPU *cpu, uint8_t why)
{
    cpu->env.mbus_stalled |= why;
    cpu_interrupt(CPU(cpu), CPU_INTERRUPT_HALT);
}

static void cpu_mbus_resume(SPARCCPU *cpu, uint8_t why)
{
    CPUState *cs = CPU(cpu);

    cpu->env.mbus_stalled &= ~why;
    if (!cpu->env.mbus_stalled) {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HALT);
        cs->halted = 0;
        qemu_cpu_kick(cs);
    }
}

static void mbus_handover_mod(int64_t us)
{
    timer_mod(mbus_handover_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + us);
}

/*
 * The CPU runs one instruction at a time. The turns alone aren't
 * enough: on a busy host the end of one can come late.
 */
static void mbus_handover_slow(bool slow)
{
    const uint32_t flags = CF_NO_GOTO_TB | CF_NO_GOTO_PTR | 1;
    CPUState *cs = CPU(mbus_handover_cpu);

    if (slow) {
        cs->tcg_cflags |= flags;
    } else {
        cs->tcg_cflags &= ~flags;
    }
}

/*
 * Solaris doesn't switch threads during a call of the PROM, and doesn't look
 * afterwards whether an interrupt asked for that. The CPU just started does
 * ask for it, and as the call takes so much longer here, that would be lost
 * until the next interrupt, which only the first CPU gets often. So a CPU
 * that calls the PROM gets its interrupts when it is back in the kernel.
 */
static void mbus_handover_no_irq(bool no_irq)
{
    CPUSPARCState *env = &mbus_handover_cpu->env;

    if (env->mbus_no_irq != no_irq) {
        env->mbus_no_irq = no_irq;
        cpu_check_irqs(env);
    }
}

static void mbus_handover_end(void)
{
    timer_del(mbus_handover_timer);
    mbus_handover_leaves = false;
    mbus_handover_parks = false;
    mbus_handover_slow(false);
    mbus_handover_no_irq(false);
    if (mbus_handover_cpu->env.mbus_stalled & MBUS_STALL_HANDOVER) {
        cpu_mbus_resume(mbus_handover_cpu, MBUS_STALL_HANDOVER);
    }
}

/* The PROM runs at its physical address first, then here */
#define PROM_VADDR          0xffd00000
#define KERNEL_VADDR        0xf0000000

static bool prom_addr(target_ulong addr)
{
    return addr < KERNEL_VADDR || addr >= PROM_VADDR;
}

/* The PROM is in charge, not a kernel with its own trap table that calls it */
static bool prom_runs(CPUState *cs)
{
    CPUSPARCState *env = cpu_env(cs);

    return prom_addr(env->pc) && prom_addr(env->tbr);
}

/* Runs in the CPU's thread */
static void mbus_time_sample(CPUState *cs, run_on_cpu_data data)
{
    int n = cs->cpu_index;
    struct timespec ts;

    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    mbus_time[n].last = ts.tv_sec * NANOSECONDS_PER_SECOND + ts.tv_nsec;
    if (mbus_time[n].first < 0) {
        mbus_time[n].first = mbus_time[n].last;
    }
    mbus_time[n].in_kernel = !prom_addr(cpu_env(cs)->pc);
    mbus_time[n].asked = false;
}

/* The CPU stands still until those it let go have run for @need ns */
static void mbus_handover_wait(int64_t need, int64_t max_us)
{
    int i;

    cpu_mbus_stall(mbus_handover_cpu, MBUS_STALL_HANDOVER);
    for (i = 0; i < MAX_CPUS; i++) {
        mbus_time[i].first = -1;
        mbus_time[i].in_kernel = false;
    }
    /* they share a thread */
    mbus_handover_need = qemu_tcg_mttcg_enabled() ?
                         need : need * current_machine->smp.cpus;
    mbus_handover_deadline = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + max_us;
    mbus_handover_mod(MBUS_HANDOVER_POLL_US);
}

static bool mbus_handover_waits(void)
{
    bool waits = false;
    CPUState *cs;

    if (qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) >= mbus_handover_deadline) {
        return false;
    }
    CPU_FOREACH(cs) {
        int n = cs->cpu_index;
        uint8_t stalled = SPARC_CPU(cs)->env.mbus_stalled;

        if (!(mbus_handover_for & (1u << n)) ||
            (stalled & (MBUS_STALL_ARBITER | MBUS_STALL_RESET))) {
            continue;
        }
        if (mbus_handover_parks) {
            if (mbus_time[n].in_kernel) {
                mbus_time[n].first = -1;
            }
        } else if (mbus_time[n].in_kernel || (cs->halted && !stalled)) {
            continue;
        }
        if (mbus_time[n].first >= 0 &&
            mbus_time[n].last - mbus_time[n].first >= mbus_handover_need) {
            continue;
        }
        waits = true;
        if (!mbus_time[n].asked) {
            mbus_time[n].asked = true;
            async_run_on_cpu(cs, mbus_time_sample, RUN_ON_CPU_NULL);
        }
    }
    return waits;
}

/* A kernel has all the CPUs it wanted */
static bool mbus_handover_done(void)
{
    int i;

    for (i = 0; i < MAX_CPUS; i++) {
        if ((mbus_handover_for & (1u << i)) && !mbus_time[i].in_kernel) {
            return false;
        }
    }
    return true;
}

/* True once the CPU has run for a while since it was seen in the kernel */
static bool mbus_handover_left(void)
{
    CPUState *cs = CPU(mbus_handover_cpu);
    int n = cs->cpu_index;

    if (qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) >= mbus_handover_deadline) {
        return true;
    }
    if (mbus_time[n].asked) {
        return false;
    }
    if (!mbus_time[n].in_kernel) {
        mbus_time[n].first = -1;
    } else if (mbus_time[n].last - mbus_time[n].first >=
               MBUS_HANDOVER_LEFT_NS) {
        return true;
    }
    mbus_time[n].asked = true;
    async_run_on_cpu(cs, mbus_time_sample, RUN_ON_CPU_NULL);
    return false;
}

/* Interrupt 15 for @cpu: the PROM parks it, if that comes from the PROM */
static void mbus_handover_park(SPARCCPU *cpu)
{
    CPUState *cs = CPU(cpu);

    if (!mbus_handover_timer || !current_cpu || current_cpu == cs ||
        !prom_addr(cpu_env(current_cpu)->pc) || prom_runs(current_cpu)) {
        return;
    }
    mbus_handover_end();
    mbus_handover_cpu = SPARC_CPU(current_cpu);
    mbus_handover_for = 1u << cs->cpu_index;
    mbus_handover_parks = true;
    mbus_handover_turns = 0;
    mbus_handover_no_irq(true);
    mbus_handover_wait(MBUS_HANDOVER_LEFT_NS, MBUS_HANDOVER_MAX_US);
}

static void mbus_handover_start(void)
{
    mbus_handover_leaves = false;
    mbus_handover_parks = false;
    mbus_handover_no_irq(!prom_runs(CPU(mbus_handover_cpu)));
    mbus_handover_turns = MBUS_HANDOVER_TURNS;
    mbus_handover_wait(MBUS_HANDOVER_NS, MBUS_HANDOVER_MAX_US);
}

static void mbus_handover_tick(void *opaque)
{
    if (mbus_handover_leaves) {
        if (mbus_handover_left()) {
            mbus_handover_end();
        } else {
            mbus_handover_mod(MBUS_HANDOVER_POLL_US);
        }
        return;
    }
    if (!(mbus_handover_cpu->env.mbus_stalled & MBUS_STALL_HANDOVER)) {
        mbus_handover_wait(MBUS_HANDOVER_GAP_NS, MBUS_HANDOVER_GAP_MAX_US);
        return;
    }
    if (mbus_handover_waits()) {
        mbus_handover_mod(MBUS_HANDOVER_POLL_US);
        return;
    }
    if (mbus_handover_turns-- > 0 && !mbus_handover_done()) {
        mbus_handover_slow(true);
        cpu_mbus_resume(mbus_handover_cpu, MBUS_STALL_HANDOVER);
        mbus_handover_mod(MBUS_HANDOVER_TURN_US);
    } else if (mbus_handover_cpu->env.mbus_no_irq) {
        mbus_handover_slow(false);
        cpu_mbus_resume(mbus_handover_cpu, MBUS_STALL_HANDOVER);
        mbus_handover_leaves = true;
        mbus_time[CPU(mbus_handover_cpu)->cpu_index].in_kernel = false;
        mbus_handover_deadline = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) +
                                 MBUS_HANDOVER_MAX_US;
        mbus_handover_mod(MBUS_HANDOVER_POLL_US);
    } else {
        mbus_handover_end();
    }
}

/*
 * The register was written (or reset): the CPU's bit is now @level. The
 * first CPU, whose bit is always set, is told first.
 */
static void cpu_set_mbus_grant(void *opaque, int n, int level)
{
    SPARCCPU *cpu = opaque;
    /* in the PROM's self-test the others write the register as well */
    bool handover = current_cpu &&
                    (current_cpu == first_cpu || !prom_runs(current_cpu));
    int n_cpu = CPU(cpu)->cpu_index;

    if (CPU(cpu) == first_cpu) {
        if (handover) {
            bool waits = timer_pending(mbus_handover_timer) &&
                         !mbus_handover_leaves && !mbus_handover_parks;

            mbus_handover_end();
            mbus_handover_cpu = SPARC_CPU(current_cpu);
            if (prom_runs(current_cpu)) {
                mbus_handover_for = ~1u;
            } else if (!waits) {
                mbus_handover_for = 0;
            }
            mbus_handover_for &= ~(1u << current_cpu->cpu_index);
        }
        return;
    }
    if (!level) {
        if (current_cpu) {
            cpu->env.mbus_stalled &= ~MBUS_STALL_RESET;
        }
        cpu_mbus_stall(cpu, MBUS_STALL_ARBITER);
        return;
    }
    if (cpu->env.mbus_stalled & MBUS_STALL_ARBITER) {
        cpu_mbus_resume(cpu, MBUS_STALL_ARBITER);
        /* a kernel wants only this one, the others may be idle */
        mbus_handover_for |= 1u << n_cpu;
    } else if (handover && !prom_runs(current_cpu) &&
               current_cpu != CPU(cpu) && prom_addr(cpu->env.pc)) {
        /* or it wants to wake those it has parked */
        mbus_handover_for |= 1u << n_cpu;
    }
    if (!cpu->env.mbus_stalled && handover &&
        (mbus_handover_for & (1u << n_cpu))) {
        mbus_handover_start();
    }
}

static void prom_timer_end(void *opaque)
{
    CPUState *cs;

    timer_del(prom_timer_timer);
    CPU_FOREACH(cs) {
        if (SPARC_CPU(cs)->env.mbus_stalled & MBUS_STALL_TIMER) {
            cpu_mbus_resume(SPARC_CPU(cs), MBUS_STALL_TIMER);
        }
    }
    if (prom_timer_in_handover) {
        prom_timer_in_handover = false;
        mbus_handover_start();
    }
}

/* CPU @n's timer got a limit (@level 1) or runs freely (0) */
static void prom_timer_set(void *opaque, int n, int level)
{
    CPUState *cs;

    if (!level) {
        prom_timer_end(NULL);
        return;
    }
    if (!current_cpu || current_cpu->cpu_index != n ||
        !prom_runs(current_cpu) ||
        cpu_env(current_cpu)->psrpil != 15) {
        return;
    }
    /*
     * It measures its delay loop: it now lets the interrupt in and then sets
     * the limit again, and would wait forever for one that came in between.
     */
    qemu_irq_raise(qdev_get_gpio_in_named(opaque, "cpu-late", n));
    CPU_FOREACH(cs) {
        if (cs != current_cpu) {
            cpu_mbus_stall(SPARC_CPU(cs), MBUS_STALL_TIMER);
        }
    }
    if (current_cpu == CPU(mbus_handover_cpu) &&
        timer_pending(mbus_handover_timer)) {
        mbus_handover_end();
        prom_timer_in_handover = true;
    }
    timer_mod(prom_timer_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) +
                                PROM_TIMER_US);
}

static void cpu_set_irq(void *opaque, int irq, int level)
{
    SPARCCPU *cpu = opaque;
    CPUSPARCState *env = &cpu->env;

    if (level) {
        trace_sun4m_cpu_set_irq_raise(irq);
        env->pil_in |= 1 << irq;
        cpu_kick_irq(cpu);
        if (irq == 15) {
            mbus_handover_park(cpu);
        }
    } else {
        trace_sun4m_cpu_set_irq_lower(irq);
        env->pil_in &= ~(1 << irq);
        cpu_check_irqs(env);
    }
}

/*
 * The PROM's mailboxes: a byte of the NVRAM for each CPU. The first CPU
 * writes 0xff to the others', and those that are there change it.
 */
#define PROM_MAILBOX        0xf

static uint64_t prom_mailbox_read(void *opaque, hwaddr addr, unsigned size)
{
    return NVRAM_GET_CLASS(opaque)->read(opaque, PROM_MAILBOX + addr);
}

static void prom_mailbox_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    NVRAM_GET_CLASS(opaque)->write(opaque, PROM_MAILBOX + addr, val);
    /* not in its self-test, where they don't answer or it waits long */
    if (current_cpu && current_cpu == first_cpu && prom_runs(current_cpu) &&
        cpu_env(current_cpu)->pc >= PROM_VADDR) {
        mbus_handover_end();
        mbus_handover_cpu = SPARC_CPU(current_cpu);
        mbus_handover_for = ~1u;
        mbus_handover_start();
    }
}

static const MemoryRegionOps prom_mailbox_ops = {
    .read = prom_mailbox_read,
    .write = prom_mailbox_write,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
    .endianness = DEVICE_BIG_ENDIAN,
};

static void mbus_handover_reset(void *opaque)
{
    mbus_handover_end();
    timer_del(prom_timer_timer);
    prom_timer_in_handover = false;
}

static void sun4m_cpu_reset(void *opaque)
{
    SPARCCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);

    cpu_reset(cs);
    cpu->env.mbus_stalled &= ~(MBUS_STALL_HANDOVER | MBUS_STALL_TIMER);
    if (cpu->env.prom_smp && cs->cpu_index != 0) {
        cpu->env.mbus_stalled |= MBUS_STALL_RESET;
    }
    if (cpu->env.mbus_stalled) {
        cs->halted = 1;
    }
}

static void cpu_halt_signal(void *opaque, int irq, int level)
{
    if (level && current_cpu) {
        cpu_interrupt(current_cpu, CPU_INTERRUPT_HALT);
    }
}

static uint64_t translate_kernel_address(void *opaque, uint64_t addr)
{
    return addr - 0xf0000000ULL;
}

static unsigned long sun4m_load_kernel(const char *kernel_filename,
                                       const char *initrd_filename,
                                       ram_addr_t RAM_size,
                                       uint32_t *initrd_size)
{
    int linux_boot;
    unsigned int i;
    long kernel_size;
    uint8_t *ptr;

    linux_boot = (kernel_filename != NULL);

    kernel_size = 0;
    if (linux_boot) {
        kernel_size = load_elf(kernel_filename, NULL,
                               translate_kernel_address, NULL,
                               NULL, NULL, NULL, NULL,
                               ELFDATA2MSB, EM_SPARC, 0, 0);
        if (kernel_size < 0)
            kernel_size = load_aout(kernel_filename, KERNEL_LOAD_ADDR,
                                    RAM_size - KERNEL_LOAD_ADDR, true,
                                    TARGET_PAGE_SIZE);
        if (kernel_size < 0)
            kernel_size = load_image_targphys(kernel_filename,
                                              KERNEL_LOAD_ADDR,
                                              RAM_size - KERNEL_LOAD_ADDR,
                                              NULL);
        if (kernel_size < 0) {
            error_report("could not load kernel '%s'", kernel_filename);
            exit(1);
        }

        /* load initrd */
        *initrd_size = 0;
        if (initrd_filename) {
            *initrd_size = load_image_targphys(initrd_filename,
                                               INITRD_LOAD_ADDR,
                                               RAM_size - INITRD_LOAD_ADDR,
                                               NULL);
            if ((int)*initrd_size < 0) {
                error_report("could not load initial ram disk '%s'",
                             initrd_filename);
                exit(1);
            }
        }
        if (*initrd_size > 0) {
            for (i = 0; i < 64 * TARGET_PAGE_SIZE; i += TARGET_PAGE_SIZE) {
                ptr = rom_ptr(KERNEL_LOAD_ADDR + i, 24);
                if (ptr && ldl_be_p(ptr) == 0x48647253) { /* HdrS */
                    stl_be_p(ptr + 16, INITRD_LOAD_ADDR);
                    stl_be_p(ptr + 20, *initrd_size);
                    break;
                }
            }
        }
    }
    return kernel_size;
}

static void *iommu_init(hwaddr addr, uint32_t version, uint32_t base_mask,
                        uint32_t sbcfg_mask, uint32_t tlb_data_mask,
                        bool enable_bit, qemu_irq irq)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new(TYPE_SUN4M_IOMMU);
    qdev_prop_set_uint32(dev, "version", version);
    if (base_mask) {
        qdev_prop_set_uint32(dev, "base-mask", base_mask);
    }
    if (sbcfg_mask) {
        qdev_prop_set_uint32(dev, "sbcfg-mask", sbcfg_mask);
    }
    if (tlb_data_mask) {
        qdev_prop_set_uint32(dev, "tlb-data-mask", tlb_data_mask);
    }
    if (enable_bit) {
        qdev_prop_set_bit(dev, "enable-bit", true);
    }
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_connect_irq(s, 0, irq);
    sysbus_mmio_map(s, 0, addr);

    return s;
}

static void *sparc32_dma_init(hwaddr dma_base,
                              hwaddr esp_base, qemu_irq espdma_irq,
                              hwaddr le_base, qemu_irq ledma_irq,
                              hwaddr lebuffer_base, uint32_t le_rap_mask,
                              bool le_am7990, bool esp_dma_esc,
                              uint8_t esp_cfg2_mask, bool esp_cdb_lun,
                              MACAddr *mac)
{
    DeviceState *dma;
    ESPDMADeviceState *espdma;
    LEDMADeviceState *ledma;
    SysBusESPState *esp;
    SysBusPCNetState *lance;
    NICInfo *nd = qemu_find_nic_info("lance", true, NULL);

    dma = qdev_new(TYPE_SPARC32_DMA);
    espdma = SPARC32_ESPDMA_DEVICE(object_resolve_path_component(
                                   OBJECT(dma), "espdma"));

    esp = SYSBUS_ESP(object_resolve_path_component(OBJECT(espdma), "esp"));

    ledma = SPARC32_LEDMA_DEVICE(object_resolve_path_component(
                                 OBJECT(dma), "ledma"));

    lance = SYSBUS_PCNET(object_resolve_path_component(
                         OBJECT(ledma), "lance"));

    if (nd) {
        qdev_set_nic_properties(DEVICE(lance), nd);
        memcpy(mac->a, nd->macaddr.a, sizeof(mac->a));
    } else {
        qemu_macaddr_default_if_unset(mac);
        qdev_prop_set_macaddr(DEVICE(lance), "mac", mac->a);
    }

    if (lebuffer_base) {
        qdev_prop_set_uint32(dma, "lebuffer-size", SUN4M_LEBUFFER_SIZE);
    }
    if (le_rap_mask) {
        qdev_prop_set_uint32(DEVICE(lance), "rap-mask", le_rap_mask);
    }
    if (le_am7990) {
        qdev_prop_set_bit(DEVICE(lance), "am7990", true);
    }
    if (esp_dma_esc) {
        qdev_prop_set_bit(DEVICE(espdma), "esc", true);
    }
    if (esp_cfg2_mask) {
        qdev_prop_set_uint8(DEVICE(esp), "cfg2-mask", esp_cfg2_mask);
    }
    if (esp_cdb_lun) {
        qdev_prop_set_bit(DEVICE(esp), "cdb-lun", true);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dma), &error_fatal);
    if (lebuffer_base) {
        sysbus_mmio_map(SYS_BUS_DEVICE(dma), 1, lebuffer_base);
    }

    sysbus_connect_irq(SYS_BUS_DEVICE(espdma), 0, espdma_irq);

    sysbus_connect_irq(SYS_BUS_DEVICE(ledma), 0, ledma_irq);

    sysbus_mmio_map(SYS_BUS_DEVICE(dma), 0, dma_base);

    if (esp_dma_esc) {
        /* the ESP's registers are reached through the ESC */
        sysbus_mmio_map(SYS_BUS_DEVICE(espdma), 1, esp_base);
    } else {
        sysbus_mmio_map(SYS_BUS_DEVICE(esp), 0, esp_base);
    }
    scsi_bus_legacy_handle_cmdline(&esp->esp.bus);

    sysbus_mmio_map(SYS_BUS_DEVICE(lance), 0, le_base);

    return dma;
}

static DeviceState *slavio_intctl_init(hwaddr addr,
                                       hwaddr addrg,
                                       unsigned int smp_cpus,
                                       DeviceState **cpus)
{
    DeviceState *dev;
    SysBusDevice *s;
    unsigned int i, j;

    dev = qdev_new("slavio_intctl");

    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    for (i = 0; i < smp_cpus; i++) {
        for (j = 0; j < MAX_PILS; j++) {
            sysbus_connect_irq(s, i * MAX_PILS + j,
                               qdev_get_gpio_in_named(cpus[i], "pil", j));
        }
    }
    sysbus_mmio_map(s, 0, addrg);
    for (i = 0; i < MAX_CPUS; i++) {
        sysbus_mmio_map(s, i + 1, addr + i * TARGET_PAGE_SIZE);
    }

    return dev;
}

#define SYS_TIMER_OFFSET      0x10000ULL
#define CPU_TIMER_OFFSET(cpu) (0x1000ULL * cpu)

static DeviceState *slavio_timer_init_all(hwaddr addr, qemu_irq master_irq,
                                          qemu_irq *cpu_irqs,
                                          unsigned int num_cpus,
                                          bool read_ahead)
{
    DeviceState *dev;
    SysBusDevice *s;
    unsigned int i;

    dev = qdev_new("slavio_timer");
    qdev_prop_set_uint32(dev, "num_cpus", num_cpus);
    qdev_prop_set_bit(dev, "read-ahead", read_ahead);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_connect_irq(s, 0, master_irq);
    sysbus_mmio_map(s, 0, addr + SYS_TIMER_OFFSET);

    for (i = 0; i < MAX_CPUS; i++) {
        sysbus_mmio_map(s, i + 1, addr + (hwaddr)CPU_TIMER_OFFSET(i));
        sysbus_connect_irq(s, i + 1, cpu_irqs[i]);
    }
    return dev;
}

static qemu_irq  slavio_system_powerdown;

static void slavio_powerdown_req(Notifier *n, void *opaque)
{
    qemu_irq_raise(slavio_system_powerdown);
}

static Notifier slavio_system_powerdown_notifier = {
    .notify = slavio_powerdown_req
};

#define MISC_LEDS 0x01600000
#define MISC_CFG  0x01800000
#define MISC_DIAG 0x01a00000
#define MISC_MDM  0x01b00000
#define MISC_SYS  0x01f00000

static void slavio_misc_init(hwaddr base,
                             hwaddr aux1_base,
                             hwaddr aux2_base, qemu_irq irq,
                             qemu_irq fdc_tc)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new("slavio_misc");
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    if (base) {
        /* 8 bit registers */
        /* Slavio control */
        sysbus_mmio_map(s, 0, base + MISC_CFG);
        /* Diagnostics */
        sysbus_mmio_map(s, 1, base + MISC_DIAG);
        /* Modem control */
        sysbus_mmio_map(s, 2, base + MISC_MDM);
        /* 16 bit registers */
        /* ss600mp diag LEDs */
        sysbus_mmio_map(s, 3, base + MISC_LEDS);
        /* 32 bit registers */
        /* System control */
        sysbus_mmio_map(s, 4, base + MISC_SYS);
    }
    if (aux1_base) {
        /* AUX 1 (Misc System Functions) */
        sysbus_mmio_map(s, 5, aux1_base);
    }
    if (aux2_base) {
        /* AUX 2 (Software Powerdown Control) */
        sysbus_mmio_map(s, 6, aux2_base);
    }
    sysbus_connect_irq(s, 0, irq);
    sysbus_connect_irq(s, 1, fdc_tc);
    slavio_system_powerdown = qdev_get_gpio_in(dev, 0);
    qemu_register_powerdown_notifier(&slavio_system_powerdown_notifier);
}

static void ecc_init(hwaddr base, qemu_irq irq, uint32_t version)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new("eccmemctl");
    qdev_prop_set_uint32(dev, "version", version);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_connect_irq(s, 0, irq);
    sysbus_mmio_map(s, 0, base);
    if (version == 0) { // SS-600MP only
        sysbus_mmio_map(s, 1, base + 0x1000);
    }
}

static void apc_init(hwaddr power_base, qemu_irq cpu_halt)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new("apc");
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    /* Power management (APC) XXX: not a Slavio device */
    sysbus_mmio_map(s, 0, power_base);
    sysbus_connect_irq(s, 0, cpu_halt);
}

static DeviceState *tcx_init(hwaddr addr, qemu_irq irq, int vram_size,
                             int width, int height, int depth)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new("sun-tcx");
    qdev_prop_set_uint32(dev, "vram_size", vram_size);
    qdev_prop_set_uint16(dev, "width", width);
    qdev_prop_set_uint16(dev, "height", height);
    qdev_prop_set_uint16(dev, "depth", depth);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    /* 10/ROM : FCode ROM */
    sysbus_mmio_map(s, 0, addr);
    /* 2/STIP : Stipple */
    sysbus_mmio_map(s, 1, addr + 0x04000000ULL);
    /* 3/BLIT : Blitter */
    sysbus_mmio_map(s, 2, addr + 0x06000000ULL);
    /* 5/RSTIP : Raw Stipple */
    sysbus_mmio_map(s, 3, addr + 0x0c000000ULL);
    /* 6/RBLIT : Raw Blitter */
    sysbus_mmio_map(s, 4, addr + 0x0e000000ULL);
    /* 7/TEC : Transform Engine */
    sysbus_mmio_map(s, 5, addr + 0x00700000ULL);
    /* 8/CMAP  : DAC */
    sysbus_mmio_map(s, 6, addr + 0x00200000ULL);
    /* 9/THC : */
    if (depth == 8) {
        sysbus_mmio_map(s, 7, addr + 0x00300000ULL);
    } else {
        sysbus_mmio_map(s, 7, addr + 0x00301000ULL);
    }
    /* 11/DHC : */
    sysbus_mmio_map(s, 8, addr + 0x00240000ULL);
    /* 12/ALT : */
    sysbus_mmio_map(s, 9, addr + 0x00280000ULL);
    /* 0/DFB8 : 8-bit plane */
    sysbus_mmio_map(s, 10, addr + 0x00800000ULL);
    /* 1/DFB24 : 24bit plane */
    sysbus_mmio_map(s, 11, addr + 0x02000000ULL);
    /* 4/RDFB32: Raw framebuffer. Control plane */
    sysbus_mmio_map(s, 12, addr + 0x0a000000ULL);
    /* 9/THC24bits : NetBSD writes here even with 8-bit display: dummy */
    if (depth == 8) {
        sysbus_mmio_map(s, 13, addr + 0x00301000ULL);
    } else {
        /* the 8 bit board address, which the FCode still advertises */
        sysbus_mmio_map(s, 13, addr + 0x00300000ULL);
    }

    sysbus_connect_irq(s, 0, irq);
    return dev;
}

static void cg3_init(hwaddr addr, qemu_irq irq, int vram_size, int width,
                     int height, int depth)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new("cgthree");
    qdev_prop_set_uint32(dev, "vram-size", vram_size);
    qdev_prop_set_uint16(dev, "width", width);
    qdev_prop_set_uint16(dev, "height", height);
    qdev_prop_set_uint16(dev, "depth", depth);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    /* FCode ROM */
    sysbus_mmio_map(s, 0, addr);
    /* DAC */
    sysbus_mmio_map(s, 1, addr + 0x400000ULL);
    /* 8-bit plane */
    sysbus_mmio_map(s, 2, addr + 0x800000ULL);

    sysbus_connect_irq(s, 0, irq);
}

/* NCR89C100/MACIO Internal ID register */

#define TYPE_MACIO_ID_REGISTER "macio_idreg"

static const uint8_t idreg_data[] = { 0xfe, 0x81, 0x01, 0x03 };

static void idreg_init(hwaddr addr)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new(TYPE_MACIO_ID_REGISTER);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    sysbus_mmio_map(s, 0, addr);
    address_space_write_rom(&address_space_memory, addr,
                            MEMTXATTRS_UNSPECIFIED,
                            idreg_data, sizeof(idreg_data));
}

OBJECT_DECLARE_SIMPLE_TYPE(IDRegState, MACIO_ID_REGISTER)

struct IDRegState {
    SysBusDevice parent_obj;

    MemoryRegion mem;
};

static void idreg_realize(DeviceState *ds, Error **errp)
{
    IDRegState *s = MACIO_ID_REGISTER(ds);
    SysBusDevice *dev = SYS_BUS_DEVICE(ds);

    if (!memory_region_init_rom(&s->mem, OBJECT(ds), "sun4m.idreg",
                                sizeof(idreg_data), errp)) {
        return;
    }
    sysbus_init_mmio(dev, &s->mem);
}

static void idreg_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = idreg_realize;
}

static const TypeInfo idreg_info = {
    .name          = TYPE_MACIO_ID_REGISTER,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(IDRegState),
    .class_init    = idreg_class_init,
};

#define TYPE_TCX_AFX "tcx_afx"
OBJECT_DECLARE_SIMPLE_TYPE(AFXState, TCX_AFX)

struct AFXState {
    SysBusDevice parent_obj;

    MemoryRegion mem;
};

/*
 * The SPARCserver 600MP's VMEbus interface registers: control, AFAR and
 * AFSR (NetBSD's vmereg.h). The control register keeps its four enable
 * bits: I/O cache, VME slave, loopback and VMEbus reset (bits 31-28);
 * its implementation number (bits 3-0) reads 0. The boot PROM writes a
 * walking one and all ones to it and wants these bits back. There is no
 * VMEbus or I/O cache behind them; the fault registers read 0 and the
 * rest of the page is ignored, as before.
 *
 * The I/O cache's tags and data, 64 KB below the registers (SunOS's
 * sun4m iocache.h): 1024 lines of 32 bytes, a tag per line at its line
 * offset in the first 32 KB (bits 31-20: the address tag and the line's
 * valid and writable bits), the data in the next 32 KB. The boot PROM
 * writes and reads back both; they are storage, no cache acts on them.
 */
#define TYPE_SUN4M_VME "sun4m-vme"
OBJECT_DECLARE_SIMPLE_TYPE(Sun4mVMEState, SUN4M_VME)

#define VME_REGS_SIZE   0x1000
#define VME_CR          0x0
#define VME_CR_MASK     0xf0000000

#define VME_IOC_SIZE        0x10000     /* MMIO region 1, the tags and data */
#define VME_IOC_LINES       0x400
#define VME_IOC_LINE_SHIFT  5
#define VME_IOC_DATA        0x8000
#define VME_IOC_TAG_MASK    0xfff00000

struct Sun4mVMEState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion ioc;
    uint32_t cr;
    uint32_t ioc_tags[VME_IOC_LINES];
    uint32_t ioc_data[VME_IOC_DATA / 4];
};

static uint64_t sun4m_vme_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4mVMEState *s = opaque;

    return addr == VME_CR ? s->cr : 0;
}

static void sun4m_vme_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    Sun4mVMEState *s = opaque;

    if (addr == VME_CR) {
        s->cr = val & VME_CR_MASK;
    }
}

static const MemoryRegionOps sun4m_vme_ops = {
    .read = sun4m_vme_read,
    .write = sun4m_vme_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static uint64_t sun4m_vme_ioc_read(void *opaque, hwaddr addr, unsigned size)
{
    Sun4mVMEState *s = opaque;

    if (addr >= VME_IOC_DATA) {
        return s->ioc_data[(addr - VME_IOC_DATA) >> 2];
    }
    return s->ioc_tags[addr >> VME_IOC_LINE_SHIFT];
}

static void sun4m_vme_ioc_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    Sun4mVMEState *s = opaque;

    if (addr >= VME_IOC_DATA) {
        s->ioc_data[(addr - VME_IOC_DATA) >> 2] = val;
    } else {
        s->ioc_tags[addr >> VME_IOC_LINE_SHIFT] = val & VME_IOC_TAG_MASK;
    }
}

static const MemoryRegionOps sun4m_vme_ioc_ops = {
    .read = sun4m_vme_ioc_read,
    .write = sun4m_vme_ioc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void sun4m_vme_reset(DeviceState *d)
{
    SUN4M_VME(d)->cr = 0;
}

static void sun4m_vme_init(Object *obj)
{
    Sun4mVMEState *s = SUN4M_VME(obj);

    memory_region_init_io(&s->iomem, obj, &sun4m_vme_ops, s, "sun-vme",
                          VME_REGS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    memory_region_init_io(&s->ioc, obj, &sun4m_vme_ioc_ops, s, "sun-vme-ioc",
                          VME_IOC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->ioc);
}

static bool sun4m_vme_ioc_needed(void *opaque)
{
    Sun4mVMEState *s = opaque;

    return !buffer_is_zero(s->ioc_tags, sizeof(s->ioc_tags)) ||
           !buffer_is_zero(s->ioc_data, sizeof(s->ioc_data));
}

static const VMStateDescription vmstate_sun4m_vme_ioc = {
    .name = TYPE_SUN4M_VME "/ioc",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sun4m_vme_ioc_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(ioc_tags, Sun4mVMEState, VME_IOC_LINES),
        VMSTATE_UINT32_ARRAY(ioc_data, Sun4mVMEState, VME_IOC_DATA / 4),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_sun4m_vme = {
    .name = TYPE_SUN4M_VME,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cr, Sun4mVMEState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_sun4m_vme_ioc,
        NULL
    }
};

static void sun4m_vme_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, sun4m_vme_reset);
    dc->vmsd = &vmstate_sun4m_vme;
}

static const TypeInfo sun4m_vme_info = {
    .name          = TYPE_SUN4M_VME,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Sun4mVMEState),
    .instance_init = sun4m_vme_init,
    .class_init    = sun4m_vme_class_init,
};

/* SS-5 TCX AFX register */
static void afx_init(hwaddr addr)
{
    DeviceState *dev;
    SysBusDevice *s;

    dev = qdev_new(TYPE_TCX_AFX);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    sysbus_mmio_map(s, 0, addr);
}

static void afx_realize(DeviceState *ds, Error **errp)
{
    AFXState *s = TCX_AFX(ds);
    SysBusDevice *dev = SYS_BUS_DEVICE(ds);

    if (!memory_region_init_ram(&s->mem, OBJECT(ds), "sun4m.afx", 4, errp)) {
        return;
    }
    sysbus_init_mmio(dev, &s->mem);
}

static void afx_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = afx_realize;
}

static const TypeInfo afx_info = {
    .name          = TYPE_TCX_AFX,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AFXState),
    .class_init    = afx_class_init,
};

#define TYPE_OPENPROM "openprom"
typedef struct PROMState PROMState;
DECLARE_INSTANCE_CHECKER(PROMState, OPENPROM,
                         TYPE_OPENPROM)

struct PROMState {
    SysBusDevice parent_obj;

    MemoryRegion prom;
};

/* Boot PROM (OpenBIOS) */
static uint64_t translate_prom_address(void *opaque, uint64_t addr)
{
    hwaddr *base_addr = (hwaddr *)opaque;
    return addr + *base_addr - PROM_VADDR;
}

/*
 * The SS-20 PROM (2.25) carries a 1920x1080x72 monitor description but only
 * ever reads three monitor sense bits, so nothing selects it: its mode
 * table is keyed on 4 bit codes and that entry sits at 11. Make sense code 7
 * choose it instead by swapping the two selectors, if this is that PROM.
 */
static void sun4m_prom_select_1080(hwaddr prom_addr)
{
    static const uint8_t sel11[] = { 0x10, 0, 0, 0, 0x0b, 0x1c, 0, 0x0f,
                                     0x08, 0x29 };
    static const uint8_t sel7[] = { 0x10, 0, 0, 0, 0x07, 0x1c, 0, 0x07,
                                    0x08, 0x23 };
    uint8_t *a = rom_ptr(prom_addr + 0x2eca1, sizeof(sel11));
    uint8_t *b = rom_ptr(prom_addr + 0x2ecdd, sizeof(sel7));

    if (!a || !b || memcmp(a, sel11, sizeof(sel11)) ||
        memcmp(b, sel7, sizeof(sel7))) {
        warn_report("1920x1080 needs the SS-20 2.25 PROM; "
                    "the PROM will pick another mode");
        return;
    }
    a[4] = 0x07;
    b[4] = 0x0b;
}

static void prom_init(hwaddr addr, const char *bios_name)
{
    DeviceState *dev;
    SysBusDevice *s;
    char *filename;
    int ret;

    dev = qdev_new(TYPE_OPENPROM);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);

    sysbus_mmio_map(s, 0, addr);

    /* load boot prom */
    if (bios_name == NULL) {
        bios_name = PROM_FILENAME;
    }
    filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, bios_name);
    if (filename) {
        ret = load_elf(filename, NULL,
                       translate_prom_address, &addr, NULL,
                       NULL, NULL, NULL, ELFDATA2MSB, EM_SPARC, 0, 0);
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
}

static void prom_realize(DeviceState *ds, Error **errp)
{
    PROMState *s = OPENPROM(ds);
    SysBusDevice *dev = SYS_BUS_DEVICE(ds);

    if (!memory_region_init_rom(&s->prom, OBJECT(ds), "sun4m.prom",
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

#define TYPE_SUN4M_MEMORY "memory"
typedef struct RamDevice RamDevice;
DECLARE_INSTANCE_CHECKER(RamDevice, SUN4M_RAM,
                         TYPE_SUN4M_MEMORY)

struct RamDevice {
    SysBusDevice parent_obj;
    HostMemoryBackend *memdev;
};

/* System RAM */
static void ram_realize(DeviceState *dev, Error **errp)
{
    RamDevice *d = SUN4M_RAM(dev);
    MemoryRegion *ram = host_memory_backend_get_memory(d->memdev);

    sysbus_init_mmio(SYS_BUS_DEVICE(dev), ram);
}

static void ram_initfn(Object *obj)
{
    RamDevice *d = SUN4M_RAM(obj);
    object_property_add_link(obj, "memdev", TYPE_MEMORY_BACKEND,
                             (Object **)&d->memdev,
                             object_property_allow_set_link,
                             OBJ_PROP_LINK_STRONG);
    object_property_set_description(obj, "memdev", "Set RAM backend"
                                    "Valid value is ID of a hostmem backend");
}

static void ram_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ram_realize;
}

static const TypeInfo ram_info = {
    .name          = TYPE_SUN4M_MEMORY,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RamDevice),
    .instance_init = ram_initfn,
    .class_init    = ram_class_init,
};

/* Halt the CPU in the SunOS 4.1.4 idle loop, see target/sparc/sunos_idle.c */
static bool sun4m_sunos_idle = true;

static bool sun4m_get_sunos_idle(Object *obj, Error **errp)
{
    return sun4m_sunos_idle;
}

static void sun4m_set_sunos_idle(Object *obj, bool value, Error **errp)
{
    sun4m_sunos_idle = value;
}

/* Halt the CPU in the Solaris 2.x idle loop, see target/sparc/solaris_idle.c */
static bool sun4m_solaris_idle = true;

static bool sun4m_get_solaris_idle(Object *obj, Error **errp)
{
    return sun4m_solaris_idle;
}

static void sun4m_set_solaris_idle(Object *obj, bool value, Error **errp)
{
    sun4m_solaris_idle = value;
}

/*
 * Halt the CPUs in the multiprocessor idle loop of Solaris 2.x, see
 * target/sparc/solaris_idle.c
 */
static bool sun4m_solaris_smp_idle = true;

static bool sun4m_get_solaris_smp_idle(Object *obj, Error **errp)
{
    return sun4m_solaris_smp_idle;
}

static void sun4m_set_solaris_smp_idle(Object *obj, bool value, Error **errp)
{
    sun4m_solaris_smp_idle = value;
}

/* Halt the CPU in the Linux 2.2-2.6 idle loop, see target/sparc/linux_idle.c */
static bool sun4m_linux_idle = true;

static bool sun4m_get_linux_idle(Object *obj, Error **errp)
{
    return sun4m_linux_idle;
}

static void sun4m_set_linux_idle(Object *obj, bool value, Error **errp)
{
    sun4m_linux_idle = value;
}

/*
 * Let guest programs with LEMU's libGL draw with the host's OpenGL, see
 * sun4m_hostcall.c and machines/sun4m/hostgl
 */
static bool sun4m_host_gl;

static bool sun4m_get_host_gl(Object *obj, Error **errp)
{
    return sun4m_host_gl;
}

static void sun4m_set_host_gl(Object *obj, bool value, Error **errp)
{
    sun4m_host_gl = value;
}

/*
 * On the SS-600MP a CPU store to the SBus that the SBus answers with an error
 * acknowledge comes back as an M-to-S write error in the IOMMU's AFSR and
 * AFAR, with an interrupt; the CPU reports nothing itself.
 */
static bool sun4m_cpu_store_error(void *opaque, hwaddr addr, unsigned size,
                                  unsigned mid, bool supervisor)
{
    if ((addr >> 32) != 0xe) {
        return false;
    }
    sun4m_iommu_cpu_write_error(opaque, addr, size, mid, supervisor);
    return true;
}

static DeviceState *cpu_devinit(const char *cpu_type, unsigned int id,
                                uint64_t prom_addr, bool buserr_trap,
                                bool prom_smp)
{
    SPARCCPU *cpu;
    CPUSPARCState *env;
    DeviceState *cpudev;

    cpu = SPARC_CPU(object_new(cpu_type));
    env = &cpu->env;
    cpudev = DEVICE(cpu);

    qemu_register_reset(sun4m_cpu_reset, cpu);
    env->prom_smp = prom_smp;
    object_property_set_bool(OBJECT(cpu), "start-powered-off",
                             id != 0 && !prom_smp,
                             &error_abort);
    if (buserr_trap) {
        object_property_set_bool(OBJECT(cpu), "buserr-trap", true,
                                 &error_abort);
    }
    qdev_init_gpio_in_named(cpudev, cpu_set_irq, "pil", MAX_PILS);
    qdev_init_gpio_in_named(cpudev, cpu_set_mbus_grant, "mbus-grant", 1);
    qdev_realize_and_unref(cpudev, NULL, &error_fatal);
    cpu_sparc_set_id(env, id);
    env->prom_addr = prom_addr;
    return cpudev;
}

/*
 * The DBRI's own FCode PROM, which the boot PROMs of the SS-10, SS-20 and
 * LX load from offset 0x1000 of its slot. Without FCode there they make
 * the DBRI's SBus node without a "name", and SunOS 4 and Solaris 2.1 and
 * 2.2 panic on it. This FCode makes the node a DBRI has: its name, its
 * registers at offset 0x10000 and its interrupt at SBus level 5. With no
 * DBRI behind the registers the drivers find no codec and go without
 * sound.
 */
static const uint8_t dbri_fcode[] = {
    0xf1, 0x08,                     /* start1, format */
    0x0d, 0x13,                     /* checksum of the bytes after the header */
    0x00, 0x00, 0x00, 0x59,         /* length, with the header */
    /* " SUNW,DBRIe" encode-string " name" property */
    0x12, 0x0a, 'S', 'U', 'N', 'W', ',', 'D', 'B', 'R', 'I', 'e',
    0x01, 0x14,
    0x12, 0x04, 'n', 'a', 'm', 'e',
    0x01, 0x10,
    /* my-address 10000 + my-space 100 reg */
    0x01, 0x02,
    0x10, 0x00, 0x01, 0x00, 0x00,
    0x1e,
    0x01, 0x03,
    0x10, 0x00, 0x00, 0x01, 0x00,
    0x01, 0x16,
    /*
     * 39 0 intr, as a plain property (the "intr" word takes an SBus level
     * and the PROM would turn 0x39 into 0x30): OPENSTEP indexes its handler
     * table with it. On-board
     * devices (esp 0x24, le 0x26) sit at 0x20 + PIL, but interrupts that
     * arrive through the SBus are dispatched from 0x30 + the PIL of the
     * SBus level, so level 5 (PIL 9) must say 0x39
     */
    0x10, 0x00, 0x00, 0x00, 0x39,
    0x01, 0x11,                     /* encode-int */
    0xa5,
    0x01, 0x11,                     /* encode-int */
    0x01, 0x12,                     /* encode+ */
    0x12, 0x04, 'i', 'n', 't', 'r',
    0x01, 0x10,                     /* property */
    /* NetBSD and Linux read the plain level: 5 encode-int " interrupts" */
    0x10, 0x00, 0x00, 0x00, 0x05,
    0x01, 0x11,
    0x12, 0x0a, 'i', 'n', 't', 'e', 'r', 'r', 'u', 'p', 't', 's',
    0x01, 0x10,
    0x00,                           /* end0 */
};

#define DBRI_PROM_SIZE 0x80

static uint64_t dbri_prom_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t val = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        val <<= 8;
        if (addr + i < sizeof(dbri_fcode)) {
            val |= dbri_fcode[addr + i];
        }
    }
    return val;
}

static void dbri_prom_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
}

static const MemoryRegionOps dbri_prom_ops = {
    .read = dbri_prom_read,
    .write = dbri_prom_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

/*
 * A SuperSPARC module with an MXCC answers in its MBus module space too:
 * module ID n has the 16 MB at 0xf.f000_0000 + (n << 24), and the MXCC's
 * registers, which its CPU reaches through ASI 2 at 0x01c0_0000, are at
 * offset 0x00c0_0000 there. SunOS's sun4m mmu.h has the control register
 * at ASI 2 0x01c0_0a04 (MXCC_CNTL) and the error register at 0x01c0_0e00
 * (MXCC_ERROR). The SS-600MP's boot PROM reads and writes the control
 * register of the module it runs on at 0xf.f8c0_0a04 through the MMU
 * bypass ASI. This is the state ASI 2 reaches: the control, error,
 * module reset and port address registers; the rest reads 0.
 */
#define MXCC_MBUS_BASE      0xff0000000ULL
#define MXCC_MBUS_OFFSET    0x00c00000
#define MXCC_MBUS_SIZE      0x1000

static uint64_t *mxcc_mbus_reg(CPUSPARCState *env, hwaddr addr)
{
    switch (addr & ~7) {
    case 0xa00:     /* control */
        return &env->mxccregs[3];
    case 0xc00:     /* module reset */
        return &env->mxccregs[5];
    case 0xe00:     /* error */
        return &env->mxccregs[6];
    case 0xf00:     /* MBus port address */
        return &env->mxccregs[7];
    default:
        return NULL;
    }
}

static uint64_t mxcc_mbus_read(void *opaque, hwaddr addr, unsigned size)
{
    CPUSPARCState *env = &SPARC_CPU(opaque)->env;
    uint64_t *reg = mxcc_mbus_reg(env, addr);
    uint64_t val = 0;

    if (!reg) {
        qemu_log_mask(LOG_UNIMP, "mxcc-mbus: read of unimplemented "
                      "register 0x%" HWADDR_PRIx "\n", addr);
    } else if (size == 8) {
        val = *reg;
    } else {
        val = extract64(*reg, (addr & 4) ? 0 : 32, 32);
    }
    trace_sun4m_mxcc_mbus_read(addr, size, val);
    return val;
}

static void mxcc_mbus_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    CPUSPARCState *env = &SPARC_CPU(opaque)->env;
    uint64_t *reg = mxcc_mbus_reg(env, addr);
    uint64_t mask = size == 8 ? ~0ULL :
                    (addr & 4) ? 0xffffffffULL : 0xffffffff00000000ULL;

    trace_sun4m_mxcc_mbus_write(addr, size, val);
    if (size == 4 && !(addr & 4)) {
        val <<= 32;
    }
    if (!reg || reg == &env->mxccregs[5]) {
        qemu_log_mask(LOG_UNIMP, "mxcc-mbus: write of unimplemented "
                      "register 0x%" HWADDR_PRIx "\n", addr);
    } else if (reg == &env->mxccregs[6]) {
        /* writing a 1 clears an error bit, as through ASI 2 */
        *reg &= ~(val & mask);
    } else {
        *reg = (*reg & ~mask) | (val & mask);
    }
}

static const MemoryRegionOps mxcc_mbus_ops = {
    .read = mxcc_mbus_read,
    .write = mxcc_mbus_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
};

static void mxcc_mbus_init(SPARCCPU *cpu)
{
    CPUSPARCState *env = &cpu->env;
    MemoryRegion *mr = g_new(MemoryRegion, 1);
    unsigned int mid = (env->mxccregs[7] >> 24) & 0xf;

    memory_region_init_io(mr, OBJECT(cpu), &mxcc_mbus_ops, cpu, "mxcc-mbus",
                          MXCC_MBUS_SIZE);
    memory_region_add_subregion(get_system_memory(), MXCC_MBUS_BASE +
                                ((hwaddr)mid << 24) + MXCC_MBUS_OFFSET, mr);
}

static void dummy_fdc_tc(void *opaque, int irq, int level)
{
}

typedef struct Sun4mMctl {
    MemoryRegion io;
    CPUSPARCState *env;
    uint8_t ram[0x1000];
} Sun4mMctl;

static bool sun4m_mctl_is_mxcc(hwaddr off)
{
    return off >= 0xa00 && off < 0x1000;
}

static uint64_t sun4m_mctl_read(void *opaque, hwaddr off, unsigned size)
{
    Sun4mMctl *m = opaque;
    uint64_t v = 0;
    unsigned i;

    if (sun4m_mctl_is_mxcc(off)) {
        return cpu_sparc_mxcc_read(m->env, off, size);
    }
    for (i = 0; i < size; i++) {
        v = (v << 8) | m->ram[off + i];
    }
    return v;
}

static void sun4m_mctl_write(void *opaque, hwaddr off, uint64_t val,
                             unsigned size)
{
    Sun4mMctl *m = opaque;
    int i;

    if (sun4m_mctl_is_mxcc(off)) {
        cpu_sparc_mxcc_write(m->env, off, val, size);
        return;
    }
    for (i = size - 1; i >= 0; i--) {
        m->ram[off + i] = val;
        val >>= 8;
    }
}

static const MemoryRegionOps sun4m_mctl_ops = {
    .read = sun4m_mctl_read,
    .write = sun4m_mctl_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/* for the add-on SBus cards, see sun4m_machine_plug() */
static IOMMUState *sun4m_iommu_dev;
static qemu_irq sun4m_slavio_irq[32];

static void sun4m_hw_init(MachineState *machine)
{
    const struct sun4m_hwdef *hwdef = SUN4M_MACHINE_GET_CLASS(machine)->hwdef;
    DeviceState *slavio_intctl;
    unsigned int i;
    Nvram *nvram;
    qemu_irq slavio_irq[32], slavio_cpu_irq[MAX_CPUS];
    void *iommu;
    qemu_irq fdc_tc;
    unsigned long kernel_size;
    uint32_t initrd_size;
    DriveInfo *fd[MAX_FD];
    FWCfgState *fw_cfg;
    DeviceState *dev, *ms_kb_orgate, *serial_orgate, *sbus5_orgate;
    DeviceState *sbus5_split, *tcxdev = NULL;
    DeviceState *cpus[MAX_CPUS];
    SysBusDevice *s;
    unsigned int smp_cpus = machine->smp.cpus;
    unsigned int max_cpus = machine->smp.max_cpus;
    HostMemoryBackend *ram_memdev = machine->memdev;
    MACAddr hostid;
    uint64_t max_ram = hwdef->max_ram ? hwdef->max_ram : hwdef->max_mem;
    g_autofree char *prom_name = g_path_get_basename(machine->firmware ?:
                                                     PROM_FILENAME);
    /* OpenBIOS starts the other CPUs itself, with an interrupt */
    bool prom_smp = hwdef->prom_smp &&
                    !g_str_has_prefix(prom_name, "openbios");

    if (machine->ram_size > max_ram) {
        error_report("Too much memory for this machine: %" PRId64 ","
                     " maximum %" PRId64,
                     machine->ram_size / MiB, max_ram / MiB);
        exit(1);
    }

    /* init CPUs */
    for(i = 0; i < smp_cpus; i++) {
        cpus[i] = cpu_devinit(machine->cpu_type, i, hwdef->slavio_base,
                              hwdef->sbus_bus_errors, prom_smp);
        /* With more CPUs, one gives another work without an interrupt */
        SPARC_CPU(cpus[i])->env.sunos_idle = sun4m_sunos_idle && smp_cpus == 1;
        SPARC_CPU(cpus[i])->env.solaris_idle = sun4m_solaris_idle &&
                                               smp_cpus == 1;
        SPARC_CPU(cpus[i])->env.linux_idle = sun4m_linux_idle && smp_cpus == 1;
        /* That loop wakes a CPU when another queues work for it */
        SPARC_CPU(cpus[i])->env.solaris_idle_mp = sun4m_solaris_smp_idle &&
                                                  smp_cpus > 1;
        if (hwdef->mbus_mxcc && SPARC_CPU(cpus[i])->env.def.mxcc_version) {
            mxcc_mbus_init(SPARC_CPU(cpus[i]));
        }
    }

    /* Create and map RAM frontend */
    dev = qdev_new("memory");
    object_property_set_link(OBJECT(dev), "memdev", OBJECT(ram_memdev), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0);

    /* models without ECC don't trap when missing ram is accessed */
    if (!hwdef->ecc_base) {
        empty_slot_init("ecc", machine->ram_size,
                        hwdef->max_mem - machine->ram_size);
    }

    prom_init(hwdef->slavio_base, machine->firmware);

    slavio_intctl = slavio_intctl_init(hwdef->intctl_base,
                                       hwdef->intctl_base + 0x10000ULL,
                                       smp_cpus,
                                       cpus);

    for (i = 0; i < 32; i++) {
        slavio_irq[i] = qdev_get_gpio_in(slavio_intctl, i);
    }

    for (i = 0; i < MAX_CPUS; i++) {
        slavio_cpu_irq[i] = qdev_get_gpio_in(slavio_intctl, 32 + i);
    }

    if (hwdef->idreg_base) {
        idreg_init(hwdef->idreg_base);
    }

    if (hwdef->afx_base) {
        afx_init(hwdef->afx_base);
    }

    iommu = iommu_init(hwdef->iommu_base, hwdef->iommu_version,
                       hwdef->iommu_base_mask, hwdef->iommu_sbcfg_mask,
                       hwdef->iommu_tlb_data_mask, hwdef->iommu_enable_bit,
                       slavio_irq[30]);
    sun4m_iommu_dev = iommu;
    memcpy(sun4m_slavio_irq, slavio_irq, sizeof(slavio_irq));

    if (prom_smp) {
        mbus_handover_timer = timer_new_us(QEMU_CLOCK_VIRTUAL,
                                           mbus_handover_tick, NULL);
        mbus_handover_cpu = SPARC_CPU(cpus[0]);
        qemu_register_reset(mbus_handover_reset, NULL);
        for (i = 0; i < smp_cpus; i++) {
            qdev_connect_gpio_out_named(DEVICE(iommu), "mbus-grant", i,
                                        qdev_get_gpio_in_named(cpus[i],
                                                               "mbus-grant",
                                                               0));
        }
    }

    if (hwdef->sbus_bus_errors) {
        for (i = 0; i < smp_cpus; i++) {
            SPARC_CPU(cpus[i])->store_error = sun4m_cpu_store_error;
            SPARC_CPU(cpus[i])->store_error_opaque = iommu;
        }
    }

    if (hwdef->iommu_pad_base) {
        /* On the real hardware (SS-5, LX) the MMU is not padded, but aliased.
           Software shouldn't use aliased addresses, neither should it crash
           when does. Using empty_slot instead of aliasing can help with
           debugging such accesses */
        empty_slot_init("iommu.alias",
                        hwdef->iommu_pad_base, hwdef->iommu_pad_len);
    }

    sparc32_dma_init(hwdef->dma_base,
                     hwdef->esp_base, slavio_irq[18],
                     hwdef->le_base, slavio_irq[16],
                     hwdef->lebuffer_base, hwdef->le_rap_mask,
                     hwdef->le_am7990, hwdef->esp_dma_esc,
                     hwdef->esp_cfg2_mask, hwdef->esp_cdb_lun, &hostid);

    /* SBus level 5 is shared by the framebuffer and the audio chip */
    sbus5_orgate = qdev_new(TYPE_OR_IRQ);
    object_property_set_int(OBJECT(sbus5_orgate), "num-lines", 2, &error_fatal);
    qdev_realize_and_unref(sbus5_orgate, NULL, &error_fatal);
    sbus5_split = qdev_new(TYPE_SPLIT_IRQ);
    object_property_set_int(OBJECT(sbus5_split), "num-lines", 2, &error_fatal);
    qdev_realize_and_unref(sbus5_split, NULL, &error_fatal);
    qdev_connect_gpio_out(sbus5_orgate, 0, qdev_get_gpio_in(sbus5_split, 0));
    qdev_connect_gpio_out(sbus5_split, 0, slavio_irq[11]);

    if (!graphic_width) {
        graphic_width = vga_interface_type == VGA_CG14 ? 0 :
                        vga_interface_type == VGA_CG6 ? 1152 : 1024;
    }
    if (!graphic_height) {
        graphic_height = vga_interface_type == VGA_CG14 ? 0 :
                         vga_interface_type == VGA_CG6 ? 900 : 768;
    }
    if (!graphic_depth) {
        graphic_depth = 8;
    }
    if (graphic_depth != 8 && graphic_depth != 24) {
        error_report("Unsupported depth: %d", graphic_depth);
        exit (1);
    }
    if (sun4m_host_gl) {
        if (hostgl_init()) {
            for (i = 0; i < smp_cpus; i++) {
                sun4m_hostcall_init(SPARC_CPU(cpus[i]));
            }
        } else {
            warn_report("host-gl: no usable OpenGL on this host; the "
                        "guest's own is used");
            sun4m_host_gl = false;
        }
    }
    if (vga_interface_type != VGA_NONE) {
        if (vga_interface_type == VGA_CG14) {
            DeviceState *cg14;

            if (!hwdef->vsimm[0].reg_base) {
                error_report("-vga cg14 needs a machine with a VSIMM slot");
                exit(1);
            }
            cg14 = qdev_new("sun-cg14");
            qdev_prop_set_uint16(cg14, "width", graphic_width);
            qdev_prop_set_uint16(cg14, "height", graphic_height);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(cg14), &error_fatal);
            /* the VSIMM's own interrupt, PIL 8 ("interrupts" 8 in the PROM) */
            sysbus_connect_irq(SYS_BUS_DEVICE(cg14), 0, slavio_irq[20]);
            /* the device picked the size if none was given */
            graphic_width = object_property_get_uint(OBJECT(cg14), "width",
                                                     &error_abort);
            graphic_height = object_property_get_uint(OBJECT(cg14), "height",
                                                      &error_abort);
            if (graphic_width == 1920 && graphic_height == 1080) {
                sun4m_prom_select_1080(hwdef->slavio_base);
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(cg14), 0,
                            hwdef->vsimm[0].reg_base);
            sysbus_mmio_map(SYS_BUS_DEVICE(cg14), 1,
                            hwdef->vsimm[0].vram_base);
            sysbus_mmio_map(SYS_BUS_DEVICE(cg14), 2,
                            hwdef->vsimm[0].vram_base + 0x03000000ULL);
            sysbus_mmio_map(SYS_BUS_DEVICE(cg14), 3,
                            hwdef->vsimm[0].vram_base + 0x02000000ULL);
            sysbus_mmio_map(SYS_BUS_DEVICE(cg14), 4,
                            hwdef->vsimm[0].vram_base + 0x01000000ULL);
            if (hwdef->sx_base) {
                DeviceState *sx = qdev_new("sun-sx");

                sysbus_realize_and_unref(SYS_BUS_DEVICE(sx), &error_fatal);
                sysbus_mmio_map(SYS_BUS_DEVICE(sx), 0, hwdef->sx_base);
                /* memory instructions: writes to 0x8_0000_0000 + target PA */
                sysbus_mmio_map(SYS_BUS_DEVICE(sx), 1, 0x800000000ULL);
            }
            if (sun4m_host_gl) {
                /* the other frame buffers get the frames through X */
                hostgl_set_display(sun_cg14_present, cg14);
            }
            vga_interface_created = true;
        } else if (vga_interface_type == VGA_CG6) {
            DeviceState *cg6;

            if (graphic_depth != 8) {
                error_report("Unsupported depth: %d", graphic_depth);
                exit(1);
            }
            if (!(graphic_width == 1024 && graphic_height == 768) &&
                !(graphic_width == 1152 && graphic_height == 900) &&
                !(graphic_width == 1280 && graphic_height == 1024) &&
                !(graphic_width == 1600 && graphic_height == 1200)) {
                error_report("Unsupported resolution: %d x %d", graphic_width,
                             graphic_height);
                exit(1);
            }
            cg6 = qdev_new("sun-cg6");
            qdev_prop_set_uint16(cg6, "width", graphic_width);
            qdev_prop_set_uint16(cg6, "height", graphic_height);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(cg6), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(cg6), 0, hwdef->tcx_base);
            /* sbus irq 5, as the other cards in this slot */
            sysbus_connect_irq(SYS_BUS_DEVICE(cg6), 0,
                               qdev_get_gpio_in(sbus5_orgate, 0));
            vga_interface_created = true;
        } else if (vga_interface_type == VGA_CG3) {
            if (graphic_depth != 8) {
                error_report("Unsupported depth: %d", graphic_depth);
                exit(1);
            }

            /*
             * A real cg3 has 1 MB of video RAM, for 1152 x 900. The frame
             * buffer starts in the middle of the 16 MB of its slot, so
             * there is room for 8 MB. The guest takes the size from the
             * properties that the card's FCode gives it, and so SunOS 4
             * runs screens of other sizes too.
             */
            if (graphic_width < 640 || graphic_height < 480 ||
                graphic_width % 8 ||
                (int64_t)graphic_width * graphic_height > CG3_MAX_VRAM_SIZE) {
                error_report("Unsupported resolution: %d x %d (640 x 480 or "
                             "more, 8 MB of pixels at most, and a width that "
                             "8 divides)", graphic_width, graphic_height);
                exit(1);
            }

            /* sbus irq 5 */
            cg3_init(hwdef->tcx_base, qdev_get_gpio_in(sbus5_orgate, 0),
                     MAX(CG3_VRAM_SIZE,
                         ROUND_UP(graphic_width * graphic_height, MiB)),
                     graphic_width, graphic_height, graphic_depth);
            vga_interface_created = true;
        } else {
            /* If no display specified, default to TCX */
            if (graphic_depth != 8 && graphic_depth != 24) {
                error_report("Unsupported depth: %d", graphic_depth);
                exit(1);
            }

            if (!(graphic_width == 1024 && graphic_height == 768) &&
                !(graphic_width == 1152 && graphic_height == 900)) {
                error_report("Unsupported resolution: %d x %d",
                             graphic_width, graphic_height);
                exit(1);
            }

            tcxdev = tcx_init(hwdef->tcx_base,
                              qdev_get_gpio_in(sbus5_orgate, 0),
                              0x00100000, graphic_width, graphic_height,
                              graphic_depth);
            qdev_connect_gpio_out(sbus5_split, 1,
                                  qdev_get_gpio_in_named(tcxdev, "sbus-irq",
                                                         0));
            vga_interface_created = true;
        }
    }

    for (i = 0; i < MAX_VSIMMS; i++) {
        /* vsimm registers probed by OBP */
        if (hwdef->vsimm[i].reg_base) {
            char *name = g_strdup_printf("vsimm[%d]", i);
            empty_slot_init(name, hwdef->vsimm[i].reg_base, 0x2000);
            g_free(name);
        }
    }

    if (hwdef->sx_base) {
        create_unimplemented_device("sun-sx", hwdef->sx_base, 0x2000);
    }

    if (hwdef->mctl_base) {
        /*
         * The Sun ROM reads and writes a few registers here while probing
         * memory; their meaning is unknown, so most of the window is a plain
         * register file. The MXCC registers at 0xa00 and up are the real
         * ones, which is how the ROM learns the module's version and cache
         * configuration. Each module has its own 16 MB of MBus space, and
         * with more CPUs the ROM reads the other modules' registers too.
         */
        for (i = 0; i < smp_cpus; i++) {
            Sun4mMctl *m = g_new0(Sun4mMctl, 1);

            m->env = &SPARC_CPU(cpus[i])->env;
            memory_region_init_io(&m->io, NULL, &sun4m_mctl_ops, m,
                                  "sun4m.mctl", 0x1000);
            memory_region_add_subregion(get_system_memory(),
                                        hwdef->mctl_base + ((hwaddr)i << 24),
                                        &m->io);
        }
    }

    dev = qdev_new("sysbus-m48t08");
    qdev_prop_set_int32(dev, "base-year", 1968);
    /* a fixed path, by which query-block names the device of its drive */
    object_property_add_child(OBJECT(machine), "nvram", OBJECT(dev));
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_connect_irq(s, 0, slavio_irq[0]);
    sysbus_mmio_map(s, 0, hwdef->nvram_base);
    nvram = NVRAM(dev);
    if (prom_smp && smp_cpus > 1) {
        MemoryRegion *mailbox = g_new(MemoryRegion, 1);

        memory_region_init_io(mailbox, NULL, &prom_mailbox_ops, nvram,
                              "sun4m.prom-mailbox", smp_cpus);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            hwdef->nvram_base + PROM_MAILBOX,
                                            mailbox, 1);
    }

    dev = slavio_timer_init_all(hwdef->counter_base, slavio_irq[19],
                                slavio_cpu_irq, smp_cpus,
                                hwdef->timer_read_ahead);
    if (prom_smp) {
        prom_timer_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, prom_timer_end,
                                        NULL);
        for (i = 0; i < smp_cpus; i++) {
            qdev_connect_gpio_out_named(dev, "cpu-limit", i,
                                        qemu_allocate_irq(prom_timer_set,
                                                          dev, i));
        }
    }

    /* Slavio TTYA (base+4, Linux ttyS0) is the first QEMU serial device
       Slavio TTYB (base+0, Linux ttyS1) is the second QEMU serial device */
    dev = qdev_new(TYPE_ESCC);
    qdev_prop_set_uint32(dev, "disabled", !machine->enable_graphics);
    qdev_prop_set_uint32(dev, "frequency", ESCC_CLOCK);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    qdev_prop_set_chr(dev, "chrB", NULL);
    qdev_prop_set_chr(dev, "chrA", NULL);
    qdev_prop_set_uint32(dev, "chnBtype", escc_mouse);
    qdev_prop_set_uint32(dev, "chnAtype", escc_kbd);
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, hwdef->ms_kb_base);

    /* Logically OR both its IRQs together */
    ms_kb_orgate = qdev_new(TYPE_OR_IRQ);
    object_property_set_int(OBJECT(ms_kb_orgate), "num-lines", 2, &error_fatal);
    qdev_realize_and_unref(ms_kb_orgate, NULL, &error_fatal);
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(ms_kb_orgate, 0));
    sysbus_connect_irq(s, 1, qdev_get_gpio_in(ms_kb_orgate, 1));
    qdev_connect_gpio_out(ms_kb_orgate, 0, slavio_irq[14]);

    dev = qdev_new(TYPE_ESCC);
    qdev_prop_set_uint32(dev, "disabled", 0);
    qdev_prop_set_uint32(dev, "frequency", ESCC_CLOCK);
    qdev_prop_set_uint32(dev, "it_shift", 1);
    qdev_prop_set_chr(dev, "chrB", serial_hd(1));
    qdev_prop_set_chr(dev, "chrA", serial_hd(0));
    qdev_prop_set_uint32(dev, "chnBtype", escc_serial);
    qdev_prop_set_uint32(dev, "chnAtype", escc_serial);

    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, hwdef->serial_base);

    /* Logically OR both its IRQs together */
    serial_orgate = qdev_new(TYPE_OR_IRQ);
    object_property_set_int(OBJECT(serial_orgate), "num-lines", 2,
                            &error_fatal);
    qdev_realize_and_unref(serial_orgate, NULL, &error_fatal);
    sysbus_connect_irq(s, 0, qdev_get_gpio_in(serial_orgate, 0));
    sysbus_connect_irq(s, 1, qdev_get_gpio_in(serial_orgate, 1));
    qdev_connect_gpio_out(serial_orgate, 0, slavio_irq[15]);

    if (hwdef->apc_base) {
        apc_init(hwdef->apc_base, qemu_allocate_irq(cpu_halt_signal, NULL, 0));
    }

    if (hwdef->fd_base) {
        /* there is zero or one floppy drive */
        memset(fd, 0, sizeof(fd));
        fd[0] = drive_get(IF_FLOPPY, 0, 0);
        sun4m_fdctrl_init(slavio_irq[22], hwdef->fd_base, fd,
                          &fdc_tc);
    } else {
        fdc_tc = qemu_allocate_irq(dummy_fdc_tc, NULL, 0);
    }

    slavio_misc_init(hwdef->slavio_base, hwdef->aux1_base, hwdef->aux2_base,
                     slavio_irq[30], fdc_tc);

    if (hwdef->cs_base) {
        /* the APC DMA in front of the codec reads memory through the IOMMU */
        dev = qdev_new("sun-CS4231");
        if (machine->audiodev) {
            qdev_prop_set_string(dev, "audiodev", machine->audiodev);
        }
        object_property_set_link(OBJECT(dev), "iommu", OBJECT(iommu),
                                 &error_abort);
        s = SYS_BUS_DEVICE(dev);
        sysbus_realize_and_unref(s, &error_fatal);
        sysbus_mmio_map(s, 0, hwdef->cs_base);
        /*
         * SBus level 5, processor level 9, as the real SS-5 and its PROM
         * have it. OpenBIOS (machines/openbios patch 0018) gives the node
         * "interrupts" 5 and "intr" 9 to match: Solaris takes the first,
         * SunOS 4 the second.
         */
        sysbus_connect_irq(s, 0, qdev_get_gpio_in(sbus5_orgate, 1));
    }

    if (hwdef->dbri_base) {
        /* ISDN chip with attached CS4215 audio codec */
        /* prom space */
        MemoryRegion *dbri_prom = g_new(MemoryRegion, 1);
        hwaddr prom_offset = hwdef->dbri_prom_at_0 ? 0 : 0x1000;

        memory_region_init_io(dbri_prom, NULL, &dbri_prom_ops, NULL,
                              "sun-DBRI.prom", DBRI_PROM_SIZE);
        /* below a frame buffer that -vga puts in the same slot (LX) */
        memory_region_add_subregion_overlap(get_system_memory(),
                                            hwdef->dbri_base + prom_offset,
                                            dbri_prom, -1000);
        /* the chip and its CS4215, on the board or in the SpeakerBox */
        dev = qdev_new("sun-DBRI");
        object_property_set_link(OBJECT(dev), "iommu", OBJECT(iommu),
                                 &error_abort);
        s = SYS_BUS_DEVICE(dev);
        if (machine->audiodev) {
            qdev_prop_set_string(dev, "audiodev", machine->audiodev);
        }
        qdev_prop_set_bit(dev, "speakerbox", hwdef->dbri_speakerbox);
        sysbus_realize_and_unref(s, &error_fatal);
        sysbus_mmio_map_overlap(s, 0, hwdef->dbri_base + 0x10000, -1000);
        sysbus_connect_irq(s, 0, qdev_get_gpio_in(sbus5_orgate, 1));
    }

    if (hwdef->cg6_base) {
        /*
         * The on-board cgsix (GX) of the SPARCstation LX, which has no model
         * here: its registers and frame buffer, the 16 MB its "reg" gives.
         * The boot PROM carries its FCode and probes it in every
         * configuration, and stops at a bus error there.
         */
        create_unimplemented_device("sun-cgsix", hwdef->cg6_base, 0x1000000);
    }

    /* -nic ...,model=sun-hme-sbus (or hme): an HME in the default slot */
    dev = qemu_create_nic_device("sun-hme-sbus", false, "hme");
    if (dev) {
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    }

    if (hwdef->amd_audio_base) {
        create_unimplemented_device("sun-audio", hwdef->amd_audio_base, 8);
    }

    if (hwdef->vme_base) {
        /*
         * The SPARCserver 600MP's VMEbus interface registers (control,
         * AFSR, AFAR), which SunOS 4.1.2 sets up through the MMU bypass
         * before its banner. No VMEbus model: the control register keeps
         * its enable bits (TYPE_SUN4M_VME), the VMEbus spaces themselves
         * stay empty, so the kernel's probes for VME devices find none.
         * The I/O cache's tags and data are 64 KB below the registers.
         */
        SysBusDevice *vme = SYS_BUS_DEVICE(
            sysbus_create_simple(TYPE_SUN4M_VME, hwdef->vme_base, NULL));

        sysbus_mmio_map(vme, 1, hwdef->vme_base - VME_IOC_SIZE);
    }

    if (hwdef->bpp_base) {
        /* parallel port */
        sysbus_create_simple("sun-bpp", hwdef->bpp_base, NULL);
    }

    initrd_size = 0;
    kernel_size = sun4m_load_kernel(machine->kernel_filename,
                                    machine->initrd_filename,
                                    machine->ram_size, &initrd_size);

    {
        g_autofree char *prom = g_path_get_basename(machine->firmware ?:
                                                    PROM_FILENAME);

        /*
         * Sun's own PROM on the SS-600MP gets a configuration area it
         * accepts; OpenBIOS, and the Sun PROMs of the other machines, get
         * OpenBIOS's partitions as before.
         */
        nvram_init(nvram, hostid.a, machine->kernel_cmdline,
                   machine->boot_config.order, machine->ram_size, kernel_size,
                   graphic_width, graphic_height, graphic_depth,
                   hwdef->nvram_machine_id, "Sun4m",
                   hwdef->prom_config && !g_str_has_prefix(prom, "openbios"));
    }

    if (hwdef->ecc_base) {
        uint32_t ecc_version = hwdef->ecc_version;
        g_autofree char *prom = g_path_get_basename(machine->firmware ?:
                                                    PROM_FILENAME);

        /*
         * The SS-10's EMC and the SS-20's SMC decode eight SIMM slots of
         * 64 MB, 512 MB in all, and Solaris counts a page above that as no
         * memory on them: with more RAM it panics in startup.  The
         * SS-600MP's MCC has no such limit, so present that one when the
         * machine has more than 512 MB and runs OpenBIOS.  The Sun PROMs
         * know only the machine's own controller: with the MCC the SS-20
         * PROM stops after its CPU probe, with the SMC it uses 512 MB.
         */
        if (machine->ram_size > 512 * MiB &&
            g_str_has_prefix(prom, "openbios")) {
            ecc_version = 0x00000000; /* MCC: version 0, implementation 0 */
        }
        ecc_init(hwdef->ecc_base, slavio_irq[28], ecc_version);
    }

    dev = qdev_new(TYPE_FW_CFG_MEM);
    fw_cfg = FW_CFG(dev);
    qdev_prop_set_uint32(dev, "data_width", 1);
    qdev_prop_set_bit(dev, "dma_enabled", false);
    object_property_add_child(OBJECT(qdev_get_machine()), TYPE_FW_CFG,
                              OBJECT(fw_cfg));
    s = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(s, &error_fatal);
    sysbus_mmio_map(s, 0, CFG_ADDR);
    sysbus_mmio_map(s, 1, CFG_ADDR + 2);

    fw_cfg_add_i16(fw_cfg, FW_CFG_NB_CPUS, (uint16_t)smp_cpus);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MAX_CPUS, (uint16_t)max_cpus);
    fw_cfg_add_i64(fw_cfg, FW_CFG_RAM_SIZE, (uint64_t)machine->ram_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_MACHINE_ID, hwdef->machine_id);
    fw_cfg_add_i16(fw_cfg, FW_CFG_SUN4M_DEPTH, graphic_depth);
    fw_cfg_add_i16(fw_cfg, FW_CFG_SUN4M_WIDTH, graphic_width);
    fw_cfg_add_i16(fw_cfg, FW_CFG_SUN4M_HEIGHT, graphic_height);
    fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_ADDR, KERNEL_LOAD_ADDR);
    fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_SIZE, kernel_size);
    if (machine->kernel_cmdline) {
        fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_CMDLINE, CMDLINE_ADDR);
        pstrcpy_targphys("cmdline", CMDLINE_ADDR, TARGET_PAGE_SIZE,
                         machine->kernel_cmdline);
        fw_cfg_add_string(fw_cfg, FW_CFG_CMDLINE_DATA, machine->kernel_cmdline);
        fw_cfg_add_i32(fw_cfg, FW_CFG_CMDLINE_SIZE,
                       strlen(machine->kernel_cmdline) + 1);
    } else {
        fw_cfg_add_i32(fw_cfg, FW_CFG_KERNEL_CMDLINE, 0);
        fw_cfg_add_i32(fw_cfg, FW_CFG_CMDLINE_SIZE, 0);
    }
    fw_cfg_add_i32(fw_cfg, FW_CFG_INITRD_ADDR, INITRD_LOAD_ADDR);
    fw_cfg_add_i32(fw_cfg, FW_CFG_INITRD_SIZE, initrd_size);
    fw_cfg_add_i16(fw_cfg, FW_CFG_BOOT_DEVICE, machine->boot_config.order[0]);
    qemu_register_boot_set(fw_cfg_boot_set, fw_cfg);
}

enum {
    ss5_id = 32,
    vger_id,
    lx_id,
    ss4_id,
    scls_id,
    sbook_id,
    ss10_id = 64,
    ss20_id,
    ss600mp_id,
};

/*
 * Add-on SBus cards (-device sun-hme-sbus,slot=N and the like): the machine
 * maps them into their slot, hands them the IOMMU to DMA through and wires
 * their interrupt levels to the system interrupt controller.
 */
static hwaddr sun4m_sbus_slot_base(const struct sun4m_hwdef *hwdef,
                                   unsigned slot)
{
    /* SS-10/20/600MP: 0xe_n000_0000; SS-5 and friends: 0x2000_0000 + n<<28 */
    hwaddr base = hwdef->tcx_base >= 0x100000000ULL ? 0xe00000000ULL
                                                    : 0x20000000ULL;

    return base + ((hwaddr)slot << 28);
}

/* the slots share a line for each level: a bit for each slot that pulls it */
static uint8_t sun4m_sbus_lines[SBUS_LEVELS + 1];

static void sun4m_sbus_irq(void *opaque, int n, int on)
{
    unsigned slot = n >> 3, level = n & 7;

    sun4m_sbus_lines[level] = deposit32(sun4m_sbus_lines[level], slot, 1, on);
    /* SBus levels 1..7 are system interrupt bits 7..13 */
    qemu_set_irq(sun4m_slavio_irq[6 + level], sun4m_sbus_lines[level] != 0);
}

static const HotplugHandler *
sun4m_get_hotplug_handler(MachineState *machine, DeviceState *dev)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_SBUS_CARD)) {
        return HOTPLUG_HANDLER(machine);
    }
    return NULL;
}

static void sun4m_machine_pre_plug(const HotplugHandler *hotplug_dev,
                                   DeviceState *dev, Error **errp)
{
    SBusCard *card = SBUS_CARD(dev);
    uint64_t base = SUN4M_MACHINE_GET_CLASS(hotplug_dev)->hwdef->iommu_base;
    g_autofree char *path = g_strdup_printf("/iommu@%x,%x/sbus@%x,%x",
        (uint32_t)(base >> 32), (uint32_t)base,
        (uint32_t)(base >> 32), (uint32_t)base + 0x1000);

    if (card->slot == SBUS_SLOT_AUTO) {
        card->slot = 1;
    }
    if (card->slot > 3) {
        error_setg(errp, "SBus slot must be 0..3");
        return;
    }
    card->obp2_intr = true;
    card->bus_path = g_intern_string(path);
    object_property_set_link(OBJECT(dev), "dma-mr",
                             OBJECT(&sun4m_iommu_dev->iommu), errp);
}

static void sun4m_machine_plug(const HotplugHandler *hotplug_dev,
                               DeviceState *dev, Error **errp)
{
    Sun4mMachineClass *smc = SUN4M_MACHINE_GET_CLASS(OBJECT(hotplug_dev));
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    unsigned slot = SBUS_CARD(dev)->slot;

    sysbus_mmio_map(sbd, 0, sun4m_sbus_slot_base(smc->hwdef, slot));
    for (int level = 1; level <= SBUS_LEVELS; level++) {
        sysbus_connect_irq(sbd, level - 1,
                           qemu_allocate_irq(sun4m_sbus_irq, NULL,
                                             slot << 3 | level));
    }
}

/*
 * Behaviours of shared devices that the sun4m guests need and that are off
 * in the devices themselves: see machines/sun4m/README.md. -global overrides
 * them.
 */
static GlobalProperty sun4m_compat_props[] = {
    /* OPENSTEP's sd driver asks for MODE SENSE page 0 */
    { "scsi-hd", "quirk_mode_page_vendor_specific_empty", "on" },
    /*
     * Solaris 2.1 to 2.5 read the CD's block size from the block descriptor
     * of MODE SENSE, which MMC leaves out; 2.1 to 2.3 send MODE SELECT with
     * PF=0 (the Apple quirk lets that through); all of them set the error
     * recovery page to values QEMU does not let change.
     */
    { "scsi-cd", "quirk_mode_sense_rom_use_dbd", "on" },
    { "scsi-cd", "quirk_mode_page_vendor_specific_apple", "on" },
    { "scsi-cd", "quirk_mode_select_ignore", "on" },
    /* NetBSD waits for the keyboard's reply to its reset: 10 ms, as a real one */
    { TYPE_ESCC, "chnA-sunkbd-reply-delay-ns", "10000000" },
    /* OpenBSD's zs driver drops a Tx interrupt by turning it off in WR1 */
    { TYPE_ESCC, "txint-follows-ie", "on" },
    /* a faulting DVMA read is the bus master's business, not the CPU's */
    { TYPE_SUN4M_IOMMU, "read-fault-irq", "off" },
    /*
     * Solaris' scsi_watch sends a write of no blocks to disks of SCSI-3 on,
     * without a buffer, and that panics its USB disk driver.
     */
    { "usb-storage", "scsi_version", "2" },
};

static void sun4m_add_compat_props(MachineClass *mc)
{
    /* the machines are concrete subclasses of an abstract one */
    compat_props_add(mc->compat_props, sun4m_compat_props,
                     G_N_ELEMENTS(sun4m_compat_props));
}

static void sun4m_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(oc);

    mc->init = sun4m_hw_init;
    mc->block_default_type = IF_SCSI;
    mc->default_boot_order = "c";
    mc->default_display = "tcx";
    mc->default_ram_id = "sun4m.ram";
    machine_add_audiodev_property(mc);

    object_class_property_add_bool(oc, "sunos-idle", sun4m_get_sunos_idle,
                                   sun4m_set_sunos_idle);
    object_class_property_set_description(oc, "sunos-idle",
        "Halt the CPU while SunOS 4.1.4 is idle, instead of spinning "
        "(default: on)");

    object_class_property_add_bool(oc, "solaris-idle", sun4m_get_solaris_idle,
                                   sun4m_set_solaris_idle);
    object_class_property_set_description(oc, "solaris-idle",
        "Halt the CPU while Solaris 2.1 to 9 is idle, instead of spinning "
        "(default: on)");

    object_class_property_add_bool(oc, "solaris-smp-idle",
                                   sun4m_get_solaris_smp_idle,
                                   sun4m_set_solaris_smp_idle);
    object_class_property_set_description(oc, "solaris-smp-idle",
        "Halt idle CPUs of Solaris 2.5.1 to 9 with more than one CPU, "
        "instead of spinning (default: on)");

    object_class_property_add_bool(oc, "linux-idle", sun4m_get_linux_idle,
                                   sun4m_set_linux_idle);
    object_class_property_set_description(oc, "linux-idle",
        "Halt the CPU while Linux 2.2 to 2.6 is idle, instead of spinning "
        "(default: on)");

    object_class_property_add_bool(oc, "host-gl", sun4m_get_host_gl,
                                   sun4m_set_host_gl);
    object_class_property_set_description(oc, "host-gl",
        "Let guest programs with LEMU's libGL draw with the host's OpenGL");
    mc->get_hotplug_handler = sun4m_get_hotplug_handler;
    hc->pre_plug = sun4m_machine_pre_plug;
    hc->plug = sun4m_machine_plug;
    machine_class_allow_dynamic_sysbus_dev(mc, TYPE_SBUS_CARD);
}

static void ss5_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss5_hwdef = {
        .iommu_base   = 0x10000000,
        .iommu_pad_base = 0x10004000,
        .iommu_pad_len  = 0x0fffb000,
        .tcx_base     = 0x50000000,
        .cs_base      = 0x6c000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .bpp_base     = 0x7c800000,
        .apc_base     = 0x6a000000,
        .afx_base     = 0x6e000000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = ss5_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
    };

    sun4m_add_compat_props(mc);
    mc->desc = "Sun4m platform, SPARCstation 5";
    mc->is_default = true;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("Fujitsu-MB86904");
    smc->hwdef = &ss5_hwdef;
}

static void ss10_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss10_hwdef = {
        .iommu_base   = 0xfe0000000ULL,
        .tcx_base     = 0xe20000000ULL,
        .slavio_base  = 0xff0000000ULL,
        .ms_kb_base   = 0xff1000000ULL,
        .serial_base  = 0xff1100000ULL,
        .nvram_base   = 0xff1200000ULL,
        .fd_base      = 0xff1700000ULL,
        .counter_base = 0xff1300000ULL,
        .intctl_base  = 0xff1400000ULL,
        .idreg_base   = 0xef0000000ULL,
        .dma_base     = 0xef0400000ULL,
        .esp_base     = 0xef0800000ULL,
        .le_base      = 0xef0c00000ULL,
        /*
         * The parallel port in slot f at 0x4800000, as on the SS-20: Sun's
         * SS-10 PROM makes its SUNW,bpp node, and NetBSD faults at attach
         * reading the registers of a slot nothing backs
         */
        .bpp_base     = 0xef4800000ULL,
        .apc_base     = 0xefa000000ULL, /* XXX should not exist */
        .aux1_base    = 0xff1800000ULL,
        .aux2_base    = 0xff1a01000ULL,
        /*
         * The DBRI in slot f at 0x8000000, its FCode PROM at the start
         * and its registers at 0x10000, where the PROM looks for them
         * (the SS-20 has it in slot e). The SS-10 has no codec on the
         * board: its sound is in the SpeakerBox
         */
        .dbri_base    = 0xef8000000ULL,
        .dbri_prom_at_0 = true,
        .dbri_speakerbox = true,
        .mctl_base    = 0xff8c00000ULL,
        .prom_smp = true,
        .vsimm        = {
            {
                .reg_base  = 0x94000000ULL,
                .vram_base = 0xf4000000ULL
            }, {
                .reg_base  = 0x90000000ULL,
                .vram_base = 0xf0000000ULL
            }, {
                .reg_base  = 0x98000000ULL
            }, {
                .reg_base  = 0x9c000000ULL
            }
        },
        .ecc_base     = 0xf00000000ULL,
        .ecc_version  = 0x10000000, /* version 0, implementation 1 */
        .nvram_machine_id = 0x72,
        .machine_id = ss10_id,
        .iommu_version = 0x03000000,
        .max_mem = 0xf00000000ULL,
    };

    sun4m_add_compat_props(mc);
    mc->desc = "Sun4m platform, SPARCstation 10";
    mc->max_cpus = 4;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-SuperSparc-II");
    smc->hwdef = &ss10_hwdef;
}

static void ss600mp_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss600mp_hwdef = {
        .iommu_base   = 0xfe0000000ULL,
        .tcx_base     = 0xe20000000ULL,
        .slavio_base  = 0xff0000000ULL,
        .ms_kb_base   = 0xff1000000ULL,
        .serial_base  = 0xff1100000ULL,
        .nvram_base   = 0xff1200000ULL,
        .counter_base = 0xff1300000ULL,
        .intctl_base  = 0xff1400000ULL,
        .dma_base     = 0xef0081000ULL,
        .esp_base     = 0xef0080000ULL,
        .le_base      = 0xef0060000ULL,
        .apc_base     = 0xefa000000ULL, /* XXX should not exist */
        .aux1_base    = 0xff1800000ULL,
        .aux2_base    = 0xff1a01000ULL, /* XXX should not exist */
        .ecc_base     = 0xf00000000ULL,
        .ecc_version  = 0x00000000, /* version 0, implementation 0 */
        .vme_base     = 0xfdf010000ULL,
        .lebuffer_base = 0xef0040000ULL,
        /*
         * Its boot PROM has an "audio" node at obio 0x500000 (an AMD
         * 79C30, eight byte registers), and SunOS 4.1.2's audio driver
         * attaches to it and writes the chip's registers; QEMU has no
         * model of the chip. OpenBIOS makes no such node.
         */
        .amd_audio_base = 0xff1500000ULL,
        /*
         * Its boot PROM finds OpenBIOS's NVRAM layout invalid, sets
         * diag-switch? and boots from the network forever: with that PROM
         * (any firmware but OpenBIOS) a blank NVRAM gets the PROM's own
         * configuration area instead.
         */
        .prom_config = true,
        .nvram_machine_id = 0x71,
        .machine_id = ss600mp_id,
        /*
         * Its boot PROM reads a running counter twice a few instructions
         * apart and wants the second value greater, as it is on the board,
         * where a read takes longer than the 500 ns tick.
         */
        .timer_read_ahead = true,
        /*
         * Its boot PROM reads and writes the offsets of the lance's page
         * the lance doesn't decode and wants each load to trap with a bus
         * error in the SFSR, with the MMU off and through the MMU bypass
         * ASIs, and each store to come back as an M-to-S write error in
         * the IOMMU's AFSR and AFAR with a level 15 interrupt.
         */
        .sbus_bus_errors = true,
        .iommu_version = 0x01000000,
        /*
         * Its IOMMU keeps all of the page table base address (bits 31-10,
         * physical address bits 35-14, NetBSD's IOMMU_BAR_IBA) and bits
         * 17-15 and 3-0 of each SBus slot's configuration register. The
         * boot PROM writes 0x5a5a5a5a and 0xa5a5a5a5 to them and wants
         * these bits back; the default masks are the microSPARC-II's (a
         * 31-bit physical address) and the bits Linux names (SA30, BA8,
         * bypass). Nothing in QEMU acts on bits 17, 15 and 3 of the slot
         * registers.
         */
        .iommu_base_mask = 0xfffffc00,
        .iommu_sbcfg_mask = 0x0003800f,
        .iommu_tlb_data_mask = 0xffffff86,
        /*
         * Its boot PROM's ESP DMA read test turns the IOMMU off and gives
         * the ESC physical addresses. The other machines translate
         * whatever the enable bit says (their firmware and OSes turn the
         * IOMMU on before any DVMA).
         */
        .iommu_enable_bit = true,
        /*
         * Its lance's register address port keeps bits 1-0, as on the
         * Am7990 (CSR0-CSR3): the boot PROM writes a walking one to it and
         * wants them back. The other machines keep the PCnet core's 7 bits
         * (the drivers select only CSR0-CSR3 either way).
         */
        .le_rap_mask = 0x3,
        /*
         * Its boot PROM's lance loopback test leaves garbage in the
         * receive descriptor's message count word and gives a 40-byte
         * buffer for a 32-byte frame: the lance receives as the Am7990,
         * which ignores that word and doesn't pad a loopback frame. The
         * other machines keep QEMU's receive path: with it the SS-5 and
         * SS-20 PROMs' loopback test fails, so with a blank NVRAM their
         * default network boot gives up and they reach "ok".
         */
        .le_am7990 = true,
        /*
         * Its on-board SCSI DMA is the ESC gate array (device ID 4, as
         * SunOS's esp driver knows it), not the DMA2: the boot PROM
         * writes a walking one to its registers, wants the ESC's bits
         * back, and wants a byte, halfword or doubleword access to trap
         * and set the slave size error bit.
         */
        .esp_dma_esc = true,
        /*
         * Its ESP doesn't keep bit 5 of configuration register 2: the
         * boot PROM writes a walking one and all ones to it and wants each
         * back without that bit. SunOS's esp driver tells the chips apart
         * by bits 3-0 of that register and by configuration register 3,
         * so it sees the same chip as before. The other machines keep all
         * eight bits.
         */
        .esp_cfg2_mask = 0xdf,
        /*
         * Its boot PROM's probe-scsi selects each target without ATN, so
         * without an IDENTIFY message, and asks each LUN with an INQUIRY
         * that has the LUN in its CDB. The other machines keep the LUN
         * of the last IDENTIFY, as before.
         */
        .esp_cdb_lun = true,
        /*
         * Its boot PROM reads and writes the MXCC control register of the
         * module it runs on through the module's MBus space. The other
         * machines' boot PROMs and OSes use ASI 2 only.
         */
        .mbus_mxcc = true,
        .max_mem = 0xf00000000ULL,
    };

    sun4m_add_compat_props(mc);
    mc->desc = "Sun4m platform, SPARCserver 600MP";
    mc->max_cpus = 4;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-SuperSparc-II");
    smc->hwdef = &ss600mp_hwdef;
}

static void ss20_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss20_hwdef = {
        .iommu_base   = 0xfe0000000ULL,
        .tcx_base     = 0xe20000000ULL,
        .slavio_base  = 0xff0000000ULL,
        .ms_kb_base   = 0xff1000000ULL,
        .serial_base  = 0xff1100000ULL,
        .nvram_base   = 0xff1200000ULL,
        .fd_base      = 0xff1700000ULL,
        .counter_base = 0xff1300000ULL,
        .intctl_base  = 0xff1400000ULL,
        .idreg_base   = 0xef0000000ULL,
        .dma_base     = 0xef0400000ULL,
        .esp_base     = 0xef0800000ULL,
        .le_base      = 0xef0c00000ULL,
        .bpp_base     = 0xef4800000ULL,
        .apc_base     = 0xefa000000ULL, /* XXX should not exist */
        .aux1_base    = 0xff1800000ULL,
        .aux2_base    = 0xff1a01000ULL,
        .dbri_base    = 0xee0000000ULL,
        .sx_base      = 0xf80000000ULL,
        .mctl_base    = 0xff8c00000ULL,
        .prom_smp = true,
        .vsimm        = {
            {
                .reg_base  = 0x9c000000ULL,
                .vram_base = 0xfc000000ULL
            }, {
                .reg_base  = 0x90000000ULL,
                .vram_base = 0xf0000000ULL
            }, {
                .reg_base  = 0x94000000ULL
            }, {
                .reg_base  = 0x98000000ULL
            }
        },
        .ecc_base     = 0xf00000000ULL,
        .ecc_version  = 0x20000000, /* version 0, implementation 2 */
        .nvram_machine_id = 0x72,
        .machine_id = ss20_id,
        .iommu_version = 0x13000000,
        .max_mem = 0xf00000000ULL,
    };

    sun4m_add_compat_props(mc);
    mc->desc = "Sun4m platform, SPARCstation 20";
    mc->max_cpus = 4;
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-SuperSparc-II");
    smc->hwdef = &ss20_hwdef;
}

static void voyager_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef voyager_hwdef = {
        .iommu_base   = 0x10000000,
        .tcx_base     = 0x50000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .apc_base     = 0x71300000, /* pmc */
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = vger_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
    };

    sun4m_add_compat_props(mc);
    mc->desc = "Sun4m platform, SPARCstation Voyager";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("Fujitsu-MB86904");
    smc->hwdef = &voyager_hwdef;
}

static void ss_lx_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss_lx_hwdef = {
        .iommu_base   = 0x10000000,
        .iommu_pad_base = 0x10004000,
        .iommu_pad_len  = 0x0fffb000,
        .tcx_base     = 0x50000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .bpp_base     = 0x7c800000, /* SBus slot 4 */
        .dbri_base    = 0x50000000, /* on-board, SBus slot 2 */
        .cg6_base     = 0x60000000, /* on-board, SBus slot 3 */
        .nvram_machine_id = 0x80,
        .machine_id = lx_id,
        .iommu_version = 0x04000000,
        .max_mem = 0x10000000,
        .max_ram = 0x08000000, /* microSPARC-I: 128 MB */
    };

    sun4m_add_compat_props(mc);
    mc->desc = "Sun4m platform, SPARCstation LX";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-MicroSparc-I");
    smc->hwdef = &ss_lx_hwdef;
}

static void ss4_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef ss4_hwdef = {
        .iommu_base   = 0x10000000,
        .tcx_base     = 0x50000000,
        .cs_base      = 0x6c000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .apc_base     = 0x6a000000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = ss4_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
    };

    sun4m_add_compat_props(mc);
    mc->desc = "Sun4m platform, SPARCstation 4";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("Fujitsu-MB86904");
    smc->hwdef = &ss4_hwdef;
}

static void scls_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef scls_hwdef = {
        .iommu_base   = 0x10000000,
        .tcx_base     = 0x50000000,
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .apc_base     = 0x6a000000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = scls_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
        .max_ram = 0x08000000, /* microSPARC-I: 128 MB */
    };

    sun4m_add_compat_props(mc);
    mc->desc = "Sun4m platform, SPARCClassic";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-MicroSparc-I");
    smc->hwdef = &scls_hwdef;
}

static void sbook_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    Sun4mMachineClass *smc = SUN4M_MACHINE_CLASS(mc);
    static const struct sun4m_hwdef sbook_hwdef = {
        .iommu_base   = 0x10000000,
        .tcx_base     = 0x50000000, /* XXX */
        .slavio_base  = 0x70000000,
        .ms_kb_base   = 0x71000000,
        .serial_base  = 0x71100000,
        .nvram_base   = 0x71200000,
        .fd_base      = 0x71400000,
        .counter_base = 0x71d00000,
        .intctl_base  = 0x71e00000,
        .idreg_base   = 0x78000000,
        .dma_base     = 0x78400000,
        .esp_base     = 0x78800000,
        .le_base      = 0x78c00000,
        .apc_base     = 0x6a000000,
        .aux1_base    = 0x71900000,
        .aux2_base    = 0x71910000,
        .nvram_machine_id = 0x80,
        .machine_id = sbook_id,
        .iommu_version = 0x05000000,
        .max_mem = 0x10000000,
        .max_ram = 0x08000000, /* microSPARC-I: 128 MB */
    };

    sun4m_add_compat_props(mc);
    mc->desc = "Sun4m platform, SPARCbook";
    mc->default_cpu_type = SPARC_CPU_TYPE_NAME("TI-MicroSparc-I");
    smc->hwdef = &sbook_hwdef;
}

static const TypeInfo sun4m_machine_types[] = {
    {
        .name           = MACHINE_TYPE_NAME("SS-5"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss5_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SS-10"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss10_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SS-600MP"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss600mp_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SS-20"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss20_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("Voyager"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = voyager_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("LX"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss_lx_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SS-4"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = ss4_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SPARCClassic"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = scls_class_init,
    }, {
        .name           = MACHINE_TYPE_NAME("SPARCbook"),
        .parent         = TYPE_SUN4M_MACHINE,
        .class_init     = sbook_class_init,
    }, {
        .name           = TYPE_SUN4M_MACHINE,
        .parent         = TYPE_MACHINE,
        .class_size     = sizeof(Sun4mMachineClass),
        .class_init     = sun4m_machine_class_init,
        .abstract       = true,
        .interfaces     = (const InterfaceInfo[]) {
            { TYPE_HOTPLUG_HANDLER },
            { }
        },
    }
};

DEFINE_TYPES(sun4m_machine_types)

static void sun4m_register_types(void)
{
    type_register_static(&idreg_info);
    type_register_static(&afx_info);
    type_register_static(&sun4m_vme_info);
    type_register_static(&prom_info);
    type_register_static(&ram_info);
}

type_init(sun4m_register_types)
