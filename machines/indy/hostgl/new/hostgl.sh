#!/sbin/sh
# Use the host's OpenGL when the emulator offers it (LEMU: -M indy,host-gl=on),
# and SGI's own libraries when it does not.
# hostgl start    ask the host (runs at boot)
# hostgl on|off   choose by hand, until the next boot

dir=/usr/gfx/lemu
sgi=/usr/gfx/arch/IP22NG1

use() {
	for lib in libGL.so libgl.so; do
		now=`ls -l /var/arch/lib/$lib 2>/dev/null | sed 's/.* -> //'`
		if [ "$now" != "$1/$lib" ]; then
			rm -f /var/arch/lib/$lib
			ln -s $1/$lib /var/arch/lib/$lib
		fi
	done
}

case "$1" in
start)
	if [ -x $dir/hostgl ] && $dir/hostgl -q; then
		use $dir
	else
		use $sgi
	fi
	;;
on)	use $dir ;;
off)	use $sgi ;;
stop)	;;
*)	echo "usage: $0 {start|on|off}"; exit 1 ;;
esac
exit 0
