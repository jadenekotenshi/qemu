/*
 * select, poll, sginap and sleep: libc's (which has them under these names
 * with an underscore too), after hgl_waiting(where the call came from). See
 * irisgl_show.c. The arguments, up to five, stay where they are.
 */
	.text
	.globl	hgl_waiting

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
	.end	rot
