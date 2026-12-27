/*
 * NCR Tower 1632 and Tower XP (class 3400)
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A Multibus UNIX system of 1983 to 1986: a 68010 behind a memory
 * management unit of its own, 1 to 8 MB of RAM, an NEC 7201 with two serial
 * ports, an Am9513 with the clock interrupts, an MM58167 with the time, and
 * the fix/flex disk controller.  There is no manual of the processor board
 * here: all of this is from NCR UNIX 3.01, which has the kernel, its
 * headers and the loader.
 *
 * Address map of the supervisor (a user gets a bus error above 0x1fffff):
 *
 *   000000-1fffff  the paged space
 *   1f0000-1fffff  the Multibus I/O space, for the supervisor only
 *   600000-7fffff  the segment registers, at 600000 + address
 *   800000-9fffff  the page registers, at 800000 + address
 *   c00000-c07fff  the PROM
 *   e00000         the context, in bits 8-12
 *   e00040         where a bus time-out happened (memory status)
 *   e00080         read: bit 1, the AUTO/MANUAL switch is on AUTO; bit 2,
 *                  there is a cache.  Write: bit 7, the fault light
 *   e000c0         the cache control
 *   e00100         NEC 7201
 *   e00140         Am9513
 *   e00180, 182    error correction and power
 *   e001c0         MM58167
 *
 * The MMU: 32 contexts of 64 segments of 32 KB.  A segment register has the
 * number of a group of 16 page registers in bits 0-7 and the protection in
 * bits 8-11.  A page register has the 2 KB frame in bits 0-11, 0x1000 for
 * a page that is not there, 0x4000 for a modified and 0x8000 for a
 * referenced one.  Supervisor and user share a context.  The disk
 * controller's DMA goes through context 31.
 *
 * The PROM of the real machine (NCR's "Start-Up Subsystem") is not needed:
 * this file does what it did.  It loads the ISL, the loader on the
 * maintenance track of a disk, runs it, maps the kernel and starts it, and
 * it serves the calls that the ISL and the kernel make to the PROM.  Their
 * entry points are in a table at the end of the PROM.  Here each points to
 * an instruction that the 68010 does not have, followed by an RTS:
 * tower_prom_call() does the work.
 *
 * A battery keeps the RAM while the power is off, also when the operator
 * turns the machine off.  At the power down interrupt the kernel saves its
 * registers, writes "WARM" at address 0x400 and stops.  When the power is
 * back, the PROM sees that word and calls the kernel's restart address, and
 * all programs go on.  The monitor's system_powerdown takes the power away
 * and system_reset brings it back.  With the RAM in a shared
 * memory-backend-file, it also lasts from one run of the emulator to the
 * next.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "exec/cputlb.h"
#include "exec/page-protection.h"
#include "exec/tb-flush.h"
#include "hw/block/tower_wd.h"
#include "hw/char/upd7201.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/rtc/mm58167.h"
#include "hw/timer/am9513.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"
#include "target/m68k/cpu.h"
#include "trace.h"

#define TYPE_TOWER_MACHINE MACHINE_TYPE_NAME("tower1632")
OBJECT_DECLARE_SIMPLE_TYPE(TowerState, TOWER_MACHINE)

#define TOWER_CONTEXTS      32
#define TOWER_DMA_CONTEXT   31
#define TOWER_SEGMENTS      64
#define TOWER_SEG_BITS      15
#define TOWER_GROUPS        256
#define TOWER_PAGE_BITS     11
#define TOWER_PAGE_SIZE     (1 << TOWER_PAGE_BITS)
#define TOWER_PAGED_SIZE    (TOWER_SEGMENTS << TOWER_SEG_BITS)

#define SEG_GROUP           0x00ff
#define SEG_WRITE           0x0400
#define SEG_USER            0x0900  /* both bits */
#define SEG_PROT            0x0f00

#define PAGE_FRAME          0x0fff
#define PAGE_ABSENT         0x1000
#define PAGE_MODIFIED       0x4000
#define PAGE_REFERENCED     0x8000

/* The CPU's address space here: the RAM, and the 24-bit bus of the rest */
#define BUS_WIN             0x01000000
#define RAM_MAX             (8 * MiB)

#define MBIO_BASE           0x1f0000
#define SEG_BASE            0x600000
#define PAGE_BASE           0x800000
#define PROM_BASE           0xc00000
#define PROM_SIZE           0x8000
#define IO_BASE             0xe00000
#define IO_SIZE             0x200

/* the interrupts: level 1, 2, 4 and 6 */
enum {
    IRQ_ECC,
    IRQ_CONSOLE,
    IRQ_DISK,
    IRQ_COUNTER1,
    IRQ_COUNTER2,
    IRQ_COUNTER3,
    IRQ_POWER,
    IRQ_COUNT,
};

#define VECTOR_SPURIOUS     24
#define VECTOR_ECC          0xcf
#define VECTOR_CONSOLE      0xd7
#define VECTOR_COUNTER3     0xe4
#define VECTOR_COUNTER2     0xe5
#define VECTOR_COUNTER1     0xe6
#define VECTOR_POWER        0xf6

struct TowerState {
    MachineState parent_obj;

    M68kCPU *cpu;
    UPD7201State *serial;
    TowerWDState *disk;
    MemoryRegion no_ram, bus, mbio, seg_regs, page_regs, io, board_regs, prom;

    uint16_t seg[TOWER_CONTEXTS][TOWER_SEGMENTS];
    uint16_t page[TOWER_GROUPS * 16];
    uint8_t context;
    uint16_t cache_control;
    bool fault_light;
    bool ecc_test;          /* writes to the RAM get wrong check bits */
    bool irq[IRQ_COUNT];
    Notifier powerdown;

    /* the PROM's part */
    bool manual;            /* the AUTO/MANUAL switch */
    char *kernel_path;      /* for the ISL, instead of /unix */
    bool reboot;            /* the kernel asked for the next start: */
    uint8_t reboot_record[84];
    uint8_t line_length;    /* of the line that is typed in */
};

/* -------- the MMU -------- */

static uint16_t *tower_page_reg(TowerState *s, int context, uint32_t addr)
{
    uint16_t seg = s->seg[context][addr >> TOWER_SEG_BITS & 63];

    return &s->page[(seg & SEG_GROUP) << 4 | (addr >> TOWER_PAGE_BITS & 15)];
}

static bool tower_seg_allows(uint16_t seg, bool store, bool super)
{
    if (super ? !(seg & SEG_PROT) : (seg & SEG_USER) != SEG_USER) {
        return false;
    }
    return !store || (seg & SEG_WRITE);
}

static bool tower_translate(void *opaque, vaddr va, MMUAccessType type,
                            bool super, bool debug, hwaddr *phys, int *prot,
                            int *lg_page_size)
{
    TowerState *s = opaque;
    uint32_t addr = va & 0xffffff;
    bool store = type == MMU_DATA_STORE;
    uint16_t seg, *page;

    *lg_page_size = TOWER_PAGE_BITS;
    if (super && addr >= MBIO_BASE &&
        (addr < TOWER_PAGED_SIZE || (addr >= SEG_BASE &&
                                     addr < PAGE_BASE + TOWER_PAGED_SIZE) ||
         (addr >= PROM_BASE && addr < PROM_BASE + PROM_SIZE) ||
         (addr >= IO_BASE && addr < IO_BASE + TOWER_PAGE_SIZE))) {
        *phys = BUS_WIN + addr;
        *prot = PAGE_READ | PAGE_WRITE | PAGE_EXEC;
        return true;
    }
    if (addr >= TOWER_PAGED_SIZE) {
        return false;
    }

    seg = s->seg[s->context][addr >> TOWER_SEG_BITS];
    page = tower_page_reg(s, s->context, addr);
    if (!tower_seg_allows(seg, store, super) || (*page & PAGE_ABSENT)) {
        return false;
    }
    if (!debug) {
        *page |= PAGE_REFERENCED | (store ? PAGE_MODIFIED : 0);
    }
    *phys = (hwaddr)(*page & PAGE_FRAME) << TOWER_PAGE_BITS |
            (addr & (TOWER_PAGE_SIZE - 1));
    *prot = PAGE_READ | PAGE_EXEC;
    /* the first write to a page comes back here, to set the modified bit */
    if ((*page & PAGE_MODIFIED) && tower_seg_allows(seg, true, super)) {
        *prot |= PAGE_WRITE;
    }
    return true;
}

static bool tower_dma(void *opaque, uint32_t addr, void *buf, uint32_t len,
                      bool to_memory)
{
    TowerState *s = opaque;
    uint8_t *p = buf;

    while (len) {
        uint32_t off = addr & (TOWER_PAGE_SIZE - 1);
        uint32_t n = MIN(len, TOWER_PAGE_SIZE - off);
        uint16_t *page = tower_page_reg(s, TOWER_DMA_CONTEXT, addr);

        if (addr >= TOWER_PAGED_SIZE || (*page & PAGE_ABSENT) ||
            !tower_seg_allows(s->seg[TOWER_DMA_CONTEXT]
                                    [addr >> TOWER_SEG_BITS],
                              to_memory, true)) {
            qemu_log_mask(LOG_GUEST_ERROR, "tower1632: no DMA page at "
                          "0x%06x\n", addr);
            return false;
        }
        *page |= PAGE_REFERENCED | (to_memory ? PAGE_MODIFIED : 0);
        address_space_rw(&address_space_memory,
                         (hwaddr)(*page & PAGE_FRAME) << TOWER_PAGE_BITS | off,
                         MEMTXATTRS_UNSPECIFIED, p, n, to_memory);
        addr += n;
        p += n;
        len -= n;
    }
    return true;
}

/* The top byte of an address is not on the bus: flush all its aliases */
static void tower_flush(TowerState *s, uint32_t addr, uint32_t size)
{
    tlb_flush_range_by_mmuidx(CPU(s->cpu), addr, size,
                              1 << MMU_KERNEL_IDX | 1 << MMU_USER_IDX, 24);
}

static uint64_t tower_seg_read(void *opaque, hwaddr addr, unsigned size)
{
    TowerState *s = opaque;

    return s->seg[s->context][addr >> TOWER_SEG_BITS];
}

static void tower_seg_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    TowerState *s = opaque;
    int n = addr >> TOWER_SEG_BITS;

    trace_tower_segment(s->context, n, val);
    if (s->seg[s->context][n] != val) {
        s->seg[s->context][n] = val;
        tower_flush(s, n << TOWER_SEG_BITS, 1 << TOWER_SEG_BITS);
    }
}

static uint64_t tower_page_read(void *opaque, hwaddr addr, unsigned size)
{
    TowerState *s = opaque;

    return *tower_page_reg(s, s->context, addr);
}

static void tower_page_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    TowerState *s = opaque;
    uint16_t *page = tower_page_reg(s, s->context, addr);
    uint16_t old = *page;
    uint8_t group = s->seg[s->context][addr >> TOWER_SEG_BITS] & SEG_GROUP;

    trace_tower_page(group, addr >> TOWER_PAGE_BITS & 15, val);
    *page = val;
    if (old == val || (old & PAGE_ABSENT)) {
        return;
    }
    /* every segment of this context that has the group sees the change */
    for (int n = 0; n < TOWER_SEGMENTS; n++) {
        if ((s->seg[s->context][n] & SEG_GROUP) == group) {
            tower_flush(s, n << TOWER_SEG_BITS |
                        (addr & (15 << TOWER_PAGE_BITS)), TOWER_PAGE_SIZE);
        }
    }
}

static const MemoryRegionOps tower_seg_ops = {
    .read = tower_seg_read,
    .write = tower_seg_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static const MemoryRegionOps tower_page_ops = {
    .read = tower_page_read,
    .write = tower_page_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

/* -------- the interrupts -------- */

static void tower_update_irq(TowerState *s)
{
    int level = 0;

    if (s->irq[IRQ_POWER]) {
        level = 6;
    } else if (s->irq[IRQ_COUNTER1] || s->irq[IRQ_COUNTER2] ||
               s->irq[IRQ_COUNTER3]) {
        level = 4;
    } else if (s->irq[IRQ_CONSOLE] || s->irq[IRQ_DISK]) {
        level = 2;
    } else if (s->irq[IRQ_ECC]) {
        level = 1;
    }
    m68k_set_irq_level(s->cpu, level, VECTOR_SPURIOUS);
}

static void tower_set_irq(void *opaque, int n, int level)
{
    TowerState *s = opaque;

    if (s->irq[n] != !!level) {
        trace_tower_irq(n, level);
        s->irq[n] = level;
        tower_update_irq(s);
    }
}

/* the timer's outputs are high at rest */
static void tower_set_counter(void *opaque, int n, int level)
{
    tower_set_irq(opaque, IRQ_COUNTER1 + n, !level);
}

static int tower_iack(void *opaque, int level)
{
    TowerState *s = opaque;

    if (level == 6) {
        return VECTOR_POWER;
    }
    if (level == 4) {
        return s->irq[IRQ_COUNTER3] ? VECTOR_COUNTER3 :
               s->irq[IRQ_COUNTER2] ? VECTOR_COUNTER2 :
               s->irq[IRQ_COUNTER1] ? VECTOR_COUNTER1 : VECTOR_SPURIOUS;
    }
    if (level == 2 && s->irq[IRQ_CONSOLE]) {
        return VECTOR_CONSOLE;
    }
    if (level == 2 && s->irq[IRQ_DISK]) {
        return tower_wd_iack(s->disk);
    }
    if (level == 1 && s->irq[IRQ_ECC]) {
        return VECTOR_ECC;
    }
    return VECTOR_SPURIOUS;
}

/* The power goes away.  The interrupt stays until it is back: the reset. */
static void tower_powerdown(Notifier *n, void *opaque)
{
    tower_set_irq(container_of(n, TowerState, powerdown), IRQ_POWER, 1);
}

/* -------- the registers of the board -------- */

static uint64_t tower_board_read(void *opaque, hwaddr addr, unsigned size)
{
    TowerState *s = opaque;

    switch (addr) {
    case 0x00:
        return s->context;
    case 0x81:
        return s->manual ? 0 : 0x02;
    case 0xc0:
        return s->cache_control;
    case 0x180:
        /* where the error was: always at 0 */
        tower_set_irq(s, IRQ_ECC, 0);
        return 0;
    default:
        return 0;
    }
}

static void tower_board_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    TowerState *s = opaque;

    switch (addr) {
    case 0x00:
        val &= TOWER_CONTEXTS - 1;
        if (val != s->context) {
            trace_tower_context(val);
            s->context = val;
            tlb_flush(CPU(s->cpu));
        }
        break;
    case 0x81:
        if (s->fault_light != !!(val & 0x80)) {
            s->fault_light = val & 0x80;
            trace_tower_fault_light(s->fault_light);
        }
        break;
    case 0xc0:
        s->cache_control = val;
        break;
    case 0x183:
        /*
         * After the power was off, the kernel writes a word with wrong
         * check bits, turns the test off and reads the word.  It does its
         * recovery in the interrupt of that error, once it is back at
         * level 0.  The RAM here has no check bits: the error comes when the
         * test ends.
         */
        if (s->ecc_test && !(val & 2)) {
            tower_set_irq(s, IRQ_ECC, 1);
        }
        s->ecc_test = val & 2;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps tower_board_ops = {
    .read = tower_board_read,
    .write = tower_board_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

/* where there is no RAM */
static uint64_t tower_no_ram_read(void *opaque, hwaddr addr, unsigned size)
{
    return -1;
}

static void tower_no_ram_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
}

static const MemoryRegionOps tower_no_ram_ops = {
    .read = tower_no_ram_read,
    .write = tower_no_ram_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

/* -------- the PROM -------- */

/* the calls: the low byte of the instruction 0xa0nn */
enum {
    CALL_BOOT,
    CALL_ISL_DONE,
    CALL_ANY_KEY,
    CALL_ERROR_TEXT,
    CALL_ERROR_LOG,
    CALL_MEMORY_CHECK,
    CALL_ERROR_SHOW,
    CALL_DISK,
    CALL_CONSOLE,
    CALL_GET_CHAR,
    CALL_READ_LINE,
    CALL_SUS_LOG,
    CALL_RESTART,
    CALL_COUNT,
};

#define CALL_ENTRY(n)       (PROM_BASE + 16 * (n))
#define PROM_ERROR_TEXT     (PROM_BASE + 0x200)
#define PROM_BOARD_ID       0x7ff0

/* the RAM that the start-up uses, physical addresses */
#define LOW_MEMORY_TABLE    0x0812  /* for the ISL */
#define LOW_KERNEL          0x1400  /* address 0x400 of the kernel */
#define LOW_DEVICE          0x1800  /* the disk request */
#define LOW_REBOOT          0x1880  /* what to start */
#define LOW_BOOT_BLOCK      0x1a00
#define LOW_STACK           0x3000
#define ISL_ADDRESS         0x3e000

#define FIRST_FRAME         7       /* the kernel's memory begins here */
#define LOW_RESTART         0x1404  /* 0x404: where to call it again */
#define KERNEL_WARM         0x5741524d  /* "WARM", at 0x400 */
#define KERNEL_REBOOT       0x4ac   /* where it says what to start next */

/* the boot block */
#define BOOT_ISL_BLOCK      0x14
#define BOOT_ISL_COUNT      0x18
#define BOOT_ISL_ADDRESS    0x1a
#define BOOT_MAGIC_AT       0x50
#define BOOT_MAGIC          0x55aa66cc

/* what the ISL is to load */
enum {
    ISL_UNIX,
    ISL_INSTALL,
    ISL_PATH,
    ISL_ASK,
};

static void tower_write(uint32_t phys, const void *buf, uint32_t len)
{
    address_space_write(&address_space_memory, phys, MEMTXATTRS_UNSPECIFIED,
                        buf, len);
}

static void tower_print(TowerState *s, const char *text, int len)
{
    for (int i = 0; i < len; i++) {
        upd7201_putc(s->serial, 1, text[i]);
    }
}

static void G_GNUC_PRINTF(2, 3) tower_say(TowerState *s, const char *fmt, ...)
{
    g_autofree char *text = NULL;
    va_list ap;

    va_start(ap, fmt);
    text = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    tower_print(s, text, strlen(text));
}

/* "f501" is the first floppy drive, "h501" the first hard disk */
static int tower_unit(const char *name)
{
    int unit = name[3] - '1';

    if (name[1] != '5' || name[2] != '0' || unit < 0 || unit > 1) {
        return -1;
    }
    switch (name[0]) {
    case 'f':
    case 'F':
        return TOWER_WD_FLOPPY + unit;
    case 'h':
    case 'H':
        return unit;
    default:
        return -1;
    }
}

static bool tower_read_boot_block(TowerState *s, const char *name,
                                  uint8_t *block)
{
    int unit = tower_unit(name);

    return unit >= 0 && !tower_wd_read(s->disk, unit, 0, 1, block) &&
           ldl_be_p(block + BOOT_MAGIC_AT) == BOOT_MAGIC;
}

/* Every address is that of the RAM with the same number */
static void tower_map_identity(TowerState *s)
{
    for (int c = 0; c < TOWER_CONTEXTS; c++) {
        for (int i = 0; i < TOWER_SEGMENTS; i++) {
            s->seg[c][i] = 0x700 | i;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(s->page); i++) {
        s->page[i] = i < TOWER_SEGMENTS * 16 ? i : PAGE_ABSENT;
    }
    s->context = 0;
    tlb_flush(CPU(s->cpu));
}

/*
 * The kernel relies on the PROM to set the timers up: all outputs high, so
 * that none asks for an interrupt.  This is what the kernel itself does
 * before it goes back to the PROM.
 */
static void tower_setup_timers(TowerState *s)
{
    static const uint16_t commands[] = {
        0xffff,             /* reset */
        0xffef,             /* a 16-bit bus */
        0xff5f,             /* load all counters */
    };
    hwaddr data = BUS_WIN + IO_BASE + 0x140, control = data + 2;

    for (int i = 0; i < ARRAY_SIZE(commands); i++) {
        address_space_stw_be(&address_space_memory, control, commands[i],
                             MEMTXATTRS_UNSPECIFIED, NULL);
    }
    address_space_stw_be(&address_space_memory, control, 0xff17,
                         MEMTXATTRS_UNSPECIFIED, NULL);
    address_space_stw_be(&address_space_memory, data, 0x2200,
                         MEMTXATTRS_UNSPECIFIED, NULL);
    for (int i = 1; i <= AM9513_COUNTERS; i++) {
        /* F1, repeat, the output toggles; then set it */
        address_space_stw_be(&address_space_memory, control, 0xff00 + i,
                             MEMTXATTRS_UNSPECIFIED, NULL);
        address_space_stw_be(&address_space_memory, data, 0x0b22,
                             MEMTXATTRS_UNSPECIFIED, NULL);
        address_space_stw_be(&address_space_memory, control, 0xffe8 + i,
                             MEMTXATTRS_UNSPECIFIED, NULL);
    }
}

/* The kernel is in the RAM from FIRST_FRAME on.  It runs at 0x1000. */
static void tower_map_kernel(TowerState *s)
{
    uint32_t frames = MACHINE(s)->ram_size >> TOWER_PAGE_BITS;

    for (int i = 0; i < TOWER_SEGMENTS * 16; i++) {
        uint32_t frame = i < 2 ? i + 2 : i - 2 + FIRST_FRAME;

        s->page[i] = frame < frames ? frame : PAGE_ABSENT;
    }
    tlb_flush(CPU(s->cpu));
}

/* The kernel was running when the power went away: call it again */
static uint32_t tower_prom_warm_start(TowerState *s, CPUM68KState *env)
{
    uint32_t restart = address_space_ldl_be(&address_space_memory,
                                            LOW_RESTART,
                                            MEMTXATTRS_UNSPECIFIED, NULL);

    tower_map_kernel(s);
    cpu_m68k_set_sr(env, 0x2700);
    env->aregs[7] = 0x1000;
    trace_tower_kernel(restart);
    return restart;
}

/* Find a disk to start from, load its ISL and call it */
static uint32_t tower_prom_boot(TowerState *s, CPUM68KState *env)
{
    MachineState *machine = MACHINE(s);
    /* every floppy has a boot block, so the hard disk comes first */
    const char *order = machine->boot_config.order ?: "ca";
    char name[5] = "";
    uint8_t block[TOWER_WD_SECTOR];
    uint8_t record[14] = {};
    uint8_t reboot[sizeof(s->reboot_record)] = {};
    uint8_t table[4];
    g_autofree uint8_t *isl = NULL;
    uint32_t isl_block, isl_count, isl_address;
    int function = ISL_UNIX;

    tower_map_identity(s);
    tower_setup_timers(s);

    if (address_space_ldl_be(&address_space_memory, LOW_KERNEL,
                             MEMTXATTRS_UNSPECIFIED, NULL) == KERNEL_WARM) {
        return tower_prom_warm_start(s, env);
    }

    if (s->reboot) {
        s->reboot = false;
        memcpy(reboot, s->reboot_record, sizeof(reboot) - 1);
        for (int i = 0; i < 4; i++) {
            name[i] = g_ascii_tolower(reboot[i]);
        }
        memcpy(reboot, name, 4);
        if (reboot[4]) {
            function = ISL_PATH;
        }
        if (!tower_read_boot_block(s, name, block)) {
            name[0] = '\0';
        }
    } else {
        for (; *order; order++) {
            bool floppy = *order == 'a';

            if (*order != 'a' && *order != 'c') {
                continue;
            }
            strcpy(name, floppy ? "f501" : "h501");
            if (tower_read_boot_block(s, name, block)) {
                function = floppy ? ISL_INSTALL : ISL_UNIX;
                break;
            }
            name[0] = '\0';
        }
        if (machine->boot_config.has_menu && machine->boot_config.menu) {
            function = ISL_ASK;
        } else if (s->kernel_path && *s->kernel_path) {
            function = ISL_PATH;
            memcpy(reboot, name, 4);
            g_strlcpy((char *)reboot + 4, s->kernel_path, sizeof(reboot) - 4);
        }
    }
    if (!name[0]) {
        tower_say(s, "\r\nNo disk to start from.  Put one in and press a "
                  "key.\r\n");
        return CALL_ENTRY(CALL_ANY_KEY);
    }

    isl_block = ldl_be_p(block + BOOT_ISL_BLOCK);
    isl_count = lduw_be_p(block + BOOT_ISL_COUNT);
    isl_address = ldl_be_p(block + BOOT_ISL_ADDRESS);
    isl = g_malloc(isl_count * TOWER_WD_SECTOR);
    if (isl_address != ISL_ADDRESS || !isl_count || isl_count > 64 ||
        tower_wd_read(s->disk, tower_unit(name), isl_block, isl_count, isl)) {
        tower_say(s, "\r\nThe disk %s has no loader.  Press a key.\r\n",
                  name);
        return CALL_ENTRY(CALL_ANY_KEY);
    }
    trace_tower_isl(name, function, isl_block);
    tower_write(ISL_ADDRESS, isl, isl_count * TOWER_WD_SECTOR);
    tower_write(LOW_BOOT_BLOCK, block, sizeof(block));
    tower_write(LOW_REBOOT, reboot, sizeof(reboot));
    memcpy(record, name, 4);
    record[12] = 1;
    record[13] = 3;
    tower_write(LOW_DEVICE, record, sizeof(record));
    stw_be_p(table, FIRST_FRAME);
    stw_be_p(table + 2, (machine->ram_size >> TOWER_PAGE_BITS) - FIRST_FRAME);
    tower_write(LOW_MEMORY_TABLE, table, sizeof(table));

    env->dregs[0] = function;
    env->aregs[0] = LOW_DEVICE;
    env->aregs[2] = LOW_BOOT_BLOCK;
    env->aregs[3] = LOW_REBOOT;
    env->aregs[7] = LOW_STACK - 4;
    address_space_stl_be(&address_space_memory, LOW_STACK - 4,
                         CALL_ENTRY(CALL_ISL_DONE), MEMTXATTRS_UNSPECIFIED,
                         NULL);
    return ISL_ADDRESS;
}

/*
 * Start the kernel, with a page below it that has what the PROM knows:
 *
 *   400  "UNIX"
 *   40c  the memory: the first frame, the number of frames
 *   42c  the disk (the ISL put it there)
 *   430  "on ", and the serial port of the console
 */
static uint32_t tower_prom_start_kernel(TowerState *s, CPUM68KState *env)
{
    uint32_t frames = MACHINE(s)->ram_size >> TOWER_PAGE_BITS;
    uint8_t low[0x2c] = {};

    if (env->dregs[1] & 0xff) {
        tower_say(s, "\r\nPress a key to start again.\r\n");
        return CALL_ENTRY(CALL_ANY_KEY);
    }

    memcpy(low, "UNIX", 4);
    stw_be_p(low + 0x0c, FIRST_FRAME);
    stw_be_p(low + 0x0e, frames - FIRST_FRAME);
    tower_write(LOW_KERNEL, low, sizeof(low));
    tower_write(LOW_KERNEL + 0x30, "on b", 4);

    tower_map_kernel(s);
    cpu_m68k_set_sr(env, 0x2700);
    env->aregs[7] = 0x1000;
    trace_tower_kernel(env->aregs[1]);
    return env->aregs[1];
}

/* a0: name (4), block (4), buffer (4), count (1), operation (1) */
static void tower_prom_disk(TowerState *s, CPUM68KState *env)
{
    CPUState *cs = CPU(s->cpu);
    uint8_t record[14];
    uint8_t data[255 * TOWER_WD_SECTOR];
    uint32_t len;
    int unit;

    env->dregs[1] = 0;
    if ((env->dregs[0] & 0xff) != 0x13) {
        return;             /* reset the drive */
    }
    if (cpu_memory_rw_debug(cs, env->aregs[0], record, sizeof(record),
                            false)) {
        env->dregs[1] = 0x20;
        return;
    }
    unit = tower_unit((char *)record);
    len = record[12] * TOWER_WD_SECTOR;
    trace_tower_prom_disk(unit, ldl_be_p(record + 4), record[12],
                          ldl_be_p(record + 8), record[13]);
    if (unit < 0 || record[13] != 3 ||
        tower_wd_read(s->disk, unit, ldl_be_p(record + 4), record[12],
                      data) ||
        cpu_memory_rw_debug(cs, ldl_be_p(record + 8), data, len, true)) {
        env->dregs[1] = 0x20;
    }
}

static uint32_t tower_prom_console(TowerState *s, CPUM68KState *env,
                                   uint32_t next)
{
    uint8_t text[256];
    uint32_t len = MIN(env->dregs[1] & 0xffff, sizeof(text));

    switch (env->dregs[0] & 0xff) {
    case 0x13:
        if (!cpu_memory_rw_debug(CPU(s->cpu), env->aregs[0], text, len,
                                 false)) {
            tower_print(s, (char *)text, len);
        }
        /* the ISL prints what is here after a message of its own */
        env->aregs[5] = PROM_ERROR_TEXT;
        return next;
    case 0x20:
    case 0x31:
        return CALL_ENTRY(CALL_GET_CHAR);
    case 0x24:
        s->line_length = 0;
        return CALL_ENTRY(CALL_READ_LINE);
    default:
        qemu_log_mask(LOG_UNIMP, "tower1632: PROM console call 0x%02x\n",
                      env->dregs[0] & 0xff);
        return next;
    }
}

/* One character of a line for a0, which ends with a zero */
static uint32_t tower_prom_read_line(TowerState *s, CPUM68KState *env,
                                     uint32_t next)
{
    int c = upd7201_getc(s->serial, 1);
    uint8_t byte = c;

    if (c == '\r' || c == '\n') {
        byte = 0;
        tower_say(s, "\r\n");
    } else if (c == '\b' || c == 0x7f) {
        if (s->line_length) {
            s->line_length--;
            tower_say(s, "\b \b");
        }
        return CALL_ENTRY(CALL_READ_LINE);
    } else if (c < ' ' || s->line_length >= 78) {
        return CALL_ENTRY(CALL_READ_LINE);
    } else {
        tower_print(s, (char *)&byte, 1);
    }
    cpu_memory_rw_debug(CPU(s->cpu), env->aregs[0] + s->line_length, &byte,
                        1, true);
    s->line_length++;
    return byte ? CALL_ENTRY(CALL_READ_LINE) : next;
}

static bool tower_prom_call(void *opaque, CPUM68KState *env, int excp)
{
    TowerState *s = opaque;
    uint32_t off = (env->pc & 0xffffff) - PROM_BASE;
    uint32_t next = env->pc + 2;
    int call;
    int c;

    if (excp != EXCP_LINEA || off >= PROM_SIZE) {
        return false;
    }
    call = ((uint8_t *)memory_region_get_ram_ptr(&s->prom))[off + 1];
    trace_tower_prom_call(call, env->dregs[0], env->dregs[1], env->aregs[0]);

    switch (call) {
    case CALL_BOOT:
        next = tower_prom_boot(s, env);
        break;
    case CALL_ISL_DONE:
        next = tower_prom_start_kernel(s, env);
        break;
    case CALL_ANY_KEY:
        upd7201_getc(s->serial, 1);
        next = CALL_ENTRY(CALL_BOOT);
        break;
    case CALL_ERROR_TEXT:
        /* a5 has the length and the text */
        env->aregs[5] = PROM_ERROR_TEXT;
        break;
    case CALL_MEMORY_CHECK:
        env->dregs[1] = 0;
        break;
    case CALL_DISK:
        tower_prom_disk(s, env);
        break;
    case CALL_CONSOLE:
        next = tower_prom_console(s, env, next);
        break;
    case CALL_GET_CHAR:
        c = upd7201_getc(s->serial, 1);
        env->dregs[1] = c & 0x7f;
        break;
    case CALL_READ_LINE:
        next = tower_prom_read_line(s, env, next);
        break;
    case CALL_SUS_LOG:
        env->dregs[1] = 1;
        break;
    case CALL_RESTART:
        /* the kernel says in its low memory what comes next */
        s->reboot = !cpu_memory_rw_debug(CPU(s->cpu), KERNEL_REBOOT,
                                         s->reboot_record,
                                         sizeof(s->reboot_record), false) &&
                    tower_unit((char *)s->reboot_record) >= 0;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        next += 2;          /* to a loop */
        break;
    case CALL_ERROR_LOG:
    case CALL_ERROR_SHOW:
        break;
    default:
        return false;
    }
    env->pc = next;
    return true;
}

static void tower_build_prom(TowerState *s)
{
    static const struct {
        uint16_t offset;
        uint8_t call;
    } table[] = {
        { 0x7fc0, CALL_ERROR_TEXT },
        { 0x7fc4, CALL_ERROR_LOG },
        { 0x7fe0, CALL_MEMORY_CHECK },
        { 0x7fe4, CALL_ERROR_SHOW },
        { 0x7fe8, CALL_DISK },
        { 0x7fec, CALL_CONSOLE },
        { 0x7ff8, CALL_SUS_LOG },
        { 0x7ffc, CALL_RESTART },
    };
    static const char error_text[] = "The file cannot be loaded.\r\n";
    uint8_t *rom = memory_region_get_ram_ptr(&s->prom);

    memset(rom, 0xff, PROM_SIZE);
    for (int i = 0; i < CALL_COUNT; i++) {
        uint8_t *p = rom + 16 * i;

        if (i == CALL_ANY_KEY || i == CALL_GET_CHAR || i == CALL_READ_LINE) {
            /* wait: btst #0,$e00106; beq.s wait */
            stw_be_p(p, 0x0839);
            stw_be_p(p + 2, 0);
            stl_be_p(p + 4, IO_BASE + 0x106);
            stw_be_p(p + 8, 0x67f6);
            p += 10;
        }
        stw_be_p(p, 0xa000 | i);
        stw_be_p(p + 2, 0x4e75);    /* rts */
        stw_be_p(p + 4, 0x60fe);    /* bra.s to itself */
    }
    for (int i = 0; i < ARRAY_SIZE(table); i++) {
        stl_be_p(rom + table[i].offset, CALL_ENTRY(table[i].call));
    }
    stw_be_p(rom + PROM_ERROR_TEXT - PROM_BASE, strlen(error_text));
    memcpy(rom + PROM_ERROR_TEXT - PROM_BASE + 2, error_text,
           strlen(error_text));
    /*
     * The board, and the release of the PROM: 2.9 was the last one for the
     * Tower XP.  2.0 took the name for the restart from another address.
     */
    stw_be_p(rom + PROM_BOARD_ID, 0x2029);
}

/* -------- the machine -------- */

static void tower_reset(MachineState *machine, ResetType type)
{
    TowerState *s = TOWER_MACHINE(machine);
    CPUState *cs = CPU(s->cpu);

    qemu_devices_reset(type);
    cpu_reset(cs);
    s->cache_control = 0;
    s->line_length = 0;
    s->fault_light = false;
    s->ecc_test = false;
    s->irq[IRQ_ECC] = false;
    s->irq[IRQ_POWER] = false;
    tower_map_identity(s);
    tower_update_irq(s);
    queue_tb_flush(cs);

    s->cpu->env.aregs[7] = LOW_STACK;
    s->cpu->env.pc = CALL_ENTRY(CALL_BOOT);
}

/* The RESET instruction */
static void tower_bus_reset(void *opaque, int n, int level)
{
    TowerState *s = opaque;

    if (level) {
        device_cold_reset(DEVICE(s->disk));
        device_cold_reset(DEVICE(s->serial));
    }
}

static int tower_post_load(void *opaque, int version_id)
{
    TowerState *s = opaque;

    if (s->context >= TOWER_CONTEXTS) {
        return -EINVAL;
    }
    tlb_flush(CPU(s->cpu));
    tower_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_tower = {
    .name = "tower1632",
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = tower_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_2DARRAY(seg, TowerState, TOWER_CONTEXTS,
                               TOWER_SEGMENTS),
        VMSTATE_UINT16_ARRAY(page, TowerState, TOWER_GROUPS * 16),
        VMSTATE_UINT8(context, TowerState),
        VMSTATE_UINT16(cache_control, TowerState),
        VMSTATE_BOOL(fault_light, TowerState),
        VMSTATE_BOOL(ecc_test, TowerState),
        VMSTATE_BOOL_ARRAY(irq, TowerState, IRQ_COUNT),
        VMSTATE_BOOL(reboot, TowerState),
        VMSTATE_UINT8_ARRAY(reboot_record, TowerState, 84),
        VMSTATE_UINT8(line_length, TowerState),
        VMSTATE_END_OF_LIST()
    }
};

static void tower_attach(DeviceState *dev, const char *prop,
                         BlockInterfaceType type, int unit)
{
    DriveInfo *dinfo = drive_get(type, 0, unit);

    if (dinfo) {
        qdev_prop_set_drive_err(dev, prop, blk_by_legacy_dinfo(dinfo),
                                &error_fatal);
    }
}

static void tower_init(MachineState *machine)
{
    TowerState *s = TOWER_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    SysBusDevice *sbd;
    DeviceState *dev;

    if (machine->ram_size < 1 * MiB || machine->ram_size > RAM_MAX ||
        machine->ram_size % (256 * KiB)) {
        error_report("tower1632: the memory is 1 to 8 MB, in steps of "
                     "256 KB");
        exit(1);
    }

    s->cpu = M68K_CPU(cpu_create(machine->cpu_type));
    m68k_cpu_set_board_mmu(s->cpu, tower_translate, s);
    s->cpu->iack = tower_iack;
    s->cpu->iack_opaque = s;
    s->cpu->exc_hook = tower_prom_call;
    s->cpu->exc_hook_opaque = s;
    qdev_connect_gpio_out_named(DEVICE(s->cpu), "reset-out", 0,
                                qemu_allocate_irq(tower_bus_reset, s, 0));
    vmstate_register(NULL, 0, &vmstate_tower, s);
    s->powerdown.notify = tower_powerdown;
    qemu_register_powerdown_notifier(&s->powerdown);

    /* the RAM, and what the MMU does not translate */
    memory_region_init_io(&s->no_ram, OBJECT(s), &tower_no_ram_ops, s,
                          "tower.no-ram", RAM_MAX);
    memory_region_add_subregion_overlap(sysmem, 0, &s->no_ram, -1);
    memory_region_add_subregion(sysmem, 0, machine->ram);

    memory_region_init(&s->bus, OBJECT(s), "tower.bus", 16 * MiB);
    memory_region_add_subregion(sysmem, BUS_WIN, &s->bus);
    memory_region_init(&s->mbio, OBJECT(s), "tower.multibus-io", 64 * KiB);
    memory_region_add_subregion(&s->bus, MBIO_BASE, &s->mbio);
    memory_region_init_io(&s->seg_regs, OBJECT(s), &tower_seg_ops, s,
                          "tower.segments", TOWER_PAGED_SIZE);
    memory_region_add_subregion(&s->bus, SEG_BASE, &s->seg_regs);
    memory_region_init_io(&s->page_regs, OBJECT(s), &tower_page_ops, s,
                          "tower.pages", TOWER_PAGED_SIZE);
    memory_region_add_subregion(&s->bus, PAGE_BASE, &s->page_regs);
    memory_region_init_rom(&s->prom, NULL, "tower.prom", PROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(&s->bus, PROM_BASE, &s->prom);
    tower_build_prom(s);
    memory_region_init(&s->io, OBJECT(s), "tower.io", IO_SIZE);
    memory_region_add_subregion(&s->bus, IO_BASE, &s->io);
    memory_region_init_io(&s->board_regs, OBJECT(s), &tower_board_ops, s,
                          "tower.board", IO_SIZE);
    memory_region_add_subregion_overlap(&s->io, 0, &s->board_regs, -1);

    /* the serial ports: B has the console */
    dev = qdev_new(TYPE_UPD7201);
    s->serial = UPD7201(dev);
    qdev_prop_set_uint8(dev, "reg-shift", 1);
    qdev_prop_set_chr(dev, "chrA", serial_hd(1));
    qdev_prop_set_chr(dev, "chrB", serial_hd(0));
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, qemu_allocate_irq(tower_set_irq, s,
                                                 IRQ_CONSOLE));
    memory_region_add_subregion(&s->io, 0x100,
                                sysbus_mmio_get_region(sbd, 0));

    /* the timers: 1 is the time slice, 3 the clock, 4 and 5 baud rates */
    dev = qdev_new(TYPE_AM9513);
    qdev_prop_set_uint32(dev, "frequency", 4915200);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    for (int i = 0; i < 3; i++) {
        sysbus_connect_irq(sbd, i, qemu_allocate_irq(tower_set_counter, s,
                                                     i));
    }
    memory_region_add_subregion(&s->io, 0x140,
                                sysbus_mmio_get_region(sbd, 0));

    /* the time */
    dev = qdev_new(TYPE_MM58167);
    qdev_prop_set_uint8(dev, "reg-shift", 1);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    memory_region_add_subregion(&s->io, 0x1c0,
                                sysbus_mmio_get_region(sbd, 0));

    /* the disks: -hda, -hdb, -fda, -fdb */
    dev = qdev_new(TYPE_TOWER_WD);
    s->disk = TOWER_WD(dev);
    tower_attach(dev, "hd0", IF_IDE, 0);
    tower_attach(dev, "hd1", IF_IDE, 1);
    tower_attach(dev, "fd0", IF_FLOPPY, 0);
    tower_attach(dev, "fd1", IF_FLOPPY, 1);
    tower_wd_set_dma(s->disk, tower_dma, s);
    sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_connect_irq(sbd, 0, qemu_allocate_irq(tower_set_irq, s,
                                                 IRQ_DISK));
    memory_region_add_subregion(&s->mbio, 0x200,
                                sysbus_mmio_get_region(sbd, 0));
}

static bool tower_get_manual(Object *obj, Error **errp)
{
    return TOWER_MACHINE(obj)->manual;
}

static void tower_set_manual(Object *obj, bool value, Error **errp)
{
    TOWER_MACHINE(obj)->manual = value;
}

static bool tower_get_fault_light(Object *obj, Error **errp)
{
    return TOWER_MACHINE(obj)->fault_light;
}

static char *tower_get_kernel_path(Object *obj, Error **errp)
{
    return g_strdup(TOWER_MACHINE(obj)->kernel_path);
}

static void tower_set_kernel_path(Object *obj, const char *value,
                                  Error **errp)
{
    TowerState *s = TOWER_MACHINE(obj);

    if (strlen(value) > sizeof(s->reboot_record) - 6) {
        error_setg(errp, "the path is too long");
        return;
    }
    g_free(s->kernel_path);
    s->kernel_path = g_strdup(value);
}

static void tower_finalize(Object *obj)
{
    g_free(TOWER_MACHINE(obj)->kernel_path);
}

static void tower_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = {
        M68K_CPU_TYPE_NAME("m68010"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "NCR Tower 1632 / Tower XP";
    mc->init = tower_init;
    mc->reset = tower_reset;
    mc->default_cpu_type = M68K_CPU_TYPE_NAME("m68010");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 4 * MiB;
    mc->default_ram_id = "tower.ram";
    mc->max_cpus = 1;
    mc->minimum_page_bits = TOWER_PAGE_BITS;
    mc->block_default_type = IF_IDE;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;

    object_class_property_add_bool(oc, "manual", tower_get_manual,
                                   tower_set_manual);
    object_class_property_set_description(oc, "manual",
        "the AUTO/MANUAL switch at the back is on MANUAL");
    object_class_property_add_bool(oc, "fault-light", tower_get_fault_light,
                                   NULL);
    object_class_property_set_description(oc, "fault-light",
        "the fault light: an operator should look at the console");
    object_class_property_add_str(oc, "kernel-path", tower_get_kernel_path,
                                  tower_set_kernel_path);
    object_class_property_set_description(oc, "kernel-path",
        "the file on the disk to start instead of /unix");
}

static const TypeInfo tower_types[] = {
    {
        .name = TYPE_TOWER_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(TowerState),
        .instance_finalize = tower_finalize,
        .class_init = tower_class_init,
    },
};

DEFINE_TYPES(tower_types)
