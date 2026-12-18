/*
 * sun4v-ldom virtual disk, see include/hw/block/sun4v_vdisk.h
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/block/sun4v_vdisk.h"
#include "system/block-backend.h"
#include "qemu/iov.h"

#define SUN4V_VDISK_CD_BLOCK_SIZE   2048

uint32_t sun4v_vdisk_block_size(Sun4vVdisk *d)
{
    return d->conf.logical_block_size;
}

uint64_t sun4v_vdisk_nblocks(Sun4vVdisk *d)
{
    int64_t len = blk_getlength(d->conf.blk);

    return len < 0 ? 0 : len / d->conf.logical_block_size;
}

uint32_t sun4v_vdisk_flags(Sun4vVdisk *d)
{
    uint32_t flags = 0;

    if (d->cdrom || !blk_supports_write_perm(d->conf.blk)) {
        flags |= SUN4V_VDISK_F_READONLY;
    }
    if (d->cdrom) {
        flags |= SUN4V_VDISK_F_CDROM;
    }
    return flags;
}

int sun4v_vdisk_read(Sun4vVdisk *d, uint64_t offset, void *buf, size_t len)
{
    return blk_pread(d->conf.blk, offset, len, buf, 0);
}

int sun4v_vdisk_write(Sun4vVdisk *d, uint64_t offset, const void *buf,
                      size_t len)
{
    return blk_pwrite(d->conf.blk, offset, len, buf, 0);
}

typedef struct Sun4vVdiskAio {
    QEMUIOVector qiov;
    Sun4vVdiskAioCB *cb;
    void *opaque;
} Sun4vVdiskAio;

static void sun4v_vdisk_aio_done(void *opaque, int ret)
{
    Sun4vVdiskAio *a = opaque;
    Sun4vVdiskAioCB *cb = a->cb;
    void *cb_opaque = a->opaque;

    qemu_iovec_destroy(&a->qiov);
    g_free(a);
    cb(cb_opaque, ret < 0 ? ret : 0);
}

void sun4v_vdisk_aio_rw(Sun4vVdisk *d, bool write, uint64_t offset, void *buf,
                        size_t len, Sun4vVdiskAioCB *cb, void *opaque)
{
    Sun4vVdiskAio *a = g_new0(Sun4vVdiskAio, 1);

    a->cb = cb;
    a->opaque = opaque;
    qemu_iovec_init_buf(&a->qiov, buf, len);
    if (write) {
        blk_aio_pwritev(d->conf.blk, offset, &a->qiov, 0,
                        sun4v_vdisk_aio_done, a);
    } else {
        blk_aio_preadv(d->conf.blk, offset, &a->qiov, 0,
                       sun4v_vdisk_aio_done, a);
    }
}

static void sun4v_vdisk_realize(DeviceState *dev, Error **errp)
{
    Sun4vVdisk *d = SUN4V_VDISK(dev);
    bool read_only;

    if (!d->conf.blk) {
        error_setg(errp, "drive property not set");
        return;
    }
    if (d->cdrom) {
        /* 2048-byte blocks, unless the command line says otherwise; the
         * physical size must not be smaller than the logical one */
        if (!d->conf.logical_block_size) {
            d->conf.logical_block_size = SUN4V_VDISK_CD_BLOCK_SIZE;
        }
        if (!d->conf.physical_block_size) {
            d->conf.physical_block_size = d->conf.logical_block_size;
        }
    }
    if (!blkconf_blocksizes(&d->conf, errp)) {
        return;
    }
    read_only = d->cdrom || !blk_supports_write_perm(d->conf.blk);
    if (!blkconf_apply_backend_options(&d->conf, read_only, false, errp)) {
        return;
    }
}

static const Property sun4v_vdisk_properties[] = {
    DEFINE_BLOCK_PROPERTIES(Sun4vVdisk, conf),
    DEFINE_PROP_UINT32("cfg-handle", Sun4vVdisk, cfg_handle,
                       SUN4V_VDISK_AUTO_HANDLE),
    DEFINE_PROP_BOOL("cdrom", Sun4vVdisk, cdrom, false),
};

static void sun4v_vdisk_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = sun4v_vdisk_realize;
    dc->desc = "sun4v-ldom virtual disk";
    device_class_set_props(dc, sun4v_vdisk_properties);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo sun4v_vdisk_info = {
    .name = TYPE_SUN4V_VDISK,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(Sun4vVdisk),
    .class_init = sun4v_vdisk_class_init,
};

static void sun4v_vdisk_register_types(void)
{
    type_register_static(&sun4v_vdisk_info);
}

type_init(sun4v_vdisk_register_types)
