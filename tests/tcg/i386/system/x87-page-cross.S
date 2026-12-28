/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * x87 80-bit loads and stores that cross a page, where the two pages
 * are not next to each other in physical memory.  The part after the
 * page boundary must go to the second page, and not to the physical
 * page that follows the first one.
 */

        .set    PHYS1, 0x300000         /* mapped at VIRT */
        .set    AFTER, 0x301000         /* follows PHYS1; not mapped there */
        .set    PHYS2, 0x310000         /* mapped at VIRT + 0x1000 */
        .set    VIRT,  0x400000
        .set    MARK,  0xdeadbeef

        .code32
        .section .text

main:
        /* Identity-map the first 4 MB, and the two pages at VIRT */
        xor     %ecx, %ecx
1:      mov     %ecx, %eax
        shl     $12, %eax
        or      $3, %eax
        mov     %eax, ptab0(,%ecx,4)
        inc     %ecx
        cmp     $1024, %ecx
        jne     1b
        movl    $PHYS1 + 3, ptab1
        movl    $PHYS2 + 3, ptab1 + 4
        movl    $ptab0 + 3, pdir
        movl    $ptab1 + 3, pdir + 4
        mov     $pdir, %eax
        mov     %eax, %cr3
        mov     %cr0, %eax
        and     $~0xc, %eax             /* no EM, no TS */
        or      $0x80000000, %eax
        mov     %eax, %cr0
        fninit

        /* The value in one piece, to compare with */
        fldpi
        fstpt   whole

        /* %ebx: how many of the ten bytes are in the first page */
        mov     $1, %ebx
next:
        mov     $VIRT + 0x1000, %edx
        sub     %ebx, %edx

        movl    $MARK, AFTER
        movl    $MARK, AFTER + 4
        movl    $MARK, AFTER + 8
        fldpi
        fstpt   (%edx)
        mov     $1, %eax
        cmpl    $MARK, AFTER
        jne     fail
        cmpl    $MARK, AFTER + 4
        jne     fail
        cmpl    $MARK, AFTER + 8
        jne     fail

        mov     $2, %eax
        mov     $whole, %esi
        mov     %edx, %edi
        mov     $10, %ecx
        repe cmpsb
        jne     fail

        fldt    (%edx)
        fstpt   again
        mov     $3, %eax
        mov     $whole, %esi
        mov     $again, %edi
        mov     $10, %ecx
        repe cmpsb
        jne     fail

        inc     %ebx
        cmp     $10, %ebx
        jne     next
        xor     %eax, %eax
fail:
        mov     %cr0, %edx
        and     $0x7fffffff, %edx
        mov     %edx, %cr0
        ret

        .globl  main
        .type   main, @function
        .size   main, . - main

        .section .bss
        .align  4096
pdir:   .space  4096
ptab0:  .space  4096
ptab1:  .space  4096
whole:  .space  16
again:  .space  16
