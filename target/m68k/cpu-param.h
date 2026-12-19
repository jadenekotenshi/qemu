/*
 * m68k cpu parameters for qemu.
 *
 * Copyright (c) 2005-2007 CodeSourcery
 * Copyright (c) 2026 Natalia Portillo <claunia@claunia.com>
 * SPDX-License-Identifier: LGPL-2.0-or-later
 */

#ifndef M68K_CPU_PARAM_H
#define M68K_CPU_PARAM_H

/*
 * Coldfire Linux uses 8k pages
 * and m68k linux uses 4k pages
 * use the smallest one
 */
#ifdef CONFIG_USER_ONLY
# define TARGET_PAGE_BITS 12
#else
/*
 * The Apple Lisa's MMU maps segments in 512-byte steps: its machine asks
 * for pages that small.  The others keep 4K pages.
 */
# define TARGET_PAGE_BITS_VARY
# define TARGET_PAGE_BITS_LEGACY 12
#endif
#define TARGET_VIRT_ADDR_SPACE_BITS 32

#endif
