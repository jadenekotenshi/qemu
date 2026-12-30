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

#define NEWS_IDROM_SIZE 256

/* Each byte becomes two, with four bits in the low half */
static inline void news_idrom_spread(uint8_t *out, const uint8_t *rom)
{
    int i;

    for (i = 0; i < NEWS_IDROM_SIZE / 2; i++) {
        out[2 * i] = 0xf0 | (rom[i] >> 4);
        out[2 * i + 1] = 0xf0 | (rom[i] & 0x0f);
    }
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

static inline void news_idrom_make(uint8_t *out, const uint8_t *mac,
                                   uint16_t board_id, const char *board,
                                   const char *model, const char *family,
                                   const char *cpu)
{
    uint8_t rom[NEWS_IDROM_SIZE / 2] = { 0xff };
    uint32_t sum = 0;
    int i;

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
    for (i = 0; i < 0x7c; i += 4) {
        sum += ldl_be_p(rom + i);
    }
    stl_be_p(rom + 0x7c, -sum);
    news_idrom_spread(out, rom);
}

#endif
