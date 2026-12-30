/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The PROM is at 0xfffe0000, 128 KB.  Its variables are in the first pages
 * of RAM, which it maps at 0xfffd0000; there they stay when the kernel has
 * its own page tables.  0x100 is the SCB of the Ethernet chip and 0x180
 * holds what outlives a reset.
 */
ENTRY(start32)
SECTIONS
{
    . = 0xfffe0000;
    .text : { KEEP(*(.romvec)) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    __rom_end = .;

    .reset16 0xffffff00 : { KEEP(*(.reset16)) }
    .iscp 0xffffffe0 : { KEEP(*(.iscp)) }
    .vector 0xfffffff0 : { KEEP(*(.vector)) }

    .bss 0xfffd0200 (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(4);
        __bss_end = .;
    }

    .data : { *(.data .data.*) }
    /DISCARD/ : { *(.note*) *(.comment) *(.eh_frame*) *(.llvm*) }

    ASSERT(SIZEOF(.data) == 0, "the PROM has no place for initialised data")
    ASSERT(__rom_end <= 0xffffff00, "the PROM is full")
    ASSERT(__bss_end <= 0xfffd5000, "too many variables")
}
