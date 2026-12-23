/*
 * OpenGL for guest programs: macOS
 *
 * The contexts are CGL's, in the legacy profile, which still has glBegin and
 * the matrix stacks.  Frames go through an IOSurface: the GPU draws into it,
 * and the CPU can read the same memory.
 *
 * Everything is found at run time, as on the other hosts.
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
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>

#define FRAMEWORK "/System/Library/Frameworks/OpenGL.framework/OpenGL"

/* kCGLPFAAccelerated, kCGLPFAOpenGLProfile, kCGLOGLPVersion_Legacy */
static const int pixel_format[] = { 73, 99, 0x1000, 0 };

static struct {
    void *lib;
    int (*SetCurrentContext)(void *ctx);
    void *(*GetCurrentContext)(void);
    int (*ChoosePixelFormat)(const int *attrs, void **pix, int *npix);
    int (*DestroyPixelFormat)(void *pix);
    int (*CreateContext)(void *pix, void *share, void **ctx);
    int (*DestroyContext)(void *ctx);
    int (*TexImageIOSurface2D)(void *ctx, uint32_t target, uint32_t internal,
                               int w, int h, uint32_t format, uint32_t type,
                               IOSurfaceRef surface, uint32_t plane);
} cgl;

static bool cgl_init(void)
{
    cgl.lib = dlopen(FRAMEWORK, RTLD_LAZY | RTLD_LOCAL);
    if (!cgl.lib) {
        return false;
    }
    cgl.SetCurrentContext = dlsym(cgl.lib, "CGLSetCurrentContext");
    cgl.GetCurrentContext = dlsym(cgl.lib, "CGLGetCurrentContext");
    cgl.ChoosePixelFormat = dlsym(cgl.lib, "CGLChoosePixelFormat");
    cgl.DestroyPixelFormat = dlsym(cgl.lib, "CGLDestroyPixelFormat");
    cgl.CreateContext = dlsym(cgl.lib, "CGLCreateContext");
    cgl.DestroyContext = dlsym(cgl.lib, "CGLDestroyContext");
    cgl.TexImageIOSurface2D = dlsym(cgl.lib, "CGLTexImageIOSurface2D");
    return cgl.SetCurrentContext && cgl.GetCurrentContext &&
           cgl.ChoosePixelFormat && cgl.DestroyPixelFormat &&
           cgl.CreateContext && cgl.DestroyContext && cgl.TexImageIOSurface2D;
}

static void *cgl_create_context(void *share)
{
    void *pix = NULL, *ctx = NULL;
    int n = 0, r;

    if (cgl.ChoosePixelFormat(pixel_format, &pix, &n) || !pix) {
        warn_report("hostgl: macOS has no accelerated OpenGL here");
        return NULL;
    }
    r = cgl.CreateContext(pix, share, &ctx);
    cgl.DestroyPixelFormat(pix);
    if (r) {
        warn_report("hostgl: CGLCreateContext failed: %d", r);
        return NULL;
    }
    return ctx;
}

static void cgl_destroy_context(void *ctx)
{
    if (cgl.GetCurrentContext() == ctx) {
        cgl.SetCurrentContext(NULL);
    }
    cgl.DestroyContext(ctx);
}

static bool cgl_make_current(void *ctx)
{
    return cgl.SetCurrentContext(ctx) == 0;
}

static void *cgl_lookup(const char *name)
{
    return dlsym(cgl.lib, name);
}

static HostGLSurface *cgl_surface_new(uint32_t tex, int width, int height)
{
    const void *keys[] = {
        kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
        kIOSurfacePixelFormat,
    };
    int numbers[] = { width, height, 4, 'BGRA' };
    const void *values[ARRAY_SIZE(keys)];
    CFDictionaryRef props;
    IOSurfaceRef surface;
    int i, r;

    for (i = 0; i < ARRAY_SIZE(keys); i++) {
        values[i] = CFNumberCreate(NULL, kCFNumberIntType, &numbers[i]);
    }
    props = CFDictionaryCreate(NULL, keys, values, ARRAY_SIZE(keys),
                               &kCFTypeDictionaryKeyCallBacks,
                               &kCFTypeDictionaryValueCallBacks);
    surface = IOSurfaceCreate(props);
    CFRelease(props);
    for (i = 0; i < ARRAY_SIZE(keys); i++) {
        CFRelease(values[i]);
    }
    if (!surface) {
        return NULL;
    }
    gl.BindTexture(GL_TEXTURE_RECTANGLE, tex);
    r = cgl.TexImageIOSurface2D(cgl.GetCurrentContext(), GL_TEXTURE_RECTANGLE,
                                GL_RGBA8, width, height, GL_BGRA,
                                GL_UNSIGNED_INT_8_8_8_8_REV, surface, 0);
    gl.BindTexture(GL_TEXTURE_RECTANGLE, 0);
    if (r) {
        gl.DeleteTextures(1, &tex);
        CFRelease(surface);
        return NULL;
    }
    return (HostGLSurface *)surface;
}

static const uint8_t *cgl_surface_lock(HostGLSurface *s, size_t *stride)
{
    IOSurfaceRef surface = (IOSurfaceRef)s;

    /* this waits until the GPU has drawn all of it */
    if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL)) {
        return NULL;
    }
    *stride = IOSurfaceGetBytesPerRow(surface);
    return IOSurfaceGetBaseAddress(surface);
}

static void cgl_surface_unlock(HostGLSurface *s)
{
    IOSurfaceUnlock((IOSurfaceRef)s, kIOSurfaceLockReadOnly, NULL);
}

static void cgl_surface_free(HostGLSurface *s)
{
    CFRelease((IOSurfaceRef)s);
}

static const HostGLBackend cgl_backend = {
    .name = "CGL",
    .init = cgl_init,
    .create_context = cgl_create_context,
    .destroy_context = cgl_destroy_context,
    .make_current = cgl_make_current,
    .lookup = cgl_lookup,
    .surface_new = cgl_surface_new,
    .surface_lock = cgl_surface_lock,
    .surface_unlock = cgl_surface_unlock,
    .surface_free = cgl_surface_free,
};

const HostGLBackend *hostgl_native_backend(void)
{
    return &cgl_backend;
}
