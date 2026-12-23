/*
 * System calls of IRIX programs that the machine answers itself
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MIPS_SGI_HOSTCALL_H
#define HW_MIPS_SGI_HOSTCALL_H

#include "target/mips/cpu-qom.h"

/* Take the host calls of @cpu's programs, and give them the host's OpenGL */
void sgi_hostcall_init(MIPSCPU *cpu);

#endif
