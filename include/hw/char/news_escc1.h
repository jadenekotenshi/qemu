/*
 * Serial ports of the Sony NEWS workstations with an APbus: WSC-ESCC1
 *
 * MMIO region 0: the 1 MiB window of the chip. Interrupts: 0 the serial
 * chip, 1 the FIFOs. Properties: chrA, the first port, and chrB.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_CHAR_NEWS_ESCC1_H
#define HW_CHAR_NEWS_ESCC1_H

#define TYPE_NEWS_ESCC1 "news-escc1"

#endif
