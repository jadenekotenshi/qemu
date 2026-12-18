/*
 * Virtual disk server of the "sun4v-ldom" machine
 *
 * The other end of the LDC channel of a virtual disk: it speaks the VIO
 * virtual-disk protocol (version 1.1, descriptor ring mode) that the Solaris
 * vdc driver uses and serves a sun4v-vdisk block backend, the way the Solaris
 * vds driver serves a disk image: block reads and writes (relative to a slice
 * when the image carries a label), the label operations (VTOC, geometry, EFI),
 * capacity.
 *
 * Copyright (c) 2026 the sun4v-ldom authors
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#ifndef HW_SPARC_SUN4V_VDS_H
#define HW_SPARC_SUN4V_VDS_H

#include "hw/sparc/sun4v_ldc.h"
#include "hw/block/sun4v_vdisk.h"

typedef struct Sun4vVds Sun4vVds;

/*
 * Serve @disk on channel @ldc_id (interrupt numbers @tx_ino and @rx_ino of
 * channel-devices).  @hostid goes into the device id of a disk image that
 * has none yet.  Returns NULL when the channel cannot be created.
 */
Sun4vVds *sun4v_vds_new(Sun4vHv *hv, Sun4vVdisk *disk, uint32_t ldc_id,
                        uint32_t tx_ino, uint32_t rx_ino, uint32_t hostid);

#endif
