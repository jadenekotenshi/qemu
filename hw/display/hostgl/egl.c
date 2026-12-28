/*
 * OpenGL for guest programs: EGL, for Linux and other Unix hosts
 *
 * The contexts have no surface at all: every drawable is a framebuffer
 * object.  So this needs no X or Wayland session.  libEGL is opened at run
 * time.
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr.  The licence notice is in service.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "hostgl-int.h"
#include <dlfcn.h>

enum {
    EGL_NONE = 0x3038,
    EGL_EXTENSIONS = 0x3055,
    EGL_SURFACE_TYPE = 0x3033,
    EGL_PBUFFER_BIT = 0x0001,
    EGL_RENDERABLE_TYPE = 0x3040,
    EGL_OPENGL_BIT = 0x0008,
    EGL_OPENGL_API = 0x30a2,
    EGL_PLATFORM_SURFACELESS_MESA = 0x31dd,
    EGL_PLATFORM_DEVICE_EXT = 0x313f,
};

#define EGL_FUNCS(X)                                                        \
    X(void *, GetProcAddress, (const char *))                               \
    X(void *, GetDisplay, (void *))                                         \
    X(unsigned, Initialize, (void *, int *, int *))                         \
    X(const char *, QueryString, (void *, int))                             \
    X(unsigned, BindAPI, (unsigned))                                        \
    X(unsigned, ChooseConfig, (void *, const int *, void **, int, int *))   \
    X(void *, CreateContext, (void *, void *, void *, const int *))         \
    X(unsigned, DestroyContext, (void *, void *))                           \
    X(unsigned, MakeCurrent, (void *, void *, void *, void *))              \
    X(int, GetError, (void))

static struct {
#define X(ret, name, args) ret (*name) args;
    EGL_FUNCS(X)
#undef X
    void *display, *config;
} egl;

static bool has(const char *list, const char *name)
{
    size_t n = strlen(name);
    const char *p = list;

    while (p && (p = strstr(p, name))) {
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || !p[n])) {
            return true;
        }
        p += n;
    }
    return false;
}

/* Mesa's platform without a screen, else the first device, else any */
static void *find_display(void)
{
    const char *client = egl.QueryString(NULL, EGL_EXTENSIONS);
    void *(*platform)(unsigned, void *, const int *);
    unsigned (*devices)(int, void **, int *);
    void *d = NULL, *dev = NULL;
    int n = 0;

    if (has(client, "EGL_EXT_platform_base")) {
        platform = egl.GetProcAddress("eglGetPlatformDisplayEXT");
        if (platform && has(client, "EGL_MESA_platform_surfaceless")) {
            d = platform(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
        }
        devices = egl.GetProcAddress("eglQueryDevicesEXT");
        if (!d && platform && devices &&
            has(client, "EGL_EXT_platform_device") &&
            devices(1, &dev, &n) && n > 0) {
            d = platform(EGL_PLATFORM_DEVICE_EXT, dev, NULL);
        }
    }
    return d ? d : egl.GetDisplay(NULL);
}

static bool egl_init(void)
{
    static const int attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_NONE
    };
    void *lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    const char *ext;
    int n = 0;

    if (!lib) {
        return false;
    }
#define X(ret, name, args)                                                  \
    egl.name = dlsym(lib, "egl" #name);                                     \
    if (!egl.name) {                                                        \
        return false;                                                       \
    }
    EGL_FUNCS(X)
#undef X
    egl.display = find_display();
    if (!egl.display || !egl.Initialize(egl.display, NULL, NULL)) {
        return false;
    }
    ext = egl.QueryString(egl.display, EGL_EXTENSIONS);
    if (!has(ext, "EGL_KHR_surfaceless_context")) {
        return false;
    }
    return has(ext, "EGL_KHR_no_config_context") ||
           (egl.ChooseConfig(egl.display, attrs, &egl.config, 1, &n) && n);
}

static void *egl_create_context(void *share)
{
    /* the newest version that still has the fixed-function pipeline */
    static const int attrs[] = { EGL_NONE };
    void *ctx;

    egl.BindAPI(EGL_OPENGL_API);
    ctx = egl.CreateContext(egl.display, egl.config, share, attrs);
    if (!ctx) {
        warn_report("hostgl: eglCreateContext failed: 0x%x", egl.GetError());
    }
    return ctx;
}

static bool egl_make_current(void *ctx)
{
    egl.BindAPI(EGL_OPENGL_API);
    return egl.MakeCurrent(egl.display, NULL, NULL, ctx);
}

static void egl_destroy_context(void *ctx)
{
    /* the service has made another one current, or none */
    egl.DestroyContext(egl.display, ctx);
}

/*
 * This answers any name with a function, also one that does not exist.  The
 * names that hostgl asks for are all in OpenGL 2.1, in its imaging subset, or
 * in EXT_framebuffer_object, _blit and _multisample.
 */
static void *egl_lookup(const char *name)
{
    return egl.GetProcAddress(name);
}

static HostGLSurface *egl_surface_new(uint32_t tex, int width, int height)
{
    return NULL;
}

static const HostGLBackend egl_backend = {
    .name = "EGL",
    .init = egl_init,
    .create_context = egl_create_context,
    .destroy_context = egl_destroy_context,
    .make_current = egl_make_current,
    .lookup = egl_lookup,
    .surface_new = egl_surface_new,
};

const HostGLBackend *hostgl_native_backend(void)
{
    return &egl_backend;
}
