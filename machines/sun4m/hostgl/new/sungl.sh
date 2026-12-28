#!/sbin/sh
# sungl PROGRAM [ARGUMENTS]: run a program with Sun's own OpenGL library,
# not with the host's OpenGL.
if [ $# = 0 ]; then
	echo "usage: sungl program [arguments]" >&2
	exit 2
fi
LD_LIBRARY_PATH=/opt/lemugl/sun${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
export LD_LIBRARY_PATH
exec "$@"
