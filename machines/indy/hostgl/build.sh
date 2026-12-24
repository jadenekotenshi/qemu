#!/sbin/sh
# Build the library in IRIX 5.3 or 6.5 with SGI's cc: makes the folder out, for
# install.sh. IRIX 6.5 has two kinds of 32-bit programs, o32 (as 5.3) and n32:
# the n32 library goes to out/lib32.
# usage: sh build.sh
cd `dirname $0` || exit 1
rm -rf out obj obj32; mkdir out || exit 1

# build CC OBJECTS OUT SO_LOCATIONS
build() {
	cc="$1"; o=$2; out=$3; bad=
	mkdir $o; [ -d $out ] || mkdir $out; mkdir $out/tests || return 1
	for f in *.c *.s; do
		echo $f
		$cc -O2 $inc -c $f -o $o/`echo $f | sed 's/[.][cs]$//'`.o > cc.err 2>&1 ||
			{ egrep 'Error|ERROR' cc.err; bad="$bad $f"; }
	done
	[ -n "$bad" ] && { echo "not compiled:$bad"; return 1; }
	# a list of our own of where shared libraries go in memory
	cp $4 so_loc && chmod u+w so_loc
	so="$cc -shared -Wl,-update_registry,../so_loc -Wl,-set_version,sgi1.0"
	(cd $o && $so -Wl,-soname,libGL.so -Wl,-init,hgl_lib_init -o ../$out/libGL.so \
		glshim_rt.o glshim_glx.o glshim_glxcfg.o glshim_gen.o glshim_sgi.o \
		hostcall_trap32.o -lXext -lX11 -lm) || return 1
	(cd $o && $so -Wl,-soname,libgl.so -o ../$out/libgl.so \
		irisgl_rt.o irisgl_draw.o irisgl_pixels.o irisgl_font.o irisgl_extra.o \
		irisgl_wake.o irisgl_show.o irisgl_wait.o irisgl_nurbs.o irisgl_pup.o irisgl_stubs.o \
		../$out/libGL.so -lGLU -lXext -lX11 -lm) || return 1
	# IRIX 6.5 has the OpenGL functions in a library of their own
	if [ $rel != 5.3 ]; then
		(cd $o && $so -Wl,-soname,libGLcore.so -o ../$out/libGLcore.so \
			glcore_stub.o ../$out/libGL.so) || return 1
	fi
	$cc -o $out/tests/hctest $o/hctest.o $o/hostcall_trap32.o || return 1
	for p in glcheck glbench gltest gloverlay; do
		$cc -o $out/tests/$p $o/$p.o $out/libGL.so -lX11 -lm || return 1
	done
	for p in irisgltest irisglcmp; do
		$cc -o $out/tests/$p $o/$p.o $out/libgl.so $out/libGL.so -lX11 -lm || return 1
	done
}

rel=`uname -r`
if [ $rel = 5.3 ]; then
	# GL has what the headers of 5.3 lack
	inc=-I.
	build "cc -mips2" obj out /usr/lib/so_locations || exit 1
else
	inc=
	build "cc -32 -mips2" obj out /usr/lib/so_locations || exit 1
	build "cc -n32 -mips3" obj32 out/lib32 /usr/lib32/so_locations || exit 1
fi
cc="cc -mips2"; [ $rel = 5.3 ] || cc="cc -32 -mips2"
$cc -o out/hostgl obj/hostgl.o obj/hostcall_trap32.o || exit 1
cp hostgl.sh sgigl.sh sgi.list install.sh LICENSE out
rm -f cc.err so_loc
echo "built: out"
