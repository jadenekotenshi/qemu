/*
 * The X server's GLX visual configurations: none, on Solaris.
 *
 * On IRIX this library asks the X server's GLX extension what its visuals
 * are (glshim_glxcfg.c). Sun's X server has that extension only with Sun's
 * OpenGL installed, and its answers describe Sun's software renderer. So
 * here the server is never asked, and glshim_glx.c keeps its own rules:
 * every 24-bit TrueColor visual is an RGBA one with a back buffer, 24 bits
 * of depth, 8 of stencil and an accumulation buffer.
 */
#include <stdio.h>
#include "glshim_glxcfg.h"

const struct hgl_glxcfg *
hgl_glx_configs(Display *dpy, int screen, int *n)
{
	(void)dpy; (void)screen;
	*n = 0;
	return NULL;
}

const struct hgl_glxcfg *
hgl_glx_config(Display *dpy, int screen, VisualID id)
{
	(void)dpy; (void)screen; (void)id;
	return NULL;
}

const struct hgl_fbcfg *
hgl_glx_fbconfigs(Display *dpy, int screen, int *n)
{
	(void)dpy; (void)screen;
	*n = 0;
	return NULL;
}

int
hgl_fbcfg_attr(const struct hgl_fbcfg *c, int attr, int *value)
{
	(void)c; (void)attr; (void)value;
	return 0;
}

const char *
hgl_glx_server_string(Display *dpy, int screen, int name)
{
	(void)dpy; (void)screen; (void)name;
	return NULL;
}
