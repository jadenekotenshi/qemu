/*
 * OpenGL for guest programs: a host that hostgl has no contexts for
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hostgl-int.h"

const HostGLBackend *hostgl_native_backend(void)
{
    return NULL;
}
