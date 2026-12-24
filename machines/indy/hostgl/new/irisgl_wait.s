/*
 * select, poll, sginap and sleep: libc's (which has them under these names
 * with an underscore too), after hgl_waiting(where the call came from). See
 * irisgl_show.c. The arguments, up to five, stay where they are.
 */
	.text
	.globl	hgl_waiting

#if defined(_ABIN32) && _MIPS_SIM == _ABIN32
#define WAIT(name, real)			\
	.globl	name;				\
	.ent	name;				\
name:	.frame	$sp, 64, $31;			\
	subu	$sp, 64;			\
	.cpsetup $25, 48, name;			\
	sd	$31, 40($sp);			\
	sd	$4, 0($sp);			\
	sd	$5, 8($sp);			\
	sd	$6, 16($sp);			\
	sd	$7, 24($sp);			\
	sd	$8, 32($sp);			\
	move	$4, $31;			\
	jal	hgl_waiting;			\
	ld	$31, 40($sp);			\
	ld	$4, 0($sp);			\
	ld	$5, 8($sp);			\
	ld	$6, 16($sp);			\
	ld	$7, 24($sp);			\
	ld	$8, 32($sp);			\
	la	$25, real;			\
	.cpreturn;				\
	addu	$sp, 64;			\
	j	$25;				\
	.end	name
#else
#define WAIT(name, real)			\
	.globl	name;				\
	.ent	name;				\
name:	.frame	$sp, 40, $31;			\
	.set	noreorder;			\
	.cpload	$25;				\
	.set	reorder;			\
	subu	$sp, 40;			\
	.cprestore 24;				\
	sw	$31, 36($sp);			\
	sw	$4, 40($sp);			\
	sw	$5, 44($sp);			\
	sw	$6, 48($sp);			\
	sw	$7, 52($sp);			\
	move	$4, $31;			\
	jal	hgl_waiting;			\
	lw	$31, 36($sp);			\
	lw	$4, 40($sp);			\
	lw	$5, 44($sp);			\
	lw	$6, 48($sp);			\
	lw	$7, 52($sp);			\
	la	$25, real;			\
	addu	$sp, 40;			\
	j	$25;				\
	.end	name
#endif

WAIT(select, _select)
WAIT(poll, _poll)
WAIT(sginap, _sginap)
WAIT(sleep, _sleep)

/*
 * rot(angle, axis): hgl_rot, and then register a1 is not 0. SGI's chess draws
 * its knights and bishops with DrawSolid(model), and forgets the second
 * argument, which says whether to draw at all. So that is what rot left in
 * a1: with SGI's library an address.
 */
	.globl	rot
	.ent	rot
#if defined(_ABIN32) && _MIPS_SIM == _ABIN32
rot:	.frame	$sp, 32, $31
	subu	$sp, 32
	.cpsetup $25, 16, rot
	sd	$31, 8($sp)
	jal	hgl_rot
	ld	$31, 8($sp)
	la	$5, hgl_iris
	.cpreturn
	addu	$sp, 32
	j	$31
#else
rot:	.frame	$sp, 32, $31
	.set	noreorder
	.cpload	$25
	.set	reorder
	subu	$sp, 32
	.cprestore 24
	sw	$31, 28($sp)
	jal	hgl_rot
	lw	$31, 28($sp)
	la	$5, hgl_iris
	addu	$sp, 32
	j	$31
#endif
	.end	rot
