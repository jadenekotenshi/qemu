/*
 * Sony NEWS keyboard and mouse interface
 *
 * MMIO region 0: eight byte registers; with the property "m68k" they are the
 * keyboard's, and region 1 has eight for the mouse; with "apbus" they are
 * eighteen words. Interrupts: 0 keyboard,
 * 1 mouse.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_INPUT_NEWS_HID_H
#define HW_INPUT_NEWS_HID_H

#define TYPE_NEWS_HID "news-hid"

#endif
