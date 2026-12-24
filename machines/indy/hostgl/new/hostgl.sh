#!/sbin/sh
# Use the host's OpenGL when the emulator offers it (LEMU: -M indy,host-gl=on),
# and SGI's own libraries when it does not.
# hostgl start    ask the host (runs at boot)
# hostgl on|off   choose by hand, until the next boot

dir=/usr/gfx/lemu

# use lemu|sgi: both kinds of programs, o32 and (IRIX 6.5) n32
use() {
	case $1 in
	lemu)	link lib $dir; link lib32 $dir/lib32 ;;
	sgi)	link lib /usr/gfx/arch/IP22NG1; link lib32 /usr/gfx/arch/IP22NG132 ;;
	esac
}

# link lib|lib32 FOLDER
link() {
	for f in $2/libGL.so $2/libGLcore.so $2/libgl.so; do
		to=/var/arch/$1/`basename $f`
		[ -f $f ] || continue
		now=`ls -l $to 2>/dev/null | sed 's/.* -> //'`
		if [ "$now" != $f ]; then
			rm -f $to
			ln -s $f $to
		fi
	done
}

case "$1" in
start)
	if [ -x $dir/hostgl ] && $dir/hostgl -q; then
		use lemu
	else
		use sgi
	fi
	;;
on)	use lemu ;;
off)	use sgi ;;
stop)	;;
*)	echo "usage: $0 {start|on|off}"; exit 1 ;;
esac
exit 0
