#!/bin/sh
# Build the library in Solaris with gcc: makes the folder out, for install.sh.
# Needs Sun's OpenGL headers (package SUNWglh) in /usr/openwin/include/GL.
# usage: sh build.sh
cd `dirname $0` || exit 1
PATH=$PATH:/usr/local/bin:/usr/ccs/bin:/usr/sfw/bin; export PATH
CC=${CC:-gcc}
rm -rf out *.o; mkdir out out/tests || exit 1
# Sun's gl.h makes macros of glVertex and its kind: not in the library itself
flags="-O2 -DSUN_OGL_NO_VERTEX_MACROS -I. -I/usr/openwin/include"
bad=
for f in glshim_rt.c glshim_glx.c glshim_glxcfg_none.c glshim_gen.c glshim_sun.c \
	lemu_hostcall.c lemu_hostcall_trap.s; do
	echo $f
	$CC $flags -fPIC -c $f > cc.err 2>&1 || { cat cc.err; bad="$bad $f"; }
done
for f in hostgl.c hctest.c glcheck.c gltest.c glbench.c; do
	echo $f
	$CC $flags -c $f > cc.err 2>&1 || { cat cc.err; bad="$bad $f"; }
done
[ -n "$bad" ] && { echo "not compiled:$bad"; exit 1; }
x="-L/usr/openwin/lib -R/usr/openwin/lib"
# libgcc inside: a program has no /usr/local/lib to find libgcc_s in
$CC -shared -static-libgcc -Wl,-h,libGL.so.1 -Wl,-z,defs -o out/libGL.so.1 \
	glshim_rt.o glshim_glx.o glshim_glxcfg_none.o glshim_gen.o glshim_sun.o \
	lemu_hostcall.o lemu_hostcall_trap.o $x -lXext -lX11 -lm -ldl -lc || exit 1
$CC -o out/hostgl hostgl.o lemu_hostcall.o lemu_hostcall_trap.o || exit 1
$CC -o out/tests/hctest hctest.o lemu_hostcall.o lemu_hostcall_trap.o || exit 1
for p in glcheck gltest glbench; do
	$CC -o out/tests/$p $p.o out/libGL.so.1 $x -lX11 -lm -ldl || exit 1
done
cp hostgl.sh sungl.sh install.sh LICENSE out
rm -f cc.err
echo "built: out"
