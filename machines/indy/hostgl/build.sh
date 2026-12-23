#!/sbin/sh
# Build the library in IRIX 5.3 with SGI's cc: makes the folder out, for install.sh.
# usage: sh build.sh
cd `dirname $0` || exit 1
rm -rf out *.o; mkdir out out/tests || exit 1
bad=
for f in *.c *.s; do
	# glcore_stub.c is for IRIX 6.5
	[ $f = glcore_stub.c ] && continue
	echo $f
	cc -O2 -mips2 -I. -c $f > cc.err 2>&1 || { grep Error cc.err; bad="$bad $f"; }
done
[ -n "$bad" ] && { echo "not compiled:$bad"; exit 1; }
# a list of our own of where shared libraries go in memory
cp /usr/lib/so_locations so_loc && chmod u+w so_loc
so="cc -shared -Wl,-update_registry,./so_loc -Wl,-set_version,sgi1.0"
$so -Wl,-soname,libGL.so -Wl,-init,hgl_lib_init -o out/libGL.so \
	glshim_rt.o glshim_glx.o glshim_glxcfg.o glshim_gen.o glshim_sgi.o \
	hostcall_trap32.o -lXext -lX11 -lm || exit 1
$so -Wl,-soname,libgl.so -o out/libgl.so \
	irisgl_rt.o irisgl_draw.o irisgl_pixels.o irisgl_font.o irisgl_extra.o \
	irisgl_wake.o irisgl_show.o irisgl_wait.o irisgl_nurbs.o irisgl_pup.o irisgl_stubs.o \
	out/libGL.so -lGLU -lXext -lX11 -lm || exit 1
cc -o out/hostgl hostgl.o hostcall_trap32.o || exit 1
cc -o out/tests/hctest hctest.o hostcall_trap32.o || exit 1
for p in glcheck glbench gltest gloverlay; do
	cc -o out/tests/$p $p.o out/libGL.so -lX11 -lm || exit 1
done
for p in irisgltest irisglcmp; do
	cc -o out/tests/$p $p.o out/libgl.so out/libGL.so -lX11 -lm || exit 1
done
cp hostgl.sh sgigl.sh sgi.list install.sh LICENSE out
rm -f cc.err
echo "built: out"
