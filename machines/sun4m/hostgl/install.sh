#!/sbin/sh
# Put the library into Solaris, or take it out again. Run it as root.
# usage: sh install.sh [-r]     (-r: remove)
cd `dirname $0` || exit 1
[ -f libGL.so.1 ] || cd out || exit 1
dir=/opt/lemugl
lib=/usr/openwin/lib/libGL.so.1
umask 022
if [ "$1" = -r ]; then
	# Sun's library gets its file name back
	if [ -h $lib ]; then
		rm -f $lib
		[ -f $lib.sun ] && mv $lib.sun $lib
	fi
	rm -rf $dir
	rm -f /etc/init.d/hostgl /etc/rc2.d/S20hostgl /usr/bin/sungl
	exit 0
fi
[ -d $dir ] || mkdir $dir || exit 1
[ -d $dir/sun ] || mkdir $dir/sun || exit 1
# a program may have the old one open: give it a new file, do not write into it
for f in libGL.so.1 hostgl LICENSE; do
	cp $f $dir/$f.new && mv $dir/$f.new $dir/$f || exit 1
done
# where sungl finds Sun's library under its own name
rm -f $dir/sun/libGL.so.1
ln -s $lib.sun $dir/sun/libGL.so.1
cp hostgl.sh /etc/init.d/hostgl
cp sungl.sh /usr/bin/sungl
chmod 755 $dir/libGL.so.1 $dir/hostgl /etc/init.d/hostgl /usr/bin/sungl
chmod 644 $dir/LICENSE
rm -f /etc/rc2.d/S20hostgl
ln -s /etc/init.d/hostgl /etc/rc2.d/S20hostgl
/etc/init.d/hostgl start
$dir/hostgl
exit 0
