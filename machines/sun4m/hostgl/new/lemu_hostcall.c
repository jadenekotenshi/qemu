/*
 * Host calls of LEMU's sun4m machines: is the machine one that answers them?
 *
 * The trap (lemu_hostcall_trap.s) ends a program with SIGILL on a real
 * SPARCstation, and in LEMU without -M ...,host-gl=on. So the first call
 * asks the machine's self-test service for a sign of life, with SIGILL
 * caught, and remembers the answer. A child after fork() has the same
 * machine and need not ask again.
 */
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <string.h>

#define LEMU_SELFTEST	3009
#define LEMU_PING	0x1215

extern int lemu_hostcall_trap(long number, const long *args, long *v0, long *v1);
extern int lemu_hostcall(long number, const long *args, long *v0, long *v1);

static sigjmp_buf lemu_jmp;

static void
lemu_ill(int sig)
{
	(void)sig;
	siglongjmp(lemu_jmp, 1);
}

static int
lemu_ask(void)
{
	struct sigaction sa, old;
	sigset_t set, oldset;
	long args[6], v0 = 0, v1 = 0;
	volatile int there = 0;

	memset(args, 0, sizeof args);
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = lemu_ill;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGILL, &sa, &old) != 0)
		return 0;
	/* The program may have it blocked: then the kernel would end us. */
	sigemptyset(&set);
	sigaddset(&set, SIGILL);
	sigprocmask(SIG_UNBLOCK, &set, &oldset);
	if (sigsetjmp(lemu_jmp, 1) == 0)
		there = lemu_hostcall_trap(LEMU_SELFTEST, args, &v0, &v1) == 0 && v0 == LEMU_PING;
	sigprocmask(SIG_SETMASK, &oldset, NULL);
	sigaction(SIGILL, &old, NULL);
	return there;
}

int
lemu_hostcall(long number, const long *args, long *v0, long *v1)
{
	static int state;       /* 1: the machine answers; -1: it does not */

	if (state == 0)
		state = lemu_ask() ? 1 : -1;
	if (state < 0) {
		*v0 = ENOSYS;
		*v1 = 0;
		return 1;
	}
	return lemu_hostcall_trap(number, args, v0, v1);
}
