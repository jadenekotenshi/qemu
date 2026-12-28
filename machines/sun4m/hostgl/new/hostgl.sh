#!/sbin/sh
# Use the host's OpenGL when the emulator offers it (LEMU: -M SS-20,host-gl=on),
# and Sun's own library when it does not.
# hostgl start    ask the host (runs at boot)
# hostgl on|off   choose by hand, until the next boot

dir=/opt/lemugl
lib=/usr/openwin/lib/libGL.so.1
sun=$lib.sun

# Sun's library keeps its file under another name; libGL.so.1 is a link.
# A patch of Sun's may have put a file there again.
keep() {
	if [ -f $lib -a ! -h $lib ]; then
		rm -f $sun
		mv $lib $sun
	fi
}

use() {
	keep
	now=`ls -l $lib 2>/dev/null | sed 's/.* -> //'`
	if [ "$now" != "$1" ]; then
		rm -f $lib
		ln -s $1 $lib
	fi
}

use_sun() {
	keep
	if [ -f $sun ]; then
		use $sun
	else
		rm -f $lib
	fi
}

case "$1" in
start)
	if [ -x $dir/hostgl ] && $dir/hostgl -q; then
		use $dir/libGL.so.1
	else
		use_sun
	fi
	;;
on)	use $dir/libGL.so.1 ;;
off)	use_sun ;;
stop)	;;
*)	echo "usage: $0 {start|on|off}"; exit 1 ;;
esac
exit 0
