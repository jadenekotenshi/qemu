#!/sbin/sh
# sgigl PROGRAM [ARGUMENTS]: run a program with SGI's own GL library,
# not with the host's OpenGL.
if [ $# = 0 ]; then
	echo "usage: sgigl program [arguments]" >&2
	exit 2
fi
HGL_SGI=1
# for n32 programs; they search LD_LIBRARY_PATH if this is not set
old=${LD_LIBRARYN32_PATH:-$LD_LIBRARY_PATH}
LD_LIBRARYN32_PATH=/usr/gfx/arch/IP22NG132${old:+:$old}
LD_LIBRARY_PATH=/usr/gfx/arch/IP22NG1${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
export HGL_SGI LD_LIBRARYN32_PATH LD_LIBRARY_PATH
exec "$@"
