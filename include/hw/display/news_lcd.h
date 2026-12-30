/*
 * Sony NWS-3260 LCD panel. MMIO region 0: the video RAM.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_NEWS_LCD_H
#define HW_DISPLAY_NEWS_LCD_H

#include "hw/core/qdev.h"

#define TYPE_NEWS_LCD "news-lcd"

void news_lcd_set_enable(DeviceState *dev, bool on);
void news_lcd_set_dim(DeviceState *dev, bool on);

#endif
