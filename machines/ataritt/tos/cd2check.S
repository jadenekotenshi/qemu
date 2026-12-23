| CD2CHECK.PRG: put it first in \AUTO. If a Crazy Dots II (ET4000 at VME
| 0xFEBF0000) answers, it turns REDIRECT.PRG and SLCT_DEV.PRG on, else it
| turns them off (renames them to .PRX), so one disk boots with and without
| the card.
| Then it sets Geneva's start resolution (\GENEVA\GENEVA.CNF bytes 16-17,
| "rez+2" in hex after "[Geneva]\r\n1.06\r\n"): 08 TT high on a mono
| monitor; on a colour monitor 09 TT low if NVRAM bytes 14-15 are 'T', 7
| (LEMU -M ataritt,rez=low), else 06 TT medium. 08 on a colour monitor
| makes Geneva pick ST medium, where NVDI crashes.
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
	bsr.w	rename
	lea	slct_x(%pc),%a3
	lea	slct_p(%pc),%a4
	bsr.w	rename
	bra.s	quit
nocard:
	pea	m_off(%pc)
	move.w	#9,-(%sp)
	trap	#1
	addq.l	#6,%sp
	lea	redir_p(%pc),%a3
	lea	redir_x(%pc),%a4
	bsr.w	rename
	lea	slct_p(%pc),%a3
	lea	slct_x(%pc),%a4
	bsr.w	rename
quit:
	bsr.s	geneva
	clr.w	-(%sp)			| Pterm0
	trap	#1

geneva:
	pea	wanted(%pc)
	move.w	#38,-(%sp)		| Supexec
	trap	#14
	addq.l	#6,%sp
	lea	want(%pc),%a0
	move.w	%d0,(%a0)
	move.w	#2,-(%sp)		| Fopen(gcnf, read/write)
	pea	gcnf(%pc)
	move.w	#0x3d,-(%sp)
	trap	#1
	addq.l	#8,%sp
	tst.l	%d0
	bmi.s	g_rts
	move.w	%d0,%d7
	pea	buf(%pc)		| Fread(h, 18, buf)
	move.l	#18,-(%sp)
	move.w	%d7,-(%sp)
	move.w	#0x3f,-(%sp)
	trap	#1
	lea	12(%sp),%sp
	moveq	#18,%d1
	cmp.l	%d1,%d0
	bne.s	g_close
	lea	buf(%pc),%a0
	lea	hdr(%pc),%a1
	moveq	#15,%d1
g_cmp:	cmpm.b	(%a0)+,(%a1)+
	dbne	%d1,g_cmp
	bne.s	g_close
	move.w	want(%pc),%d0		| a0 = buf + 16
	cmp.w	(%a0),%d0
	beq.s	g_close
	clr.w	-(%sp)			| Fseek(16, h, from the start)
	move.w	%d7,-(%sp)
	moveq	#16,%d0
	move.l	%d0,-(%sp)
	move.w	#0x42,-(%sp)
	trap	#1
	lea	10(%sp),%sp
	pea	want(%pc)		| Fwrite(h, 2, want)
	moveq	#2,%d0
	move.l	%d0,-(%sp)
	move.w	%d7,-(%sp)
	move.w	#0x40,-(%sp)
	trap	#1
	lea	12(%sp),%sp
	pea	m_rez(%pc)
	move.w	#9,-(%sp)		| Cconws
	trap	#1
	addq.l	#6,%sp
g_close:
	move.w	%d7,-(%sp)		| Fclose(h)
	move.w	#0x3e,-(%sp)
	trap	#1
	addq.l	#4,%sp
g_rts:
	rts

| Supervisor: d0 = the 2 characters Geneva wants, from the monitor type
| (MFP GPIP bit 7: 1 = colour, as TOS reads it) and NVRAM bytes 14-15
| (RTC registers 28-29: register number at 0xffff8961, data at 0xffff8963).
wanted:
	move.w	#0x3038,%d0		| "08" TT high
	btst	#7,0xfffffa01
	beq.s	w_rts
	move.w	#0x3036,%d0		| "06" TT medium
	move.b	#28,0xffff8961
	cmpi.b	#'T',0xffff8963
	bne.s	w_rts
	move.b	#29,0xffff8961
	cmpi.b	#7,0xffff8963
	bne.s	w_rts
	move.w	#0x3039,%d0		| "09" TT low
w_rts:
	rts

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
gcnf:	.asciz	"\\GENEVA\\GENEVA.CNF"
hdr:	.ascii	"[Geneva]\r\n1.06\r\n"
m_rez:	.asciz	"Geneva start resolution set\r\n"
	.even
want:	.word	0
buf:	.space	18
