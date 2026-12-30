/*
 * Driver in the ROM of the "news-dsc32" card, for the monitor of the NEWS
 * NWS-5000X
 *
 * The monitor loads it into RAM (an ELF object that it relocates itself) and
 * draws its console with it. It only hands the arguments to registers of the
 * emulated card, see dsc32_text().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define CARD            0xb4900000
#define TEXT_ARGS       0x3800
#define TEXT_COMMAND    0x3820
#define TEXT_OPEN       1

#define ARG_FIRST       32              /* columns, in the monitor's struct */
#define ARG_BYTES       32

#define CMD_INFO        3100
#define CMDS            7

        .set    noreorder
        .set    nomacro
        .set    noat
        .text

/* the monitor's table of 16 functions; zero: there is none */
        .word   0, 0, 0, 0, 0, 0, 0, 0
        .word   open, 0, 0, 0, ioctl, 0, 0, 0

open:
        lui     $3, %hi(CARD)
        addiu   $8, $0, TEXT_OPEN
        sw      $8, TEXT_COMMAND($3)
        jr      $31
        addu    $2, $0, $0

/* ioctl(controller, unit, command, arguments) */
ioctl:
        addiu   $8, $6, -CMD_INFO
        sltiu   $8, $8, CMDS
        beq     $8, $0, 3f
        addiu   $2, $0, -1

        lui     $3, %hi(CARD)
        ori     $3, $3, TEXT_ARGS
        addiu   $8, $0, ARG_BYTES
1:
        addiu   $8, $8, -4
        addu    $9, $7, $8
        lw      $10, ARG_FIRST($9)
        addu    $11, $3, $8
        bne     $8, $0, 1b
        sw      $10, 0($11)

        sw      $6, TEXT_COMMAND - TEXT_ARGS($3)
        addiu   $8, $6, -CMD_INFO
        bne     $8, $0, 2f
        nop
        /* columns and rows */
        lw      $9, 0($3)
        lw      $10, 4($3)
        nop
        sw      $9, ARG_FIRST($7)
        sw      $10, ARG_FIRST + 4($7)
2:
        addu    $2, $0, $0
3:
        jr      $31
        nop
