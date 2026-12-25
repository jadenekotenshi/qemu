/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Sequent EISA machine (one i486), for DYNIX/ptx.
 *
 * Ported from the MAME driver sequent_els.cpp of
 * https://github.com/ajfa/mame-dynix-ptx,
 * Copyright (c) MAME Team and contributors.
 *
 * DYNIX/ptx comes with two kernels: sb8000_unix for the Symmetry, whose
 * boards are all Sequent's own, and eisa_unix for a PC AT with EISA slots
 * and a SLIC, Sequent's interrupt and lock chip. This is the second one:
 *
 *   0x00000000  RAM, 512 KB
 *   0x00080000  adapter memory (Ethernet at 0x84000, VGA at 0xa0000)
 *   0x000f0000  boot code
 *   0x00100000  the rest of the RAM
 *   0xc8000000  SLIC, where the older machines have it
 *   0xf8000000  SLIC
 *
 *   I/O 0x330, IRQ 11   Adaptec AHA-154x: disk at ID 0, tape at ID 6
 *   I/O 0x2a0, IRQ 10   WD8013EBT Ethernet (0x2c0, IRQ 15: the second)
 *   VGA, PS/2 keyboard, two 16550s, floppy, printer port: as in a PC
 *
 * No firmware dump of the machine is known, so this file does what the
 * firmware and the /boot program do: it reads the kernel from the root
 * file system (or takes the file given with -kernel), loads it, leaves a
 * struct config_desc at 0x2000 (Sequent's sys/cfg.h) and enters the
 * kernel in flat 32-bit protected mode. It does so at every reset, so
 * "init 6" starts a kernel that was just linked in the guest.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/qapi-builtin-visit.h"
#include "qapi/qapi-builtin-type-infos.h"
#include "elf.h"
#include "hw/block/block.h"
#include "hw/block/fdc.h"
#include "hw/char/parallel-isa.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/dma/i8257.h"
#include "hw/i386/pc.h"
#include "hw/i386/x86.h"
#include "hw/isa/isa.h"
#include "hw/misc/sequent_slic.h"
#include "hw/rtc/mc146818rtc.h"
#include "hw/scsi/scsi.h"
#include "net/net.h"
#include "scsi/constants.h"
#include "system/address-spaces.h"
#include "system/block-backend.h"
#include "system/ioport.h"
#include "system/rtc.h"
#include "system/system.h"
#include "system/tcg.h"
#include "target/i386/cpu.h"
#include "ui/vgafont.h"
#include "fw_cfg.h"

#define TYPE_SEQUENT_MACHINE MACHINE_TYPE_NAME("sequent-els")
OBJECT_DECLARE_SIMPLE_TYPE(SequentMachineState, SEQUENT_MACHINE)

#define SLIC_BASE       0xf8000000
#define SLIC_BASE_OLD   0xc8000000

#define LOW_RAM_SIZE    (512 * KiB)
#define HIGH_RAM_BASE   (1 * MiB)
#define BOOT_ROM_BASE   0x000f0000
#define BOOT_ROM_TOP    0xffff0000
#define BOOT_ROM_SIZE   (64 * KiB)

/* Low memory, as the boot code and the kernel expect it */
#define BOOT_ENTRY      0x0600  /* the kernel's entry point */
#define BOOT_GDTR       0x0700
#define BOOT_GDT        0x0708
#define CD_LOC          0x2000  /* struct config_desc */
#define CD_BOOTNAME     0x2100
#define CD_MMAP         0x2200
#define CD_BOTTOM       0x4000  /* the first byte /boot does not use */
#define CD_SIZE         0xa8

#define BNAMESIZE       80      /* the most the kernel copies */

/* The memory map has a bit for each of these (MC_CLICK in sys/cfg.h) */
#define MC_CLICK        (512 * KiB)

/* Disk labels */
#define VTOC_SECTOR     16
#define VTOC_MAGIC      0x00061160
#define VTOC_PARTS      96
#define VTOC_NPARTS     16
#define UFS_MAGIC       0x00011954
#define UFS_SB_OFFSET   8192
#define UFS_ROOT_INO    2
#define UFS_NDADDR      12
#define UFS_INODE_SIZE  128

#define KERNEL_MAX      (32 * MiB)

struct SequentMachineState {
    PCMachineState parent;

    ISADevice *hba;
    int32_t root_slice;         /* -1: look for it */
    uint32_t boot_flag;         /* c_boot_flag, the RB_* bits */
    char *boot_string;          /* the whole c_boot_name */
    char *console;
    bool idle_hlt;
};

/* The UNIX file system on the disk */

typedef struct SequentFS {
    BlockBackend *blk;
    uint64_t base;
    uint32_t bsize, fsize, iblkno, cgoffset, cgmask, ipg, fpg;
} SequentFS;

static bool fs_pread(SequentFS *fs, uint64_t off, void *buf, uint32_t len)
{
    return blk_pread(fs->blk, fs->base + off, len, buf, 0) >= 0;
}

static bool fs_open(SequentFS *fs, BlockBackend *blk, uint32_t sector)
{
    uint8_t sb[1376];

    fs->blk = blk;
    fs->base = (uint64_t)sector * 512;
    if (!fs_pread(fs, UFS_SB_OFFSET, sb, sizeof(sb)) ||
        ldl_le_p(sb + 0x55c) != UFS_MAGIC) {
        return false;
    }
    fs->iblkno = ldl_le_p(sb + 16);
    fs->cgoffset = ldl_le_p(sb + 24);
    fs->cgmask = ldl_le_p(sb + 28);
    fs->bsize = ldl_le_p(sb + 48);
    fs->fsize = ldl_le_p(sb + 52);
    fs->ipg = ldl_le_p(sb + 184);
    fs->fpg = ldl_le_p(sb + 188);
    return is_power_of_2(fs->bsize) && fs->bsize >= 4096 &&
           fs->bsize <= 65536 && is_power_of_2(fs->fsize) &&
           fs->fsize >= 512 && fs->fsize <= fs->bsize && fs->ipg;
}

static bool fs_inode(SequentFS *fs, uint32_t ino, uint8_t *inode)
{
    uint32_t cg = ino / fs->ipg;
    uint64_t start = (uint64_t)fs->fpg * cg +
                     (uint64_t)fs->cgoffset * (cg & ~fs->cgmask);

    return fs_pread(fs, (start + fs->iblkno) * fs->fsize +
                    ino % fs->ipg * UFS_INODE_SIZE, inode, UFS_INODE_SIZE);
}

/* The disk address of block N of a file, in fragments; 0 is a hole. */
static uint32_t fs_bmap(SequentFS *fs, const uint8_t *inode, uint32_t n)
{
    const uint8_t *db = inode + 40;
    uint32_t nindir = fs->bsize / 4, frag, idx;
    uint8_t w[4];

    if (n < UFS_NDADDR) {
        return ldl_le_p(db + n * 4);
    }
    n -= UFS_NDADDR;
    if (n < nindir) {
        frag = ldl_le_p(db + UFS_NDADDR * 4);
        idx = n;
    } else {
        n -= nindir;
        frag = ldl_le_p(db + (UFS_NDADDR + 1) * 4);
        if (n / nindir >= nindir || !frag ||
            !fs_pread(fs, (uint64_t)frag * fs->fsize + n / nindir * 4, w, 4)) {
            return 0;
        }
        frag = ldl_le_p(w);
        idx = n % nindir;
    }
    if (!frag || !fs_pread(fs, (uint64_t)frag * fs->fsize + idx * 4, w, 4)) {
        return 0;
    }
    return ldl_le_p(w);
}

static uint8_t *fs_read(SequentFS *fs, const uint8_t *inode, uint32_t *size)
{
    uint32_t len = ldl_le_p(inode + 8), off, n;
    g_autofree uint8_t *buf = NULL;

    if (!len || len > KERNEL_MAX) {
        return NULL;
    }
    buf = g_malloc0(len);
    for (off = 0; off < len; off += n) {
        uint32_t frag = fs_bmap(fs, inode, off / fs->bsize);

        n = MIN(len - off, fs->bsize);
        if (frag && !fs_pread(fs, (uint64_t)frag * fs->fsize, buf + off, n)) {
            return NULL;
        }
    }
    *size = len;
    return g_steal_pointer(&buf);
}

/* A file in the root directory */
static uint8_t *fs_load(SequentFS *fs, const char *name, uint32_t *size)
{
    uint8_t inode[UFS_INODE_SIZE];
    g_autofree uint8_t *dir = NULL;
    uint32_t len, off = 0;

    if (!fs_inode(fs, UFS_ROOT_INO, inode)) {
        return NULL;
    }
    dir = fs_read(fs, inode, &len);
    while (dir && off + 8 <= len) {
        uint32_t ino = ldl_le_p(dir + off);
        uint32_t reclen = lduw_le_p(dir + off + 4);
        uint32_t namlen = lduw_le_p(dir + off + 6);

        if (reclen < 8 || off + reclen > len || 8 + namlen > reclen) {
            break;
        }
        if (ino && namlen == strlen(name) &&
            !memcmp(dir + off + 8, name, namlen)) {
            if (!fs_inode(fs, ino, inode) ||
                (lduw_le_p(inode) & 0xf000) != 0x8000) {
                return NULL;
            }
            return fs_read(fs, inode, size);
        }
        off += reclen;
    }
    return NULL;
}

static BlockBackend *sequent_disk(SequentMachineState *sms)
{
    BusState *bus = QLIST_FIRST(&DEVICE(sms->hba)->child_bus);
    SCSIDevice *d = scsi_device_find(SCSI_BUS(bus), 0, 0, 0);

    if (!d || d->type != TYPE_DISK || !d->conf.blk ||
        !blk_is_available(d->conf.blk)) {
        return NULL;
    }
    return d->conf.blk;
}

/*
 * The slice with the root file system. The installer puts the small
 * install root in slice 0 and the real root in a higher one, so it is the
 * highest of 1 to 9 with a file system, else 0. /usr and the others are
 * from 10 up.
 */
static int sequent_find_root(SequentMachineState *sms, BlockBackend *blk,
                             SequentFS *fs)
{
    uint8_t vtoc[512];
    int slice, first = 9, last = 0;

    if (blk_pread(blk, VTOC_SECTOR * 512, sizeof(vtoc), vtoc, 0) < 0 ||
        ldl_le_p(vtoc) != VTOC_MAGIC) {
        return -1;
    }
    if (sms->root_slice >= 0) {
        first = last = sms->root_slice;
    }
    for (slice = first; slice >= last; slice--) {
        const uint8_t *p = vtoc + VTOC_PARTS + slice * 16;

        if (ldl_le_p(p + 4) && fs_open(fs, blk, ldl_le_p(p))) {
            return slice;
        }
    }
    return -1;
}

/*
 * The kernel's idle loop reads its flags again and again, with interrupts
 * on, and never halts the CPU. On this machine only an interrupt changes
 * them. Put a hlt in the copy in memory, so that an idle guest does not
 * use a whole host CPU. The code is in every eisa_unix, also in one that
 * was linked again in the guest.
 */
static void sequent_patch_idle(uint8_t *img, uint32_t size)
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
        0xfa,                           /* cli */
        0x83, 0x7b, 0x3c, 0xff,         /* cmp dword [ebx + 0x3c], -1 */
        0x75, 0x12,                     /* jne 1f */
        0x85, 0x73, 0x08,               /* test [ebx + 0x08], esi */
        0x75, 0x0d,                     /* jne 1f */
        0x80, 0x7b, 0x0d, 0x7f,         /* cmp byte [ebx + 0x0d], 0x7f */
        0x75, 0x07,                     /* jne 1f */
        0xfb,                           /* sti */
        0xf4,                           /* hlt */
        0xe9, 0x74, 0xff, 0xff, 0xff,   /* jmp loop */
        0xfb,                           /* 1: sti */
                                        /* out: */
    };
    uint32_t i;

    QEMU_BUILD_BUG_ON(sizeof(old) != sizeof(new));
    /* No memmem(): Windows does not have it. */
    for (i = 0; i + sizeof(old) <= size; i++) {
        if (img[i] == old[0] && !memcmp(img + i, old, sizeof(old))) {
            memcpy(img + i, new, sizeof(new));
            break;
        }
    }
}

/* The boot program */

static void put32(uint32_t addr, uint32_t val)
{
    address_space_stl_le(&address_space_memory, addr, val,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

static void put8(uint32_t addr, uint8_t val)
{
    address_space_stb(&address_space_memory, addr, val,
                      MEMTXATTRS_UNSPECIFIED, NULL);
}

static void put_bytes(uint32_t addr, const void *buf, uint32_t len)
{
    address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                        buf, len);
}

static bool sequent_load_elf(const uint8_t *img, uint32_t size,
                             uint32_t ram_size, uint32_t *entry)
{
    uint32_t phoff, i;
    uint16_t phentsize, phnum;

    if (size < sizeof(Elf32_Ehdr) || memcmp(img, ELFMAG, SELFMAG) ||
        img[EI_CLASS] != ELFCLASS32 || img[EI_DATA] != ELFDATA2LSB ||
        lduw_le_p(img + offsetof(Elf32_Ehdr, e_machine)) != EM_386) {
        return false;
    }
    *entry = ldl_le_p(img + offsetof(Elf32_Ehdr, e_entry));
    phoff = ldl_le_p(img + offsetof(Elf32_Ehdr, e_phoff));
    phentsize = lduw_le_p(img + offsetof(Elf32_Ehdr, e_phentsize));
    phnum = lduw_le_p(img + offsetof(Elf32_Ehdr, e_phnum));
    if (phentsize < sizeof(Elf32_Phdr) ||
        phoff > size || (uint64_t)phnum * phentsize > size - phoff) {
        return false;
    }
    for (i = 0; i < phnum; i++) {
        const uint8_t *ph = img + phoff + i * phentsize;
        uint32_t off = ldl_le_p(ph + offsetof(Elf32_Phdr, p_offset));
        uint32_t pa = ldl_le_p(ph + offsetof(Elf32_Phdr, p_paddr));
        uint32_t filesz = ldl_le_p(ph + offsetof(Elf32_Phdr, p_filesz));
        uint32_t memsz = ldl_le_p(ph + offsetof(Elf32_Phdr, p_memsz));

        if (ldl_le_p(ph + offsetof(Elf32_Phdr, p_type)) != PT_LOAD) {
            continue;
        }
        if (off > size || filesz > size - off || filesz > memsz ||
            pa > ram_size || memsz > ram_size - pa) {
            return false;
        }
        put_bytes(pa, img + off, filesz);
        address_space_set(&address_space_memory, pa + filesz, 0,
                          memsz - filesz, MEMTXATTRS_UNSPECIFIED);
    }
    return true;
}

static void sequent_config_desc(SequentMachineState *sms, uint32_t ram_size,
                                const char *bootname)
{
    uint32_t clicks = ram_size / MC_CLICK, i;
    uint8_t con = !strcmp(sms->console, "com1") ? 1 :
                  !strcmp(sms->console, "com2") ? 2 : 0;

    address_space_set(&address_space_memory, CD_LOC, 0, CD_SIZE,
                      MEMTXATTRS_UNSPECIFIED);
    put8(CD_LOC + 0x00, 1);             /* c_version */
    /*
     * A spare byte on the Symmetry; here, the console: the index into the
     * kernel's table of putchar routines (kd, asy0, asy1).
     */
    put8(CD_LOC + 0x02, con);
    put8(CD_LOC + 0x04, 5);             /* c_sys.sd_type */
    put8(CD_LOC + 0x15, 32);            /* c_sys_mode.sm_tsize */
    put8(CD_LOC + 0x16, 32);            /* c_sys_mode.sm_bsize */
    put8(CD_LOC + 0x18, 1);             /* c_sys_mode.sm_cache */
    put32(CD_LOC + 0x1c, sms->boot_flag);
    put32(CD_LOC + 0x20, CD_BOOTNAME);
    put8(CD_LOC + 0x24, strlen(bootname) + 1);
    put8(CD_LOC + 0x26, 25);            /* c_clock_rate, MHz */
    put8(CD_LOC + 0x27, 0x15);          /* c_kill, ^U */
    put8(CD_LOC + 0x28, 0x08);          /* c_erase, ^H */
    put8(CD_LOC + 0x29, 0x7f);          /* c_interrupt, DEL */
    put32(CD_LOC + 0x2c, (ram_size - MC_CLICK) / KiB);  /* c_memsize */
    put32(CD_LOC + 0x30, ram_size);     /* c_maxmem */
    put32(CD_LOC + 0x34, CD_BOTTOM);
    put32(CD_LOC + 0x38, clicks);       /* c_mmap_size, in bits */
    put32(CD_LOC + 0x40, CD_MMAP);
    put_bytes(CD_BOOTNAME, bootname, strlen(bootname) + 1);

    /*
     * The second click is adapter memory. With its bit set, the kernel
     * takes the VGA's memory for RAM and panics when the console scrolls.
     */
    for (i = 0; i < DIV_ROUND_UP(clicks, 32); i++) {
        uint32_t n = MIN(clicks - i * 32, 32);

        put32(CD_MMAP + i * 4, MAKE_64BIT_MASK(0, n) & (i ? ~0u : ~2u));
    }
}

/* 80x25 text with a font, as the video BIOS leaves the VGA. */
static void sequent_vga_text(void)
{
    static const uint8_t seq[] = { 0x03, 0x00, 0x03, 0x00, 0x02 };
    static const uint8_t crtc[] = {
        0x5f, 0x4f, 0x50, 0x82, 0x55, 0x81, 0xbf, 0x1f, 0x00, 0x4f,
        0x0d, 0x0e, 0x00, 0x00, 0x00, 0x00, 0x9c, 0x8e, 0x8f, 0x28,
        0x1f, 0x96, 0xb9, 0xa3, 0xff,
    };
    static const uint8_t gfx[] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x0e, 0x0f, 0xff,
    };
    static const uint8_t attr[] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x14, 0x07, 0x38, 0x39,
        0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x0c, 0x00, 0x0f, 0x08,
        0x00,
    };
    int i;

    cpu_outb(0x3c2, 0x67);
    for (i = 0; i < ARRAY_SIZE(seq); i++) {
        cpu_outb(0x3c4, i);
        cpu_outb(0x3c5, seq[i]);
    }
    cpu_outb(0x3d4, 0x11);
    cpu_outb(0x3d5, 0x00);              /* unlock registers 0 to 7 */
    for (i = 0; i < ARRAY_SIZE(crtc); i++) {
        cpu_outb(0x3d4, i);
        cpu_outb(0x3d5, crtc[i]);
    }
    for (i = 0; i < ARRAY_SIZE(gfx); i++) {
        cpu_outb(0x3ce, i);
        cpu_outb(0x3cf, gfx[i]);
    }
    cpu_inb(0x3da);
    for (i = 0; i < ARRAY_SIZE(attr); i++) {
        cpu_outb(0x3c0, i);
        cpu_outb(0x3c0, attr[i]);
    }
    cpu_outb(0x3c0, 0x20);
    cpu_inb(0x3da);                     /* the kernel writes an index next */
    cpu_outb(0x3c6, 0xff);
    cpu_outb(0x3c8, 0);
    for (i = 0; i < 64; i++) {
        /* the EGA's 64 colours: rgbRGB */
        cpu_outb(0x3c9, (i & 4 ? 0x2a : 0) + (i & 32 ? 0x15 : 0));
        cpu_outb(0x3c9, (i & 2 ? 0x2a : 0) + (i & 16 ? 0x15 : 0));
        cpu_outb(0x3c9, (i & 1 ? 0x2a : 0) + (i & 8 ? 0x15 : 0));
    }

    /* the font, in plane 2 */
    cpu_outb(0x3c4, 2);
    cpu_outb(0x3c5, 4);
    cpu_outb(0x3c4, 4);
    cpu_outb(0x3c5, 6);
    cpu_outb(0x3ce, 5);
    cpu_outb(0x3cf, 0);
    cpu_outb(0x3ce, 6);
    cpu_outb(0x3cf, 4);
    for (i = 0; i < 256; i++) {
        put_bytes(0xa0000 + i * 32, &vgafont16[i * FONT_HEIGHT], FONT_HEIGHT);
    }
    cpu_outb(0x3c4, 2);
    cpu_outb(0x3c5, seq[2]);
    cpu_outb(0x3c4, 4);
    cpu_outb(0x3c5, seq[4]);
    cpu_outb(0x3ce, 5);
    cpu_outb(0x3cf, gfx[5]);
    cpu_outb(0x3ce, 6);
    cpu_outb(0x3cf, gfx[6]);
    for (i = 0; i < 80 * 25; i++) {
        put8(0xb8000 + i * 2, ' ');
        put8(0xb8001 + i * 2, 0x07);
    }
}

static void sequent_boot_message(const char *text)
{
    int i;

    for (i = 0; text[i] && i < 80 * 25; i++) {
        put8(0xb8000 + i * 2, text[i]);
    }
}

/* 9600 8N1: the kernel's first messages go out with no setup of the port */
static void sequent_uart(uint16_t port)
{
    cpu_outb(port + 3, 0x83);
    cpu_outb(port + 0, 12);
    cpu_outb(port + 1, 0);
    cpu_outb(port + 3, 0x03);
    cpu_outb(port + 2, 0x07);
    cpu_outb(port + 4, 0x03);
}

/*
 * The 8042: keyboard interrupts on, and scan codes turned into set 1,
 * which is all that the kernel knows. The mouse port is off.
 */
static void sequent_keyboard(void)
{
    cpu_outb(0x64, 0x60);
    cpu_outb(0x60, 0x65);
}

static void sequent_boot(SequentMachineState *sms)
{
    /* flat 32-bit code at 0x08, flat data at 0x10 */
    static const uint8_t gdt[24] = {
        [8] = 0xff, 0xff, 0x00, 0x00, 0x00, 0x9a, 0xcf, 0x00,
        0xff, 0xff, 0x00, 0x00, 0x00, 0x92, 0xcf, 0x00,
    };
    MachineState *ms = MACHINE(sms);
    MC146818RtcState *rtc = MC146818_RTC(X86_MACHINE(sms)->rtc);
    BlockBackend *blk = sequent_disk(sms);
    g_autofree uint8_t *kernel = NULL;
    g_autofree char *bootname = NULL;
    const char *why = NULL, *name = "unix";
    uint32_t size = 0, entry = 0;
    uint8_t gdtr[6];
    SequentFS fs;
    int root = -1;

    mc146818rtc_set_cmos_data(rtc, 0x15, LOW_RAM_SIZE / KiB);
    mc146818rtc_set_cmos_data(rtc, 0x16, LOW_RAM_SIZE / KiB >> 8);
    sequent_uart(0x3f8);
    sequent_uart(0x2f8);
    sequent_keyboard();
    sequent_vga_text();

    if (blk) {
        root = sequent_find_root(sms, blk, &fs);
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
        kernel = fs_load(&fs, name, &size);
        if (!kernel) {
            name = "eisa_unix";
            kernel = fs_load(&fs, name, &size);
        }
        if (!kernel) {
            why = "no /unix in the root file system";
        }
    }
    if (kernel && sms->idle_hlt) {
        sequent_patch_idle(kernel, size);
    }
    if (kernel && !sequent_load_elf(kernel, size, ms->ram_size, &entry)) {
        why = "the kernel is not an i386 ELF file, or too large for the RAM";
    }

    if (why) {
        g_autofree char *msg = g_strdup_printf("Sequent boot: %s", why);

        warn_report("%s", msg);
        sequent_boot_message(msg);
        put32(BOOT_ENTRY, BOOT_ROM_BASE + 0x80);
    } else {
        bootname = sms->boot_string ? g_strdup(sms->boot_string) :
                   g_strdup_printf("ad(0,%d)%s -v", MAX(root, 0), name);
        bootname[MIN(strlen(bootname), BNAMESIZE - 1)] = '\0';
        sequent_config_desc(sms, ms->ram_size, bootname);
        put32(BOOT_ENTRY, entry);
    }
    stw_le_p(gdtr, sizeof(gdt) - 1);
    stl_le_p(gdtr + 2, BOOT_GDT);
    put_bytes(BOOT_GDTR, gdtr, sizeof(gdtr));
    put_bytes(BOOT_GDT, gdt, sizeof(gdt));
}

/* The boot ROM: from the reset vector to the address in BOOT_ENTRY */
static void sequent_boot_rom(MemoryRegion *sysmem)
{
    static const uint8_t pm_entry[] = {
        0xb8, 0x10, 0x00, 0x00, 0x00,   /* mov eax, 0x10 */
        0x8e, 0xd8,                     /* mov ds, ax */
        0x8e, 0xc0,                     /* mov es, ax */
        0x8e, 0xe0,                     /* mov fs, ax */
        0x8e, 0xe8,                     /* mov gs, ax */
        0x8e, 0xd0,                     /* mov ss, ax */
        0xbc, 0x00, 0x00, 0x08, 0x00,   /* mov esp, 0x80000 */
        0xa1, 0x00, 0x06, 0x00, 0x00,   /* mov eax, [BOOT_ENTRY] */
        0xff, 0xe0,                     /* jmp eax */
    };
    static const uint8_t idle[] = {
        0xfa, 0xf4, 0xeb, 0xfc,         /* cli; hlt; jmp back */
    };
    static const uint8_t rm_entry[] = {
        0x31, 0xc0,                     /* xor ax, ax */
        0x8e, 0xd8,                     /* mov ds, ax */
        0xfa, 0xfc,                     /* cli; cld */
        0x66, 0x0f, 0x01, 0x16, 0x00, 0x07, /* o32 lgdt [BOOT_GDTR] */
        0x0f, 0x20, 0xc0,               /* mov eax, cr0 */
        0x0c, 0x01,                     /* or al, 1 */
        0x0f, 0x22, 0xc0,               /* mov cr0, eax */
        0x66, 0xea, 0x00, 0x00, 0x0f, 0x00, 0x08, 0x00, /* jmp 8:0xf0000 */
    };
    static const uint8_t vector[] = {
        0xea, 0x00, 0x01, 0x00, 0xf0,   /* jmp f000:0100 */
    };
    MemoryRegion *rom = g_new(MemoryRegion, 1);
    MemoryRegion *low = g_new(MemoryRegion, 1);
    uint8_t *p;

    memory_region_init_ram(rom, NULL, "sequent.bootrom", BOOT_ROM_SIZE,
                           &error_fatal);
    p = memory_region_get_ram_ptr(rom);
    memset(p, 0xff, BOOT_ROM_SIZE);
    memcpy(p + 0x0000, pm_entry, sizeof(pm_entry));
    memcpy(p + 0x0080, idle, sizeof(idle));
    memcpy(p + 0x0100, rm_entry, sizeof(rm_entry));
    memcpy(p + 0xfff0, vector, sizeof(vector));
    memory_region_set_readonly(rom, true);
    memory_region_add_subregion(sysmem, BOOT_ROM_TOP, rom);
    memory_region_init_alias(low, NULL, "sequent.bootrom-low", rom, 0,
                             BOOT_ROM_SIZE);
    memory_region_add_subregion(sysmem, BOOT_ROM_BASE, low);
}

static void sequent_reset(MachineState *ms, ResetType type)
{
    ObjectClass *parent = object_class_get_parent(object_get_class(OBJECT(ms)));

    MACHINE_CLASS(parent)->reset(ms, type);
    if (type != RESET_TYPE_SNAPSHOT_LOAD) {
        sequent_boot(SEQUENT_MACHINE(ms));
    }
}

/*
 * The kernel reads a two-digit year and takes 00 to 69 for a bad clock.
 * Go back 28 years, or 56, to a year of the 1900s with the same weekdays
 * and leap years: 2026 is 1998.
 */
static int sequent_base_year(void)
{
    struct tm tm;
    int back = 0;

    qemu_get_timedate(&tm, 0);
    while (tm.tm_year + 1900 - back >= 2000) {
        back += 28;
    }
    return 1900 + back;
}

static void sequent_init(MachineState *machine)
{
    SequentMachineState *sms = SEQUENT_MACHINE(machine);
    PCMachineState *pcms = PC_MACHINE(machine);
    PCMachineClass *pcmc = PC_MACHINE_GET_CLASS(pcms);
    X86MachineState *x86ms = X86_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    static const uint16_t nic_io[] = { 0x2a0, 0x2c0 };
    static const uint8_t nic_irq[] = { 10, 15 };
    MemoryRegion *low = g_new(MemoryRegion, 1);
    MemoryRegion *high = g_new(MemoryRegion, 1);
    MemoryRegion *slic_old = g_new(MemoryRegion, 1);
    SysBusDevice *slic;
    GSIState *gsi_state;
    ISABus *isa_bus;
    NICInfo *nd;
    unsigned i;

    if (machine->ram_size < 8 * MiB || machine->ram_size > 1 * GiB ||
        machine->ram_size % MC_CLICK) {
        error_report("sequent-els: the memory must be 8 MB to 1 GB");
        exit(1);
    }
    x86ms->above_4g_mem_size = 0;
    x86ms->below_4g_mem_size = machine->ram_size;

    x86_cpus_init(x86ms, pcmc->default_cpu_version);

    memory_region_init_alias(low, NULL, "ram-low", machine->ram, 0,
                             LOW_RAM_SIZE);
    memory_region_add_subregion(sysmem, 0, low);
    memory_region_init_alias(high, NULL, "ram-high", machine->ram,
                             HIGH_RAM_BASE, machine->ram_size - HIGH_RAM_BASE);
    memory_region_add_subregion(sysmem, HIGH_RAM_BASE, high);
    sequent_boot_rom(sysmem);

    /* for the option ROMs of the cards; nothing in the guest reads them */
    x86ms->fw_cfg = fw_cfg_arch_create(machine, x86ms->boot_cpus,
                                       x86ms->apic_id_limit);
    rom_set_fw(x86ms->fw_cfg);

    slic = SYS_BUS_DEVICE(qdev_new(TYPE_SEQUENT_SLIC));
    sysbus_realize_and_unref(slic, &error_fatal);
    sysbus_mmio_map(slic, 0, SLIC_BASE);
    memory_region_init_alias(slic_old, NULL, "sequent-slic-old",
                             sysbus_mmio_get_region(slic, 0), 0,
                             SEQUENT_SLIC_SIZE);
    memory_region_add_subregion(sysmem, SLIC_BASE_OLD, slic_old);

    gsi_state = pc_gsi_create(&x86ms->gsi, false);
    isa_bus = isa_bus_new(NULL, sysmem, get_system_io(), &error_abort);
    isa_bus_register_input_irqs(isa_bus, x86ms->gsi);

    x86ms->rtc = isa_new(TYPE_MC146818_RTC);
    qdev_prop_set_int32(DEVICE(x86ms->rtc), "base_year", sequent_base_year());
    isa_realize_and_unref(x86ms->rtc, isa_bus, &error_fatal);
    isa_connect_gpio_out(x86ms->rtc, 0,
                         object_property_get_uint(OBJECT(x86ms->rtc), "irq",
                                                  &error_fatal));

    i8257_dma_init(OBJECT(machine), isa_bus, 0);
    pcms->hpet_enabled = false;
    pc_i8259_create(isa_bus, gsi_state->i8259_irq);
    if (tcg_enabled()) {
        x86_register_ferr_irq(x86ms->gsi[13]);
    }

    pc_vga_init(isa_bus, NULL);
    pcms->vmport = ON_OFF_AUTO_OFF;
    pc_basic_device_init(pcms, isa_bus, x86ms->gsi, x86ms->rtc,
                         !MACHINE_CLASS(pcmc)->no_floppy, 0x4);

    sms->hba = isa_create_simple(isa_bus, "aha154x");
    scsi_bus_legacy_handle_cmdline(
        SCSI_BUS(QLIST_FIRST(&DEVICE(sms->hba)->child_bus)));

    for (i = 0; i < ARRAY_SIZE(nic_io); i++) {
        ISADevice *nic;

        nd = qemu_find_nic_info("wd8003", true, NULL);
        if (!nd) {
            break;
        }
        nic = isa_new("wd8003");
        qdev_prop_set_string(DEVICE(nic), "model", "8013ebt");
        qdev_prop_set_uint32(DEVICE(nic), "iobase", nic_io[i]);
        qdev_prop_set_uint32(DEVICE(nic), "irq", nic_irq[i]);
        qdev_set_nic_properties(DEVICE(nic), nd);
        isa_realize_and_unref(nic, isa_bus, &error_fatal);
    }
}

static char *sequent_get_boot(Object *obj, Error **errp)
{
    return g_strdup(SEQUENT_MACHINE(obj)->boot_string);
}

static void sequent_set_boot(Object *obj, const char *value, Error **errp)
{
    SequentMachineState *sms = SEQUENT_MACHINE(obj);

    g_free(sms->boot_string);
    sms->boot_string = g_strdup(value);
}

static char *sequent_get_console(Object *obj, Error **errp)
{
    return g_strdup(SEQUENT_MACHINE(obj)->console);
}

static void sequent_set_console(Object *obj, const char *value, Error **errp)
{
    SequentMachineState *sms = SEQUENT_MACHINE(obj);

    if (strcmp(value, "vga") && strcmp(value, "com1") &&
        strcmp(value, "com2")) {
        error_setg(errp, "console must be vga, com1 or com2");
        return;
    }
    g_free(sms->console);
    sms->console = g_strdup(value);
}

static bool sequent_get_idle_hlt(Object *obj, Error **errp)
{
    return SEQUENT_MACHINE(obj)->idle_hlt;
}

static void sequent_set_idle_hlt(Object *obj, bool value, Error **errp)
{
    SEQUENT_MACHINE(obj)->idle_hlt = value;
}

static void sequent_get_slice(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    visit_type_int32(v, name, &SEQUENT_MACHINE(obj)->root_slice, errp);
}

static void sequent_set_slice(Object *obj, Visitor *v, const char *name,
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
    SEQUENT_MACHINE(obj)->root_slice = val;
}

static void sequent_instance_init(Object *obj)
{
    SequentMachineState *sms = SEQUENT_MACHINE(obj);

    sms->root_slice = -1;
    sms->idle_hlt = true;
    sms->console = g_strdup("vga");
    object_property_add_uint32_ptr(obj, "boot-flag", &sms->boot_flag,
                                   OBJ_PROP_FLAG_READWRITE);
    object_property_set_description(obj, "boot-flag",
        "The kernel's boot flags: 1 asks for names, 2 is single user");
}

static void sequent_instance_finalize(Object *obj)
{
    SequentMachineState *sms = SEQUENT_MACHINE(obj);

    g_free(sms->boot_string);
    g_free(sms->console);
}

static void sequent_class_init(ObjectClass *oc, const void *data)
{
    static const char * const valid_cpu_types[] = {
        X86_CPU_TYPE_NAME("486"),
        X86_CPU_TYPE_NAME("pentium"),
        NULL
    };
    MachineClass *mc = MACHINE_CLASS(oc);
    PCMachineClass *pcmc = PC_MACHINE_CLASS(oc);

    mc->desc = "Sequent EISA machine (DYNIX/ptx)";
    mc->init = sequent_init;
    mc->reset = sequent_reset;
    mc->max_cpus = 1;
    mc->default_cpu_type = X86_CPU_TYPE_NAME("486");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_ram_size = 64 * MiB;
    mc->default_nic = "wd8003";
    mc->default_display = "std";
    mc->block_default_type = IF_SCSI;
    mc->option_rom_has_mr = true;
    mc->rom_file_has_mr = false;
    mc->no_floppy = !module_object_class_by_name(TYPE_ISA_FDC);
    mc->no_parallel = !module_object_class_by_name(TYPE_ISA_PARALLEL);
    pcmc->pci_enabled = false;
    pcmc->has_acpi_build = false;
    pcmc->smbios_defaults = false;
    pcmc->gigabyte_align = false;
    pcmc->smbios_legacy_mode = true;
    pcmc->has_reserved_memory = false;

    object_class_property_add_str(oc, "boot-string", sequent_get_boot,
                                  sequent_set_boot);
    object_class_property_set_description(oc, "boot-string",
        "What the kernel gets as its boot string (default: ad(0,ROOT)unix -v)");
    object_class_property_add_str(oc, "console", sequent_get_console,
                                  sequent_set_console);
    object_class_property_set_description(oc, "console",
        "The kernel's console: vga (default), com1 or com2");
    object_class_property_add_bool(oc, "idle-hlt", sequent_get_idle_hlt,
                                   sequent_set_idle_hlt);
    object_class_property_set_description(oc, "idle-hlt",
        "Halt the CPU in the kernel's idle loop (default: on)");
    object_class_property_add(oc, "root-slice", "int32",
                              &int32_type_info, sequent_get_slice,
                              sequent_set_slice, NULL, NULL);
    object_class_property_set_description(oc, "root-slice",
        "The disk slice to boot from (default: -1, look for it)");
}

static const TypeInfo sequent_types[] = {
    {
        .name = TYPE_SEQUENT_MACHINE,
        .parent = TYPE_PC_MACHINE,
        .instance_size = sizeof(SequentMachineState),
        .instance_init = sequent_instance_init,
        .instance_finalize = sequent_instance_finalize,
        .class_init = sequent_class_init,
    },
};

DEFINE_TYPES(sequent_types)
