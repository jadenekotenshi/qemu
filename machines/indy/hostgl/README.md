# OpenGL and IRIS GL on the host's GPU

IRIX programs draw with the OpenGL of the host, not with the emulated CPU.
`libGL.so` and `libgl.so` in this folder take the place of SGI's in IRIX 5.3
and 6.5 and pass the calls to QEMU (`-M indy,host-gl=on`), which draws them.
A Gouraud-shaded torus of 1920 triangles in a 500x400 window: 16 frames per
second with SGI's library, 60 with this one, which is the refresh rate of the
monitor, and more than 900 without that limit.

The library is [iris-guest-tools](https://github.com/atomchild411/iris-guest-tools)
(BSD-3-Clause, `LICENSE`), made for IRIS, with changes for IRIX 5.3 and 6.5:
`irix53.patch` and the files in `new/`.

## Build and install

On the host:

    sh mksrc.sh hostgl.tar      # gets iris-guest-tools and adds the changes

Copy `hostgl.tar` into IRIX. There, as root, with SGI's `cc`:

    tar xf hostgl.tar; cd hostgl
    sh build.sh                 # less than a minute
    sh install.sh               # -r takes it out again

Programs that start from now on use it. Restart IRIX 6.5 first, for its X
server.

## What it does in IRIX

- `/etc/init.d/hostgl start` runs at each boot. It asks QEMU and links
  `/var/arch/lib/libGL.so` and `libgl.so` to this library, or to SGI's when
  there is no host OpenGL. On IRIX 6.5 it does the same in `/var/arch/lib32`,
  for n32 programs, and with `libGLcore.so`. So the same disk works with and
  without `host-gl=on`, and on a real Indy. `hostgl on` and `hostgl off` switch
  by hand.
- On IRIX 6.5 the X server needs SGI's `libGLcore.so`: `install.sh` puts
  `/sbin/env LD_LIBRARYN32_PATH=/usr/gfx/arch/IP22NG132` before it in
  `/var/X11/xdm/Xservers`.
- `sgigl PROGRAM` runs one program with SGI's library.
- `/usr/gfx/lemu/sgi.list` names the programs that always get SGI's library.
  Alias is one: it draws into single bit planes, which OpenGL cannot do.
- `IRIS_GL_SWAP=async` in the environment turns the limit of 60 frames per
  second off.

## Limits

- Programs linked with `libgl_s`, IRIX 4's shared library, keep SGI's code:
  Softimage 3D, Alias 3 to 5.0, Wavefront.
- These IRIS GL calls do nothing: feedback, z-buffer drawing (`zdraw`,
  `zsource`), `scrsubdivide`, `blink`, `qcontrol`, and the image filters of
  ImageVision.
- Colour-map programs draw in true colour. When a program changes the shared
  colour map, what is on the screen already keeps its colours.
- On a Mac, what is behind a spot light turns black: a fault of the OpenGL of
  macOS. LightWave has such lights in its scenes, so `LW` is in `sgi.list`.
- A program that asks for a bigger SGI board (VGX, RealityEngine) still finds
  an Indy.

## Tests

`out/tests` after the build: `hctest` (calls to QEMU), `glcheck`, `gltest`
(OpenGL; the features of bigger boards fail), `irisgltest` (IRIS GL, needs a
window manager), `irisglcmp` (run it with both libraries and compare),
`glbench`.
