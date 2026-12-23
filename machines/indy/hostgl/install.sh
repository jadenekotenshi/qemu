#!/sbin/sh
# Put the library into IRIX 5.3, or take it out again. Run it as root.
# usage: sh install.sh [-r]     (-r: remove)
cd `dirname $0` || exit 1
[ -f libGL.so ] || cd out || exit 1
dir=/usr/gfx/lemu
umask 022
if [ "$1" = -r ]; then
	[ -x /etc/init.d/hostgl ] && /etc/init.d/hostgl off
	rm -rf $dir
	rm -f /etc/init.d/hostgl /etc/rc2.d/S20hostgl /usr/sbin/sgigl
	exit 0
fi
[ -d $dir ] || mkdir $dir || exit 1
# a program may have the old one open: give it a new file, do not write into it
for f in libGL.so libgl.so hostgl sgi.list LICENSE; do
	cp $f $dir/$f.new && mv $dir/$f.new $dir/$f || exit 1
done
cp hostgl.sh /etc/init.d/hostgl
cp sgigl.sh /usr/sbin/sgigl
chmod 755 $dir/*.so $dir/hostgl /etc/init.d/hostgl /usr/sbin/sgigl
chmod 644 $dir/sgi.list $dir/LICENSE
rm -f /etc/rc2.d/S20hostgl
ln -s /etc/init.d/hostgl /etc/rc2.d/S20hostgl
/etc/init.d/hostgl start
$dir/hostgl
exit 0
