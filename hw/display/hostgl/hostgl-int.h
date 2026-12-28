/*
 * OpenGL for guest programs: what the parts of hostgl share
 *
 * Ported from IRIS (https://github.com/techomancer/iris),
 * Copyright (c) 2026, Dominik Behr.  The licence notice is in service.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later AND BSD-3-Clause
 */

#ifndef HW_DISPLAY_HOSTGL_INT_H
#define HW_DISPLAY_HOSTGL_INT_H

#include "hw/display/hostgl.h"

/* The most guest memory that one argument may name */
#define MAX_TRANSFER        (64 * MiB)
/* Zeros after every pixel buffer, and after every array (in elements) */
#define PIXEL_PAD           4096
#define ARRAY_PAD           16
#define MAX_DIM             8192
/* X window IDs keep these bits clear */
#define PBUFFER_ID          0x40000000
#define TEX_UNITS           8

/*
 * The host's OpenGL, found when the first context is made.  Building needs no
 * OpenGL headers or libraries.
 */
#define HOSTGL_API(X)                                                       \
    X(void, ActiveTexture, (uint32_t))                                      \
    X(void, AttachShader, (uint32_t, uint32_t))                             \
    X(void, Begin, (uint32_t))                                              \
    X(void, BindFramebufferEXT, (uint32_t, uint32_t))                       \
    X(void, BindRenderbufferEXT, (uint32_t, uint32_t))                      \
    X(void, BindTexture, (uint32_t, uint32_t))                              \
    X(void, BlitFramebufferEXT, (int, int, int, int, int, int, int, int,    \
                                 uint32_t, uint32_t))                       \
    X(uint32_t, CheckFramebufferStatusEXT, (uint32_t))                      \
    X(void, Clear, (uint32_t))                                              \
    X(void, ClientActiveTexture, (uint32_t))                                \
    X(void, ColorMask, (uint8_t, uint8_t, uint8_t, uint8_t))                \
    X(void, ColorPointer, (int, uint32_t, int, const void *))               \
    X(void, CompileShader, (uint32_t))                                      \
    X(void, CopyTexSubImage2D, (uint32_t, int, int, int, int, int, int,     \
                                int))                                       \
    X(uint32_t, CreateProgram, (void))                                      \
    X(uint32_t, CreateShader, (uint32_t))                                   \
    X(void, DeleteFramebuffersEXT, (int, const uint32_t *))                 \
    X(void, DeleteRenderbuffersEXT, (int, const uint32_t *))                \
    X(void, DeleteTextures, (int, const uint32_t *))                        \
    X(void, Disable, (uint32_t))                                            \
    X(void, DisableClientState, (uint32_t))                                 \
    X(void, DrawArrays, (uint32_t, int, int))                               \
    X(void, DrawBuffer, (uint32_t))                                         \
    X(void, DrawBuffers, (int, const uint32_t *))                           \
    X(void, DrawElements, (uint32_t, int, uint32_t, const void *))          \
    X(void, EdgeFlagPointer, (int, const void *))                           \
    X(void, Enable, (uint32_t))                                             \
    X(void, EnableClientState, (uint32_t))                                  \
    X(void, End, (void))                                                    \
    X(void, FeedbackBuffer, (int, uint32_t, float *))                       \
    X(void, Finish, (void))                                                 \
    X(void, Flush, (void))                                                  \
    X(void, FramebufferRenderbufferEXT, (uint32_t, uint32_t, uint32_t,      \
                                         uint32_t))                         \
    X(void, FramebufferTexture2DEXT, (uint32_t, uint32_t, uint32_t,         \
                                      uint32_t, int))                       \
    X(void, GenFramebuffersEXT, (int, uint32_t *))                          \
    X(void, GenRenderbuffersEXT, (int, uint32_t *))                         \
    X(uint32_t, GetError, (void))                                           \
    X(void, GetIntegerv, (uint32_t, int *))                                 \
    X(void, GetMapiv, (uint32_t, uint32_t, int *))                          \
    X(void, GetProgramiv, (uint32_t, uint32_t, int *))                      \
    X(void, GetShaderiv, (uint32_t, uint32_t, int *))                       \
    X(const char *, GetString, (uint32_t))                                  \
    X(void, GetTexLevelParameteriv, (uint32_t, int, uint32_t, int *))       \
    X(int, GetUniformLocation, (uint32_t, const char *))                    \
    X(void, IndexPointer, (uint32_t, int, const void *))                    \
    X(uint8_t, IsEnabled, (uint32_t))                                       \
    X(void, LinkProgram, (uint32_t))                                        \
    X(void, LoadIdentity, (void))                                           \
    X(void, MatrixMode, (uint32_t))                                         \
    X(void, MultiTexCoord2f, (uint32_t, float, float))                      \
    X(void, NormalPointer, (uint32_t, int, const void *))                   \
    X(void, PixelStoref, (uint32_t, float))                                 \
    X(void, PixelStorei, (uint32_t, int))                                   \
    X(void, PolygonMode, (uint32_t, uint32_t))                              \
    X(void, PolygonOffset, (float, float))                                  \
    X(void, PopAttrib, (void))                                              \
    X(void, PopMatrix, (void))                                              \
    X(void, PushAttrib, (uint32_t))                                         \
    X(void, PushMatrix, (void))                                             \
    X(void, ReadBuffer, (uint32_t))                                         \
    X(void, ReadPixels, (int, int, int, int, uint32_t, uint32_t, void *))   \
    X(void, RenderbufferStorageEXT, (uint32_t, uint32_t, int, int))         \
    X(void, RenderbufferStorageMultisampleEXT, (uint32_t, int, uint32_t,    \
                                                int, int))                  \
    X(int, RenderMode, (uint32_t))                                          \
    X(void, SelectBuffer, (int, uint32_t *))                                \
    X(void, ShaderSource, (uint32_t, int, const char *const *,              \
                           const int *))                                    \
    X(void, TexCoord2f, (float, float))                                     \
    X(void, TexCoordPointer, (int, uint32_t, int, const void *))            \
    X(void, TexImage2D, (uint32_t, int, int, int, int, int, uint32_t,       \
                         uint32_t, const void *))                           \
    X(void, TexParameteri, (uint32_t, uint32_t, int))                       \
    X(void, Uniform1i, (int, int))                                          \
    X(void, Uniform4f, (int, float, float, float, float))                   \
    X(void, UseProgram, (uint32_t))                                         \
    X(void, Vertex2f, (float, float))                                       \
    X(void, VertexPointer, (int, uint32_t, int, const void *))              \
    X(void, Viewport, (int, int, int, int))

typedef struct HostGLApi {
#define X(ret, name, args) ret (*name) args;
    HOSTGL_API(X)
#undef X
} HostGLApi;

extern HostGLApi gl;

/* The names of the parts of OpenGL that hostgl uses itself */
enum {
    GL_COLOR_BUFFER_BIT = 0x4000,
    GL_ACCUM_BUFFER_BIT = 0x0200,
    GL_QUADS = 0x0007,
    GL_ACCUM = 0x0100,
    GL_LOAD = 0x0101,
    GL_RETURN = 0x0102,
    GL_MULT = 0x0103,
    GL_ADD = 0x0104,
    GL_FRONT_LEFT = 0x0400,
    GL_FRONT_RIGHT = 0x0401,
    GL_BACK_LEFT = 0x0402,
    GL_BACK_RIGHT = 0x0403,
    GL_FRONT = 0x0404,
    GL_BACK = 0x0405,
    GL_LEFT = 0x0406,
    GL_RIGHT = 0x0407,
    GL_FRONT_AND_BACK = 0x0408,
    GL_ACCUM_CLEAR_VALUE = 0x0b80,
    GL_LIGHTING = 0x0b50,
    GL_SCISSOR_TEST = 0x0c11,
    GL_UNPACK_SWAP_BYTES = 0x0cf0,
    GL_UNPACK_ROW_LENGTH = 0x0cf2,
    GL_UNPACK_SKIP_ROWS = 0x0cf3,
    GL_UNPACK_SKIP_PIXELS = 0x0cf4,
    GL_UNPACK_ALIGNMENT = 0x0cf5,
    GL_PACK_SWAP_BYTES = 0x0d00,
    GL_PACK_LSB_FIRST = 0x0d01,
    GL_PACK_ROW_LENGTH = 0x0d02,
    GL_PACK_SKIP_ROWS = 0x0d03,
    GL_PACK_SKIP_PIXELS = 0x0d04,
    GL_PACK_ALIGNMENT = 0x0d05,
    GL_ACCUM_RED_BITS = 0x0d58,
    GL_ACCUM_ALPHA_BITS = 0x0d5b,
    GL_TEXTURE_1D = 0x0de0,
    GL_TEXTURE_2D = 0x0de1,
    GL_TEXTURE_INTERNAL_FORMAT = 0x1003,
    GL_BYTE = 0x1400,
    GL_UNSIGNED_BYTE = 0x1401,
    GL_SHORT = 0x1402,
    GL_UNSIGNED_SHORT = 0x1403,
    GL_INT = 0x1404,
    GL_UNSIGNED_INT = 0x1405,
    GL_FLOAT = 0x1406,
    GL_DOUBLE = 0x140a,
    GL_MODELVIEW = 0x1700,
    GL_PROJECTION = 0x1701,
    GL_TEXTURE = 0x1702,
    GL_RGBA = 0x1908,
    GL_BITMAP = 0x1a00,
    GL_FILL = 0x1b02,
    GL_FEEDBACK = 0x1c01,
    GL_SELECT = 0x1c02,
    GL_VENDOR = 0x1f00,
    GL_RENDERER = 0x1f01,
    GL_VERSION = 0x1f02,
    GL_EXTENSIONS = 0x1f03,
    GL_NEAREST = 0x2600,
    GL_TEXTURE_MAG_FILTER = 0x2800,
    GL_TEXTURE_MIN_FILTER = 0x2801,
    GL_TEXTURE_WRAP_S = 0x2802,
    GL_TEXTURE_WRAP_T = 0x2803,
    GL_CLIP_PLANE0 = 0x3000,
    GL_ABGR_EXT = 0x8000,
    GL_RGBA8 = 0x8058,
    GL_PACK_SKIP_IMAGES = 0x806b,
    GL_PACK_IMAGE_HEIGHT = 0x806c,
    GL_UNPACK_SKIP_IMAGES = 0x806d,
    GL_UNPACK_IMAGE_HEIGHT = 0x806e,
    GL_VERTEX_ARRAY = 0x8074,
    GL_MULTISAMPLE = 0x809d,
    GL_COLOR_MATRIX = 0x80b1,
    GL_COLOR_MATRIX_STACK_DEPTH = 0x80b2,
    GL_MAX_COLOR_MATRIX_STACK_DEPTH = 0x80b3,
    GL_BGRA = 0x80e1,
    GL_CLAMP_TO_EDGE = 0x812f,
    GL_DEPTH_COMPONENT24 = 0x81a6,
    GL_TEXTURE0_SGIS = 0x835e,
    GL_TEXTURE1_SGIS = 0x835f,
    GL_UNSIGNED_INT_8_8_8_8_REV = 0x8367,
    GL_TEXTURE0 = 0x84c0,
    GL_ACTIVE_TEXTURE = 0x84e0,
    GL_MAX_TEXTURE_UNITS = 0x84e2,
    GL_TEXTURE_RECTANGLE = 0x84f5,
    GL_RGBA32F = 0x8814,
    GL_DEPTH24_STENCIL8 = 0x88f0,
    GL_FRAGMENT_SHADER = 0x8b30,
    GL_VERTEX_SHADER = 0x8b31,
    GL_COMPILE_STATUS = 0x8b81,
    GL_LINK_STATUS = 0x8b82,
    GL_CURRENT_PROGRAM = 0x8b8d,
    GL_DRAW_FRAMEBUFFER_BINDING = 0x8ca6,
    GL_READ_FRAMEBUFFER = 0x8ca8,
    GL_DRAW_FRAMEBUFFER = 0x8ca9,
    GL_READ_FRAMEBUFFER_BINDING = 0x8caa,
    GL_FRAMEBUFFER_COMPLETE = 0x8cd5,
    GL_COLOR_ATTACHMENT0 = 0x8ce0,
    GL_COLOR_ATTACHMENT1 = 0x8ce1,
    GL_DEPTH_ATTACHMENT = 0x8d00,
    GL_STENCIL_ATTACHMENT = 0x8d20,
    GL_FRAMEBUFFER = 0x8d40,
    GL_RENDERBUFFER = 0x8d41,
};

#define GL_ALL_ATTRIB_BITS  0x000fffff

/* ---- The host's window system (cgl.c, egl.c) -------------------------- */

/* A picture that the GPU draws into and the CPU can read */
typedef struct HostGLSurface HostGLSurface;

typedef struct HostGLBackend {
    const char *name;
    /* false if the host can't make contexts */
    bool (*init)(void);
    /* a context with the fixed-function pipeline, not made current */
    void *(*create_context)(void *share);
    void (*destroy_context)(void *ctx);
    bool (*make_current)(void *ctx);
    /* an OpenGL function, or NULL */
    void *(*lookup)(const char *name);
    /*
     * A surface wrapped in texture @tex (GL_TEXTURE_RECTANGLE) of the current
     * context.  NULL if there is no such thing: frames then are read back
     * with glReadPixels.
     */
    HostGLSurface *(*surface_new)(uint32_t tex, int width, int height);
    /* rows of B, G, R, A bytes, when the GPU has finished with it */
    const uint8_t *(*surface_lock)(HostGLSurface *s, size_t *stride);
    void (*surface_unlock)(HostGLSurface *s);
    void (*surface_free)(HostGLSurface *s);
} HostGLBackend;

extern const HostGLBackend *hostgl_backend;
const HostGLBackend *hostgl_native_backend(void);

/* Names for textures of our own: no program picks or gets these */
uint32_t hostgl_texture_name(void);

/* ---- Drawables (draw.c) ----------------------------------------------- */

typedef struct Draw {
    uint32_t id;                /* an X window or a pbuffer */
    uint32_t fbo, color, depth;
    /*
     * What the last swap showed, for programs that draw into GL_FRONT:
     * attachment 1 of fbo, and attachment 0 of front_fbo.  Pbuffers and
     * multisampled drawables have none.
     */
    uint32_t front, front_fbo;
    /* a multisampled drawable is resolved into this one to be read */
    uint32_t resolve_fbo, resolve_color;
    /* the frame the right way up for the screen */
    uint32_t flip_fbo, flip_color, flip_tex;
    HostGLSurface *surface;
    int samples, w, h;
    bool presents;              /* the last frame could go to the screen */
    int64_t due;                /* when the monitor shows the last swap */
} Draw;

typedef struct Frame {
    int w, h;                   /* of the window */
    bool placed;
    int x, y;
    bool front;                 /* show the front buffer */
    bool keep_front;            /* a swap updates the front buffer */
    bool abgr;                  /* the visual has red in the low byte */
} Frame;

Draw *draw_get(GHashTable *draws, uint32_t id);
Draw *draw_ensure(GHashTable *draws, uint32_t id, int w, int h, int samples);
void draw_free(Draw *d);
/* The context of @d is gone, and its OpenGL objects with it */
void draw_forget(Draw *d);
void draw_bind(Draw *draw, Draw *read, bool fronts, uint32_t draw_mode,
               uint32_t read_mode);
void draw_buffers(Draw *draw, Draw *read, bool fronts, uint32_t draw_mode,
                  uint32_t read_mode);
void draw_resolve(Draw *d);
/* Draw the frame to show into the flip buffer; false if there is nothing */
bool draw_flip(Draw *d, const Frame *f);
/* Show it: false if the screen did not take it */
bool draw_present(Draw *d, const Frame *f);
/* The frame for the program to put on the screen itself: X's pixels */
uint8_t *draw_hand_back(Draw *d, const Frame *f, size_t *len);

typedef struct Accum {
    GHashTable *buffers;
    float clear[4];
    uint32_t program;
    bool broken;
} Accum;

void accum_op(Accum *a, Draw *d, uint32_t op, float value);
void accum_clear(Accum *a, Draw *d);
void accum_drop(Accum *a, uint32_t draw_id);
void accum_free(Accum *a);

/* ---- Contexts and commands (exec.c) ------------------------------------ */

typedef struct ClientArray {
    bool enabled;
    int size;
    uint32_t type;
    int stride;
    uint64_t addr;
} ClientArray;

/* What a context has in guest terms, which the host's OpenGL can't hold */
typedef struct ClientSide {
    /* vertex, normal, colour, index, texture coordinate, edge flag */
    ClientArray arrays[6];
    unsigned client_unit;
    /* the other units' coordinate arrays; the current one's is stale */
    ClientArray tex_arrays[TEX_UNITS];
    bool unpack_swap, pack_swap;
    uint32_t render_mode;
    uint64_t feedback_addr;
    float *feedback;
    size_t feedback_size;
    uint64_t select_addr;
    uint32_t *select;
    size_t select_size;
    Accum accum;
    bool fronts;                /* its library knows front from back */
    uint32_t draw_buffer, read_buffer;
    /* the internal format that the program gave each texture image */
    GHashTable *internal;
} ClientSide;

typedef struct ExecStaged {
    uint64_t addr;
    uint8_t *buf;
    size_t bytes;
    unsigned elem;              /* values of this size, to be swapped */
    /* pixels to turn round: row stride, components, bytes for each */
    size_t row;
    unsigned comps, comp_size;
} ExecStaged;

typedef struct Exec {
    const uint8_t *c;           /* the command, its header included */
    size_t len;
    HostGLCall *call;           /* NULL: nobody waits for this buffer */
    bool faulted;
    ClientSide *cs;
    GHashTable *draws;
    uint32_t current_draw, current_read;
    bool swapped;               /* the host's pixel store swaps bytes */
    size_t arena_used;
    GPtrArray *big;             /* what did not fit in the arena */
    GArray *staged;             /* results on their way to the guest */
    uint8_t arena[32 * KiB] QEMU_ALIGNED(16);
} Exec;

typedef struct HostGLCallDef {
    const char *name;
    bool (*run)(Exec *x, uint64_t *ret);
    const char *host;           /* the name of the host's function */
    bool imaging;               /* only a host with the imaging subset has it */
} HostGLCallDef;

extern const HostGLCallDef hostgl_calls[];
extern const unsigned hostgl_num_calls;

void client_side_init(ClientSide *cs, bool fronts);
void client_side_free(ClientSide *cs);

Exec *exec_new(void);
/*
 * Run the commands of a buffer from *at on.  False when one needs guest memory
 * that isn't there: *at is that command, which has done nothing yet.
 */
bool exec_run(Exec *x, const uint8_t *buf, size_t len, size_t *at,
              uint64_t *last);

/* ---- The guest's memory, from hostgl's thread (service.c) -------------- */

/*
 * The bytes at @addr with PIXEL_PAD zeros after them, valid until the
 * command ends.  NULL if a page is missing.
 */
const uint8_t *hostgl_read(HostGLCall *call, uint64_t addr, size_t len);
/* Store @data, which hostgl then owns, when the whole call has run */
void hostgl_write(HostGLCall *call, uint64_t addr, uint8_t *data, size_t len);
void hostgl_command_done(HostGLCall *call);

extern bool hostgl_has_imaging;
extern HostGLPresent *hostgl_present;
extern void *hostgl_present_opaque;

#endif
