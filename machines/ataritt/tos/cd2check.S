| CD2CHECK.PRG: put it first in \AUTO. If a Crazy Dots II (ET4000 at VME
| 0xFEBF0000) answers, it turns REDIRECT.PRG and SLCT_DEV.PRG on, else it
| turns them off (renames them to .PRX), so one disk boots with and without
| the card.
	.text
	.globl	_start
_start:
	pea	probe(%pc)
	move.w	#38,-(%sp)		| Supexec
	trap	#14
	addq.l	#6,%sp
	tst.l	%d0
	beq.s	nocard
	pea	m_on(%pc)
	move.w	#9,-(%sp)		| Cconws
	trap	#1
	addq.l	#6,%sp
	lea	redir_x(%pc),%a3
	lea	redir_p(%pc),%a4
	bsr.s	rename
	lea	slct_x(%pc),%a3
	lea	slct_p(%pc),%a4
	bsr.s	rename
	bra.s	quit
nocard:
	pea	m_off(%pc)
	move.w	#9,-(%sp)
	trap	#1
	addq.l	#6,%sp
	lea	redir_p(%pc),%a3
	lea	redir_x(%pc),%a4
	bsr.s	rename
	lea	slct_p(%pc),%a3
	lea	slct_x(%pc),%a4
	bsr.s	rename
quit:
	clr.w	-(%sp)			| Pterm0
	trap	#1

| Frename(0, a3, a4); an error (no such file) is fine.
rename:
	move.l	%a4,-(%sp)
	move.l	%a3,-(%sp)
	clr.w	-(%sp)
	move.w	#0x56,-(%sp)
	trap	#1
	lea	12(%sp),%sp
	rts

| Supervisor: d0 = 1 if the graphics controller index at port 3CEh keeps
| what is written to it. A bus error or another value means no card.
probe:
	move.l	8,%a1			| bus error vector
	move.l	%sp,%a2
	lea	berr(%pc),%a0
	move.l	%a0,8
	moveq	#0,%d0
	lea	0xfebf03ce,%a0
	move.b	(%a0),%d2
	move.b	#5,(%a0)
	nop
	move.b	(%a0),%d1
	andi.b	#15,%d1
	cmpi.b	#5,%d1
	bne.s	done
	move.b	#10,(%a0)
	nop
	move.b	(%a0),%d1
	andi.b	#15,%d1
	cmpi.b	#10,%d1
	bne.s	done
	move.b	%d2,(%a0)
	moveq	#1,%d0
	bra.s	done
berr:
	move.l	%a2,%sp
	moveq	#0,%d0
done:
	move.l	%a1,8
	rts

	.data
m_on:	.asciz	"Crazy Dots II found: REDIRECT and SLCT_DEV on\r\n"
m_off:	.asciz	"No Crazy Dots II: REDIRECT and SLCT_DEV off\r\n"
redir_p: .asciz	"\\AUTO\\REDIRECT.PRG"
redir_x: .asciz	"\\AUTO\\REDIRECT.PRX"
slct_p:	.asciz	"\\AUTO\\SLCT_DEV.PRG"
slct_x:	.asciz	"\\AUTO\\SLCT_DEV.PRX"
