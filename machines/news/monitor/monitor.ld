/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The ROM is at 0x1fc00000, 64 KB, and runs from KSEG0. The variables are in
 * the last 256 KB of RAM. A TLB entry has the last megabyte at 0xfff00000;
 * the kernel of NEWS-OS makes the same entry again.
 */
OUTPUT_ARCH(mips)
ENTRY(reset)
SECTIONS
{
    . = 0x9fc00000;
    .text : { KEEP(*(.vectors)) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    __rom_end = .;
    .last 0x9fc0fffc : { LONG(0x4e573430) }     /* fills the ROM */

    .bss 0xfffc0000 (NOLOAD) : {
        __bss_start = .;
        *(.bss.dma_map)                 /* 8 KB, on an 8 KB boundary */
        *(.bss.bounce)                  /* 64 KB */
        *(.bss .bss.* .sbss .sbss.* COMMON)
        . = ALIGN(8);
        __bss_end = .;
    }

    .data : { *(.data .data.* .sdata .sdata.*) }
    /DISCARD/ : {
        *(.note*) *(.comment) *(.eh_frame*) *(.reginfo) *(.MIPS.*) *(.pdr)
        *(.gnu.attributes) *(.mdebug*) *(.gptab*)
    }

    ASSERT(SIZEOF(.data) == 0, "the ROM has no place for initialised data")
    ASSERT(__rom_end <= 0x9fc0fffc, "the ROM is full")
    ASSERT(__bss_end <= 0xffffc000, "too many variables")
}
