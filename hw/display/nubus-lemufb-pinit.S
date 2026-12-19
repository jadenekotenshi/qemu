| SPDX-License-Identifier: GPL-2.0-or-later
|
| PrimaryInit of the LEMU NuBus frame buffer card. The Slot Manager runs
| it at startup, from the card's Declaration ROM, before Mac OS opens
| the video driver.
|
| The ROM has a video sResource for each resolution, ids 128 and up; 128
| is the card's start size. The slot's PRAM, byte vendorUse2, has the
| id of the one to use, as the driver saved it, and vendorUse3 the id of
| the card's list of resolutions then. If the list is another one now
| (a new start size or list), or the PRAM was cleared, the start size
| is used. PrimaryInit removes the other video sResources from the slot
| resource table, so Mac OS opens one screen. The driver puts another
| one in when the Display Manager switches the resolution.
|
| The card writes the count of video sResources and the list id in the
| last two words.
| a0 = SEBlock. Only Slot Manager calls: works in 24- and 32-bit mode.
|
| Build: see nubus-lemufb-drvr.sh.

	.set	seSlot, 0		| SEBlock
	.set	seStatus, 2

	.set	spResult, 0		| SpBlock
	.set	spSlot, 49
	.set	spID, 50
	.set	spExtDev, 51
	.set	SPSIZE, 56
	.set	sReadPRAMRec, 0x11
	.set	sDeleteSRTRec, 0x31
	.set	vendorUse2, 3		| SPRAMRecord
	.set	vendorUse3, 4

	.set	FIRST, 128		| the first video sResource

	.text
pinit:
	movem.l	d0-d4/a0-a2,-(sp)
	movea.l	a0,a2			| SEBlock
	move.b	seSlot(a2),d2
	lea	-SPSIZE-8(sp),sp	| an SpBlock, then the SPRAMRecord
	movea.l	sp,a0
	lea	SPSIZE(sp),a1
	move.l	a1,spResult(a0)		| SReadPRAMRec: the buffer
	move.b	d2,spSlot(a0)
	moveq	#sReadPRAMRec,d0
	.word	0xA06E			| _SlotManager
	moveq	#0,d1
	tst.w	d0
	bne.s	1f
	move.b	SPSIZE+vendorUse3(sp),d0
	cmp.b	listid+1(pc),d0
	bne.s	1f			| saved for another list
	move.b	SPSIZE+vendorUse2(sp),d1
1:	move.w	nres(pc),d3
	subi.b	#FIRST,d1		| the index of the one to keep
	cmp.b	d3,d1
	blo.s	2f
	moveq	#0,d1			| none valid: the start size
2:	moveq	#0,d4
3:	cmp.b	d1,d4
	beq.s	4f
	movea.l	sp,a0
	move.b	d2,spSlot(a0)
	move.b	d4,d0
	addi.b	#FIRST,d0
	move.b	d0,spID(a0)
	clr.b	spExtDev(a0)
	moveq	#sDeleteSRTRec,d0
	.word	0xA06E			| _SlotManager
4:	addq.b	#1,d4
	cmp.b	d3,d4
	blo.s	3b
	lea	SPSIZE+8(sp),sp
	move.w	#1,seStatus(a2)
	movem.l	(sp)+,d0-d4/a0-a2
	rts

	.balign	2
nres:	.word	0			| the card writes the count here,
listid:	.word	0			| and the list id
