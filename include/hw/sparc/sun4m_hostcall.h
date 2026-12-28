/*
 * Calls of user programs that the sun4m machines answer themselves
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_SPARC_SUN4M_HOSTCALL_H
#define HW_SPARC_SUN4M_HOSTCALL_H

#include "target/sparc/cpu-qom.h"

/* Take the host calls of @cpu's programs, and give them the host's OpenGL */
void sun4m_hostcall_init(SPARCCPU *cpu);

#endif
