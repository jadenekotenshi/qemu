/*
 * ID ROM of the Sony NEWS workstations
 *
 * 128 bytes, each in the low halves of two, high half first: the MAC
 * address, numbers and names of the board and the model, and a checksum.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_NEWS_IDROM_H
#define HW_MISC_NEWS_IDROM_H

#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "hw/core/qdev-properties-system.h"
#include "net/net.h"
#include "net/util.h"
#include "qapi/error.h"

#define NEWS_IDROM_SIZE 256

/*
 * Connect the Ethernet chip to the -nic option. The monitor ROM of the
 * NWS-5000X and the boot program of NEWS-OS 3.3 take only a MAC address with
 * Sony's prefix, so QEMU's own addresses get that.
 */
static inline void news_configure_nic(DeviceState *chip, const char *alias)
{
    static const uint8_t qemu[3] = { 0x52, 0x54, 0x00 };
    static const uint8_t sony[3] = { 0x08, 0x00, 0x46 };
    g_autofree char *str = NULL;
    MACAddr mac;

    qemu_configure_nic_device(chip, true, alias);
    str = object_property_get_str(OBJECT(chip), "mac", &error_abort);
    net_parse_macaddr(mac.a, str);
    qemu_macaddr_default_if_unset(&mac);
    if (!memcmp(mac.a, qemu, sizeof(qemu))) {
        memcpy(mac.a, sony, sizeof(sony));
        qdev_prop_set_macaddr(chip, "mac", mac.a);
    }
}

/* Each byte becomes two, with four bits in the low half */
static inline void news_idrom_spread(uint8_t *out, const uint8_t *rom)
{
    int i;

    for (i = 0; i < NEWS_IDROM_SIZE / 2; i++) {
        out[2 * i] = 0xf0 | (rom[i] >> 4);
        out[2 * i + 1] = 0xf0 | (rom[i] & 0x0f);
    }
}

/* Checksum of the first fields: turn it left one bit, add the next word */
static inline uint16_t news_idrom_sum16(const uint8_t *p, int words)
{
    uint32_t sum = 0;
    int i;

    for (i = 0; i < words; i++) {
        sum = (uint16_t)((sum << 1) | (sum >> 15)) + lduw_be_p(p + i * 2);
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return sum;
}

/* The older boards have the model, a serial number and the MAC address in it */
static inline void news_idrom_make_old(uint8_t *out, const uint8_t *mac,
                                       uint8_t model)
{
    uint8_t rom[NEWS_IDROM_SIZE / 2];

    memset(rom, 0xff, sizeof(rom));
    rom[0] = model;
    stw_be_p(rom + 1, 12345);           /* serial number */
    memcpy(rom + 0x08, mac, 6);
    news_idrom_spread(out, rom);
}

/* Put the checksums in */
static inline void news_idrom_finish(uint8_t *out, uint8_t *rom)
{
    uint32_t sum = 0;
    int i;

    stw_be_p(rom + 0x06, news_idrom_sum16(rom, 3));
    stw_be_p(rom + 0x0e, news_idrom_sum16(rom + 0x08, 3));
    for (i = 0; i < 0x7c; i += 4) {
        sum += ldl_be_p(rom + i);
    }
    stl_be_p(rom + 0x7c, -sum);
    news_idrom_spread(out, rom);
}

static inline void news_idrom_make(uint8_t *out, const uint8_t *mac,
                                   uint16_t board_id, const char *board,
                                   const char *model, const char *family,
                                   const char *cpu)
{
    uint8_t rom[NEWS_IDROM_SIZE / 2] = { 0xff };

    memcpy(rom + 0x08, mac, 6);
    stw_be_p(rom + 0x10, board_id);
    stw_be_p(rom + 0x12, 1);
    stl_be_p(rom + 0x14, 12345);        /* serial number */
    stw_be_p(rom + 0x18, 1990);
    stw_be_p(rom + 0x1a, 11);
    pstrcpy((char *)rom + 0x20, 16, board);
    pstrcpy((char *)rom + 0x30, 16, model);
    pstrcpy((char *)rom + 0x40, 16, family);
    pstrcpy((char *)rom + 0x50, 16, cpu);
    news_idrom_finish(out, rom);
}

/*
 * On the boards with an APbus the Ethernet port has a ROM of its own, with
 * the same layout, and that of the board has no MAC address.
 */
static inline void news_idrom_make_apbus(uint8_t *out, uint8_t *mac_out,
                                         const uint8_t *mac,
                                         uint16_t board_id,
                                         uint16_t model_id, uint32_t serial,
                                         const char *board, const char *model,
                                         const char *family, const char *cpu)
{
    static const uint8_t sony[6] = { 0x08, 0x00, 0x46 };
    uint8_t rom[NEWS_IDROM_SIZE / 2] = { 0xff };

    memcpy(rom + 0x08, sony, 6);
    stw_be_p(rom + 0x10, board_id);
    stw_be_p(rom + 0x12, model_id);
    stl_be_p(rom + 0x14, serial);
    stw_be_p(rom + 0x18, 1994);
    stw_be_p(rom + 0x1a, 6);
    pstrcpy((char *)rom + 0x20, 16, board);
    pstrcpy((char *)rom + 0x30, 16, model);
    pstrcpy((char *)rom + 0x40, 16, family);
    pstrcpy((char *)rom + 0x50, 16, cpu);
    news_idrom_finish(out, rom);

    memset(rom + 1, 0, sizeof(rom) - 1);
    memcpy(rom + 0x01, "EN1", 3);
    memcpy(rom + 0x08, mac, 6);
    stw_be_p(rom + 0x18, 1994);
    stw_be_p(rom + 0x1a, 6);
    news_idrom_finish(mac_out, rom);
}

#endif
