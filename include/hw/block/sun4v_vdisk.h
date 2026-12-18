/*
 * sun4v-ldom virtual disk
 *
 * A block backend the "sun4v-ldom" machine presents to its guest as a
 * virtual disk: a node under channel-devices in the machine description,
 * read by the firmware through the private FW_DISK_* hypercalls and (in a
 * later milestone) served to the Solaris vdc driver over an LDC channel.
 *
 *   -drive file=disk.img,if=none,id=vd0 -device sun4v-vdisk,drive=vd0
 *   -drive file=boot.iso,if=none,id=cd0,media=cdrom \
 *       -device sun4v-vdisk,drive=cd0,media=cdrom
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_BLOCK_SUN4V_VDISK_H
#define HW_BLOCK_SUN4V_VDISK_H

#include "hw/core/qdev.h"
#include "hw/block/block.h"
#include "qom/object.h"

#define TYPE_SUN4V_VDISK "sun4v-vdisk"
OBJECT_DECLARE_SIMPLE_TYPE(Sun4vVdisk, SUN4V_VDISK)

/* cfg-handle value meaning "let the machine pick the next free one" */
#define SUN4V_VDISK_AUTO_HANDLE 0xffffffffu

struct Sun4vVdisk {
    DeviceState parent_obj;

    BlockConf conf;
    uint32_t cfg_handle;        /* MD cfg-handle: the guest's name for the disk */
    bool cdrom;                 /* DVD/CD media: read-only, 2048-byte blocks */
};

/* Flags returned by FW_DISK_INFO */
#define SUN4V_VDISK_F_READONLY  (1u << 0)
#define SUN4V_VDISK_F_CDROM     (1u << 1)

/* Largest transfer one FW_DISK_READ/WRITE call accepts */
#define SUN4V_VDISK_MAX_XFER    (1u << 20)

uint32_t sun4v_vdisk_block_size(Sun4vVdisk *d);
uint64_t sun4v_vdisk_nblocks(Sun4vVdisk *d);
uint32_t sun4v_vdisk_flags(Sun4vVdisk *d);

/* Synchronous byte-granular I/O; return 0 or a negative errno */
int sun4v_vdisk_read(Sun4vVdisk *d, uint64_t offset, void *buf, size_t len);
int sun4v_vdisk_write(Sun4vVdisk *d, uint64_t offset, const void *buf,
                      size_t len);

/*
 * Asynchronous transfer of @len bytes between the disk at @offset and @buf
 * (which must stay valid until the callback).  @cb(opaque, ret) runs later,
 * never from inside this call, in the main loop with the BQL held; ret is 0
 * or a negative errno.
 */
typedef void Sun4vVdiskAioCB(void *opaque, int ret);
void sun4v_vdisk_aio_rw(Sun4vVdisk *d, bool write, uint64_t offset, void *buf,
                        size_t len, Sun4vVdiskAioCB *cb, void *opaque);

#endif
