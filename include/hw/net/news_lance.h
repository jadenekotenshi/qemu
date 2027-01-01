/*
 * Ethernet of the Sony NEWS workstations: an Am7990 with RAM of its own
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_NEWS_LANCE_H
#define HW_NET_NEWS_LANCE_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

/* MMIO: 0 the chip's two registers, 1 its RAM, of the size "ram-size" */
#define TYPE_NEWS_LANCE "news-lance"
OBJECT_DECLARE_SIMPLE_TYPE(NewsLanceState, NEWS_LANCE)

/* the MAC address, for the ID ROM of the board */
const uint8_t *news_lance_mac(NewsLanceState *s);

#endif
