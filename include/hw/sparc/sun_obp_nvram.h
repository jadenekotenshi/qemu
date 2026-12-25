/*
 * The NVRAM variables of Sun's own OpenBoot 3 on sun4u
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SPARC_SUN_OBP_NVRAM_H
#define HW_SPARC_SUN_OBP_NVRAM_H

#include "hw/rtc/m48t59.h"

/* a run of bytes in an image of the variables */
typedef struct SunOBPNvramChunk {
    uint16_t offset;
    uint8_t len;
    const uint8_t *data;
} SunOBPNvramChunk;

void sun_obp_nvram_init(Nvram *nvram, const SunOBPNvramChunk *chunks, int n);
/* -prom-env, and -boot d (cdrom) or n (net) as the boot-device */
void sun_obp_nvram_env(Nvram *nvram, const char *boot_order);

#endif
