#!/sbin/sh
# Put the library into IRIX 5.3 or 6.5, or take it out again. Run it as root.
# usage: sh install.sh [-r]     (-r: remove)
cd `dirname $0` || exit 1
[ -f libGL.so ] || cd out || exit 1
dir=/usr/gfx/lemu
umask 022
# The X server of IRIX 6.5 has its GLX code in SGI's n32 libGLcore.so: it starts
# with SGI's folder first, when IRIX has restarted.
servers=/var/X11/xdm/Xservers
sgi32="/sbin/env LD_LIBRARYN32_PATH=/usr/gfx/arch/IP22NG132"
edit() {
	[ -f $servers ] || return
	sed "$1" $servers > /tmp/xs.$$ && cat /tmp/xs.$$ > $servers
	rm -f /tmp/xs.$$
}
if [ "$1" = -r ]; then
	[ -x /etc/init.d/hostgl ] && /etc/init.d/hostgl off
	edit "s|$sgi32 ||"
	rm -rf $dir
	rm -f /etc/init.d/hostgl /etc/rc2.d/S20hostgl /usr/sbin/sgigl
	exit 0
fi
[ -d $dir ] || mkdir $dir || exit 1
# lib32 is there on IRIX 6.5: the library for n32 programs
if [ -d lib32 ]; then
	[ -d $dir/lib32 ] || mkdir $dir/lib32 || exit 1
	grep LD_LIBRARYN32_PATH $servers > /dev/null || edit "s|^\(:.*[ 	]\)\(/usr/bin/X11/X \)|\1$sgi32 \2|"
fi
# a program may have the old one open: give it a new file, do not write into it
for f in *.so lib32/*.so hostgl sgi.list LICENSE; do
	[ -f $f ] || continue
	cp $f $dir/$f.new && mv $dir/$f.new $dir/$f || exit 1
	chmod 755 $dir/$f
done
cp hostgl.sh /etc/init.d/hostgl
cp sgigl.sh /usr/sbin/sgigl
chmod 755 /etc/init.d/hostgl /usr/sbin/sgigl
chmod 644 $dir/sgi.list $dir/LICENSE
rm -f /etc/rc2.d/S20hostgl
ln -s /etc/init.d/hostgl /etc/rc2.d/S20hostgl
/etc/init.d/hostgl start
$dir/hostgl
[ -d lib32 ] && echo "Restart IRIX now: the X server needs it."
exit 0
