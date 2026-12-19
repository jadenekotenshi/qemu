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
| The card's registers have 32-bit addresses. In 24-bit mode $FsF00000
| is $F00000, the VIA, so the driver switches to 32-bit mode for each
| access to the card and back after it. A call from 24-bit mode
| (MMU32Bit clear) sets CALL_24BIT: the card then strips the caller's
| pointers to 24 bits. A/UX keeps MMU32Bit set, and its _SwapMMUMode
| only returns 0.
| The gamma table is in the driver's storage in RAM, where callers in
| either mode can read it.
|
| Open tells the card which video sResource (resolution) the Slot
| Manager opened it for: the one PrimaryInit left. After the card does
| a cscSwitchMode to another resolution, the driver puts that one's
| sResource in the slot resource table in place of the old one, and in
| dCtlSlotId: the Display Manager's InitGDevice then reads the new size
| from it. A successful cscSavePreferredConfiguration also writes the
| resolution's sResource id to the slot's PRAM, byte vendorUse2, and the
| id of the card's list of resolutions to vendorUse3, for PrimaryInit at
| the next start. The card writes the list id in the driver's last word.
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
	.set	CALL_24BIT, 8		| bit: the caller is in 24-bit mode

	.set	ioTrap, 6		| parameter block
	.set	ioResult, 16
	.set	csCode, 26
	.set	csParam, 28
	.set	dCtlStorage, 20		| device control entry
	.set	dCtlRefNum, 24
	.set	dCtlSlot, 40
	.set	dCtlSlotId, 41
	.set	dCtlExtDev, 50

	.set	JIODone, 0x08FC		| low memory
	.set	MMU32Bit, 0x0CB2
	.set	JVBLTask, 0x0D28

	.set	SQSIZE, 16		| storage: the slot queue element,
	.set	GAMMA, SQSIZE		| then a linear gamma table
	.set	STORAGE, GAMMA + 12 + 256
	.set	cscGetGamma, 8
	.set	cscSwitchMode, 10
	.set	cscSavePref, 16		| cscSavePreferredConfiguration
	.set	csData, 2		| VDSwitchInfoRec

	.set	spResult, 0		| SpBlock
	.set	spsPointer, 4
	.set	spParamData, 24
	.set	spIOReserved, 36
	.set	spRefNum, 38
	.set	spSlot, 49
	.set	spID, 50
	.set	spExtDev, 51
	.set	SPSIZE, 56
	.set	sInsertSRTRec, 0x0A
	.set	sReadPRAMRec, 0x11
	.set	sPutPRAMRec, 0x12
	.set	sDeleteSRTRec, 0x31
	.set	vendorUse2, 3		| SPRAMRecord
	.set	vendorUse3, 4

	.set	sIQType, 6
	.set	true32b, 1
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

| Call the card: d0 = call, a0 = parameter block, a1 = DCE.
| Returns d0 = result, keeps the other registers. The DCE is read in
| the caller's mode: in 24-bit mode its address may have flags on top.
callcard:
	movem.l	d1-d2/a2,-(sp)
	move.l	d0,d1
	tst.b	MMU32Bit
	bne.s	1f
	bset	#CALL_24BIT,d1
1:	bsr.s	regs
	moveq	#true32b,d0
	.word	0xA05D			| _SwapMMUMode
	move.b	d0,d2			| the mode to go back to
	move.l	a0,R_PB(a2)
	move.l	d1,R_CALL(a2)
	move.l	R_RESULT(a2),d1
	move.b	d2,d0
	.word	0xA05D			| _SwapMMUMode: back
	move.l	d1,d0
	movem.l	(sp)+,d1-d2/a2
	rts

| Open: install the slot interrupt handler, then open the card
open:
	movem.l	d1-d2/a0-a2,-(sp)
	move.l	#STORAGE,d0
	.word	0xA71E			| _NewPtrSysClear
	tst.w	d0
	bne.s	open_fail
	movea.l	12(sp),a1
	move.l	a0,dCtlStorage(a1)
	lea	GAMMA(a0),a2
	move.w	#1,6(a2)		| gChanCnt
	move.w	#256,8(a2)		| gDataCnt
	move.w	#8,10(a2)		| gDataWidth
	lea	12(a2),a2
	moveq	#0,d0
1:	move.b	d0,(a2)+		| gData: 0 to 255
	addq.b	#1,d0
	bne.s	1b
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
	moveq	#0,d0
	move.b	dCtlSlotId(a1),d0	| the video sResource, in bits 16-23
	swap	d0
	addq.l	#CALL_OPEN,d0
	bsr.w	callcard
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
	moveq	#CALL_CONTROL,d0
	bsr.w	callcard
	tst.w	d0
	bne.s	done_io
	cmpi.w	#cscSwitchMode,csCode(a0)
	bne.s	1f
	bsr.w	switchsrt
	bra.s	done_io
1:	cmpi.w	#cscSavePref,csCode(a0)
	bne.s	done_io
	bsr.w	savepref
	bra.s	done_io
stat:
	cmpi.w	#cscGetGamma,csCode(a0)
	beq.w	getgamma
	moveq	#CALL_STATUS,d0
	bsr.w	callcard
done_io:
	move.w	d0,ioResult(a0)
	btst	#1,ioTrap(a0)		| noQueueBit (bit 9): immediate call
	bne.s	1f
	move.l	JIODone,-(sp)
1:	rts

| The card switched to the resolution in csData of the VDSwitchInfoRec:
| put its sResource in the slot resource table in place of the old one.
| a0 = parameter block, a1 = DCE; keeps all registers.
switchsrt:
	movem.l	d0-d1/a0/a2,-(sp)
	movea.l	csParam(a0),a2
	move.l	csData(a2),d1		| the new sResource id
	cmp.b	dCtlSlotId(a1),d1
	beq.s	1f
	lea	-SPSIZE(sp),sp
	movea.l	sp,a0
	move.b	dCtlSlot(a1),spSlot(a0)
	move.b	dCtlSlotId(a1),spID(a0)
	move.b	dCtlExtDev(a1),spExtDev(a0)
	moveq	#sDeleteSRTRec,d0
	.word	0xA06E			| _SlotManager
	movea.l	sp,a0
	move.b	dCtlSlot(a1),spSlot(a0)
	move.b	d1,spID(a0)
	move.b	dCtlExtDev(a1),spExtDev(a0)
	move.w	dCtlRefNum(a1),spRefNum(a0)
	clr.w	spIOReserved(a0)
	clr.l	spsPointer(a0)		| find it in the declaration ROM
	clr.l	spParamData(a0)		| enabled
	moveq	#sInsertSRTRec,d0
	.word	0xA06E			| _SlotManager
	move.b	d1,dCtlSlotId(a1)
	lea	SPSIZE(sp),sp
1:	movem.l	(sp)+,d0-d1/a0/a2
	rts

| The resolution for the next start: csData of the VDSwitchInfoRec
| (the card checked it) to the slot's PRAM, byte vendorUse2.
| a0 = parameter block, a1 = DCE; keeps all registers.
savepref:
	movem.l	d0-d2/a0-a2,-(sp)
	movea.l	csParam(a0),a2
	move.l	csData(a2),d1		| the sResource id
	move.b	dCtlSlot(a1),d2
	lea	-SPSIZE-8(sp),sp	| an SpBlock, then the SPRAMRecord
	lea	SPSIZE(sp),a2
	movea.l	sp,a0
	move.l	a2,spResult(a0)		| SReadPRAMRec: the buffer
	move.b	d2,spSlot(a0)
	moveq	#sReadPRAMRec,d0
	.word	0xA06E			| _SlotManager
	tst.w	d0
	bne.s	1f
	move.b	d1,vendorUse2(a2)
	move.b	listid+1(pc),vendorUse3(a2)
	movea.l	sp,a0
	move.l	a2,spsPointer(a0)	| SPutPRAMRec: the new record
	move.b	d2,spSlot(a0)
	moveq	#sPutPRAMRec,d0
	.word	0xA06E			| _SlotManager
1:	lea	SPSIZE+8(sp),sp
	movem.l	(sp)+,d0-d2/a0-a2
	rts

| GetGamma: the table in the storage
getgamma:
	move.l	a2,-(sp)
	movea.l	csParam(a0),a2
	move.l	dCtlStorage(a1),d0
	addi.l	#GAMMA,d0
	move.l	d0,(a2)
	movea.l	(sp)+,a2
	moveq	#0,d0
	bra.w	done_io

| Close: close the card, remove the interrupt handler
close:
	movem.l	d1-d2/a0-a2,-(sp)
	moveq	#CALL_CLOSE,d0
	bsr.w	callcard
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
	move.l	d1,-(sp)
	moveq	#true32b,d0
	.word	0xA05D			| _SwapMMUMode
	move.l	d0,d1			| the mode it was in
	moveq	#1,d0
	and.l	R_ISR(a1),d0
	beq.s	1f
	move.l	d0,R_ISR(a1)		| acknowledge
1:	exg	d0,d1
	.word	0xA05D			| _SwapMMUMode: back
	move.l	d1,d0
	move.l	(sp)+,d1
	tst.l	d0
	beq.s	2f
	move.l	a1,d0
	rol.l	#8,d0
	and.l	#0x0F,d0		| slot number
	movea.l	JVBLTask,a0
	jsr	(a0)
	moveq	#1,d0
2:	rts

	.balign	2
listid:	.word	0			| the card writes the list id here
