/*
 * Start a machine with a PCI bus for a qtest: the PC on x86, pseries on
 * ppc64, so that a test in qtests_pci finds its device on both
 *
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TESTS_QTEST_PCI_BOOT_H
#define TESTS_QTEST_PCI_BOOT_H

#include "libqos/libqos-pc.h"
#include "libqos/libqos-spapr.h"

static inline QOSState *pci_boot(const char *cmdline_fmt, ...)
    G_GNUC_PRINTF(1, 2);

static inline QOSState *pci_boot(const char *cmdline_fmt, ...)
{
    const char *arch = qtest_get_arch();
    QOSState *qs;
    va_list ap;

    va_start(ap, cmdline_fmt);
    if (strcmp(arch, "ppc64") == 0) {
        qs = qtest_spapr_vboot(cmdline_fmt, ap);
    } else {
        qs = qtest_pc_vboot(cmdline_fmt, ap);
    }
    va_end(ap);
    return qs;
}

#endif
