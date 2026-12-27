/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * What the firmware and /boot of a Sequent do: find the kernel in the root
 * file system of a DYNIX/ptx disk and load it
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/units.h"
#include "elf.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "sequent_boot.h"

/* Disk labels */
#define VTOC_SECTOR     16
#define VTOC_MAGIC      0x00061160
#define VTOC_PARTS      96
#define UFS_MAGIC       0x00011954
#define UFS_SB_OFFSET   8192
#define UFS_ROOT_INO    2
#define UFS_NDADDR      12
#define UFS_INODE_SIZE  128

#define KERNEL_MAX      (32 * MiB)

/* The UNIX file system on the disk */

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
uint8_t *sequent_fs_load(SequentFS *fs, const char *name, uint32_t *size)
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

/*
 * The slice with the root file system. The installer puts the small
 * install root in slice 0 and the real root in a higher one, so it is the
 * highest of 1 to 9 with a file system, else 0. /usr and the others are
 * from 10 up.
 */
int sequent_find_root(BlockBackend *blk, int root_slice, SequentFS *fs)
{
    uint8_t vtoc[512];
    int slice, first = 9, last = 0;

    if (blk_pread(blk, VTOC_SECTOR * 512, sizeof(vtoc), vtoc, 0) < 0 ||
        ldl_le_p(vtoc) != VTOC_MAGIC) {
        return -1;
    }
    if (root_slice >= 0) {
        first = last = root_slice;
    }
    for (slice = first; slice >= last; slice--) {
        const uint8_t *p = vtoc + VTOC_PARTS + slice * 16;

        if (ldl_le_p(p + 4) && fs_open(fs, blk, ldl_le_p(p))) {
            return slice;
        }
    }
    return -1;
}

void sequent_put32(uint32_t addr, uint32_t val)
{
    address_space_stl_le(&address_space_memory, addr, val,
                         MEMTXATTRS_UNSPECIFIED, NULL);
}

void sequent_put8(uint32_t addr, uint8_t val)
{
    address_space_stb(&address_space_memory, addr, val,
                      MEMTXATTRS_UNSPECIFIED, NULL);
}

void sequent_put_bytes(uint32_t addr, const void *buf, uint32_t len)
{
    address_space_write(&address_space_memory, addr, MEMTXATTRS_UNSPECIFIED,
                        buf, len);
}

bool sequent_load_elf(const uint8_t *img, uint32_t size, uint32_t ram_size,
                      uint32_t *entry)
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
        sequent_put_bytes(pa, img + off, filesz);
        address_space_set(&address_space_memory, pa + filesz, 0,
                          memsz - filesz, MEMTXATTRS_UNSPECIFIED);
    }
    return true;
}
