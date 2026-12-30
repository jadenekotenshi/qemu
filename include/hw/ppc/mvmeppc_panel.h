/*
 * Motorola MVME1603/MVME1604 front panel LEDs
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_PPC_MVMEPPC_PANEL_H
#define HW_PPC_MVMEPPC_PANEL_H

/* The six LEDs, in the order they appear on the front panel */
#define MVMEPPC_LED_CHS     0
#define MVMEPPC_LED_BFL     1
#define MVMEPPC_LED_CPU     2
#define MVMEPPC_LED_PCI     3
#define MVMEPPC_LED_FUS     4
#define MVMEPPC_LED_SYS     5
#define MVMEPPC_LED_COUNT   6

#define TYPE_MVMEPPC_PANEL "mvmeppc-panel"

#endif /* HW_PPC_MVMEPPC_PANEL_H */
