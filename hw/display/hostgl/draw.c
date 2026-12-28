/*
 * OpenGL for guest programs: drawables, frames and the accumulation buffer
 *
 * Every drawable, an X window or a pbuffer, is a framebuffer object of its
 * own.  They belong to a share group of contexts, one of which must be
 * current here.
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr.  The licence notice is in service.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "hostgl-int.h"

HostGLPresent *hostgl_present;
void *hostgl_present_opaque;

Draw *draw_get(GHashTable *draws, uint32_t id)
{
    return draws ? g_hash_table_lookup(draws, GUINT_TO_POINTER(id)) : NULL;
}

static uint32_t read_source(const Draw *d)
{
    return d->samples > 1 ? d->resolve_fbo : d->fbo;
}

/*
 * A multisampled framebuffer can't be read, and a resolve can't flip: so this
 * copies it to the resolve buffer, which stays bound for reading.
 */
void draw_resolve(Draw *d)
{
    int drawing = 0;

    if (!d || d->samples <= 1) {
        return;
    }
    gl.GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawing);
    gl.BindFramebufferEXT(GL_READ_FRAMEBUFFER, d->fbo);
    gl.BindFramebufferEXT(GL_DRAW_FRAMEBUFFER, d->resolve_fbo);
    gl.BlitFramebufferEXT(0, 0, d->w, d->h, 0, 0, d->w, d->h,
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
    gl.BindFramebufferEXT(GL_DRAW_FRAMEBUFFER, drawing);
    gl.BindFramebufferEXT(GL_READ_FRAMEBUFFER, d->resolve_fbo);
}

static bool is_window_buffer(uint32_t mode)
{
    return mode >= GL_FRONT_LEFT && mode <= GL_FRONT_AND_BACK;
}

/*
 * The colour buffers that glDrawBuffer and glReadBuffer name.  Without
 * @fronts, or with a drawable that has one buffer, every name of a window's
 * buffer is the back buffer, which a swap shows.
 */
void draw_buffers(Draw *draw, Draw *read, bool fronts, uint32_t draw_mode,
                  uint32_t read_mode)
{
    static const uint32_t both[] = {
        GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1
    };

    if (draw) {
        bool front = fronts && draw->front;

        switch (draw_mode) {
        case GL_FRONT_LEFT:
        case GL_FRONT_RIGHT:
        case GL_FRONT:
            gl.DrawBuffer(front ? GL_COLOR_ATTACHMENT1 : GL_COLOR_ATTACHMENT0);
            break;
        case GL_LEFT:
        case GL_RIGHT:
        case GL_FRONT_AND_BACK:
            if (front) {
                gl.DrawBuffers(2, both);
                break;
            }
            /* fall through */
        case GL_BACK_LEFT:
        case GL_BACK_RIGHT:
        case GL_BACK:
            gl.DrawBuffer(GL_COLOR_ATTACHMENT0);
            break;
        default:
            gl.DrawBuffer(draw_mode);
            break;
        }
    }
    if (read) {
        bool front = fronts && read->front;

        if (is_window_buffer(read_mode)) {
            bool back = read_mode == GL_BACK || read_mode == GL_BACK_LEFT ||
                        read_mode == GL_BACK_RIGHT ||
                        read_mode == GL_FRONT_AND_BACK;

            gl.ReadBuffer(front && !back ? GL_COLOR_ATTACHMENT1 :
                          GL_COLOR_ATTACHMENT0);
        } else if (read->samples <= 1) {
            gl.ReadBuffer(read_mode);
        }
    }
}

void draw_bind(Draw *draw, Draw *read, bool fronts, uint32_t draw_mode,
               uint32_t read_mode)
{
    if (!draw || !read) {
        return;
    }
    gl.BindFramebufferEXT(GL_DRAW_FRAMEBUFFER, draw->fbo);
    gl.BindFramebufferEXT(GL_READ_FRAMEBUFFER, read_source(read));
    draw_buffers(draw, read, fronts, draw_mode, read_mode);
}

static void delete_renderbuffer(uint32_t *rb)
{
    if (*rb) {
        gl.DeleteRenderbuffersEXT(1, rb);
        *rb = 0;
    }
}

static void delete_framebuffer(uint32_t *fbo)
{
    if (*fbo) {
        gl.DeleteFramebuffersEXT(1, fbo);
        *fbo = 0;
    }
}

static void draw_delete_buffers(Draw *d)
{
    delete_renderbuffer(&d->color);
    delete_renderbuffer(&d->depth);
    delete_renderbuffer(&d->front);
    delete_renderbuffer(&d->resolve_color);
    delete_renderbuffer(&d->flip_color);
    if (d->flip_tex) {
        gl.DeleteTextures(1, &d->flip_tex);
        d->flip_tex = 0;
    }
    if (d->surface) {
        hostgl_backend->surface_free(d->surface);
        d->surface = NULL;
    }
}

void draw_free(Draw *d)
{
    draw_delete_buffers(d);
    delete_framebuffer(&d->fbo);
    delete_framebuffer(&d->front_fbo);
    delete_framebuffer(&d->resolve_fbo);
    delete_framebuffer(&d->flip_fbo);
    g_free(d);
}

void draw_forget(Draw *d)
{
    if (d->surface) {
        hostgl_backend->surface_free(d->surface);
    }
    g_free(d);
}

static uint32_t renderbuffer(int samples, uint32_t format, int w, int h)
{
    uint32_t rb;

    gl.GenRenderbuffersEXT(1, &rb);
    gl.BindRenderbufferEXT(GL_RENDERBUFFER, rb);
    if (samples > 1) {
        gl.RenderbufferStorageMultisampleEXT(GL_RENDERBUFFER, samples, format,
                                             w, h);
    } else {
        gl.RenderbufferStorageEXT(GL_RENDERBUFFER, format, w, h);
    }
    return rb;
}

static void bind_framebuffer(uint32_t *fbo)
{
    if (!*fbo) {
        gl.GenFramebuffersEXT(1, fbo);
    }
    gl.BindFramebufferEXT(GL_FRAMEBUFFER, *fbo);
}

static void attach(uint32_t attachment, uint32_t rb)
{
    gl.FramebufferRenderbufferEXT(GL_FRAMEBUFFER, attachment, GL_RENDERBUFFER,
                                  rb);
}

static bool complete(void)
{
    return gl.CheckFramebufferStatusEXT(GL_FRAMEBUFFER) ==
           GL_FRAMEBUFFER_COMPLETE;
}

/* Where frames are read from: a surface, or else a renderbuffer */
static void draw_make_flip(Draw *d, int w, int h)
{
    bind_framebuffer(&d->flip_fbo);
    d->flip_tex = hostgl_texture_name();
    d->surface = hostgl_backend->surface_new(d->flip_tex, w, h);
    if (d->surface) {
        gl.FramebufferTexture2DEXT(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_RECTANGLE, d->flip_tex, 0);
        if (complete()) {
            return;
        }
        gl.DeleteTextures(1, &d->flip_tex);
        hostgl_backend->surface_free(d->surface);
        d->surface = NULL;
    }
    d->flip_tex = 0;
    d->flip_color = renderbuffer(0, GL_RGBA8, w, h);
    attach(GL_COLOR_ATTACHMENT0, d->flip_color);
}

/*
 * The drawable @id at this size, made or made again.  It is left bound: the
 * caller puts the current ones back.
 */
Draw *draw_ensure(GHashTable *draws, uint32_t id, int w, int h, int samples)
{
    Draw *d = draw_get(draws, id);

    if (!d) {
        d = g_new0(Draw, 1);
        d->id = id;
        g_hash_table_insert(draws, GUINT_TO_POINTER(id), d);
    }
    if (d->fbo && d->w == w && d->h == h && d->samples == samples) {
        return d;
    }
    draw_delete_buffers(d);
    draw_make_flip(d, w, h);

    bind_framebuffer(&d->fbo);
    d->color = renderbuffer(samples, GL_RGBA8, w, h);
    attach(GL_COLOR_ATTACHMENT0, d->color);
    if (samples <= 1 && !(id & PBUFFER_ID)) {
        d->front = renderbuffer(0, GL_RGBA8, w, h);
        attach(GL_COLOR_ATTACHMENT1, d->front);
        bind_framebuffer(&d->front_fbo);
        attach(GL_COLOR_ATTACHMENT0, d->front);
        bind_framebuffer(&d->fbo);
    } else {
        attach(GL_COLOR_ATTACHMENT1, 0);
    }
    d->depth = renderbuffer(samples, GL_DEPTH24_STENCIL8, w, h);
    attach(GL_DEPTH_ATTACHMENT, d->depth);
    attach(GL_STENCIL_ATTACHMENT, d->depth);
    if (!complete()) {
        attach(GL_STENCIL_ATTACHMENT, 0);
        delete_renderbuffer(&d->depth);
        d->depth = renderbuffer(samples, GL_DEPTH_COMPONENT24, w, h);
        attach(GL_DEPTH_ATTACHMENT, d->depth);
    }
    if (samples > 1) {
        bind_framebuffer(&d->resolve_fbo);
        d->resolve_color = renderbuffer(0, GL_RGBA8, w, h);
        attach(GL_COLOR_ATTACHMENT0, d->resolve_color);
        bind_framebuffer(&d->fbo);
    }
    gl.BindRenderbufferEXT(GL_RENDERBUFFER, 0);
    d->w = w;
    d->h = h;
    d->samples = samples;
    if (!complete()) {
        warn_report("hostgl: a drawable of %dx%d with %d samples is not "
                    "usable", w, h, samples);
    }
    /* an error of ours is not the program's */
    gl.GetError();
    return d;
}

/* ---- Frames ------------------------------------------------------------ */

bool draw_flip(Draw *d, const Frame *f)
{
    int w = MIN(f->w, d->w), h = MIN(f->h, d->h);
    bool scissor, front = f->front && d->front_fbo;

    if (w <= 0 || h <= 0) {
        return false;
    }
    scissor = gl.IsEnabled(GL_SCISSOR_TEST);
    if (scissor) {
        gl.Disable(GL_SCISSOR_TEST);
    }
    draw_resolve(d);
    if (front) {
        gl.BindFramebufferEXT(GL_READ_FRAMEBUFFER, d->front_fbo);
        gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
    } else {
        gl.BindFramebufferEXT(GL_READ_FRAMEBUFFER, read_source(d));
        if (d->front) {
            gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
        }
    }
    gl.BindFramebufferEXT(GL_DRAW_FRAMEBUFFER, d->flip_fbo);
    gl.BlitFramebufferEXT(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT,
                          GL_NEAREST);
    if (f->keep_front && !front && d->front_fbo) {
        gl.BindFramebufferEXT(GL_READ_FRAMEBUFFER, d->fbo);
        gl.BindFramebufferEXT(GL_DRAW_FRAMEBUFFER, d->front_fbo);
        gl.BlitFramebufferEXT(0, 0, d->w, d->h, 0, 0, d->w, d->h,
                              GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    if (scissor) {
        gl.Enable(GL_SCISSOR_TEST);
    }
    gl.Flush();
    return true;
}

/* The pixels of the flip buffer: draw_unmap() them */
static const uint8_t *draw_map(Draw *d, int w, int h, size_t *stride)
{
    static const struct {
        uint32_t name;
        int value;
    } pack[] = {
        { GL_PACK_ALIGNMENT, 1 },
        { GL_PACK_ROW_LENGTH, 0 },
        { GL_PACK_SKIP_ROWS, 0 },
        { GL_PACK_SKIP_PIXELS, 0 },
        { GL_PACK_SWAP_BYTES, 0 },
        { GL_PACK_LSB_FIRST, 0 },
    };
    int saved[ARRAY_SIZE(pack)];
    uint8_t *pixels;
    int i;

    if (d->surface) {
        return hostgl_backend->surface_lock(d->surface, stride);
    }
    for (i = 0; i < ARRAY_SIZE(pack); i++) {
        gl.GetIntegerv(pack[i].name, &saved[i]);
        gl.PixelStorei(pack[i].name, pack[i].value);
    }
    gl.BindFramebufferEXT(GL_READ_FRAMEBUFFER, d->flip_fbo);
    gl.ReadBuffer(GL_COLOR_ATTACHMENT0);
    *stride = w * 4;
    pixels = g_malloc(*stride * h);
    gl.ReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, pixels);
    for (i = 0; i < ARRAY_SIZE(pack); i++) {
        gl.PixelStorei(pack[i].name, saved[i]);
    }
    return pixels;
}

static void draw_unmap(Draw *d, const uint8_t *pixels)
{
    if (d->surface) {
        hostgl_backend->surface_unlock(d->surface);
    } else {
        g_free((void *)pixels);
    }
}

bool draw_present(Draw *d, const Frame *f)
{
    int w = MIN(f->w, d->w), h = MIN(f->h, d->h);
    const uint8_t *pixels;
    size_t stride;

    d->presents = false;
    if (!f->placed || !hostgl_present) {
        return false;
    }
    pixels = draw_map(d, w, h, &stride);
    if (pixels) {
        d->presents = hostgl_present(hostgl_present_opaque, f->x, f->y,
                                     pixels, stride, w, h);
        draw_unmap(d, pixels);
    }
    return d->presents;
}

uint8_t *draw_hand_back(Draw *d, const Frame *f, size_t *len)
{
    int w = MIN(f->w, d->w), h = MIN(f->h, d->h);
    const uint8_t *pixels;
    uint8_t *frame;
    size_t stride;
    int x, y;

    *len = (size_t)f->w * f->h * 4;
    frame = g_malloc0(*len);
    pixels = w > 0 && h > 0 ? draw_map(d, w, h, &stride) : NULL;
    if (!pixels) {
        return frame;
    }
    for (y = 0; y < h; y++) {
        const uint8_t *src = pixels + y * stride;
        uint32_t *dst = (uint32_t *)(frame + (size_t)y * f->w * 4);

        /* B, G, R, A bytes become a big-endian 0xAARRGGBB or 0xAABBGGRR */
        for (x = 0; x < w; x++, src += 4) {
            uint32_t v = ldl_le_p(src);

            if (f->abgr) {
                v = (v & 0xff00ff00) | (v >> 16 & 0xff) | (v & 0xff) << 16;
            }
            dst[x] = cpu_to_be32(v);
        }
    }
    draw_unmap(d, pixels);
    return frame;
}

/* ---- The accumulation buffer ------------------------------------------- */

/*
 * A framebuffer object can't have one, so it is a pair of floating-point
 * textures here.  Each operation draws one from the other with a shader:
 *
 *     new = old * a + colour * b + c
 *
 * As OpenGL says, the operations stay inside the scissor box, and GL_RETURN
 * honours the colour mask.
 */
typedef struct AccumBuffer {
    int w, h, cur;
    uint32_t tex[2], fbo[2];
    uint32_t colour;            /* a copy of the read buffer */
} AccumBuffer;

static const char accum_vertex[] =
    "varying vec2 uv;\n"
    "void main() { gl_Position = gl_Vertex; uv = gl_MultiTexCoord0.xy; }\n";

static const char accum_fragment[] =
    "uniform sampler2D acc;\n"
    "uniform sampler2D src;\n"
    "uniform vec4 a;\n"
    "uniform vec4 b;\n"
    "uniform vec4 c;\n"
    "varying vec2 uv;\n"
    "void main() {\n"
    "    gl_FragColor = texture2D(acc, uv) * a + texture2D(src, uv) * b + c;\n"
    "}\n";

/* Every test and stage that a pass must not go through */
static const uint32_t accum_off[] = {
    0x0b71 /* depth */, 0x0be2 /* blend */, 0x0bc0 /* alpha */,
    0x0b90 /* stencil */, 0x0bf2 /* logic op */, 0x0b44 /* cull */,
    GL_LIGHTING, 0x0b60 /* fog */, GL_TEXTURE_1D, GL_TEXTURE_2D,
    0x806f /* 3D */, GL_CLIP_PLANE0, GL_CLIP_PLANE0 + 1, GL_CLIP_PLANE0 + 2,
    GL_CLIP_PLANE0 + 3, GL_CLIP_PLANE0 + 4, GL_CLIP_PLANE0 + 5,
    0x0b42 /* stipple */, 0x8037 /* polygon offset */,
    0x0c60 /* texture gen s */, 0x0c61 /* t */, 0x8513 /* cube map */,
};

static uint32_t accum_shader(uint32_t kind, const char *text)
{
    uint32_t s = gl.CreateShader(kind);
    int ok = 0;

    gl.ShaderSource(s, 1, &text, NULL);
    gl.CompileShader(s);
    gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
    return ok ? s : 0;
}

static uint32_t accum_program(void)
{
    uint32_t v = accum_shader(GL_VERTEX_SHADER, accum_vertex);
    uint32_t f = accum_shader(GL_FRAGMENT_SHADER, accum_fragment);
    uint32_t p;
    int ok = 0;

    if (!v || !f) {
        return 0;
    }
    p = gl.CreateProgram();
    gl.AttachShader(p, v);
    gl.AttachShader(p, f);
    gl.LinkProgram(p);
    gl.GetProgramiv(p, GL_LINK_STATUS, &ok);
    return ok ? p : 0;
}

static void accum_texture(uint32_t tex, uint32_t internal, uint32_t type,
                          int w, int h)
{
    gl.BindTexture(GL_TEXTURE_2D, tex);
    gl.TexImage2D(GL_TEXTURE_2D, 0, internal, w, h, 0, GL_RGBA, type, NULL);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

void accum_drop(Accum *a, uint32_t draw_id)
{
    AccumBuffer *b;

    if (!a->buffers) {
        return;
    }
    b = g_hash_table_lookup(a->buffers, GUINT_TO_POINTER(draw_id));
    if (b) {
        gl.DeleteFramebuffersEXT(2, b->fbo);
        gl.DeleteTextures(2, b->tex);
        gl.DeleteTextures(1, &b->colour);
        g_hash_table_remove(a->buffers, GUINT_TO_POINTER(draw_id));
    }
}

/* The objects go with their context */
void accum_free(Accum *a)
{
    g_clear_pointer(&a->buffers, g_hash_table_destroy);
}

/* *fresh: it was made now, and holds nothing */
static AccumBuffer *accum_ensure(Accum *a, Draw *d, bool *fresh)
{
    AccumBuffer *b;
    int i;

    if (!a->buffers) {
        a->buffers = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    }
    b = g_hash_table_lookup(a->buffers, GUINT_TO_POINTER(d->id));
    if (b && b->w == d->w && b->h == d->h) {
        *fresh = false;
        return b;
    }
    *fresh = true;
    accum_drop(a, d->id);
    b = g_new0(AccumBuffer, 1);
    b->w = d->w;
    b->h = d->h;
    gl.GenFramebuffersEXT(2, b->fbo);
    for (i = 0; i < 2; i++) {
        b->tex[i] = hostgl_texture_name();
        accum_texture(b->tex[i], GL_RGBA32F, GL_FLOAT, b->w, b->h);
        gl.BindFramebufferEXT(GL_DRAW_FRAMEBUFFER, b->fbo[i]);
        gl.FramebufferTexture2DEXT(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, b->tex[i], 0);
    }
    b->colour = hostgl_texture_name();
    accum_texture(b->colour, GL_RGBA8, GL_UNSIGNED_BYTE, b->w, b->h);
    g_hash_table_insert(a->buffers, GUINT_TO_POINTER(d->id), b);
    return b;
}

static void accum_quad(void)
{
    gl.Begin(GL_QUADS);
    gl.TexCoord2f(0, 0);
    gl.Vertex2f(-1, -1);
    gl.TexCoord2f(1, 0);
    gl.Vertex2f(1, -1);
    gl.TexCoord2f(1, 1);
    gl.Vertex2f(1, 1);
    gl.TexCoord2f(0, 1);
    gl.Vertex2f(-1, 1);
    gl.End();
}

typedef struct AccumPass {
    float old, colour;
    float add[4];
    bool to_drawable;
} AccumPass;

static void accum_uniform(Accum *a, const char *name, float r, float g,
                          float b, float al)
{
    gl.Uniform4f(gl.GetUniformLocation(a->program, name), r, g, b, al);
}

static void accum_pass(Accum *a, Draw *d, const AccumPass *p)
{
    static const uint32_t matrices[] = {
        GL_PROJECTION, GL_MODELVIEW, GL_TEXTURE
    };
    int program = 0, active = 0, draw = 0, read = 0, i;
    AccumBuffer *b;
    float old;
    bool fresh;

    if (!d || d->w <= 0 || d->h <= 0 || a->broken) {
        return;
    }
    if (!a->program) {
        a->program = accum_program();
        if (!a->program) {
            a->broken = true;
            warn_report("hostgl: no accumulation buffer: the host can't "
                        "compile its shader");
            return;
        }
    }
    gl.GetIntegerv(GL_CURRENT_PROGRAM, &program);
    gl.GetIntegerv(GL_ACTIVE_TEXTURE, &active);
    gl.GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    gl.GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    gl.PushAttrib(GL_ALL_ATTRIB_BITS);
    gl.ActiveTexture(GL_TEXTURE0);
    for (i = 0; i < ARRAY_SIZE(matrices); i++) {
        gl.MatrixMode(matrices[i]);
        gl.PushMatrix();
        gl.LoadIdentity();
    }

    b = accum_ensure(a, d, &fresh);
    for (i = 0; i < ARRAY_SIZE(accum_off); i++) {
        gl.Disable(accum_off[i]);
    }
    gl.PolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    gl.Viewport(0, 0, d->w, d->h);
    gl.UseProgram(a->program);
    gl.Uniform1i(gl.GetUniformLocation(a->program, "acc"), 0);
    gl.Uniform1i(gl.GetUniformLocation(a->program, "src"), 1);
    gl.BindTexture(GL_TEXTURE_2D, b->tex[b->cur]);
    if (p->colour) {
        gl.ActiveTexture(GL_TEXTURE0 + 1);
        gl.BindTexture(GL_TEXTURE_2D, b->colour);
        gl.CopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, d->w, d->h);
        gl.ActiveTexture(GL_TEXTURE0);
    }
    old = fresh ? 0 : p->old;
    accum_uniform(a, "a", old, old, old, old);
    accum_uniform(a, "b", p->colour, p->colour, p->colour, p->colour);
    accum_uniform(a, "c", p->add[0], p->add[1], p->add[2], p->add[3]);
    if (p->to_drawable) {
        gl.BindFramebufferEXT(GL_DRAW_FRAMEBUFFER, draw);
        accum_quad();
    } else {
        gl.BindFramebufferEXT(GL_DRAW_FRAMEBUFFER, b->fbo[!b->cur]);
        gl.ColorMask(1, 1, 1, 1);
        accum_quad();
        b->cur = !b->cur;
    }

    gl.ActiveTexture(GL_TEXTURE0);
    for (i = ARRAY_SIZE(matrices) - 1; i >= 0; i--) {
        gl.MatrixMode(matrices[i]);
        gl.PopMatrix();
    }
    gl.PopAttrib();
    gl.UseProgram(program);
    gl.ActiveTexture(active);
    gl.BindFramebufferEXT(GL_DRAW_FRAMEBUFFER, draw);
    gl.BindFramebufferEXT(GL_READ_FRAMEBUFFER, read);
}

void accum_clear(Accum *a, Draw *d)
{
    AccumPass p = {
        .add = { a->clear[0], a->clear[1], a->clear[2], a->clear[3] },
    };

    accum_pass(a, d, &p);
}

void accum_op(Accum *a, Draw *d, uint32_t op, float value)
{
    AccumPass p = { 0 };

    switch (op) {
    case GL_ACCUM:
        p.old = 1;
        p.colour = value;
        break;
    case GL_LOAD:
        p.colour = value;
        break;
    case GL_ADD:
        p.old = 1;
        p.add[0] = p.add[1] = p.add[2] = p.add[3] = value;
        break;
    case GL_MULT:
        p.old = value;
        break;
    case GL_RETURN:
        p.old = value;
        p.to_drawable = true;
        break;
    default:
        return;
    }
    accum_pass(a, d, &p);
}
