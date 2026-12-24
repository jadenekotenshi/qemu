# OpenGL on the host's GPU

Solaris programs draw with the OpenGL of the host, not with the emulated CPU.
`libGL.so.1` in this folder takes the place of Sun's in Solaris on SPARC and
passes the calls to QEMU (`-M SS-20,host-gl=on`), which draws them.
EtchDown's village scene in a 900x760 window on Solaris 7 with the CG14:
8 frames per second with Sun's software OpenGL 1.2, 58 with this library,
which is held to the 60 of the monitor, and about 80 without that limit.

The library is the OpenGL part of
[iris-guest-tools](https://github.com/atomchild411/iris-guest-tools)
(BSD-3-Clause, `LICENSE`), made for IRIS, with changes for Solaris:
`solaris.patch` and the files in `new/`. The Indy has the same library for
IRIX: [../../indy/hostgl](../../indy/hostgl/README.md).

## Build and install

On the host:

    sh mksrc.sh hostgl.tar      # gets iris-guest-tools and adds the changes

Copy `hostgl.tar` into Solaris. There, as root, with gcc and Sun's OpenGL
headers (package SUNWglh):

    tar xf hostgl.tar; cd hostgl
    sh build.sh                 # less than a minute
    sh install.sh               # -r takes it out again

Programs that start from now on use it. Built and tested in Solaris 7 with
gcc 3.4.6 and Sun OpenGL 1.2.

## What it does in Solaris

- The library is `/opt/lemugl/libGL.so.1`. Sun's file gets the name
  `/usr/openwin/lib/libGL.so.1.sun`, and `libGL.so.1` there is a link.
- `/etc/init.d/hostgl start` runs at each boot. It asks QEMU and links
  `libGL.so.1` to this library, or to Sun's when there is no host OpenGL. So
  the same disk works with and without `host-gl=on`, and on a real
  SPARCstation. `hostgl on` and `hostgl off` switch by hand.
- `sungl PROGRAM` runs one program with Sun's library.
- Sun's `libGLU.so.1` stays as it is and works with this library: it has
  the table of functions (`sunOglCurPrimTablePtr`) that Sun's `gl.h` makes
  the vertex calls go through. `gen_sun.py` made it (`new/glshim_sun.c`)
  from Sun's `GL/glmacros.h`.
- `IRIS_GL_SWAP=async` in the environment turns the limit of 60 frames per
  second off. `IRIS_GL_DEBUG=1` says what the library does.
- `install.sh -r` takes all of it out and gives Sun's file its name back. Do
  that before you remove or patch Sun's OpenGL packages.

## How a call gets to QEMU

- The library makes software trap `0x4c` (`ta 0x4c`), which Solaris does
  not use. With `host-gl=on` QEMU answers it and the kernel never sees it
  (`hw/sparc/sun4m_hostcall.c`). Solaris needs no driver.
- Without it the kernel ends a program that makes the trap with SIGILL. The
  library tries the trap once with that signal caught, and then says that
  there is no host OpenGL.
- On the CG14 in its 32-bit mode, QEMU puts each frame into the window's
  pixels on the screen. It leaves the pixels of 8-bit windows alone. A window
  that another one covers gets its frames through the X server (XPutImage).

## Limits

- Tested on the SS-20 with `-vga cg14` only. The X server must have a
  24-bit TrueColor visual. On another frame buffer that has one, all frames
  go through the X server; an 8-bit frame buffer (cg3, cg6) has none.
- The X server's GLX extension is not used: the library answers the GLX
  calls itself.
- A program that names Sun's library by its full path, or is set-uid, is not
  moved by `sungl`.
- The calls of GL_SUN_triangle_list do nothing, and the extension string
  does not offer Sun's extensions.
- More than one CPU (`-smp`) is not tested: Solaris 7 here came up with
  one CPU.

## Tests

`out/tests` after the build: `hctest` (calls to QEMU), `glcheck`, `gltest`
(OpenGL; the checks of SGI's extensions and of overlays fail), `glbench`.
