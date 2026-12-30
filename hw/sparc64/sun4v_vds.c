/*
 * Virtual disk server of the "sun4v-ldom" machine
 *
 * Serves a sun4v-vdisk to the Solaris vdc driver over an LDC channel, as the
 * Solaris vds driver does for a disk image exported as a full disk: VIO
 * version 1.1, descriptor ring mode, operations on whole messages.  The wire
 * formats and the order of the handshake follow the vds/vdc protocol (VER ->
 * ATTR -> DRING_REG -> RDX -> DRING_DATA); every control message is answered
 * with the same message turned into an ACK (or NACK).
 *
 * Disk labels.  A hard disk image carries its label itself, like the
 * images vds exports: an SMI label (VTOC) in block 0 with backups in the last
 * alternate cylinder, or an EFI label.  The slices of the label translate the
 * block numbers of slice relative I/O; GET/SET_VTOC, GET/SET_DISKGEOM and
 * GET/SET_EFI read and write the label.  An image without a label shows the
 * default geometry and a VTOC that has only the "backup" slice 2.  A CD or
 * DVD is read-only, addressed in its own block size, and always shows a
 * single-slice VTOC.
 *
 * Device id.  A hard disk image has a stable device id like the images vds
 * exports: a "fabricated" devid (host id, time, generation number) kept in
 * the image in the block Solaris itself uses for it (VTOC: track next to the
 * last cylinder; EFI: first block of the reserved slice).  It is read when
 * the server is created, made up when the image has none (and stored as soon
 * as the image has a label that gives it a place), and rewritten after every
 * label change, as the place moves with the geometry.  A read-only image
 * cannot hold one, so a CD or DVD answers GET_DEVID with ENOENT.
 *
 * Disk I/O is asynchronous.  The ring elements of the DRING_DATA messages
 * become jobs (from a bottom half, so that the guest's ldc_tx_set_qtail returns
 * at once); block reads and writes run in the block layer, several at a time,
 * and finish in any order, but the elements are marked Done and the messages
 * acknowledged in arrival order, which is what the vdc driver requires of the
 * sequence numbers.  Label, geometry and device id operations run when the I/O
 * before them is over (see "requests in flight").
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/main-loop.h"
#include "hw/sparc/sun4v_vds.h"

/* errno values of the guest (Solaris) */
#define VDS_ENOENT      2
#define VDS_EIO         5
#define VDS_ENOSPC      28
#define VDS_EINVAL      22
#define VDS_EROFS       30
#define VDS_ENOTSUP     48

/* VIO message tag and the values this server uses */
#define VIO_TYPE_CTRL       0x1
#define VIO_TYPE_DATA       0x2
#define VIO_SUBTYPE_INFO    0x1
#define VIO_SUBTYPE_ACK     0x2
#define VIO_SUBTYPE_NACK    0x4
#define VIO_VER_INFO        0x0001
#define VIO_ATTR_INFO       0x0002
#define VIO_DRING_REG       0x0003
#define VIO_DRING_UNREG     0x0004
#define VIO_RDX             0x0005
#define VIO_DRING_DATA      0x0042
#define VDEV_DISK           0x3
#define VDEV_DISK_SERVER    0x4
#define VIO_DESC_MODE       0x2
#define VIO_DRING_MODE_V1_0 0x3
#define VIO_DESC_FREE       0x1
#define VIO_DESC_READY      0x2
#define VIO_DESC_ACCEPTED   0x3
#define VIO_DESC_DONE       0x4

#define VIO_MSG_LEN         56      /* every fixed size message */
#define VDS_VER_MAJOR       1
#define VDS_VER_MINOR       1
#define VDS_DRING_IDENT     1       /* "There can be only one" */

/* media of ATTR */
#define VD_MEDIA_FIXED      1
#define VD_MEDIA_CD         2
#define VD_MEDIA_DVD        3
#define VD_DISK_TYPE_DISK   2
#define VD_SLICE_NONE       0xff

/* operations */
#define VD_OP_BREAD         0x01
#define VD_OP_BWRITE        0x02
#define VD_OP_FLUSH         0x03
#define VD_OP_GET_WCE       0x04
#define VD_OP_SET_WCE       0x05
#define VD_OP_GET_VTOC      0x06
#define VD_OP_SET_VTOC      0x07
#define VD_OP_GET_DISKGEOM  0x08
#define VD_OP_SET_DISKGEOM  0x09
#define VD_OP_GET_DEVID     0x0b
#define VD_OP_GET_EFI       0x0c
#define VD_OP_SET_EFI       0x0d
#define VD_OP_GET_CAPACITY  0x11

#define VD_OP_MASK_READ \
    ((1u << VD_OP_BREAD) | (1u << VD_OP_GET_WCE) | (1u << VD_OP_GET_VTOC) | \
     (1u << VD_OP_GET_DISKGEOM) | (1u << VD_OP_GET_DEVID) | \
     (1u << VD_OP_GET_EFI))
#define VD_OP_MASK_WRITE \
    ((1u << VD_OP_BWRITE) | (1u << VD_OP_FLUSH) | (1u << VD_OP_SET_WCE) | \
     (1u << VD_OP_SET_VTOC) | (1u << VD_OP_SET_DISKGEOM) | \
     (1u << VD_OP_SET_EFI))

/* sizes of the data of the ioctl-like operations (rounded to 8 bytes) */
#define VD_GEOM_LEN         22
#define VD_GEOM_BUF         24
#define VD_VTOC_BUF         336
#define VD_CAPACITY_BUF     16
#define VD_EFI_HDR          16

/* descriptor ring entry: header at 0, payload at 8 */
#define DE_STATE            0
#define DE_REQ_ID           8
#define DE_OP               0x10
#define DE_SLICE            0x11
#define DE_STATUS           0x14
#define DE_ADDR             0x18
#define DE_NBYTES           0x20
#define DE_NCOOKIES         0x28
#define DE_COOKIES          0x30
#define DE_MIN_SIZE         (DE_COOKIES + 16)

#define VDS_MAX_XFER        (1u << 20)      /* bytes of one block request */
#define VDS_ATTR_MAX_XFER   0x100           /* blocks offered in ATTR */
#define VDS_MAX_RING        (1u << 16)
#define VDS_MAX_DSIZE       (1u << 14)

/* SMI label (SPARC layout, 512 bytes, big endian) */
#define DKL_SIZE            512
#define DKL_MAGIC           0xDABE
#define VTOC_SANE           0x600DDEEE
#define V_NUMPAR            8
#define V_BACKUP            0x05
#define VD_ENTIRE_DISK_SLICE 2
#define VD_DSKIMG_NUM_BACKUP 5
#define DEV_BSIZE           512
#define DKL_ASCII           0
#define VD_MAXPART          9           /* NDKMAP + 1: EFI slice 8 is "reserved" */
#define DK_DEVID_SIZE       505         /* room for the devid in its block */
#define DK_DEVID_REV_MSB    0
#define DK_DEVID_REV_LSB    1
#define DEVID_MAGIC_MSB     0x69
#define DEVID_MAGIC_LSB     0x64
#define DEVID_REV_MSB       0x00
#define DEVID_REV_LSB       0x01
#define DEVID_FAB           3
#define DEVID_MAXTYPE       8
#define DEVID_HDR           12          /* impl_devid_t up to did_id */
#define DEVID_FAB_ID_LEN    14          /* host id, struct timeval32, generation */
#define DKL_VERSION         128
#define DKL_VOLUME          132
#define DKL_NPARTS          140
#define DKL_PART            142
#define DKL_BOOTINFO        176
#define DKL_SANITY          188
#define DKL_TIMESTAMP       232
#define DKL_WRITE_REINSTR   264
#define DKL_READ_REINSTR    266
#define DKL_RPM             420
#define DKL_PCYL            422
#define DKL_APC             424
#define DKL_INTRLV          430
#define DKL_NCYL            432
#define DKL_ACYL            434
#define DKL_NHEAD           436
#define DKL_NSECT           438
#define DKL_MAP             444
#define DKL_MAGIC_OFF       508
#define DKL_CKSUM_OFF       510

typedef enum VdsState {
    VDS_INIT,           /* expect VER */
    VDS_VER,            /* expect ATTR */
    VDS_ATTR,           /* expect DRING_REG */
    VDS_DRING,          /* expect RDX (or another DRING_REG) */
    VDS_DATA,           /* expect DRING_DATA */
} VdsState;

typedef enum VdsLabelKind {
    VDS_LABEL_UNK,
    VDS_LABEL_VTOC,
    VDS_LABEL_EFI,
} VdsLabelKind;

typedef struct VdsLabel {
    VdsLabelKind kind;
    uint16_t ncyl, acyl, nhead, nsect, intrlv, apc, rpm, pcyl;
    uint16_t write_reinstruct, read_reinstruct;
    struct {
        uint16_t tag, flag;
        uint64_t start, nblocks;
    } part[V_NUMPAR];
    uint8_t volume[8];
    uint8_t ascii[128];
    uint32_t bootinfo[3];
    uint32_t timestamp[V_NUMPAR];
    struct {
        uint64_t start, nblocks;
    } slice[V_NUMPAR];
    bool efi_resv;              /* EFI: a "reserved" slice exists ... */
    uint64_t efi_resv_start;    /* ... starting at this block */
} VdsLabel;

typedef struct VdsJob VdsJob;

struct Sun4vVds {
    Sun4vHv *hv;
    Sun4vVdisk *disk;
    Sun4vLdcEndpoint *ep;
    QEMUBH *bh;
    GQueue *work;               /* DRING_DATA messages waiting for the bottom half */
    GQueue *jobs;               /* the ring elements taken, in arrival order */
    unsigned inflight;          /* of them, the transfers in the block layer */
    VdsJob *running;            /* the one vds_pump() is at */

    uint32_t bs;                /* block size of the vdisk */
    bool cdrom;
    bool readonly;

    VdsState state;
    bool sid_set;
    uint32_t sid;
    uint16_t ver_major, ver_minor;
    bool seq_valid;
    uint64_t seq_num;
    bool dring_valid;
    uint64_t dring_cookie;      /* LDC cookie address of the ring */
    uint64_t dring_cookie_size;
    uint32_t dring_len, dring_dsize;

    uint32_t hostid;            /* for fabricated device ids */
    uint8_t devid[DK_DEVID_SIZE];   /* the device id (impl_devid_t) ... */
    unsigned int devid_len;     /* ... of this many bytes, 0: none */

    VdsLabel label;
    bool geom_valid;            /* label.n* is the driver's idea of the geometry */
};

#define VDS_TRACE(v, fmt, ...) \
    do { \
        if ((v)->hv->ldc_debug) { \
            fprintf(stderr, "vds[0x%x]: " fmt "\n", (v)->ep->id, \
                    ## __VA_ARGS__); \
        } \
    } while (0)

/* ---- backing store ------------------------------------------------------ */

static uint64_t vds_bytes(Sun4vVds *v)
{
    return sun4v_vdisk_nblocks(v->disk) * (uint64_t)v->bs;
}

/*
 * The block size the CLIENT works with.  A VIO v1.1 client (U11 vdc) uses the
 * vdisk's block size: block addresses are in its units (vdc_strategy shifts
 * b_blkno).  A v1.0 client (the Solaris 10 11/06 vdc, Generic_118833-33) comes
 * from the time the server only exported 512-byte disks: it passes b_blkno
 * unscaled, so the vdisk is a 512-byte one for it (the ATTR block size, the
 * capacity and the addresses), whatever the medium's real block is.
 */
static uint32_t vds_wire_bs(Sun4vVds *v)
{
    return v->ver_minor < 1 ? DEV_BSIZE : v->bs;
}

static int vds_img_read(Sun4vVds *v, uint64_t off, void *buf, size_t len)
{
    return sun4v_vdisk_read(v->disk, off, buf, len);
}

static int vds_img_write(Sun4vVds *v, uint64_t off, const void *buf, size_t len)
{
    return sun4v_vdisk_write(v->disk, off, buf, len);
}

/* ---- labels ------------------------------------------------------------- */

static uint16_t vds_dkl_cksum(const uint8_t *label)
{
    uint16_t sum = 0;
    int i;

    for (i = 0; i < DKL_SIZE / 2 - 1; i++) {
        sum ^= lduw_be_p(label + 2 * i);
    }
    return sum;
}

/* the label of an image that has none (the geometry vds invents for it) */
static void vds_default_label(Sun4vVds *v, VdsLabel *l)
{
    uint64_t size = vds_bytes(v);
    const char *unit;
    uint64_t shown;
    uint32_t nhead, nsect, pcyl;

    memset(l, 0, sizeof(*l));
    if (size >= 8ULL << 30) {
        nhead = 96;
        nsect = 768;
    } else if (size >= 2ULL << 20) {
        nhead = 1;
        nsect = 600;
    } else {
        nhead = 1;
        nsect = 200;
    }
    pcyl = size / (nsect * nhead * DEV_BSIZE);
    if (pcyl == 0) {
        pcyl = 1;
    }
    l->nhead = nhead;
    l->nsect = nsect;
    l->pcyl = pcyl;
    l->acyl = pcyl > 2 ? 2 : 0;
    l->ncyl = pcyl - l->acyl;
    l->rpm = 7200;

    if (size < (1ULL << 20)) {
        shown = size >> 10;
        unit = "K";
    } else if (size < (1ULL << 30)) {
        shown = size >> 20;
        unit = "M";
    } else if (size < (1ULL << 40)) {
        shown = size >> 30;
        unit = "G";
    } else {
        shown = size >> 40;
        unit = "T";
    }
    snprintf((char *)l->ascii, sizeof(l->ascii),
             "SUN-DiskImage-%" PRIu64 "%sB cyl %d alt %d hd %d sec %d",
             shown, unit, l->ncyl, l->acyl, l->nhead, l->nsect);
    l->part[VD_ENTIRE_DISK_SLICE].tag = V_BACKUP;
    l->part[VD_ENTIRE_DISK_SLICE].start = 0;
    l->part[VD_ENTIRE_DISK_SLICE].nblocks =
        (uint64_t)l->ncyl * l->nhead * l->nsect;
}

static void vds_slices_from_parts(VdsLabel *l)
{
    int i;

    memset(l->slice, 0, sizeof(l->slice));
    for (i = 0; i < V_NUMPAR; i++) {
        l->slice[i].start = l->part[i].start;
        l->slice[i].nblocks = l->part[i].nblocks;
    }
}

/* parse a valid SMI label (the caller checked magic and checksum) */
static void vds_parse_dkl(VdsLabel *l, const uint8_t *b)
{
    int i;
    uint32_t cyl_size;

    memset(l, 0, sizeof(*l));
    l->kind = VDS_LABEL_VTOC;
    l->ncyl = lduw_be_p(b + DKL_NCYL);
    l->acyl = lduw_be_p(b + DKL_ACYL);
    l->nhead = lduw_be_p(b + DKL_NHEAD);
    l->nsect = lduw_be_p(b + DKL_NSECT);
    l->intrlv = lduw_be_p(b + DKL_INTRLV);
    l->apc = lduw_be_p(b + DKL_APC);
    l->rpm = lduw_be_p(b + DKL_RPM);
    l->pcyl = lduw_be_p(b + DKL_PCYL);
    l->write_reinstruct = lduw_be_p(b + DKL_WRITE_REINSTR);
    l->read_reinstruct = lduw_be_p(b + DKL_READ_REINSTR);
    memcpy(l->volume, b + DKL_VOLUME, sizeof(l->volume));
    memcpy(l->ascii, b + DKL_ASCII, sizeof(l->ascii));
    cyl_size = (uint32_t)l->nhead * l->nsect;
    for (i = 0; i < V_NUMPAR; i++) {
        l->part[i].tag = lduw_be_p(b + DKL_PART + 4 * i);
        l->part[i].flag = lduw_be_p(b + DKL_PART + 4 * i + 2);
        l->part[i].start = (uint64_t)(uint32_t)ldl_be_p(b + DKL_MAP + 8 * i) *
                           cyl_size;
        l->part[i].nblocks = (uint32_t)ldl_be_p(b + DKL_MAP + 8 * i + 4);
        l->timestamp[i] = ldl_be_p(b + DKL_TIMESTAMP + 4 * i);
    }
    for (i = 0; i < 3; i++) {
        l->bootinfo[i] = ldl_be_p(b + DKL_BOOTINFO + 4 * i);
    }
    vds_slices_from_parts(l);
}

/* an SMI label from a geometry and a VTOC (vd_vtocgeom_to_label) */
static void vds_build_dkl(const VdsLabel *l, uint8_t *b)
{
    int i;
    uint32_t cyl_size = (uint32_t)l->nhead * l->nsect;

    memset(b, 0, DKL_SIZE);
    memcpy(b + DKL_ASCII, l->ascii, sizeof(l->ascii));
    stl_be_p(b + DKL_VERSION, 1);
    memcpy(b + DKL_VOLUME, l->volume, sizeof(l->volume));
    stw_be_p(b + DKL_NPARTS, V_NUMPAR);
    for (i = 0; i < V_NUMPAR; i++) {
        stw_be_p(b + DKL_PART + 4 * i, l->part[i].tag);
        stw_be_p(b + DKL_PART + 4 * i + 2, l->part[i].flag);
        stl_be_p(b + DKL_MAP + 8 * i, cyl_size ? l->part[i].start / cyl_size : 0);
        stl_be_p(b + DKL_MAP + 8 * i + 4, l->part[i].nblocks);
        stl_be_p(b + DKL_TIMESTAMP + 4 * i, l->timestamp[i]);
    }
    for (i = 0; i < 3; i++) {
        stl_be_p(b + DKL_BOOTINFO + 4 * i, l->bootinfo[i]);
    }
    stl_be_p(b + DKL_SANITY, VTOC_SANE);
    stw_be_p(b + DKL_WRITE_REINSTR, l->write_reinstruct);
    stw_be_p(b + DKL_READ_REINSTR, l->read_reinstruct);
    stw_be_p(b + DKL_RPM, l->rpm);
    stw_be_p(b + DKL_PCYL, l->pcyl);
    stw_be_p(b + DKL_APC, l->apc);
    stw_be_p(b + DKL_INTRLV, l->intrlv);
    stw_be_p(b + DKL_NCYL, l->ncyl);
    stw_be_p(b + DKL_ACYL, l->acyl);
    stw_be_p(b + DKL_NHEAD, l->nhead);
    stw_be_p(b + DKL_NSECT, l->nsect);
    stw_be_p(b + DKL_MAGIC_OFF, DKL_MAGIC);
    stw_be_p(b + DKL_CKSUM_OFF, vds_dkl_cksum(b));
}

static const uint8_t efi_reserved_guid[16] = {
    0x3b, 0x5a, 0x94, 0x6a, 0xd2, 0x1d, 0xb2, 0x11,
    0x99, 0xa6, 0x08, 0x00, 0x20, 0x73, 0x66, 0x31
};

/* is there an EFI label?  Fills the slices from the partition table */
static bool vds_read_efi(Sun4vVds *v, VdsLabel *l)
{
    uint8_t hdr[DEV_BSIZE];
    uint32_t nparts, esize, i;
    uint64_t lba;
    g_autofree uint8_t *ents = NULL;

    if (v->bs != DEV_BSIZE || vds_img_read(v, DEV_BSIZE, hdr, sizeof(hdr))) {
        return false;
    }
    if (memcmp(hdr, "EFI PART", 8) != 0) {
        return false;
    }
    nparts = ldl_le_p(hdr + 80);
    esize = ldl_le_p(hdr + 84);
    lba = ldq_le_p(hdr + 72);
    if (esize < 56 || esize > 4096 || nparts == 0 || nparts > 256 ||
        lba * DEV_BSIZE + (uint64_t)nparts * esize > vds_bytes(v)) {
        return false;
    }
    ents = g_malloc(nparts * esize);
    if (vds_img_read(v, lba * DEV_BSIZE, ents, nparts * esize)) {
        return false;
    }
    memset(l, 0, sizeof(*l));
    l->kind = VDS_LABEL_EFI;
    for (i = 0; i < nparts && i < VD_MAXPART; i++) {
        uint64_t start = ldq_le_p(ents + i * esize + 32);
        uint64_t end = ldq_le_p(ents + i * esize + 40);

        if (start == 0 && end == 0) {
            continue;
        }
        if (i < V_NUMPAR) {
            l->slice[i].start = start;
            l->slice[i].nblocks = end - start + 1;
        }
        /* the last entry of type EFI_RESERVED (6a945a3b-1dd2-11b2-99a6-
         * 080020736631, stored with its first three fields little endian) */
        if (memcmp(ents + i * esize, efi_reserved_guid, 16) == 0) {
            l->efi_resv = true;
            l->efi_resv_start = start;
        }
    }
    l->slice[7].start = 0;              /* EFI has no slice 7: the whole disk */
    l->slice[7].nblocks = sun4v_vdisk_nblocks(v->disk);
    return true;
}

/*
 * Read the label the way vd_dskimg_validate_geometry does.  Returns 0, or
 * VDS_EINVAL when there is no label (a default one is provided), or
 * VDS_ENOTSUP for an EFI label (no geometry or VTOC).
 */
static int vds_validate(Sun4vVds *v)
{
    uint8_t b[DKL_SIZE];
    VdsLabel *l = &v->label;

    if (vds_img_read(v, 0, b, sizeof(b))) {
        return VDS_EIO;
    }
    if (lduw_be_p(b + DKL_MAGIC_OFF) == DKL_MAGIC &&
        lduw_be_p(b + DKL_CKSUM_OFF) == vds_dkl_cksum(b) &&
        (uint32_t)ldl_be_p(b + DKL_SANITY) == VTOC_SANE &&
        lduw_be_p(b + DKL_NPARTS) == V_NUMPAR) {
        /* a Solaris boot DVD carries its own label: all slices, ":f" is
         * the one the miniroot mounts */
        vds_parse_dkl(l, b);
        return 0;
    }
    if (v->cdrom) {
        /* no label: the single-slice VTOC the sd driver shows for a CD */
        vds_default_label(v, l);
        l->kind = VDS_LABEL_VTOC;
        l->part[0].tag = 0;
        l->part[0].start = 0;
        l->part[0].nblocks = vds_bytes(v) / DEV_BSIZE;
        l->part[VD_ENTIRE_DISK_SLICE].nblocks = l->part[0].nblocks;
        vds_slices_from_parts(l);
        return 0;
    }
    if (vds_read_efi(v, l)) {
        return VDS_ENOTSUP;
    }
    vds_default_label(v, l);
    l->kind = VDS_LABEL_UNK;
    vds_slices_from_parts(l);
    memset(l->slice, 0, sizeof(l->slice));
    return VDS_EINVAL;
}

/* write the SMI label and its backups (vd_dskimg_set_vtoc) */
static int vds_write_label(Sun4vVds *v, const VdsLabel *l)
{
    uint8_t b[DKL_SIZE];
    uint64_t blk, cyl, head;
    unsigned int cnt, sec;

    vds_build_dkl(l, b);
    if (vds_img_write(v, 0, b, sizeof(b))) {
        return VDS_EIO;
    }
    if (l->acyl == 0) {
        return 0;                       /* no room for backups */
    }
    cyl = (uint64_t)l->ncyl + l->acyl - 1;
    head = l->nhead - 1;
    blk = cyl * ((uint64_t)l->nhead * l->nsect - l->apc) + head * l->nsect;
    sec = 1;
    for (cnt = 0; cnt < VD_DSKIMG_NUM_BACKUP; cnt++) {
        if (sec >= l->nsect) {
            return 0;
        }
        if ((blk + sec + 1) * DEV_BSIZE > vds_bytes(v)) {
            return 0;
        }
        if (vds_img_write(v, (blk + sec) * DEV_BSIZE, b, sizeof(b))) {
            return VDS_EIO;
        }
        sec += 2;
    }
    return 0;
}

/* ---- device id ----------------------------------------------------------- */

/* the block that holds the device id (vd_dskimg_get_devid_block) */
static int vds_devid_block(Sun4vVds *v, uint64_t *blk)
{
    const VdsLabel *l = &v->label;
    uint64_t cyl, spc;

    switch (l->kind) {
    case VDS_LABEL_UNK:
        return VDS_ENOSPC;              /* no label: no place to look at */
    case VDS_LABEL_EFI:
        if (!l->efi_resv) {
            return VDS_ENOSPC;
        }
        *blk = l->efi_resv_start;       /* the start of the reserved slice */
        return 0;
    default:
        break;
    }
    if (l->acyl < 2) {
        return VDS_ENOSPC;
    }
    /* the track next to the last cylinder, its first odd sector */
    cyl = (uint64_t)l->ncyl + l->acyl - 2;
    spc = (uint64_t)l->nhead * l->nsect;
    *blk = cyl * (spc - l->apc) + (uint64_t)(l->nhead - 1) * l->nsect + 1;
    return 0;
}

/* the checksum of a devid block: the exclusive or of its words but the last */
static uint32_t vds_dkdevid_cksum(const uint8_t *b)
{
    uint32_t sum = 0;
    int i;

    for (i = 0; i < (DEV_BSIZE - 4) / 4; i++) {
        sum ^= ldl_be_p(b + 4 * i);
    }
    return sum;
}

/*
 * Read the device id of the image (vd_dskimg_read_devid): 0 and v->devid, or
 * VDS_EIO, VDS_EINVAL (no valid devid in its block), VDS_ENOSPC (no place).
 */
static int vds_devid_read(Sun4vVds *v)
{
    uint8_t b[DEV_BSIZE];
    uint64_t blk;
    unsigned int type, len;
    int rc = vds_devid_block(v, &blk);

    if (rc) {
        return rc;
    }
    if (vds_img_read(v, blk * DEV_BSIZE, b, sizeof(b))) {
        VDS_TRACE(v, "error reading devid block at %" PRIu64, blk);
        return VDS_EIO;
    }
    if (b[0] != DK_DEVID_REV_MSB || b[1] != DK_DEVID_REV_LSB) {
        VDS_TRACE(v, "invalid devid at block %" PRIu64 " (bad revision)", blk);
        return VDS_EINVAL;
    }
    if ((uint32_t)ldl_be_p(b + DEV_BSIZE - 4) != vds_dkdevid_cksum(b)) {
        VDS_TRACE(v, "invalid devid at block %" PRIu64 " (bad checksum)", blk);
        return VDS_EINVAL;
    }
    /* ddi_devid_valid: magic, revision and a known type; the length must
     * also fit the block (the guest would overrun its buffer otherwise) */
    type = lduw_be_p(b + 3 + 4);
    len = lduw_be_p(b + 3 + 6);
    if (b[3] != DEVID_MAGIC_MSB || b[4] != DEVID_MAGIC_LSB ||
        b[5] != DEVID_REV_MSB || b[6] != DEVID_REV_LSB ||
        type == 0 || type > DEVID_MAXTYPE ||
        DEVID_HDR + len > DK_DEVID_SIZE) {
        VDS_TRACE(v, "invalid devid at block %" PRIu64, blk);
        return VDS_EINVAL;
    }
    v->devid_len = DEVID_HDR + len;
    memcpy(v->devid, b + 3, v->devid_len);
    VDS_TRACE(v, "devid read at block %" PRIu64, blk);
    return 0;
}

/* write the device id into the image (vd_dskimg_write_devid) */
static int vds_devid_write(Sun4vVds *v)
{
    uint8_t b[DEV_BSIZE] = { 0 };
    uint64_t blk;
    int rc;

    if (!v->devid_len) {
        return 0;                       /* nothing to write */
    }
    rc = vds_devid_block(v, &blk);
    if (rc) {
        return rc;
    }
    if (v->readonly) {
        return VDS_EIO;                 /* what the real server's write gets */
    }
    b[0] = DK_DEVID_REV_MSB;
    b[1] = DK_DEVID_REV_LSB;
    memcpy(b + 3, v->devid, v->devid_len);
    stl_be_p(b + DEV_BSIZE - 4, vds_dkdevid_cksum(b));
    if (vds_img_write(v, blk * DEV_BSIZE, b, sizeof(b))) {
        VDS_TRACE(v, "error writing devid block at %" PRIu64, blk);
        return VDS_EIO;
    }
    VDS_TRACE(v, "devid written at block %" PRIu64, blk);
    return 0;
}

/*
 * Fabricate a device id (ddi_devid_init with DEVID_FAB): the host id, the
 * time (struct timeval32: seconds and microseconds) and a generation number
 * that counts the ids made, all big endian; "vds" is the driver name hint.
 */
static void vds_devid_fabricate(Sun4vVds *v)
{
    static uint16_t devid_gen;
    int64_t now = g_get_real_time();
    uint8_t *d = v->devid;

    memset(d, 0, DEVID_HDR + DEVID_FAB_ID_LEN);
    d[0] = DEVID_MAGIC_MSB;
    d[1] = DEVID_MAGIC_LSB;
    d[2] = DEVID_REV_MSB;
    d[3] = DEVID_REV_LSB;
    stw_be_p(d + 4, DEVID_FAB);
    stw_be_p(d + 6, DEVID_FAB_ID_LEN);
    memcpy(d + 8, "vds", 3);
    stl_be_p(d + DEVID_HDR, v->hostid);
    stl_be_p(d + DEVID_HDR + 4, now / G_USEC_PER_SEC);
    stl_be_p(d + DEVID_HDR + 8, now % G_USEC_PER_SEC);
    stw_be_p(d + DEVID_HDR + 12, devid_gen++);
    v->devid_len = DEVID_HDR + DEVID_FAB_ID_LEN;
}

/* the server's start: find the device id of the image, or make one */
static void vds_devid_setup(Sun4vVds *v)
{
    int rc;

    v->devid_len = 0;
    if (v->cdrom) {
        return;                         /* read-only media cannot hold one */
    }
    rc = vds_validate(v);
    if (rc == VDS_EIO) {
        return;
    }
    if (v->label.kind != VDS_LABEL_UNK) {
        rc = vds_devid_read(v);
        if (rc == 0) {
            return;
        }
        if (rc != VDS_EINVAL) {
            v->devid_len = 0;           /* there may be one we cannot read */
            return;
        }
    }
    vds_devid_fabricate(v);
    VDS_TRACE(v, "devid fabricated");
    /* an image without a label gets it stored with the label */
    if (v->label.kind != VDS_LABEL_UNK && vds_devid_write(v)) {
        VDS_TRACE(v, "cannot store the devid");
        v->devid_len = 0;
    }
}

/* the label changed, and the place of the device id with it */
static void vds_devid_relocate(Sun4vVds *v)
{
    if (vds_devid_write(v)) {
        VDS_TRACE(v, "cannot store the devid");
    }
}

/* ---- guest memory through cookies --------------------------------------- */

/* the data buffer of a request: its cookie array, @len bytes of it */
static int vds_cookies_rw(Sun4vVds *v, const uint8_t *ck, uint32_t ncookies,
                          uint8_t *buf, uint64_t len, bool write)
{
    uint64_t done = 0;
    uint32_t i;

    for (i = 0; i < ncookies && done < len; i++) {
        uint64_t addr = ldq_be_p(ck + 16 * i);
        uint64_t size = ldq_be_p(ck + 16 * i + 8);
        uint64_t n = MIN(size, len - done);
        int rc = sun4v_ldc_cookie_rw(v->ep, addr, buf + done, n, write);

        if (rc) {
            VDS_TRACE(v, "cookie 0x%" PRIx64 " (%" PRIu64 " bytes): status %d",
                      addr, n, rc);
            return rc;
        }
        done += n;
    }
    return done == len ? 0 : HV_EINVAL;
}

/* ---- the operations ----------------------------------------------------- */

typedef struct VdsReq {
    uint8_t op, slice;
    uint32_t status;
    uint64_t addr, nbytes;
    uint32_t ncookies;
    const uint8_t *cookies;
} VdsReq;

/*
 * Check a block read or write and find the bytes it names on the disk.
 * Returns true when I/O is to be done: *offp / *lenp are the byte offset and
 * the length.  Otherwise the request is complete with r->status / r->nbytes.
 */
static bool vds_bio_prepare(Sun4vVds *v, VdsReq *r, bool write,
                            uint64_t *offp, uint64_t *lenp)
{
    uint64_t off, rel, len = r->nbytes, maxlen;

    r->status = 0;
    r->nbytes = 0;
    if (len == 0 || len > VDS_MAX_XFER) {
        r->status = VDS_EINVAL;
        return false;
    }
    if (write && v->readonly) {
        r->status = VDS_EROFS;
        return false;
    }
    if (r->slice == VD_SLICE_NONE) {
        /*
         * Raw disk access.  The address is in units of the vdisk's block
         * size: the U11 vdc_strategy shifts b_blkno right by
         * log2(block size / 512) (and refuses a misaligned one) before it
         * builds the descriptor.  The older OpenSolaris vdc passes b_blkno
         * unscaled, which is the same for the 512-byte disks it serves.
         */
        off = r->addr * vds_wire_bs(v);
        if (off >= vds_bytes(v)) {
            return false;                       /* nothing there: 0 bytes */
        }
        maxlen = vds_bytes(v) - off;
    } else {
        if (r->slice >= V_NUMPAR) {
            r->status = VDS_EINVAL;
            return false;
        }
        if (v->label.kind == VDS_LABEL_UNK && vds_validate(v) == VDS_EIO) {
            r->status = VDS_EIO;
            return false;
        }
        if (v->label.kind == VDS_LABEL_UNK) {
            VDS_TRACE(v, "no label: no I/O from slice %u", r->slice);
            r->status = VDS_EINVAL;
            return false;
        }
        /* the slice is in 512-byte sectors, the address in vdisk blocks */
        rel = r->addr * vds_wire_bs(v);
        if (rel >= v->label.slice[r->slice].nblocks * DEV_BSIZE) {
            return false;                       /* past the slice: 0 bytes */
        }
        off = v->label.slice[r->slice].start * DEV_BSIZE + rel;
        maxlen = v->label.slice[r->slice].nblocks * DEV_BSIZE - rel;
    }
    len = MIN(len, maxlen);
    if (off + len > vds_bytes(v)) {
        r->status = VDS_EINVAL;
        return false;
    }
    *offp = off;
    *lenp = len;
    return true;
}

static void vds_geom_out(const VdsLabel *l, uint8_t *b)
{
    memset(b, 0, VD_GEOM_BUF);
    stw_be_p(b + 0, l->ncyl);
    stw_be_p(b + 2, l->acyl);
    stw_be_p(b + 4, 0);                 /* bcyl */
    stw_be_p(b + 6, l->nhead);
    stw_be_p(b + 8, l->nsect);
    stw_be_p(b + 10, l->intrlv);
    stw_be_p(b + 12, l->apc);
    stw_be_p(b + 14, l->rpm);
    stw_be_p(b + 16, l->pcyl);
    stw_be_p(b + 18, l->write_reinstruct);
    stw_be_p(b + 20, l->read_reinstruct);
}

static void vds_vtoc_out(const VdsLabel *l, uint8_t *b)
{
    int i;

    memset(b, 0, VD_VTOC_BUF);
    memcpy(b, l->volume, 8);
    stw_be_p(b + 8, DEV_BSIZE);
    stw_be_p(b + 10, V_NUMPAR);
    memcpy(b + 12, l->ascii, 128);
    for (i = 0; i < V_NUMPAR; i++) {
        uint8_t *p = b + 144 + 24 * i;

        stw_be_p(p, l->part[i].tag);
        stw_be_p(p + 2, l->part[i].flag);
        stq_be_p(p + 8, l->part[i].start);
        stq_be_p(p + 16, l->part[i].nblocks);
    }
}

/* the ioctl-like operations: 0 on success, otherwise the status of the request */
static uint32_t vds_ioctl(Sun4vVds *v, VdsReq *r, bool *bad)
{
    g_autofree uint8_t *buf = NULL;
    uint64_t n = r->nbytes;
    uint32_t rc;
    int i;

    *bad = false;
    if ((r->op == VD_OP_SET_WCE || r->op == VD_OP_SET_VTOC ||
         r->op == VD_OP_SET_DISKGEOM || r->op == VD_OP_SET_EFI ||
         r->op == VD_OP_FLUSH) && v->readonly) {
        return VDS_EROFS;
    }
    switch (r->op) {
    case VD_OP_FLUSH:
        if (n != 0) {
            *bad = true;
        }
        return 0;
    case VD_OP_GET_WCE:
    case VD_OP_SET_WCE:
        if (n != 8) {
            *bad = true;
        }
        return VDS_ENOTSUP;             /* a disk image has no write cache */
    case VD_OP_GET_DISKGEOM:
    case VD_OP_GET_VTOC:
        if (n != (r->op == VD_OP_GET_VTOC ? VD_VTOC_BUF : VD_GEOM_BUF)) {
            *bad = true;
            return 0;
        }
        rc = vds_validate(v);
        if (rc != 0 && rc != VDS_EINVAL) {
            return rc;
        }
        buf = g_malloc0(n);
        if (r->op == VD_OP_GET_VTOC) {
            vds_vtoc_out(&v->label, buf);
        } else {
            vds_geom_out(&v->label, buf);
        }
        if (vds_cookies_rw(v, r->cookies, r->ncookies, buf, n, true)) {
            *bad = true;
        }
        return 0;
    case VD_OP_SET_DISKGEOM:
        if (n != VD_GEOM_BUF) {
            *bad = true;
            return 0;
        }
        buf = g_malloc0(n);
        if (vds_cookies_rw(v, r->cookies, r->ncookies, buf, n, false)) {
            *bad = true;
            return 0;
        }
        if (lduw_be_p(buf + 6) == 0 || lduw_be_p(buf + 8) == 0) {
            return VDS_EINVAL;
        }
        /* only the driver's notion of the geometry changes; the label is
         * written with the next SET_VTOC */
        v->label.ncyl = lduw_be_p(buf + 0);
        v->label.acyl = lduw_be_p(buf + 2);
        v->label.nhead = lduw_be_p(buf + 6);
        v->label.nsect = lduw_be_p(buf + 8);
        v->label.intrlv = lduw_be_p(buf + 10);
        v->label.apc = lduw_be_p(buf + 12);
        v->label.rpm = lduw_be_p(buf + 14);
        v->label.pcyl = lduw_be_p(buf + 16);
        v->label.write_reinstruct = lduw_be_p(buf + 18);
        v->label.read_reinstruct = lduw_be_p(buf + 20);
        v->geom_valid = true;
        return 0;
    case VD_OP_SET_VTOC: {
        VdsLabel nl;

        if (n != VD_VTOC_BUF) {
            *bad = true;
            return 0;
        }
        buf = g_malloc0(n);
        if (vds_cookies_rw(v, r->cookies, r->ncookies, buf, n, false)) {
            *bad = true;
            return 0;
        }
        if (lduw_be_p(buf + 8) != DEV_BSIZE ||
            lduw_be_p(buf + 10) != V_NUMPAR ||
            v->label.nhead == 0 || v->label.nsect == 0) {
            return VDS_EINVAL;
        }
        nl = v->label;
        nl.kind = VDS_LABEL_VTOC;
        memcpy(nl.volume, buf, 8);
        memcpy(nl.ascii, buf + 12, 128);
        memset(nl.timestamp, 0, sizeof(nl.timestamp));
        memset(nl.bootinfo, 0, sizeof(nl.bootinfo));
        for (i = 0; i < V_NUMPAR; i++) {
            const uint8_t *p = buf + 144 + 24 * i;

            nl.part[i].tag = lduw_be_p(p);
            nl.part[i].flag = lduw_be_p(p + 2);
            nl.part[i].start = ldq_be_p(p + 8);
            nl.part[i].nblocks = ldq_be_p(p + 16);
        }
        rc = vds_write_label(v, &nl);
        if (rc == 0) {
            vds_validate(v);            /* the label changed */
            vds_devid_relocate(v);
        }
        return rc;
    }
    case VD_OP_GET_EFI:
    case VD_OP_SET_EFI: {
        bool set = r->op == VD_OP_SET_EFI;
        uint64_t lba, length;

        if (n < VD_EFI_HDR + 8) {
            *bad = true;
            return 0;
        }
        buf = g_malloc0(n);
        if (vds_cookies_rw(v, r->cookies, r->ncookies, buf, n, false)) {
            *bad = true;
            return 0;
        }
        lba = ldq_be_p(buf);
        length = ldq_be_p(buf + 8);
        if (length > n - VD_EFI_HDR) {
            return VDS_EINVAL;
        }
        if (v->bs != DEV_BSIZE || lba * DEV_BSIZE + length > vds_bytes(v)) {
            return VDS_EIO;
        }
        if (set) {
            if (vds_img_write(v, lba * DEV_BSIZE, buf + VD_EFI_HDR, length)) {
                return VDS_EIO;
            }
            vds_validate(v);
            vds_devid_relocate(v);
            return 0;
        }
        if (vds_img_read(v, lba * DEV_BSIZE, buf + VD_EFI_HDR, length)) {
            return VDS_EIO;
        }
        if (vds_cookies_rw(v, r->cookies, r->ncookies, buf, n, true)) {
            *bad = true;
        }
        return 0;
    }
    case VD_OP_GET_DEVID: {
        /* vd_devid_t: reserved (2), type (2), length (4), the id; the
         * client's buffer is its size less sizeof (vd_devid_t) - 1 = 11 */
        unsigned int len, room;

        if (n < 16 || n % 8 != 0) {
            *bad = true;
            return 0;
        }
        if (!v->devid_len) {
            return VDS_ENOENT;
        }
        len = lduw_be_p(v->devid + 6);
        room = n - 11;
        buf = g_malloc0(n);
        stw_be_p(buf + 2, lduw_be_p(v->devid + 4));
        stl_be_p(buf + 4, len);
        memcpy(buf + 8, v->devid + DEVID_HDR, MIN(len, room));
        if (vds_cookies_rw(v, r->cookies, r->ncookies, buf, n, true)) {
            *bad = true;
        }
        return 0;
    }
    case VD_OP_GET_CAPACITY:
        if (n != VD_CAPACITY_BUF) {
            *bad = true;
            return 0;
        }
        buf = g_malloc0(n);
        stl_be_p(buf, vds_wire_bs(v));
        stq_be_p(buf + 8, vds_bytes(v) / vds_wire_bs(v));
        if (vds_cookies_rw(v, r->cookies, r->ncookies, buf, n, true)) {
            *bad = true;
        }
        return 0;
    default:
        return VDS_ENOTSUP;
    }
}

/* ---- descriptor ring ---------------------------------------------------- */

static int vds_ring_rw(Sun4vVds *v, uint64_t off, void *buf, size_t len,
                       bool write)
{
    return sun4v_ldc_cookie_rw(v->ep, v->dring_cookie + off, buf, len, write);
}

/*
 * Process ring element @idx.  Returns false when the element is not ready
 * or the ring cannot be reached (the message is then refused).
 */
/*
 * ---- requests in flight --------------------------------------------------
 *
 * Every ring element named by a DRING_DATA message becomes a job in the FIFO
 * v->jobs.  Block reads and writes run in the block layer, up to
 * VDS_MAX_INFLIGHT at a time (the real vds has VD_IOQ_NTHREADS = 8 I/O
 * threads), and finish in any order.  Everything else (labels, geometry,
 * device id ...) runs on the spot once the I/O in front of it is over, so it
 * sees the disk as the requests before it left it.  The jobs are *drained* in
 * arrival order only: the element is marked Done and the message answered
 * when the job is at the head of the FIFO and finished, because the client
 * accepts the acknowledgements in sequence number order
 * (vdc_verify_seq_num); the real vds does the same with its single
 * completion thread.
 *
 * Running a job on the spot takes time too: the label is read and written
 * with blk_pread() and blk_pwrite(), and a block request may have to read it
 * first.  These poll the main AioContext, or, below vds_job_io_done(), which
 * the block layer calls in a coroutine, yield to the main loop.  Until they
 * return, new messages and finished transfers come in as at any other time,
 * and the guest or a NACK can reset the connection.  v->running is the job
 * this happens to: vds_pump() starts nothing while there is one, and a reset
 * leaves it to the vds_pump() that runs it.
 */
#define VDS_MAX_INFLIGHT    8

typedef struct VdsMsg {
    uint8_t msg[VIO_MSG_LEN];   /* the DRING_DATA message, answered in place */
    unsigned pending;           /* jobs not yet drained */
    unsigned refs;              /* jobs not yet freed */
    bool nack;
} VdsMsg;

typedef enum VdsJobState {
    JOB_NEW,                    /* waiting for its turn */
    JOB_IO,                     /* in the block layer */
    JOB_DONE,                   /* result known, waiting to be drained */
} VdsJobState;

struct VdsJob {
    Sun4vVds *v;
    VdsMsg *m;
    uint32_t idx;               /* ring index */
    VdsJobState state;
    bool nack;                  /* the element could not be taken: NACK */
    /* the link was reset while it was in I/O or running */
    bool orphan;
    bool write;
    VdsReq r;
    uint8_t *e;                 /* the ring element (r.cookies points into it) */
    uint8_t *buf;               /* bounce buffer of the transfer */
    uint64_t off, len;
};

static void vds_reply(Sun4vVds *v, uint8_t *msg, size_t len, uint8_t subtype);
static void vds_reset_state(Sun4vVds *v);

static void vds_job_free(VdsJob *j)
{
    if (--j->m->refs == 0) {
        g_free(j->m);
    }
    g_free(j->e);
    g_free(j->buf);
    g_free(j);
}

/* the guest (re)started the connection: whatever was queued is void */
static void vds_jobs_drop(Sun4vVds *v)
{
    VdsJob *j;

    while ((j = g_queue_pop_head(v->jobs))) {
        if (j->state == JOB_IO || j == v->running) {
            /* its completion or vds_pump() frees it */
            j->orphan = true;
        } else {
            vds_job_free(j);
        }
    }
}

static bool vds_op_is_bio(uint8_t op)
{
    return op == VD_OP_BREAD || op == VD_OP_BWRITE;
}

/* the ring element of idx: a job, or a job that stands for a NACK */
static VdsJob *vds_job_new(Sun4vVds *v, VdsMsg *m, uint32_t idx)
{
    VdsJob *j = g_new0(VdsJob, 1);
    uint64_t base = (uint64_t)idx * v->dring_dsize;
    uint8_t state, one = VIO_DESC_ACCEPTED;

    j->v = v;
    j->m = m;
    m->refs++;
    j->idx = idx;
    j->state = JOB_DONE;
    if (vds_ring_rw(v, base, &state, 1, false)) {
        VDS_TRACE(v, "ring element %u cannot be read", idx);
        j->nack = true;
        return j;
    }
    if (state != VIO_DESC_READY) {
        VDS_TRACE(v, "ring element %u is not ready (state %u)", idx, state);
        j->nack = true;
        return j;
    }
    j->e = g_malloc0(v->dring_dsize);
    if (vds_ring_rw(v, base, &one, 1, true) ||
        vds_ring_rw(v, base, j->e, v->dring_dsize, false)) {
        j->nack = true;
        return j;
    }
    j->r.op = j->e[DE_OP];
    j->r.slice = j->e[DE_SLICE];
    j->r.addr = ldq_be_p(j->e + DE_ADDR);
    j->r.nbytes = ldq_be_p(j->e + DE_NBYTES);
    j->r.ncookies = ldl_be_p(j->e + DE_NCOOKIES);
    j->r.cookies = j->e + DE_COOKIES;
    if (DE_COOKIES + (uint64_t)j->r.ncookies * 16 > v->dring_dsize) {
        VDS_TRACE(v, "element %u: %u cookies do not fit", idx, j->r.ncookies);
        j->r.status = VDS_EINVAL;
        j->r.nbytes = 0;
        return j;
    }
    j->write = j->r.op == VD_OP_BWRITE;
    j->state = JOB_NEW;
    return j;
}

static void vds_pump(Sun4vVds *v);
static void vds_drain(Sun4vVds *v);

/* the block layer finished the transfer of a job */
static void vds_job_io_done(void *opaque, int ret)
{
    VdsJob *j = opaque;
    Sun4vVds *v = j->v;

    v->inflight--;
    if (j->orphan) {
        vds_job_free(j);
        vds_pump(v);
        vds_drain(v);
        return;
    }
    if (ret < 0) {
        j->r.status = VDS_EIO;
    } else if (!j->write &&
               vds_cookies_rw(v, j->r.cookies, j->r.ncookies, j->buf, j->len,
                              true)) {
        j->r.status = VDS_EIO;
    } else {
        j->r.nbytes = j->len;
    }
    g_free(j->buf);
    j->buf = NULL;
    j->state = JOB_DONE;
    vds_pump(v);
    vds_drain(v);
}

/* start a block read or write: the I/O, or the answer if there is none to do */
static void vds_job_start_bio(VdsJob *j)
{
    Sun4vVds *v = j->v;
    VdsReq *r = &j->r;

    VDS_TRACE(v, "%s slice %u block %" PRIu64 " %" PRIu64 " bytes",
              j->write ? "BWRITE" : "BREAD", r->slice, r->addr, r->nbytes);
    if (!vds_bio_prepare(v, r, j->write, &j->off, &j->len) || j->orphan) {
        j->state = JOB_DONE;
        return;
    }
    j->buf = g_malloc(j->len);
    r->status = 0;
    r->nbytes = 0;
    if (j->write &&
        vds_cookies_rw(v, r->cookies, r->ncookies, j->buf, j->len, false)) {
        r->status = VDS_EIO;
        g_free(j->buf);
        j->buf = NULL;
        j->state = JOB_DONE;
        return;
    }
    j->state = JOB_IO;
    v->inflight++;
    sun4v_vdisk_aio_rw(v->disk, j->write, j->off, j->buf, j->len,
                       vds_job_io_done, j);
}

/* anything but a block read or write, run to completion at once */
static void vds_job_run(VdsJob *j)
{
    Sun4vVds *v = j->v;
    bool bad = false;

    j->r.status = vds_ioctl(v, &j->r, &bad);
    VDS_TRACE(v, "op %u nbytes %" PRIu64 ": status %u%s", j->r.op,
              j->r.nbytes, j->r.status, bad ? " (malformed)" : "");
    if (bad) {
        j->r.status = VDS_EINVAL;
    }
    j->state = JOB_DONE;
}

/*
 * Start the jobs that can run, in order.  When a job is running already, the
 * vds_pump() that runs it goes on with the others: every caller calls
 * vds_drain() next, as it may have finished jobs that are not its own.
 */
static void vds_pump(Sun4vVds *v)
{
    GList *l, *next;

    if (v->running) {
        return;
    }
    for (l = v->jobs->head; l; l = next) {
        VdsJob *j = l->data;

        if (j->state != JOB_NEW) {
            next = l->next;
            continue;
        }
        if (vds_op_is_bio(j->r.op)) {
            if (v->inflight >= VDS_MAX_INFLIGHT) {
                break;
            }
            v->running = j;
            vds_job_start_bio(j);
        } else {
            if (v->inflight) {
                break;                  /* wait for the I/O before it */
            }
            v->running = j;
            vds_job_run(j);
        }
        v->running = NULL;
        if (j->orphan) {
            vds_job_free(j);            /* and @l went with the old list */
            next = v->jobs->head;
        } else {
            next = l->next;             /* jobs may have come in meanwhile */
        }
    }
}

/* mark the finished jobs at the head of the FIFO Done, answer the messages */
static void vds_drain(Sun4vVds *v)
{
    VdsJob *j;

    while ((j = g_queue_peek_head(v->jobs)) && j->state == JOB_DONE) {
        VdsMsg *m = j->m;
        uint64_t base = (uint64_t)j->idx * v->dring_dsize;
        uint8_t tmp[8], one = VIO_DESC_DONE;
        bool last, nack;

        g_queue_pop_head(v->jobs);
        if (j->nack) {
            m->nack = true;
        } else {
            /* result: nbytes and status, then the state last */
            stq_be_p(tmp, j->r.nbytes);
            vds_ring_rw(v, base + DE_NBYTES, tmp, 8, true);
            stl_be_p(tmp, j->r.status);
            vds_ring_rw(v, base + DE_STATUS, tmp, 4, true);
            vds_ring_rw(v, base, &one, 1, true);
        }
        last = --m->pending == 0;
        if (last) {
            stl_be_p(m->msg + 28, j->idx);
            vds_reply(v, m->msg, VIO_MSG_LEN,
                      m->nack ? VIO_SUBTYPE_NACK : VIO_SUBTYPE_ACK);
        }
        nack = m->nack;
        vds_job_free(j);                /* may free m */
        if (last && nack) {
            vds_reset_state(v);         /* drops what is left */
            return;
        }
    }
}

static void vds_reset_state(Sun4vVds *v)
{
    v->state = VDS_INIT;
    v->sid_set = false;
    v->seq_valid = false;
    v->dring_valid = false;
    vds_jobs_drop(v);
}

static void vds_reply(Sun4vVds *v, uint8_t *msg, size_t len, uint8_t subtype)
{
    msg[1] = subtype;
    sun4v_ldc_send(v->ep, msg, len);
}

/* a DRING_DATA message: take its range of elements as jobs, run what can run */
static void vds_take_range(Sun4vVds *v, const uint8_t *raw)
{
    VdsMsg *m = g_new0(VdsMsg, 1);
    uint32_t i = ldl_be_p(raw + 24);
    int32_t end = ldl_be_p(raw + 28);

    memcpy(m->msg, raw, VIO_MSG_LEN);
    for (;;) {
        VdsJob *j = vds_job_new(v, m, i);

        g_queue_push_tail(v->jobs, j);
        m->pending++;
        if (j->nack || i == (uint32_t)end) {
            break;
        }
        i = (i + 1) % v->dring_len;
    }
    vds_pump(v);
    vds_drain(v);
}

static void vds_bh(void *opaque)
{
    Sun4vVds *v = opaque;
    uint8_t *msg;

    while ((msg = g_queue_pop_head(v->work))) {
        if (v->state == VDS_DATA && v->dring_valid) {
            vds_take_range(v, msg);
        }
        g_free(msg);
    }
}

/* ---- the handshake and the message dispatch ----------------------------- */

static bool vds_msgtype(const uint8_t *m, uint8_t type, uint8_t subtype,
                        uint16_t env)
{
    return m[0] == type && m[1] == subtype && lduw_be_p(m + 2) == env;
}

static void vds_nack(Sun4vVds *v, uint8_t *msg, size_t len)
{
    VDS_TRACE(v, "NACK of message %u/%u/0x%x (%zu bytes)", msg[0], msg[1],
              lduw_be_p(msg + 2), len);
    vds_reply(v, msg, len, VIO_SUBTYPE_NACK);
    vds_reset_state(v);
}

static uint64_t vds_operations(Sun4vVds *v)
{
    return VD_OP_MASK_READ | (1u << VD_OP_GET_CAPACITY) |
           (v->readonly ? 0 : VD_OP_MASK_WRITE);
}

static void vds_msg(void *opaque, Sun4vLdcEndpoint *ep, const uint8_t *in,
                    size_t len)
{
    Sun4vVds *v = opaque;
    g_autofree uint8_t *msg = NULL;

    if (len < 8) {
        VDS_TRACE(v, "short message (%zu bytes)", len);
        vds_reset_state(v);
        return;
    }
    msg = g_memdup2(in, len);

    if (v->sid_set && ldl_be_p(msg + 4) != v->sid) {
        VDS_TRACE(v, "session id 0x%x, expected 0x%x", ldl_be_p(msg + 4), v->sid);
        vds_nack(v, msg, len);
        return;
    }

    switch (v->state) {
    case VDS_INIT:
        if (!vds_msgtype(msg, VIO_TYPE_CTRL, VIO_SUBTYPE_INFO, VIO_VER_INFO) ||
            len != VIO_MSG_LEN || msg[12] != VDEV_DISK) {
            vds_nack(v, msg, len);
            return;
        }
        msg[12] = VDEV_DISK_SERVER;
        if (lduw_be_p(msg + 8) == VDS_VER_MAJOR) {
            if (lduw_be_p(msg + 10) > VDS_VER_MINOR) {
                stw_be_p(msg + 10, VDS_VER_MINOR);
            }
        } else {
            /* propose our version, or "none" when the client's is lower */
            if (lduw_be_p(msg + 8) > VDS_VER_MAJOR) {
                stw_be_p(msg + 8, VDS_VER_MAJOR);
                stw_be_p(msg + 10, VDS_VER_MINOR);
            } else {
                stw_be_p(msg + 8, 0);
                stw_be_p(msg + 10, 0);
            }
            vds_reply(v, msg, len, VIO_SUBTYPE_NACK);
            return;
        }
        v->sid = ldl_be_p(msg + 4);
        v->sid_set = true;
        v->ver_major = lduw_be_p(msg + 8);
        v->ver_minor = lduw_be_p(msg + 10);
        VDS_TRACE(v, "version %u.%u, session 0x%x", v->ver_major, v->ver_minor,
                  v->sid);
        v->state = VDS_VER;
        vds_reply(v, msg, len, VIO_SUBTYPE_ACK);
        return;

    case VDS_VER: {
        uint32_t media = v->cdrom ? (vds_bytes(v) > 700ULL * 1000 * 1000
                                         ? VD_MEDIA_DVD : VD_MEDIA_CD)
                                  : VD_MEDIA_FIXED;

        if (!vds_msgtype(msg, VIO_TYPE_CTRL, VIO_SUBTYPE_INFO, VIO_ATTR_INFO) ||
            len != VIO_MSG_LEN || ldq_be_p(msg + 32) == 0 ||
            msg[8] != VIO_DRING_MODE_V1_0) {
            /* (in-band descriptors are for OBP, which uses fw_disk instead) */
            vds_nack(v, msg, len);
            return;
        }
        msg[9] = VD_DISK_TYPE_DISK;
        msg[10] = media;
        stl_be_p(msg + 12, vds_wire_bs(v));
        stq_be_p(msg + 16, vds_operations(v));
        stq_be_p(msg + 24, vds_bytes(v) / vds_wire_bs(v));
        /* the same number of bytes whatever the unit */
        stq_be_p(msg + 32, (uint64_t)VDS_ATTR_MAX_XFER * v->bs / vds_wire_bs(v));
        vds_validate(v);                /* the driver's geometry and slices */
        VDS_TRACE(v, "attributes: %u-byte blocks, %" PRIu64 " blocks, media %u,"
                  " operations 0x%" PRIx64, vds_wire_bs(v),
                  vds_bytes(v) / vds_wire_bs(v), media, vds_operations(v));
        v->state = VDS_ATTR;
        vds_reply(v, msg, len, VIO_SUBTYPE_ACK);
        return;
    }

    case VDS_ATTR:
    case VDS_DRING:
        if (v->state == VDS_DRING &&
            vds_msgtype(msg, VIO_TYPE_CTRL, VIO_SUBTYPE_INFO, VIO_RDX)) {
            if (len != VIO_MSG_LEN) {
                vds_nack(v, msg, len);
                return;
            }
            v->state = VDS_DATA;
            VDS_TRACE(v, "ready for data");
            vds_reply(v, msg, len, VIO_SUBTYPE_ACK);
            return;
        }
        if (vds_msgtype(msg, VIO_TYPE_CTRL, VIO_SUBTYPE_INFO, VIO_DRING_REG)) {
            uint32_t ndesc, dsize, ncookies;

            ndesc = ldl_be_p(msg + 16);
            dsize = ldl_be_p(msg + 20);
            ncookies = ldl_be_p(msg + 28);
            if (len != 32 + 16 * (size_t)ncookies || ncookies != 1 ||
                ndesc == 0 || ndesc > VDS_MAX_RING ||
                dsize < DE_MIN_SIZE || dsize > VDS_MAX_DSIZE ||
                (uint64_t)ndesc * dsize > ldq_be_p(msg + 40)) {
                VDS_TRACE(v, "unusable ring: %u x %u bytes, %u cookies",
                          ndesc, dsize, ncookies);
                vds_nack(v, msg, len);
                return;
            }
            v->dring_len = ndesc;
            v->dring_dsize = dsize;
            v->dring_cookie = ldq_be_p(msg + 32);
            v->dring_cookie_size = ldq_be_p(msg + 40);
            v->dring_valid = true;
            stq_be_p(msg + 8, VDS_DRING_IDENT);
            VDS_TRACE(v, "ring: %u elements of %u bytes at cookie 0x%" PRIx64,
                      ndesc, dsize, v->dring_cookie);
            v->state = VDS_DRING;
            vds_reply(v, msg, len, VIO_SUBTYPE_ACK);
            return;
        }
        vds_nack(v, msg, len);
        return;

    case VDS_DATA: {
        uint64_t seq;
        uint32_t start;
        int32_t end;

        if (!vds_msgtype(msg, VIO_TYPE_DATA, VIO_SUBTYPE_INFO, VIO_DRING_DATA)) {
            if (vds_msgtype(msg, VIO_TYPE_CTRL, VIO_SUBTYPE_INFO,
                            VIO_DRING_UNREG)) {
                /* acknowledged, but this server cannot work without its
                 * ring: the connection restarts */
                vds_reply(v, msg, len, VIO_SUBTYPE_ACK);
                vds_reset_state(v);
                return;
            }
            vds_nack(v, msg, len);
            return;
        }
        seq = ldq_be_p(msg + 8);
        start = ldl_be_p(msg + 24);
        end = ldl_be_p(msg + 28);
        if (len != VIO_MSG_LEN || (v->seq_valid && seq != v->seq_num + 1) ||
            ldq_be_p(msg + 16) != VDS_DRING_IDENT || start >= v->dring_len ||
            end < 0 || (uint32_t)end >= v->dring_len) {
            VDS_TRACE(v, "bad DRING_DATA: seq %" PRIu64 " (last %" PRIu64
                      "), start %u end %d", seq, v->seq_num, start, end);
            vds_nack(v, msg, len);
            return;
        }
        v->seq_num = seq;
        v->seq_valid = true;
        g_queue_push_tail(v->work, g_steal_pointer(&msg));
        qemu_bh_schedule(v->bh);
        return;
    }
    }
}

static void vds_reset(void *opaque, Sun4vLdcEndpoint *ep)
{
    Sun4vVds *v = opaque;

    VDS_TRACE(v, "link reset");
    vds_reset_state(v);
    g_queue_free_full(v->work, g_free);
    v->work = g_queue_new();
    v->label.kind = VDS_LABEL_UNK;
}

static const Sun4vLdcPeerOps vds_ops = {
    .msg = vds_msg,
    .reset = vds_reset,
};

Sun4vVds *sun4v_vds_new(Sun4vHv *hv, Sun4vVdisk *disk, uint32_t ldc_id,
                        uint32_t tx_ino, uint32_t rx_ino, uint32_t hostid)
{
    Sun4vVds *v = g_new0(Sun4vVds, 1);

    v->hv = hv;
    v->disk = disk;
    v->bs = sun4v_vdisk_block_size(disk);
    v->cdrom = disk->cdrom;
    v->readonly = sun4v_vdisk_flags(disk) & SUN4V_VDISK_F_READONLY;
    v->hostid = hostid;
    v->work = g_queue_new();
    v->jobs = g_queue_new();
    v->bh = qemu_bh_new(vds_bh, v);
    v->ep = sun4v_ldc_add_endpoint(hv, ldc_id, tx_ino, rx_ino, &vds_ops, v);
    if (!v->ep) {
        qemu_bh_delete(v->bh);
        g_queue_free(v->work);
        g_queue_free(v->jobs);
        g_free(v);
        return NULL;
    }
    vds_devid_setup(v);
    return v;
}
