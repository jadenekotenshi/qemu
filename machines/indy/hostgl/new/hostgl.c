/*
 * hostgl: does the host draw this machine's OpenGL? Says so, and exits 0 if
 * it does. /etc/init.d/hostgl asks at each boot which libraries to use.
 */
#include <stdio.h>
#include "glshim.h"

int
main(int argc, char **argv)
{
	long args[7], v0 = 0, v1 = 0;
	int i, on;

	for (i = 0; i < 7; i++)
		args[i] = 0;
	args[0] = HGL_GL_HELLO;
	args[1] = HGL_PROTOCOL;
	on = HGL_TRAP(HGL_HOSTCALL_GL, args, &v0, &v1) == 0 && v0 != 0 && v1 == HGL_PROTOCOL;
	if (on) {
		args[0] = HGL_GL_GOODBYE;
		args[2] = v0;
		HGL_TRAP(HGL_HOSTCALL_GL, args, &v0, &v1);
	}
	if (argc < 2 || argv[1][0] != '-' || argv[1][1] != 'q')
		printf("host OpenGL: %s\n", on ? "yes" : "no");
	return !on;
}
