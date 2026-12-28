/*
 * hctest: do host calls work from a Solaris program? Uses the self-test
 * service (3009): registers, a buffer the host reads, one it fills, a
 * copy-on-write page, the stack, and a kernel address, which must be refused.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define SELFTEST	3009
#define ENEEDPAGE	0x3000

extern int lemu_hostcall(long, const long *, long *, long *);
static int failures;

static void
result(int good, char *name, long a, long b)
{
	printf("%s %s %ld %ld\n", good ? "ok" : "FAIL", name, a, b);
	fflush(stdout);
	if (!good)
		failures++;
}

static int
call(long op, long a, long b, long c, long *v0, long *retries)
{
	long args[6], v1;

	memset(args, 0, sizeof args);
	args[0] = op; args[1] = a; args[2] = b; args[3] = c;
	while (lemu_hostcall(SELFTEST, args, v0, &v1) != 0) {
		volatile char *p = (char *)(v1 & ~1L);

		if (*v0 != ENEEDPAGE)
			return -1;
		if (v1 & 1)
			*p = *p;
		else
			(void)*p;
		if (++*retries > 100000)
			return -1;
	}
	return 0;
}

int
main(void)
{
	long v0, v1, args[6], retries, i, len;
	unsigned long want;
	unsigned char *buf, local[256];
	int status;

	memset(args, 0, sizeof args);
	args[1] = 5; args[2] = 6;
	if (lemu_hostcall(SELFTEST, args, &v0, &v1) != 0) {
		printf("absent (errno %ld)\n", v0);
		return 0;
	}
	result(v0 == 0x1215 && v1 == 2, "ping", v0, v1);

	len = 16L << 20;
	buf = (unsigned char *)malloc(len);
	for (i = 0, want = 0; i < len; i++) {
		buf[i] = (unsigned char)(i * 7 + 3);
		want += buf[i];
	}
	retries = 0;
	i = call(1L, (long)buf, len, 0L, &v0, &retries);
	result(i == 0 && (unsigned long)v0 == want, "sum of 16 MB, retries", retries, v0);

	len = 1L << 20;
	buf = (unsigned char *)malloc(len);
	retries = 0;
	i = call(2L, (long)buf, len, 0x5aL, &v0, &retries);
	if (i == 0)
		for (i = 0; i < len && buf[i] == 0x5a; i++)
			;
	result(i == len, "fill, retries", retries, i);

	len = 64L << 10;
	buf = (unsigned char *)malloc(len);
	memset(buf, 1, len);
	if (fork() == 0) {
		retries = 0;
		if (call(2L, (long)buf, len, 7L, &v0, &retries) != 0)
			_exit(2);
		for (i = 0; i < len; i++)
			if (buf[i] != 7)
				_exit(3);
		_exit(retries > 0 ? 0 : 4);
	}
	wait(&status);
	for (i = 0; i < len && buf[i] == 1; i++)
		;
	result(status == 0 && i == len, "copy on write, status", (long)status, i);

	for (i = 0, want = 0; i < 256; i++) {
		local[i] = (unsigned char)i;
		want += i;
	}
	retries = 0;
	i = call(1L, (long)local, 256L, 0L, &v0, &retries);
	result(i == 0 && (unsigned long)v0 == want, "stack", v0, retries);

	/* the kernel's text and data, which a user program cannot reach */
	args[0] = 1; args[1] = (long)0xf0041000; args[2] = 16;
	i = lemu_hostcall(SELFTEST, args, &v0, &v1);
	result(i == 1 && v0 == ENEEDPAGE, "kernel address refused", i, v0);
	args[0] = 2; args[1] = (long)0xf0041000; args[2] = 16;
	i = lemu_hostcall(SELFTEST, args, &v0, &v1);
	result(i == 1 && v0 == ENEEDPAGE, "kernel write refused", i, v0);
	args[0] = 99;
	i = lemu_hostcall(SELFTEST, args, &v0, &v1);
	result(i == 1 && v0 == 22, "unknown call is EINVAL", i, v0);
	printf("hctest: %s\n", failures ? "FAILED" : "all ok");
	return failures != 0;
}
