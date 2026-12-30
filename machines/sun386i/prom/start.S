/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sun386i boot PROM: reset, paging, interrupt entries, the idle hook.
 */

#define CS_SEL          0x08
#define DS_SEL          0x10
#define PDIR            0x14000         /* physical */
#define EARLY_STACK     0x5000
#define BOOT_STACK      0x33fff0        /* clear of all that /boot loads */

    /* ---- the last bytes of the address space ---- */

    .section .reset16, "ax"
    .code16
start16:
    cli
    cld
    lgdtl   %cs:(gdt_ptr - 0xffff0000)
    movl    %cr0, %eax
    orl     $1, %eax
    movl    %eax, %cr0
    ljmpl   $CS_SEL, $start32
    .balign 4
gdt_ptr:
    .word   gdt_end - gdt - 1
    .long   gdt

    /*
     * The Ethernet chip reads its first pointers from the end of the PROM:
     * the SCP at 0xfffff6 gives the ISCP, that gives the SCB at 0x100.
     */
    .section .iscp, "a"
    .byte   1, 0                        /* busy */
    .word   0x0100                      /* SCB offset */
    .long   0                           /* SCB base */

    .section .vector, "ax"
    .code16
    jmp     start16
    .org    6
    .word   0                           /* SCP: a 16-bit bus */
    .word   0, 0
    .long   0xffffe0                    /* the ISCP */

    /* ---- 32-bit code ---- */

    .section .rodata
    .balign 8
    /* the accessed bits are set: the table is in the PROM */
gdt:
    .quad   0
    .quad   0x00cf9b000000ffff          /* code */
    .quad   0x00cf93000000ffff          /* data */
gdt_end:

    .text
    .code32
    .globl  start32
start32:
    movw    $DS_SEL, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movw    %ax, %fs
    movw    %ax, %gs
    movl    $EARLY_STACK, %esp
    call    early                       /* RAM size, page tables */
    movl    %eax, %esi
    movl    $PDIR, %eax
    movl    %eax, %cr3
    movl    %cr0, %eax
    orl     $0x80000020, %eax           /* PG; NE: the 387 traps to 16 */
    movl    %eax, %cr0
    jmp     1f
1:
    xorl    %eax, %eax
    movl    $__bss_start, %edi
    movl    $__bss_end, %ecx
    subl    %edi, %ecx
    shrl    $2, %ecx
    rep stosl
    movl    $BOOT_STACK, %esp
    pushl   %esi
    call    prom_main
2:  hlt
    jmp     2b

    /* go_boot(entry): run a boot block on the boot stack */
    .globl  go_boot
go_boot:
    movl    4(%esp), %eax
    movl    $BOOT_STACK, %esp
    call    *%eax
    jmp     boot_returned

    /* ---- interrupts and exceptions ---- */

    .globl  isr_none, isr_clock, isr_floppy
isr_none:
    iret

isr_clock:
    pushal
    cld
    call    tickhand
    popal
    iret

isr_floppy:
    orl     $0x80, v_interrupt_word
    iret

    .macro  trap n, code
trap\n:
    .if \code == 0
    pushl   $0
    .endif
    pushl   $\n
    jmp     trap_common
    .endm

    trap    0, 0
    trap    1, 0
    trap    2, 0
    trap    3, 0
    trap    4, 0
    trap    5, 0
    trap    6, 0
    trap    7, 0
    trap    8, 1
    trap    9, 0
    trap    10, 1
    trap    11, 1
    trap    12, 1
    trap    13, 1
    trap    14, 1
    trap    15, 0
    trap    16, 0

trap_common:
    pushal
    cld
    pushl   %esp
    call    trap
3:  hlt
    jmp     3b

    .section .rodata
    .globl  trap_table
trap_table:
    .long   trap0, trap1, trap2, trap3, trap4, trap5, trap6, trap7, trap8
    .long   trap9, trap10, trap11, trap12, trap13, trap14, trap15, trap16

    /* ---- the idle hook, see idle.c ---- */

    .text
    .globl  idle_hook
idle_hook:
    call    *idle_spl0
    cli
    movl    idle_whichqs, %eax
    cmpl    $0, (%eax)
    jne     4f
    movl    idle_qrunflag, %eax
    testb   $1, (%eax)
    jne     4f
    sti                                 /* takes effect after the hlt */
    hlt
    ret
4:  sti
    ret
