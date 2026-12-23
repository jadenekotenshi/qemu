/*
 * OpenGL for guest programs: running the commands of a buffer
 *
 * The decoder (calls.c.inc) is generated: it takes the arguments out of a
 * command and calls the host's OpenGL.  This file has what it needs for that,
 * and the calls that can't go to the host as they are: pixels and arrays in
 * the guest's byte order, client arrays, and the feedback and selection
 * buffers.
 *
 * A command may find that a page of the program's memory is missing.  It
 * then returns false and runs again from its start later, so it must read
 * all it needs before it changes anything in OpenGL.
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

/* An array that is not in the command: its address is */
#define BYREF               0x80000000u

enum { GET_BOOLEAN, GET_INTEGER, GET_FLOAT, GET_DOUBLE };

enum {
    DIMS_TEXIMAGE, DIMS_COLORTABLE, DIMS_CONVOLUTIONFILTER, DIMS_HISTOGRAM,
    DIMS_MINMAX, DIMS_SEPARABLEFILTER_ROW, DIMS_SEPARABLEFILTER_COLUMN,
    DIMS_SEPARABLEFILTER_SPAN,
};

/* The host's function for each call: NULL if not looked up, or missing */
static void **funcs;
#define FUNC_MISSING        ((void *)-1)

/* ---- Arguments --------------------------------------------------------- */

static inline uint32_t x_i32(const Exec *x, size_t off)
{
    return off + 4 <= x->len ? ldl_be_p(x->c + off) : 0;
}

static inline float x_f32(const Exec *x, size_t off)
{
    union {
        uint32_t i;
        float f;
    } u = { .i = x_i32(x, off) };

    return u.f;
}

static inline double x_f64(const Exec *x, size_t off)
{
    union {
        uint64_t i;
        double d;
    } u = { .i = off + 8 <= x->len ? ldq_be_p(x->c + off) : 0 };

    return u.d;
}

static inline uint64_t x_addr(const Exec *x, size_t off)
{
    return (uint64_t)x_i32(x, off) << 32 | x_i32(x, off + 4);
}

/* Memory until the end of the command */
static void *x_alloc(Exec *x, size_t bytes)
{
    void *p;

    bytes = ROUND_UP(bytes, 16);
    if (bytes <= sizeof(x->arena) - x->arena_used) {
        p = x->arena + x->arena_used;
        x->arena_used += bytes;
        return p;
    }
    p = g_malloc(bytes);
    g_ptr_array_add(x->big, p);
    return p;
}

static const uint8_t *x_read(Exec *x, uint64_t addr, size_t len)
{
    const uint8_t *p;

    if (len > MAX_TRANSFER) {
        warn_report_once("hostgl: refused a transfer of %zu bytes", len);
        return NULL;
    }
    p = hostgl_read(x->call, addr, len);
    x->faulted |= !p;
    return p;
}

static void swap_copy(void *dst, const void *src, size_t n, unsigned size)
{
    size_t i;

    switch (HOST_BIG_ENDIAN ? 1 : size) {
    case 2:
        for (i = 0; i < n; i++) {
            ((uint16_t *)dst)[i] = lduw_be_p((const uint8_t *)src + i * 2);
        }
        break;
    case 4:
        for (i = 0; i < n; i++) {
            ((uint32_t *)dst)[i] = ldl_be_p((const uint8_t *)src + i * 4);
        }
        break;
    case 8:
        for (i = 0; i < n; i++) {
            ((uint64_t *)dst)[i] = ldq_be_p((const uint8_t *)src + i * 8);
        }
        break;
    default:
        memcpy(dst, src, n * size);
        break;
    }
}

/* Where the elements of an array argument are; NULL if it can't be read */
static const uint8_t *x_array_source(Exec *x, size_t off, size_t bytes)
{
    uint64_t at = x_addr(x, off + 4);

    if (x_i32(x, off) & BYREF) {
        return x_read(x, at, bytes);
    }
    return at <= x->len && bytes <= x->len - at ? x->c + at : NULL;
}

/*
 * An array argument of @need elements, in the host's byte order.  The host's
 * OpenGL gets no length, so a shorter one is filled up with zeros.
 */
static const void *x_array(Exec *x, size_t off, int64_t need, unsigned size)
{
    size_t n = x_i32(x, off) & ~BYREF;
    const uint8_t *src;
    uint8_t *dst;

    need = MAX(need, 0);
    if (need > MAX_TRANSFER / size) {
        warn_report_once("hostgl: refused an array of %" PRId64 " elements",
                         need);
        return NULL;
    }
    n = MIN(n, need);
    src = x_array_source(x, off, n * size);
    if (!src) {
        return NULL;
    }
    dst = x_alloc(x, (need + ARRAY_PAD) * size);
    swap_copy(dst, src, n, size);
    memset(dst + n * size, 0, (need + ARRAY_PAD - n) * size);
    return dst;
}

/* The names of glCallLists: the GL_n_BYTES types are big-endian as they are */
static const void *x_array_typed(Exec *x, size_t off, uint32_t type,
                                 int64_t need)
{
    unsigned size, swap = 1;

    switch (type) {
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
        size = swap = 2;
        break;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT:
        size = swap = 4;
        break;
    case 0x1407: /* GL_2_BYTES */
        size = 2;
        break;
    case 0x1408: /* GL_3_BYTES */
        size = 3;
        break;
    case 0x1409: /* GL_4_BYTES */
        size = 4;
        break;
    default:
        size = 1;
        break;
    }
    if (size != swap) {
        size_t n = x_i32(x, off) & ~BYREF;
        const uint8_t *src;
        uint8_t *dst;

        need = MAX(need, 0);
        if (need > MAX_TRANSFER / size) {
            return NULL;
        }
        n = MIN(n, need) * size;
        src = x_array_source(x, off, n);
        if (!src) {
            return NULL;
        }
        dst = x_alloc(x, (need + ARRAY_PAD) * size);
        memcpy(dst, src, n);
        memset(dst + n, 0, (need + ARRAY_PAD) * size - n);
        return dst;
    }
    return x_array(x, off, need, size);
}

/* Room for @need values that the call gives back to the guest at @addr */
static void *x_out(Exec *x, uint64_t addr, int64_t need, unsigned size)
{
    ExecStaged s = { .addr = addr, .elem = size };

    need = MAX(need, 0);
    if (need > MAX_TRANSFER / size) {
        warn_report_once("hostgl: refused an answer of %" PRId64 " values",
                         need);
        return NULL;
    }
    s.bytes = need * size;
    s.buf = x_alloc(x, s.bytes + ARRAY_PAD * 8);
    memset(s.buf, 0, s.bytes + ARRAY_PAD * 8);
    g_array_append_val(x->staged, s);
    return s.buf;
}

static void *x_func(Exec *x, int op)
{
    const HostGLCallDef *def = &hostgl_calls[op];

    if (!funcs[op]) {
        if (!def->imaging || hostgl_has_imaging) {
            funcs[op] = hostgl_backend->lookup(def->host);
        }
        if (!funcs[op]) {
            warn_report("hostgl: the host has no %s", def->host);
            funcs[op] = FUNC_MISSING;
        }
    }
    return funcs[op] == FUNC_MISSING ? NULL : funcs[op];
}

static int geti(uint32_t pname)
{
    int v[16] = { 0 };

    gl.GetIntegerv(pname, v);
    return v[0];
}

/* Values for each control point of an evaluator's map */
static int64_t hostgl_map_components(uint32_t target)
{
    switch (target) {
    case 0x0d91: case 0x0db1:                   /* INDEX */
    case 0x0d93: case 0x0db3:                   /* TEXTURE_COORD_1 */
        return 1;
    case 0x0d94: case 0x0db4:                   /* TEXTURE_COORD_2 */
        return 2;
    case 0x0d92: case 0x0db2:                   /* NORMAL */
    case 0x0d95: case 0x0db5:                   /* TEXTURE_COORD_3 */
    case 0x0d97: case 0x0db7:                   /* VERTEX_3 */
    case 0x8194: case 0x8195:                   /* DEFORMATION_SGIX */
        return 3;
    case 0x0d90: case 0x0db0:                   /* COLOR_4 */
    case 0x0d96: case 0x0db6:                   /* TEXTURE_COORD_4 */
    case 0x0d98: case 0x0db8:                   /* VERTEX_4 */
        return 4;
    default:
        return 0;
    }
}

/* The size of a pixel map: its enum + 0x40 */
static int64_t x_pixelmap_size(Exec *x, uint32_t map)
{
    return geti(map + 0x40);
}

static int64_t x_mapquery_count(Exec *x, uint32_t target, uint32_t query)
{
    bool two = target >= 0x0db0;
    int order[2] = { 0, 0 };

    switch (query) {
    case 0x0a01: /* GL_ORDER */
        return two ? 2 : 1;
    case 0x0a02: /* GL_DOMAIN */
        return two ? 4 : 2;
    case 0x0a00: /* GL_COEFF */
        gl.GetMapiv(target, 0x0a01, order);
        return (int64_t)order[0] * (two ? order[1] : 1) *
               hostgl_map_components(target);
    default:
        return 0;
    }
}

/* ---- Pixels ------------------------------------------------------------ */

static unsigned type_bytes(uint32_t type)
{
    switch (type) {
    case GL_BYTE:
    case GL_UNSIGNED_BYTE:
        return 1;
    case GL_SHORT:
    case GL_UNSIGNED_SHORT:
        return 2;
    case GL_INT:
    case GL_UNSIGNED_INT:
    case GL_FLOAT:
        return 4;
    case GL_DOUBLE:
        return 8;
    default:
        return 0;
    }
}

/* The size of the word that holds a whole pixel, or 0 */
static unsigned packed_bytes(uint32_t type)
{
    switch (type) {
    case 0x8032: case 0x8362:
        return 1;
    case 0x8033: case 0x8034:
    case 0x8363: case 0x8364: case 0x8365: case 0x8366:
        return 2;
    case 0x8035: case 0x8036:
    case 0x8367: case 0x8368:
        return 4;
    default:
        return 0;
    }
}

static bool pixel_layout(uint32_t format, uint32_t type, unsigned *comps,
                         unsigned *size)
{
    *comps = 1;
    *size = packed_bytes(type);
    if (*size) {
        return true;
    }
    *size = type_bytes(type);
    switch (format) {
    case 0x1900 ... 0x1906:     /* the formats with one component */
    case 0x1909:                /* GL_LUMINANCE */
        break;
    case 0x190a:                /* GL_LUMINANCE_ALPHA */
    case 0x81bb:                /* GL_YCRCB_422_SGIX */
        *comps = 2;
        break;
    case 0x1907:                /* GL_RGB */
    case 0x80e0:                /* GL_BGR */
    case 0x81bc:                /* GL_YCRCB_444_SGIX */
        *comps = 3;
        break;
    case GL_RGBA:
    case GL_BGRA:
    case GL_ABGR_EXT:
    case 0x800c:                /* GL_CMYK_EXT */
        *comps = 4;
        break;
    case 0x800d:                /* GL_CMYKA_EXT */
        *comps = 5;
        break;
    default:
        return false;
    }
    return *size;
}

/* No host has GL_ABGR_EXT: x_image() turns the components round */
static uint32_t hostgl_format(uint32_t format)
{
    return format == GL_ABGR_EXT ? GL_RGBA : format;
}

/* In a packed pixel, the type does that */
static uint32_t hostgl_type(uint32_t format, uint32_t type)
{
    if (format == GL_ABGR_EXT) {
        switch (type) {
        case 0x8033:
            return 0x8365;
        case 0x8034:
            return 0x8366;
        case 0x8035:
            return 0x8367;
        case 0x8036:
            return 0x8368;
        case 0x8365:
            return 0x8033;
        case 0x8367:
            return 0x8035;
        }
    }
    return type;
}

static void reverse_components(uint8_t *buf, size_t bytes, size_t row,
                               unsigned comps, unsigned size)
{
    size_t base, at, group = comps * size;
    unsigned i, b;

    for (base = 0; base < bytes; base += row) {
        size_t end = MIN(base + row, bytes);

        for (at = base; at + group <= end; at += group) {
            for (i = 0; i < comps / 2; i++) {
                uint8_t *lo = buf + at + i * size;
                uint8_t *hi = buf + at + (comps - 1 - i) * size;

                for (b = 0; b < size; b++) {
                    uint8_t t = lo[b];

                    lo[b] = hi[b];
                    hi[b] = t;
                }
            }
        }
    }
}

/*
 * The pixels at @addr, in *p for the host's OpenGL.  Their size comes from the
 * dimensions, the format and the pixel store (OpenGL 1.1, 3.6.4).  The host's
 * pixel store is told to swap the bytes.  For @out the guest gets the buffer
 * after the call.
 */
static bool x_image(Exec *x, void **p, uint64_t addr, const int32_t *dims,
                    int ndims, uint32_t format, uint32_t type, bool bitmap,
                    bool out)
{
    int64_t w = dims[0], h = ndims > 1 ? dims[1] : 1;
    int64_t depth = 1, align, len, row, last, bytes;
    int64_t skip_rows, skip_pixels;
    unsigned comps = 1, size = 1;
    ExecStaged s = { .addr = addr };
    bool swap, reverse;
    uint8_t *buf;
    int i;

    *p = NULL;
    for (i = 0; i < ndims; i++) {
        if (dims[i] < 0) {
            return false;
        }
        if (dims[i] > 65536) {
            warn_report_once("hostgl: refused a picture of %d pixels",
                             dims[i]);
            return false;
        }
    }
    for (i = 2; i < ndims; i++) {
        depth *= dims[i];
    }
    if (!addr || !w || !h || !depth) {
        return true;
    }
    bitmap |= type == GL_BITMAP;
    align = MAX(geti(out ? GL_PACK_ALIGNMENT : GL_UNPACK_ALIGNMENT), 1);
    len = geti(out ? GL_PACK_ROW_LENGTH : GL_UNPACK_ROW_LENGTH);
    len = len > 0 ? len : w;
    skip_rows = MAX(geti(out ? GL_PACK_SKIP_ROWS : GL_UNPACK_SKIP_ROWS), 0);
    skip_pixels = MAX(geti(out ? GL_PACK_SKIP_PIXELS :
                           GL_UNPACK_SKIP_PIXELS), 0);
    if (bitmap) {
        row = QEMU_ALIGN_UP(DIV_ROUND_UP(len, 8), align);
        last = DIV_ROUND_UP(skip_pixels + w, 8);
    } else {
        if (!pixel_layout(format, type, &comps, &size)) {
            return false;
        }
        row = len * comps * size;
        if (size < align) {
            row = QEMU_ALIGN_UP(row, align);
        }
        last = (skip_pixels + w) * comps * size;
    }
    if (row > MAX_TRANSFER || skip_rows > MAX_TRANSFER) {
        return false;
    }
    bytes = (skip_rows + h - 1) * row + last;
    if (ndims > 2) {
        int64_t rows = geti(out ? GL_PACK_IMAGE_HEIGHT :
                            GL_UNPACK_IMAGE_HEIGHT);
        int64_t skip = geti(out ? GL_PACK_SKIP_IMAGES :
                            GL_UNPACK_SKIP_IMAGES);

        rows = CLAMP(rows, 0, 65536);
        skip = CLAMP(skip, 0, 65536);
        if (bytes > MAX_TRANSFER || skip + depth > MAX_TRANSFER) {
            return false;
        }
        bytes += (skip + depth - 1) * (rows ? rows : h) * row;
    }
    if (bytes <= 0 || bytes > MAX_TRANSFER) {
        warn_report_once("hostgl: refused a picture of %" PRId64 " bytes",
                         bytes);
        return false;
    }

    reverse = format == GL_ABGR_EXT && !bitmap && !packed_bytes(type);
    if (out && !reverse) {
        buf = x_alloc(x, bytes + PIXEL_PAD);
        memset(buf, 0, bytes + PIXEL_PAD);
    } else {
        const uint8_t *src = x_read(x, addr, bytes);

        if (!src) {
            return false;
        }
        buf = (uint8_t *)src;
        if (reverse) {
            /* the data stays as it was, for when the command runs again */
            buf = x_alloc(x, bytes + PIXEL_PAD);
            memcpy(buf, src, bytes + PIXEL_PAD);
            if (!out) {
                reverse_components(buf, bytes, row, comps, size);
            }
        }
    }
    if (out) {
        s.buf = buf;
        s.bytes = bytes;
        s.elem = 1;
        if (reverse) {
            s.row = row;
            s.comps = comps;
            s.comp_size = size;
        }
        g_array_append_val(x->staged, s);
    }

    swap = size > 1 && !bitmap;
    swap ^= HOST_BIG_ENDIAN && swap;
    swap ^= out ? x->cs->pack_swap : x->cs->unpack_swap;
    if (swap || x->swapped) {
        gl.PixelStorei(out ? GL_PACK_SWAP_BYTES : GL_UNPACK_SWAP_BYTES, swap);
    }
    x->swapped |= swap;
    *p = buf;
    return true;
}

/* The size of a picture that a call reads back without naming it */
static int x_dims_from(Exec *x, int what, uint32_t target, int level,
                       int32_t *d)
{
    static void (*table)(uint32_t, uint32_t, int *);
    static void (*filter)(uint32_t, uint32_t, int *);
    static void (*histogram)(uint32_t, uint32_t, int *);
    int w = 0, h = 0, depth = 0;

    if (!table && hostgl_has_imaging) {
        table = hostgl_backend->lookup("glGetColorTableParameteriv");
        filter = hostgl_backend->lookup("glGetConvolutionParameteriv");
        histogram = hostgl_backend->lookup("glGetHistogramParameteriv");
    }
    switch (what) {
    case DIMS_TEXIMAGE:
        gl.GetTexLevelParameteriv(target, level, 0x1000, &w);
        gl.GetTexLevelParameteriv(target, level, 0x1001, &h);
        gl.GetTexLevelParameteriv(target, level, 0x8071, &depth);
        gl.GetError();
        d[0] = w;
        d[1] = MAX(h, 1);
        d[2] = depth;
        return depth > 1 ? 3 : 2;
    case DIMS_COLORTABLE:
        if (table) {
            table(target, 0x80d9, &w);
        }
        break;
    case DIMS_HISTOGRAM:
        if (histogram) {
            histogram(target, 0x8026, &w);
        }
        break;
    case DIMS_MINMAX:
        w = 2;
        break;
    case DIMS_CONVOLUTIONFILTER:
    case DIMS_SEPARABLEFILTER_ROW:
    case DIMS_SEPARABLEFILTER_COLUMN:
        if (filter) {
            filter(target, 0x8018, &w);
            filter(target, 0x8019, &h);
        }
        if (what == DIMS_CONVOLUTIONFILTER) {
            d[0] = w;
            d[1] = h;
            return 2;
        }
        w = what == DIMS_SEPARABLEFILTER_ROW ? w : h;
        break;
    default:
        break;
    }
    d[0] = w;
    return 1;
}

/* ---- Calls that need care ----------------------------------------------- */

static int64_t internal_key(uint32_t target, int level)
{
    int tex = 0;

    switch (target) {
    case GL_TEXTURE_1D:
        tex = geti(0x8068);
        break;
    case GL_TEXTURE_2D:
        tex = geti(0x8069);
        break;
    case 0x806f: /* GL_TEXTURE_3D */
        tex = geti(0x806a);
        break;
    case 0x8063: /* the proxies */
    case 0x8064:
    case 0x8070:
        break;
    default:
        return -1;
    }
    return ((int64_t)tex << 32 | (target & 0xffff) << 8 | (level & 0xff)) &
           INT64_MAX;
}

/*
 * IRIX answers GL_TEXTURE_INTERNAL_FORMAT with the format that the program
 * gave, and programs compare the two: a host answers with the one it chose.
 */
static void x_note_internal(Exec *x, uint32_t target, int level, int internal)
{
    int64_t key = internal_key(target, level);

    if (key >= 0) {
        g_hash_table_insert(x->cs->internal, g_memdup2(&key, sizeof(key)),
                            GINT_TO_POINTER(internal));
    }
}

static void x_internal_answer(Exec *x, uint32_t target, int level,
                              uint32_t pname, int32_t *i, float *f)
{
    int64_t key;
    void *asked;

    if (pname != GL_TEXTURE_INTERNAL_FORMAT || !(i ? *i : *f)) {
        return;
    }
    key = internal_key(target, level);
    if (key < 0) {
        return;
    }
    asked = g_hash_table_lookup(x->cs->internal, &key);
    if (asked && i) {
        *i = GPOINTER_TO_INT(asked);
    } else if (asked) {
        *f = GPOINTER_TO_INT(asked);
    }
}

static void set_value(void *out, int kind, int i, float v)
{
    switch (kind) {
    case GET_BOOLEAN:
        ((uint8_t *)out)[i] = v != 0;
        break;
    case GET_INTEGER:
        ((int32_t *)out)[i] = v;
        break;
    case GET_FLOAT:
        ((float *)out)[i] = v;
        break;
    case GET_DOUBLE:
        ((double *)out)[i] = v;
        break;
    }
}

/* State that the host doesn't have, or not as the guest must see it */
static bool x_get_ours(Exec *x, uint32_t pname, void *out, int kind)
{
    int i;

    switch (pname) {
    case GL_ACCUM_RED_BITS ... GL_ACCUM_ALPHA_BITS:
        set_value(out, kind, 0, 16);
        return true;
    case GL_ACCUM_CLEAR_VALUE:
        for (i = 0; i < 4; i++) {
            set_value(out, kind, i, x->cs->accum.clear[i]);
        }
        return true;
    case GL_MAX_TEXTURE_UNITS:
        set_value(out, kind, 0, MIN(geti(pname), TEX_UNITS));
        return true;
    case GL_COLOR_MATRIX:
    case GL_COLOR_MATRIX_STACK_DEPTH:
    case GL_MAX_COLOR_MATRIX_STACK_DEPTH:
        /*
         * SGI's IRIS GL library sizes a stack from this and crashes on 0.
         * A host without the imaging functions gets the Impact's answers.
         */
        if (hostgl_has_imaging) {
            return false;
        }
        if (pname == GL_COLOR_MATRIX) {
            for (i = 0; i < 16; i++) {
                set_value(out, kind, i, i % 5 == 0);
            }
        } else {
            set_value(out, kind, 0,
                      pname == GL_COLOR_MATRIX_STACK_DEPTH ? 1 : 2);
        }
        return true;
    default:
        return false;
    }
}

static void x_resolve_read(Exec *x)
{
    draw_resolve(draw_get(x->draws, x->current_read));
}

static void x_accum(Exec *x, uint32_t op, float value)
{
    x_resolve_read(x);
    accum_op(&x->cs->accum, draw_get(x->draws, x->current_draw), op, value);
}

static void x_clear_accum(Exec *x, float r, float g, float b, float a)
{
    float *clear = x->cs->accum.clear;

    clear[0] = CLAMP(r, -1.0f, 1.0f);
    clear[1] = CLAMP(g, -1.0f, 1.0f);
    clear[2] = CLAMP(b, -1.0f, 1.0f);
    clear[3] = CLAMP(a, -1.0f, 1.0f);
}

static void x_clear(Exec *x, uint32_t mask)
{
    if (mask & GL_ACCUM_BUFFER_BIT) {
        accum_clear(&x->cs->accum, draw_get(x->draws, x->current_draw));
        mask &= ~GL_ACCUM_BUFFER_BIT;
    }
    if (mask) {
        gl.Clear(mask);
    }
}

static void x_enable(Exec *x, uint32_t cap, bool on)
{
    if (on) {
        gl.Enable(cap);
        return;
    }
    gl.Disable(cap);
#ifdef CONFIG_DARWIN
    /*
     * With lighting on, macOS draws nothing more after a clip plane is
     * switched off, until lighting itself is switched.
     */
    if (cap >= GL_CLIP_PLANE0 && cap < GL_CLIP_PLANE0 + 6 &&
        gl.IsEnabled(GL_LIGHTING)) {
        gl.Disable(GL_LIGHTING);
        gl.Enable(GL_LIGHTING);
    }
#endif
}

static uint64_t x_is_enabled(Exec *x, uint32_t cap)
{
    return gl.IsEnabled(cap);
}

static void x_pixel_store(Exec *x, uint32_t pname, float v)
{
    if (pname == GL_UNPACK_SWAP_BYTES) {
        x->cs->unpack_swap = v != 0;
    } else if (pname == GL_PACK_SWAP_BYTES) {
        x->cs->pack_swap = v != 0;
    } else {
        gl.PixelStoref(pname, v);
    }
}

static void x_color_buffer(Exec *x, bool draw, uint32_t mode)
{
    ClientSide *cs = x->cs;

    if (draw) {
        cs->draw_buffer = mode;
        draw_buffers(draw_get(x->draws, x->current_draw), NULL, cs->fronts,
                     mode, 0);
    } else {
        cs->read_buffer = mode;
        draw_buffers(NULL, draw_get(x->draws, x->current_read), cs->fronts,
                     0, mode);
    }
}

/* EXT's bias is a depth value; OpenGL 1.1 counts the smallest steps */
static void x_polygon_offset_ext(Exec *x, float factor, float bias)
{
    gl.PolygonOffset(factor, bias * 16777215.0f);
}

/* ARB's units, SGIS's, or a plain number */
static uint32_t texture_unit(uint32_t target)
{
    if (target == GL_TEXTURE0_SGIS || target == GL_TEXTURE1_SGIS) {
        return GL_TEXTURE0 + target - GL_TEXTURE0_SGIS;
    }
    return target < 32 ? GL_TEXTURE0 + target : target;
}

static void set_client_unit(ClientSide *cs, uint32_t unit)
{
    unit -= GL_TEXTURE0;
    if (unit < TEX_UNITS && unit != cs->client_unit) {
        cs->tex_arrays[cs->client_unit] = cs->arrays[4];
        cs->arrays[4] = cs->tex_arrays[unit];
        cs->client_unit = unit;
    }
}

static void x_client_active_texture(Exec *x, uint32_t target)
{
    uint32_t unit = texture_unit(target);

    gl.ClientActiveTexture(unit);
    set_client_unit(x->cs, unit);
}

static void x_select_texture(Exec *x, uint32_t target)
{
    gl.ActiveTexture(texture_unit(target));
    x_client_active_texture(x, target);
}

static void x_mtex_coord2f(Exec *x, uint32_t target, float s, float t)
{
    gl.MultiTexCoord2f(texture_unit(target), s, t);
}

/* ---- Client arrays ------------------------------------------------------ */

static void x_client_state(Exec *x, uint32_t cap, bool on)
{
    if (cap - GL_VERTEX_ARRAY < 6) {
        x->cs->arrays[cap - GL_VERTEX_ARRAY].enabled = on;
    }
    if (on) {
        gl.EnableClientState(cap);
    } else {
        gl.DisableClientState(cap);
    }
}

static void x_array_pointer(Exec *x, int which, int size, uint32_t type,
                            int stride, uint64_t addr)
{
    ClientArray *a = &x->cs->arrays[which];

    a->size = size;
    a->type = type;
    a->stride = stride;
    a->addr = addr;
}

static void x_interleaved_arrays(Exec *x, uint32_t format, int stride,
                                 uint64_t addr)
{
    /* the sizes of the coordinates, colours, normals and vertices */
    static const struct {
        uint8_t tex, col, ub, norm, vert;
    } formats[] = {
        { 0, 0, 0, 0, 2 }, { 0, 0, 0, 0, 3 }, { 0, 4, 1, 0, 2 },
        { 0, 4, 1, 0, 3 }, { 0, 3, 0, 0, 3 }, { 0, 0, 0, 3, 3 },
        { 0, 4, 0, 3, 3 }, { 2, 0, 0, 0, 3 }, { 4, 0, 0, 0, 4 },
        { 2, 4, 1, 0, 3 }, { 2, 3, 0, 0, 3 }, { 2, 0, 0, 3, 3 },
        { 2, 4, 0, 3, 3 }, { 4, 4, 0, 3, 4 },
    };
    static const uint8_t order[] = { 4, 2, 1, 0 };
    unsigned i = format - 0x2a20;
    int sizes[4], off = 0, at[4], k;

    if (i >= ARRAY_SIZE(formats)) {
        return;
    }
    sizes[0] = formats[i].tex;
    sizes[1] = formats[i].col;
    sizes[2] = formats[i].norm;
    sizes[3] = formats[i].vert;
    for (k = 0; k < 4; k++) {
        at[k] = off;
        off += k == 1 && formats[i].ub ? 4 : sizes[k] * 4;
    }
    x_client_state(x, GL_VERTEX_ARRAY + 5, false);
    x_client_state(x, GL_VERTEX_ARRAY + 3, false);
    for (k = 0; k < 4; k++) {
        x_client_state(x, GL_VERTEX_ARRAY + order[k], sizes[k]);
        if (sizes[k]) {
            x_array_pointer(x, order[k], sizes[k],
                            k == 1 && formats[i].ub ? GL_UNSIGNED_BYTE :
                            GL_FLOAT, stride ? stride : off, addr + at[k]);
        }
    }
}

typedef struct ArrayCopy {
    int which;
    unsigned unit;
    const ClientArray *a;
    const uint8_t *src;
    size_t stride, elem;
    uint8_t *data;
} ArrayCopy;

/*
 * Copies of the elements @first to @first + @n - 1 of all enabled arrays, in
 * the host's byte order, and the host's arrays pointed at them.
 */
static bool x_load_arrays(Exec *x, int64_t first, int64_t n)
{
    ArrayCopy copies[5 + TEX_UNITS], *c;
    ClientSide *cs = x->cs;
    int count = 0, i;
    unsigned u, k;
    int64_t e;

    for (i = 0; i < 6; i++) {
        for (u = 0; u < (i == 4 ? TEX_UNITS : 1); u++) {
            const ClientArray *a = i == 4 && u != cs->client_unit ?
                                   &cs->tex_arrays[u] : &cs->arrays[i];

            if (a->enabled && a->addr) {
                copies[count++] = (ArrayCopy) {
                    .which = i, .unit = u, .a = a,
                };
            }
        }
    }
    for (c = copies; c < copies + count; c++) {
        unsigned each = c->which == 5 ? 1 : type_bytes(c->a->type);

        c->elem = each * (c->which == 5 ? 1 : CLAMP(c->a->size, 1, 4));
        c->stride = c->a->stride > 0 ? c->a->stride : c->elem;
        if (!each || c->stride > MAX_TRANSFER) {
            return false;
        }
        c->src = x_read(x, c->a->addr + first * c->stride,
                        (n - 1) * c->stride + c->elem);
        if (!c->src) {
            return false;
        }
    }
    for (c = copies; c < copies + count; c++) {
        unsigned each = c->which == 5 ? 1 : type_bytes(c->a->type);
        const uint8_t *base;

        k = c->elem / each;
        c->data = x_alloc(x, n * c->elem);
        if (c->stride == c->elem) {
            swap_copy(c->data, c->src, n * k, each);
        } else {
            for (e = 0; e < n; e++) {
                swap_copy(c->data + e * c->elem, c->src + e * c->stride, k,
                          each);
            }
        }
        /* element @first is the first of the copy */
        base = (const uint8_t *)((uintptr_t)c->data - first * c->elem);
        switch (c->which) {
        case 0:
            gl.VertexPointer(c->a->size, c->a->type, 0, base);
            break;
        case 1:
            gl.NormalPointer(c->a->type, 0, base);
            break;
        case 2:
            gl.ColorPointer(c->a->size, c->a->type, 0, base);
            break;
        case 3:
            gl.IndexPointer(c->a->type, 0, base);
            break;
        case 4:
            gl.ClientActiveTexture(GL_TEXTURE0 + c->unit);
            gl.TexCoordPointer(c->a->size, c->a->type, 0, base);
            gl.ClientActiveTexture(GL_TEXTURE0 + cs->client_unit);
            break;
        case 5:
            gl.EdgeFlagPointer(0, base);
            break;
        }
    }
    return true;
}

static bool x_draw_arrays(Exec *x, uint32_t mode, int first, int count)
{
    if (first < 0 || count <= 0) {
        return true;
    }
    if (!x_load_arrays(x, first, count)) {
        return false;
    }
    gl.DrawArrays(mode, first, count);
    return true;
}

static bool x_draw_elements(Exec *x, uint32_t mode, int count, uint32_t type,
                            uint64_t addr)
{
    unsigned size = type_bytes(type);
    uint32_t lo = UINT32_MAX, hi = 0;
    const uint8_t *src;
    void *idx;
    int i;

    if (count <= 0 || !addr || !size || size > 4) {
        return true;
    }
    src = x_read(x, addr, (size_t)count * size);
    if (!src) {
        return false;
    }
    idx = x_alloc(x, (size_t)count * size);
    swap_copy(idx, src, count, size);
    for (i = 0; i < count; i++) {
        uint32_t v = size == 1 ? ((uint8_t *)idx)[i] :
                     size == 2 ? ((uint16_t *)idx)[i] : ((uint32_t *)idx)[i];

        lo = MIN(lo, v);
        hi = MAX(hi, v);
    }
    if (!x_load_arrays(x, lo, (int64_t)hi - lo + 1)) {
        return false;
    }
    gl.DrawElements(mode, count, type, idx);
    return true;
}

/* ---- Feedback and selection --------------------------------------------- */

/* The host writes into these until the next one is given */
static bool x_feedback_buffer(Exec *x, int size, uint32_t type, uint64_t addr)
{
    ClientSide *cs = x->cs;
    float *old = cs->feedback;

    if (size < 0 || size > MAX_TRANSFER / 4) {
        return false;
    }
    cs->feedback = g_new0(float, size + 1);
    cs->feedback_size = size;
    cs->feedback_addr = addr;
    gl.FeedbackBuffer(size, type, cs->feedback);
    g_free(old);
    return true;
}

static bool x_select_buffer(Exec *x, int size, uint64_t addr)
{
    ClientSide *cs = x->cs;
    uint32_t *old = cs->select;

    if (size < 0 || size > MAX_TRANSFER / 4) {
        return false;
    }
    cs->select = g_new0(uint32_t, size + 1);
    cs->select_size = size;
    cs->select_addr = addr;
    gl.SelectBuffer(size, cs->select);
    g_free(old);
    return true;
}

static void x_put32(Exec *x, uint64_t addr, const void *src, size_t n)
{
    if (addr && n) {
        uint8_t *data = g_malloc(n * 4);

        swap_copy(data, src, n, 4);
        hostgl_write(x->call, addr, data, n * 4);
    }
}

/* The end of either mode copies what the host wrote to the program */
static uint64_t x_render_mode(Exec *x, uint32_t mode)
{
    ClientSide *cs = x->cs;
    uint32_t old = cs->render_mode;
    int r = gl.RenderMode(mode);
    size_t n = 0;
    int i;

    cs->render_mode = mode;
    if (old == GL_FEEDBACK && cs->feedback) {
        n = r < 0 ? cs->feedback_size : MIN(r, cs->feedback_size);
        x_put32(x, cs->feedback_addr, cs->feedback, n);
    } else if (old == GL_SELECT && cs->select) {
        /* a hit is the number of names, two depths, and the names */
        for (i = 0; i < r && n < cs->select_size; i++) {
            n += 3 + (size_t)cs->select[n];
        }
        n = r < 0 ? cs->select_size : MIN(n, cs->select_size);
        x_put32(x, cs->select_addr, cs->select, n);
    }
    return (uint32_t)r;
}

/* ---- The decoder -------------------------------------------------------- */

#include "calls.c.inc"

/* After a command: its answers go to the guest */
static void x_finish(Exec *x, bool ok)
{
    unsigned i;

    for (i = 0; ok && i < x->staged->len; i++) {
        ExecStaged *s = &g_array_index(x->staged, ExecStaged, i);
        uint8_t *data;

        if (!s->addr || !s->bytes) {
            continue;
        }
        if (s->comps > 1) {
            reverse_components(s->buf, s->bytes, s->row, s->comps,
                               s->comp_size);
        }
        data = g_malloc(s->bytes);
        swap_copy(data, s->buf, s->bytes / s->elem, s->elem);
        hostgl_write(x->call, s->addr, data, s->bytes);
    }
    if (x->staged->len) {
        g_array_set_size(x->staged, 0);
    }
    if (x->swapped) {
        /* only when there is something to undo: we may be after a glBegin */
        gl.PixelStorei(GL_UNPACK_SWAP_BYTES, 0);
        gl.PixelStorei(GL_PACK_SWAP_BYTES, 0);
        x->swapped = false;
    }
    if (x->big->len) {
        g_ptr_array_set_size(x->big, 0);
    }
    x->arena_used = 0;
}

bool exec_run(Exec *x, const uint8_t *buf, size_t len, size_t *at,
              uint64_t *last)
{
    while (*at + 4 <= len) {
        uint32_t head = ldl_be_p(buf + *at);
        unsigned op = head >> 16;
        bool ok;

        x->c = buf + *at;
        x->len = (head & 0xffff) * 4;
        x->faulted = false;
        if (!x->len || x->len > len - *at) {
            warn_report_once("hostgl: a program sent a malformed command");
            break;
        }
        if (op < hostgl_num_calls && hostgl_calls[op].run) {
            uint64_t ret = 0;

            ok = hostgl_calls[op].run(x, &ret);
            x_finish(x, ok);
            if (x->faulted) {
                return false;
            }
            if (ok) {
                *last = ret;
            }
        } else {
            warn_report_once("hostgl: %s is not available",
                             op < hostgl_num_calls ? hostgl_calls[op].name :
                             "an unknown call");
        }
        if (x->call) {
            hostgl_command_done(x->call);
        }
        *at += x->len;
    }
    return true;
}

Exec *exec_new(void)
{
    Exec *x = g_new0(Exec, 1);

    x->big = g_ptr_array_new_with_free_func(g_free);
    x->staged = g_array_new(false, false, sizeof(ExecStaged));
    if (!funcs) {
        funcs = g_new0(void *, hostgl_num_calls);
    }
    return x;
}

void client_side_init(ClientSide *cs, bool fronts)
{
    int i;

    memset(cs, 0, sizeof(*cs));
    cs->fronts = fronts;
    cs->draw_buffer = cs->read_buffer = GL_BACK;
    for (i = 0; i < 6; i++) {
        cs->arrays[i].size = i == 1 ? 3 : i == 3 || i == 5 ? 1 : 4;
        cs->arrays[i].type = i == 5 ? GL_UNSIGNED_BYTE : GL_FLOAT;
    }
    for (i = 0; i < TEX_UNITS; i++) {
        cs->tex_arrays[i] = cs->arrays[4];
    }
    cs->internal = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                         NULL);
}

void client_side_free(ClientSide *cs)
{
    g_free(cs->feedback);
    g_free(cs->select);
    g_hash_table_destroy(cs->internal);
    accum_free(&cs->accum);
}
