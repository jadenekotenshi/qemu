| SPDX-License-Identifier: GPL-2.0-or-later
|
| Mac OS video driver (DRVR) of the LEMU NuBus frame buffer card.
| The card's Declaration ROM carries it; the Slot Manager copies it to
| the system heap, so all code is position independent.
|
| The driver only passes each call to the card: it writes the address
| of the parameter block to the card and starts the call there. QEMU
| does the work (hw/display/nubus-lemufb.c) and returns the result.
| The VBL interrupt handler acknowledges the card and runs the VBL
| tasks of the slot.
|
| Build: m68k-linux-gnu-as -m68020 --register-prefix-optional
|        then objcopy -O binary; see nubus-lemufb-drvr.sh.

	.set	R_PB, 0x04		| card registers, at slot base + 0xF00000
	.set	R_CALL, 0x08
	.set	R_RESULT, 0x0C
	.set	R_ISR, 0x10

	.set	CALL_OPEN, 1
	.set	CALL_CONTROL, 2
	.set	CALL_STATUS, 3
	.set	CALL_CLOSE, 4

	.set	ioTrap, 6		| parameter block
	.set	ioResult, 16
	.set	dCtlStorage, 20		| device control entry
	.set	dCtlSlot, 40

	.set	JIODone, 0x08FC		| low memory vectors
	.set	JVBLTask, 0x0D28

	.set	sIQType, 6
	.set	openErr, -23
	.set	controlErr, -17

	.text
drvr:
	.word	0x4C00			| dNeedLock, dStatEnable, dCtlEnable
	.word	0			| drvrDelay
	.word	0			| drvrEMask
	.word	0			| drvrMenu
	.word	open-drvr
	.word	prime-drvr
	.word	ctl-drvr
	.word	stat-drvr
	.word	close-drvr
	.byte	22
	.ascii	".Display_Video_LEMU_FB"
	.balign	2

| a1 = DCE; returns a2 = card registers ($FsF00000); uses d0
regs:
	moveq	#0,d0
	move.b	dCtlSlot(a1),d0
	ror.l	#8,d0
	or.l	#0xF0F00000,d0
	movea.l	d0,a2
	rts

| Open: install the slot interrupt handler, then open the card
open:
	movem.l	d1-d2/a0-a2,-(sp)
	moveq	#16,d0
	.word	0xA71E			| _NewPtrSysClear
	tst.w	d0
	bne.s	open_fail
	movea.l	12(sp),a1
	move.l	a0,dCtlStorage(a1)
	move.w	#sIQType,4(a0)		| SQType
	move.w	#100,6(a0)		| SQPrio
	lea	vblint(pc),a2
	move.l	a2,8(a0)		| SQAddr
	bsr.w	regs
	move.l	a2,12(a0)		| SQParm = card registers
	moveq	#0,d0
	move.b	dCtlSlot(a1),d0
	.word	0xA075			| _SIntInstall
	tst.w	d0
	bne.s	open_fail
	movea.l	8(sp),a0
	movea.l	12(sp),a1
	bsr.w	regs
	move.l	a0,R_PB(a2)
	moveq	#CALL_OPEN,d0
	move.l	d0,R_CALL(a2)
	move.l	R_RESULT(a2),d0
open_done:
	movem.l	(sp)+,d1-d2/a0-a2
	rts
open_fail:
	moveq	#openErr,d0
	bra.s	open_done

| Prime: the card has no read or write
prime:
	moveq	#controlErr,d0
	bra.s	done_io

| Control and Status: the card does the call
ctl:
	move.l	a2,-(sp)
	bsr.w	regs
	move.l	a0,R_PB(a2)
	moveq	#CALL_CONTROL,d0
	bra.s	call
stat:
	move.l	a2,-(sp)
	bsr.w	regs
	move.l	a0,R_PB(a2)
	moveq	#CALL_STATUS,d0
call:
	move.l	d0,R_CALL(a2)
	move.l	R_RESULT(a2),d0
	movea.l	(sp)+,a2
done_io:
	move.w	d0,ioResult(a0)
	btst	#1,ioTrap(a0)		| noQueueBit (bit 9): immediate call
	bne.s	1f
	move.l	JIODone,-(sp)
1:	rts

| Close: close the card, remove the interrupt handler
close:
	movem.l	d1-d2/a0-a2,-(sp)
	bsr.w	regs
	move.l	a0,R_PB(a2)
	moveq	#CALL_CLOSE,d0
	move.l	d0,R_CALL(a2)
	movea.l	dCtlStorage(a1),a0
	moveq	#0,d0
	move.b	dCtlSlot(a1),d0
	.word	0xA076			| _SIntRemove
	movea.l	12(sp),a1
	movea.l	dCtlStorage(a1),a0
	.word	0xA01F			| _DisposePtr
	moveq	#0,d0
	movem.l	(sp)+,d1-d2/a0-a2
	rts

| Slot interrupt: a1 = SQParm = card registers
vblint:
	move.l	R_ISR(a1),d0
	btst	#0,d0
	beq.s	1f
	moveq	#1,d0
	move.l	d0,R_ISR(a1)		| acknowledge
	move.l	a1,d0
	rol.l	#8,d0
	and.l	#0x0F,d0		| slot number
	movea.l	JVBLTask,a0
	jsr	(a0)
	moveq	#1,d0
	rts
1:	moveq	#0,d0
	rts
