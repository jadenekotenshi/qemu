/*
 * sun4v-ldom "null" device
 *
 * A device that does nothing: no bus, no properties, no guest-visible state.
 * It stands in for devices that a management layer insists on creating but
 * that the sun4v-ldom machine does not have.  libvirt, for example, always
 * puts a SCSI or SATA controller in front of a CD-ROM; with a <qemu:override>
 * that controller becomes
 *
 *   -device sun4v-null,id=scsi0
 *
 * while the CD-ROM itself becomes a sun4v-vdisk with cdrom=on.  The machine
 * description ignores the device, so the guest never sees it.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/core/qdev.h"

#define TYPE_SUN4V_NULL "sun4v-null"

static void sun4v_null_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "sun4v-ldom placeholder for a device the machine does not have";
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo sun4v_null_info = {
    .name = TYPE_SUN4V_NULL,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(DeviceState),
    .class_init = sun4v_null_class_init,
};

static void sun4v_null_register_types(void)
{
    type_register_static(&sun4v_null_info);
}

type_init(sun4v_null_register_types)
