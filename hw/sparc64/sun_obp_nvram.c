/*
 * The NVRAM variables of Sun's own OpenBoot 3 on sun4u
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/sparc/sun_obp_nvram.h"
#include "system/system.h"

void sun_obp_nvram_init(Nvram *nvram, const SunOBPNvramChunk *chunks,
                        int n)
{
    NvramClass *k = NVRAM_GET_CLASS(nvram);
    int i, j;

    for (i = 0; i < n; i++) {
        for (j = 0; j < chunks[i].len; j++) {
            (k->write)(nvram, chunks[i].offset + j,
                       chunks[i].data[j]);
        }
    }
}

/*
 * OpenBoot's variables that -prom-env and -boot set, where OpenBoot 3.31
 * (Ultra 5) and 3.25 (Ultra 2) keep them: a string is a length byte, its
 * text and a zero; max is its longest text, 0 for a boolean (0xff true).
 * Byte 0 is a checksum that XORs in every byte from 0x10 on; diag-switch?
 * (byte 1) is outside it.
 */
#define SUN_OBP_NVRAM_SUM_START 0x10

static const struct {
    const char *name;
    uint16_t offset;
    uint16_t max;
} sun_obp_vars[] = {
    { "diag-switch?", 0x001, 0 },
    { "local-mac-address?", 0x2c9, 0 },
    { "boot-device", 0x2ca, 256 },
    { "boot-file", 0x3cc, 128 },
    { "auto-boot?", 0x5d3, 0 },
    { "input-device", 0x61a, 32 },
    { "output-device", 0x63c, 32 },
};

static void sun_obp_set_var(Nvram *nvram, const char *name,
                              const char *value)
{
    NvramClass *k = NVRAM_GET_CLASS(nvram);
    uint8_t field[1 + 256 + 1] = { 0 };
    size_t len = strlen(value);
    int i, j, size;
    uint8_t sum;

    for (i = 0; i < ARRAY_SIZE(sun_obp_vars); i++) {
        if (!strcmp(sun_obp_vars[i].name, name)) {
            break;
        }
    }
    if (i == ARRAY_SIZE(sun_obp_vars)) {
        warn_report("OpenBoot: -prom-env %s is not supported; it takes "
                    "diag-switch?, auto-boot?, local-mac-address?, "
                    "boot-device, boot-file, input-device and "
                    "output-device", name);
        return;
    }
    if (!sun_obp_vars[i].max) {
        if (strcmp(value, "true") && strcmp(value, "false")) {
            warn_report("OpenBoot: %s is true or false", name);
            return;
        }
        field[0] = strcmp(value, "true") ? 0 : 0xff;
        size = 1;
    } else {
        if (len > sun_obp_vars[i].max) {
            warn_report("OpenBoot: %s takes at most %d characters", name,
                        sun_obp_vars[i].max);
            return;
        }
        field[0] = len;
        memcpy(field + 1, value, len);
        size = sun_obp_vars[i].max + 2;
    }

    /* the checksum changes by what the field changes */
    sum = (k->read)(nvram, 0);
    for (j = 0; j < size; j++) {
        uint32_t addr = sun_obp_vars[i].offset + j;

        if (addr >= SUN_OBP_NVRAM_SUM_START) {
            sum ^= (k->read)(nvram, addr) ^ field[j];
        }
        (k->write)(nvram, addr, field[j]);
    }
    (k->write)(nvram, 0, sum);
}

/* -prom-env, and -boot d (cdrom) or n (net) as the boot-device */
void sun_obp_nvram_env(Nvram *nvram, const char *boot_order)
{
    int i;

    for (i = 0; i < nb_prom_envs; i++) {
        g_autofree char *name = g_strdup(prom_envs[i]);
        char *value = strchr(name, '=');

        if (!value) {
            warn_report("OpenBoot: -prom-env %s has no value", name);
            continue;
        }
        *value++ = 0;
        sun_obp_set_var(nvram, name, value);
    }
    if (boot_order[0] == 'd') {
        sun_obp_set_var(nvram, "boot-device", "cdrom");
    } else if (boot_order[0] == 'n') {
        sun_obp_set_var(nvram, "boot-device", "net");
    }
}
