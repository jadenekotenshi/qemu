! The host call trap of LEMU's sun4m machines (hw/sparc/sun4m_hostcall.c).
!
! int lemu_hostcall_trap(long number, const long *args, long *v0, long *v1);
!
! Software trap 0x4c, with the service's number in %g1 and args[0..5] in
! %o0-%o5. The machine answers in %o0 and %o1, which go to *v0 and *v1, and
! in %g1: 0, or 1 for an error, which is returned. Solaris does not use
! this trap: on a machine that does not answer it the program gets SIGILL
! (lemu_hostcall.c asks first, and catches that).
!
! For Sun's as and GNU as: no C comments, no preprocessor.
	.section	".text"
	.align	4
	.global	lemu_hostcall_trap
	.type	lemu_hostcall_trap, #function
lemu_hostcall_trap:
	save	%sp, -96, %sp
	mov	%i0, %g1
	ld	[%i1], %o0
	ld	[%i1 + 4], %o1
	ld	[%i1 + 8], %o2
	ld	[%i1 + 12], %o3
	ld	[%i1 + 16], %o4
	ld	[%i1 + 20], %o5
	ta	0x4c
	st	%o0, [%i2]
	st	%o1, [%i3]
	ret
	restore	%g0, %g1, %o0
	.size	lemu_hostcall_trap, . - lemu_hostcall_trap
