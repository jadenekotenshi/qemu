/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * NWS-4000 monitor: reset, exceptions, and what C cannot do.
 */

#define SR_BEV          0x00400000
#define SR_CU           0x30000000      /* CP0, FPU */

#define RAM_SIZE        0xbf3d0004
#define DATA_PAGES      0xffe00000      /* the odd page of 1 MB is ours */
#define PAGE_1M         0x001fe000
#define ENTRY_GLOBAL    0x01
#define ENTRY_OURS      0x1f            /* cached, dirty, valid, global */
#define TLB_SIZE        48
#define STACK           0xffffffe0

        .set    noreorder
        .set    noat

        .section .vectors, "ax"
        .globl  reset
reset:
        b       start
        nop
        .org    0x200                   /* TLB refill */
        b       exception
        nop
        .org    0x280                   /* the same with 64-bit addresses */
        b       exception
        nop
        .org    0x300                   /* cache error */
        b       exception
        nop
        .org    0x380                   /* all others */
exception:
        la      $k0, probing
        lw      $k0, 0($k0)
        beqz    $k0, 1f
        nop
        la      $k0, probe_failed
        mtc0    $k0, $14
        nop
        nop
        eret
1:
        move    $a3, $sp
        mfc0    $a0, $13                /* Cause */
        mfc0    $a1, $14                /* EPC */
        mfc0    $a2, $8                 /* BadVAddr */
        li      $sp, STACK - 32
        sw      $ra, 16($sp)
        li      $k0, SR_BEV | SR_CU
        mtc0    $k0, $12
        nop
        nop
        la      $k0, trap
        jr      $k0
        nop

        .text
start:
        li      $t0, SR_BEV | SR_CU
        mtc0    $t0, $12
        mtc0    $zero, $13

        jal     map_data
        nop

        la      $t0, __bss_start
        la      $t1, __bss_end
1:
        sw      $zero, 0($t0)
        addiu   $t0, $t0, 4
        bne     $t0, $t1, 1b
        nop

        li      $sp, STACK - 32
        la      $t0, monitor
        jalr    $t0
        nop
        b       reset
        nop

/* The TLB: entry 0 is the last megabyte of RAM at 0xfff00000 */
map_data:
        /* no other entry of the TLB may match */
        mtc0    $zero, $5
        mtc0    $zero, $6
        mtc0    $zero, $2
        mtc0    $zero, $3
        li      $t0, 0x80000000
        li      $t1, TLB_SIZE - 1
1:
        mtc0    $t0, $10
        mtc0    $t1, $0
        nop
        nop
        tlbwi
        addiu   $t0, $t0, 0x2000
        bgtz    $t1, 1b
        addiu   $t1, $t1, -1

        li      $t0, RAM_SIZE
        lw      $t0, 0($t0)
        lui     $t1, 0x10
        subu    $t0, $t0, $t1
        srl     $t0, $t0, 6
        ori     $t0, $t0, ENTRY_OURS
        li      $t1, DATA_PAGES
        mtc0    $t1, $10
        li      $t1, ENTRY_GLOBAL
        mtc0    $t1, $2
        mtc0    $t0, $3
        li      $t1, PAGE_1M
        mtc0    $t1, $5
        mtc0    $zero, $0
        nop
        nop
        tlbwi
        li      $t1, 1
        mtc0    $t1, $6
        mtc0    $zero, $5
        nop
        nop
        jr      $ra
        nop

/* Back to the prompt from a program: restart(code). It may have changed the TLB. */
        .globl  restart
restart:
        li      $t0, SR_BEV | SR_CU
        mtc0    $t0, $12
        nop
        nop
        jal     map_data
        nop
        li      $sp, STACK - 32
        la      $t0, returned
        jr      $t0
        nop

/*
 * int start_program(howto, device, argc, argv, sysinfo, entry): the
 * programs take their arguments as this does
 */
        .globl  start_program
start_program:
        lw      $t0, 20($sp)
        addiu   $sp, $sp, -32
        sw      $ra, 28($sp)
        lw      $t1, 48($sp)
        jalr    $t0
        sw      $t1, 16($sp)
        lw      $ra, 28($sp)
        jr      $ra
        addiu   $sp, $sp, 32

/* int probe(addr, size): 0 if a read there does not trap */
        .globl  probe
probe:
        la      $t0, probing
        li      $t1, 1
        sw      $t1, 0($t0)
        beq     $a1, $t1, 1f
        li      $t1, 2
        beq     $a1, $t1, 2f
        nop
        b       3f
        lw      $zero, 0($a0)
1:
        b       3f
        lbu     $zero, 0($a0)
2:
        lhu     $zero, 0($a0)
3:
        nop
        nop
        sw      $zero, 0($t0)
        jr      $ra
        move    $v0, $zero
probe_failed:
        la      $t0, probing
        sw      $zero, 0($t0)
        jr      $ra
        li      $v0, 1

        .comm   probing, 4, 4
