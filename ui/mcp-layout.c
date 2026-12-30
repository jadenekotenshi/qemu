/*
 * MCP: find the windows on the screen and the free desktop around them
 * (see qapi/mcp.json, screen-layout)
 *
 * Old desktops are a plain colour or a small repeating pattern.  The
 * pattern is taken from the screen edges, where the desktop most often
 * shows: the 16x16 cell that comes up most there is its tile, since
 * the patterns of old desktops repeat every 1, 2, 4, 8 or 16 pixels
 * from the top-left corner.  A cell whose every pixel matches the tile
 * is desktop; the other cells, joined where they touch, are the things
 * on it, cut to the pixels that differ, and split again where a row or
 * column of desktop runs across.  Windows that overlap become one thing
 * with desktop at a corner of its box.  The free areas are the biggest
 * rectangles of desktop cells.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-mcp.h"
#include "ui/console.h"
#include "ui/pointer.h"
#include "ui-mcp.h"

#define LAYOUT_CELL         16
#define LAYOUT_SMALL        64      /* px: smaller both ways is small */
#define LAYOUT_BAR          48      /* px: a bar is at most this thick */
#define LAYOUT_POINTER      40      /* px: the pointer is smaller */
#define LAYOUT_ITEMS        32
#define LAYOUT_FREE         4
#define LAYOUT_FREE_MIN     64      /* px: smaller free areas don't count */
#define LAYOUT_CORNER       10      /* px: a desktop square at a corner */
#define LAYOUT_DEPTH        16      /* splits of one item, at most */

typedef struct Layout {
    const uint32_t *px;
    int stride;                 /* in pixels */
    int w, h, cw, ch;
    uint32_t tile[LAYOUT_CELL][LAYOUT_CELL];
    uint8_t *desk;              /* per cell: all of it is desktop */
    int *label;                 /* per cell: the item it is part of, or 0 */
} Layout;

typedef struct LayoutItem {
    int x0, y0, x1, y1;         /* pixels, inclusive */
    uint8_t corners;            /* desktop at: 1 top left, 2 top right,
                                   4 bottom left, 8 bottom right */
} LayoutItem;

static inline uint32_t layout_px(const Layout *l, int x, int y)
{
    return l->px[y * l->stride + x] & 0xffffff;
}

static inline bool layout_desk_px(const Layout *l, int x, int y)
{
    return layout_px(l, x, y) == l->tile[y % LAYOUT_CELL][x % LAYOUT_CELL];
}

static uint64_t layout_cell_hash(const Layout *l, int cx, int cy)
{
    uint64_t hash = 0xcbf29ce484222325ull;
    int x, y;

    for (y = cy * LAYOUT_CELL; y < (cy + 1) * LAYOUT_CELL; y++) {
        for (x = cx * LAYOUT_CELL; x < (cx + 1) * LAYOUT_CELL; x++) {
            hash = (hash ^ layout_px(l, x, y)) * 0x100000001b3ull;
        }
    }
    return hash;
}

/*
 * The desktop's tile: the full cell that comes up most along the screen
 * edges, if it is at least a quarter of them
 */
static bool layout_find_tile(Layout *l, uint32_t *colour, bool *plain)
{
    int fw = l->w / LAYOUT_CELL, fh = l->h / LAYOUT_CELL;
    g_autoptr(GHashTable) count = g_hash_table_new_full(g_int64_hash,
                                                        g_int64_equal,
                                                        g_free, NULL);
    int edge = 0, best = 0, bx = 0, by = 0, cx, cy, x, y;

    if (fw < 2 || fh < 2) {
        return false;
    }
    for (cy = 0; cy < fh; cy++) {
        for (cx = 0; cx < fw; cx++) {
            uint64_t *key;
            int n;

            if (cy && cy != fh - 1 && cx && cx != fw - 1) {
                continue;
            }
            key = g_new(uint64_t, 1);
            *key = layout_cell_hash(l, cx, cy);
            n = GPOINTER_TO_INT(g_hash_table_lookup(count, key)) + 1;
            g_hash_table_replace(count, key, GINT_TO_POINTER(n));
            if (n > best) {
                best = n;
                bx = cx;
                by = cy;
            }
            edge++;
        }
    }
    if (best * 4 < edge) {
        return false;
    }
    *plain = true;
    for (y = 0; y < LAYOUT_CELL; y++) {
        for (x = 0; x < LAYOUT_CELL; x++) {
            l->tile[y][x] = layout_px(l, bx * LAYOUT_CELL + x,
                                      by * LAYOUT_CELL + y);
            *plain &= l->tile[y][x] == l->tile[0][0];
        }
    }
    *colour = l->tile[0][0];
    return true;
}

static bool layout_desk_cell(const Layout *l, int cx, int cy)
{
    int x, y;

    for (y = cy * LAYOUT_CELL; y < MIN(l->h, (cy + 1) * LAYOUT_CELL); y++) {
        for (x = cx * LAYOUT_CELL; x < MIN(l->w, (cx + 1) * LAYOUT_CELL);
             x++) {
            if (!layout_desk_px(l, x, y)) {
                return false;
            }
        }
    }
    return true;
}

/* Is @x, @y a pixel of item @id, not desktop? */
static inline bool layout_item_px(const Layout *l, int id, int x, int y)
{
    return l->label[(y / LAYOUT_CELL) * l->cw + x / LAYOUT_CELL] == id &&
           !layout_desk_px(l, x, y);
}

static bool layout_row_clear(const Layout *l, int id, int y, int x0, int x1)
{
    int x;

    for (x = x0; x <= x1; x++) {
        if (layout_item_px(l, id, x, y)) {
            return false;
        }
    }
    return true;
}

static bool layout_col_clear(const Layout *l, int id, int x, int y0, int y1)
{
    int y;

    for (y = y0; y <= y1; y++) {
        if (layout_item_px(l, id, x, y)) {
            return false;
        }
    }
    return true;
}

/* Is the @k x @k square at @x, @y free of item @id? */
static bool layout_square_clear(const Layout *l, int id, int x, int y, int k)
{
    int i;

    for (i = 0; i < k; i++) {
        if (!layout_row_clear(l, id, y + i, x, x + k - 1)) {
            return false;
        }
    }
    return true;
}

/*
 * Cut the box of item @id to its pixels; split it where a row or a
 * column of desktop runs across (two windows less than a cell apart),
 * and add the pieces to @out.  Small things are not split, so that an
 * icon stays one with its label, and no piece is thinner than a corner.
 */
static void layout_split(const Layout *l, int id, int x0, int y0, int x1,
                         int y1, int depth, GArray *out)
{
    LayoutItem it;
    int x, y, k;

    while (y0 < y1 && layout_row_clear(l, id, y0, x0, x1)) {
        y0++;
    }
    while (y1 > y0 && layout_row_clear(l, id, y1, x0, x1)) {
        y1--;
    }
    while (x0 < x1 && layout_col_clear(l, id, x0, y0, y1)) {
        x0++;
    }
    while (x1 > x0 && layout_col_clear(l, id, x1, y0, y1)) {
        x1--;
    }
    if (depth < LAYOUT_DEPTH &&
        (x1 - x0 >= LAYOUT_SMALL || y1 - y0 >= LAYOUT_SMALL)) {
        for (x = x0 + LAYOUT_CORNER; x <= x1 - LAYOUT_CORNER; x++) {
            if (layout_col_clear(l, id, x, y0, y1)) {
                layout_split(l, id, x0, y0, x - 1, y1, depth + 1, out);
                layout_split(l, id, x + 1, y0, x1, y1, depth + 1, out);
                return;
            }
        }
        for (y = y0 + LAYOUT_CORNER; y <= y1 - LAYOUT_CORNER; y++) {
            if (layout_row_clear(l, id, y, x0, x1)) {
                layout_split(l, id, x0, y0, x1, y - 1, depth + 1, out);
                layout_split(l, id, x0, y + 1, x1, y1, depth + 1, out);
                return;
            }
        }
    }
    it.x0 = x0;
    it.y0 = y0;
    it.x1 = x1;
    it.y1 = y1;
    /* rounded corners and shadows leave less than this */
    k = MIN(LAYOUT_CORNER, MIN(x1 - x0 + 1, y1 - y0 + 1) / 4);
    it.corners = 0;
    if (k >= 2) {
        it.corners = layout_square_clear(l, id, x0, y0, k) |
                     layout_square_clear(l, id, x1 - k + 1, y0, k) << 1 |
                     layout_square_clear(l, id, x0, y1 - k + 1, k) << 2 |
                     layout_square_clear(l, id, x1 - k + 1, y1 - k + 1, k)
                     << 3;
    }
    g_array_append_val(out, it);
}

/* The cells joined to @cx, @cy, as item @id; they get its label */
static void layout_item(const Layout *l, int id, int cx, int cy,
                        GArray *out)
{
    g_autofree int *stack = g_new(int, l->cw * l->ch);
    int n = 0, x0 = cx, y0 = cy, x1 = cx, y1 = cy;

    stack[n++] = cy * l->cw + cx;
    l->label[cy * l->cw + cx] = id;
    while (n) {
        int c = stack[--n], x = c % l->cw, y = c / l->cw;
        static const int d[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 },
                                     { 0, -1 } };
        int i;

        x0 = MIN(x0, x);
        y0 = MIN(y0, y);
        x1 = MAX(x1, x);
        y1 = MAX(y1, y);
        for (i = 0; i < 4; i++) {
            int nx = x + d[i][0], ny = y + d[i][1];

            if (nx < 0 || ny < 0 || nx >= l->cw || ny >= l->ch ||
                l->label[ny * l->cw + nx] || l->desk[ny * l->cw + nx]) {
                continue;
            }
            l->label[ny * l->cw + nx] = id;
            stack[n++] = ny * l->cw + nx;
        }
    }
    layout_split(l, id, x0 * LAYOUT_CELL, y0 * LAYOUT_CELL,
                 MIN(l->w, (x1 + 1) * LAYOUT_CELL) - 1,
                 MIN(l->h, (y1 + 1) * LAYOUT_CELL) - 1, 0, out);
}

static int layout_item_cmp(gconstpointer a, gconstpointer b)
{
    const LayoutItem *p = a, *q = b;
    int64_t pa = (int64_t)(p->x1 - p->x0 + 1) * (p->y1 - p->y0 + 1);
    int64_t qa = (int64_t)(q->x1 - q->x0 + 1) * (q->y1 - q->y0 + 1);

    return pa < qa ? 1 : pa > qa ? -1 : 0;
}

/* The biggest rectangle of free cells (histogram method), or false */
static bool layout_free_rect(const Layout *l, const uint8_t *free_cell,
                             int *rx, int *ry, int *rw, int *rh)
{
    g_autofree int *height = g_new0(int, l->cw);
    g_autofree int *stack = g_new(int, l->cw + 1);
    int64_t best = 0;
    int x, y;

    for (y = 0; y < l->ch; y++) {
        int n = 0;

        for (x = 0; x < l->cw; x++) {
            height[x] = free_cell[y * l->cw + x] ? height[x] + 1 : 0;
        }
        for (x = 0; x <= l->cw; x++) {
            int hgt = x < l->cw ? height[x] : 0;

            while (n && height[stack[n - 1]] >= hgt) {
                int top = height[stack[--n]];
                int left = n ? stack[n - 1] + 1 : 0;
                int64_t area = (int64_t)top * (x - left);

                if (area > best) {
                    best = area;
                    *rx = left;
                    *ry = y - top + 1;
                    *rw = x - left;
                    *rh = top;
                }
            }
            stack[n++] = x;
        }
    }
    return best > 0;
}

static McpLayoutItem *layout_item_out(const LayoutItem *it, int w, int h,
                                      GString *s)
{
    McpLayoutItem *o = g_new0(McpLayoutItem, 1);
    int iw = it->x1 - it->x0 + 1, ih = it->y1 - it->y0 + 1;
    bool hbar = iw >= w * 9 / 10 && ih <= LAYOUT_BAR &&
                (it->y0 == 0 || it->y1 == h - 1);
    bool vbar = ih >= h * 9 / 10 && iw <= LAYOUT_BAR &&
                (it->x0 == 0 || it->x1 == w - 1);

    o->x = it->x0;
    o->y = it->y0;
    o->w = iw;
    o->h = ih;
    o->kind = g_strdup(hbar || vbar ? "bar" :
                       iw < LAYOUT_SMALL && ih < LAYOUT_SMALL ? "small" :
                       "window");
    o->rectangular = !it->corners;
    o->at_edge = it->x0 == 0 || it->y0 == 0 || it->x1 == w - 1 ||
                 it->y1 == h - 1;
    g_string_append_printf(s, "\n%s %d,%d %dx%d", o->kind, it->x0, it->y0,
                           iw, ih);
    if (!o->rectangular && strcmp(o->kind, "small")) {
        static const char *const name[4] = { "top left", "top right",
                                             "bottom left", "bottom right" };
        int i, n = 0;

        g_string_append(s, " (not a rectangle, desktop at its");
        for (i = 0; i < 4; i++) {
            if (it->corners & (1 << i)) {
                g_string_append_printf(s, "%s %s", n++ ? "," : "", name[i]);
            }
        }
        g_string_append(s, n > 1 ? " corners" : " corner");
        g_string_append(s, ": windows overlap or touch)");
    }
    if (o->at_edge && !hbar && !vbar) {
        g_string_append(s, " (at the screen edge: cut off?)");
    }
    return o;
}

McpLayout *coroutine_fn qmp_screen_layout(QObject *console, Error **errp)
{
    QemuConsole *con = mcp_console(console, 0, errp);
    g_autoptr(pixman_image_t) img = NULL;
    g_autoptr(GString) s = g_string_new(NULL);
    g_autoptr(GArray) items = g_array_new(false, false, sizeof(LayoutItem));
    g_autofree int *label = NULL;
    g_autofree uint8_t *free_cell = NULL;
    g_autofree uint8_t *desk = NULL;
    McpLayoutItemList **itail;
    ScreenRegionList **ftail;
    QemuPointerMethod pm;
    McpLayout *res;
    Layout l = { 0 };
    uint32_t colour = 0;
    bool plain = false;
    int px = -1, py = -1, cx, cy, i, id = 0, nwin = 0, nsmall = 0;
    int nbar = 0;

    if (!con) {
        return NULL;
    }
    img = qemu_console_co_capture(con, NULL, 1.0, errp);
    if (!img) {
        return NULL;
    }
    l.px = pixman_image_get_data(img);
    l.stride = pixman_image_get_stride(img) / 4;
    l.w = pixman_image_get_width(img);
    l.h = pixman_image_get_height(img);
    l.cw = DIV_ROUND_UP(l.w, LAYOUT_CELL);
    l.ch = DIV_ROUND_UP(l.h, LAYOUT_CELL);

    res = g_new0(McpLayout, 1);
    res->width = l.w;
    res->height = l.h;
    if (!layout_find_tile(&l, &colour, &plain)) {
        res->summary = g_strdup_printf("screen %dx%d: no plain desktop along"
                                       " the screen edges (a desktop"
                                       " picture, or a window that fills"
                                       " the screen); use a screenshot",
                                       l.w, l.h);
        return res;
    }
    res->desktop = true;

    desk = l.desk = g_new0(uint8_t, l.cw * l.ch);
    for (cy = 0; cy < l.ch; cy++) {
        for (cx = 0; cx < l.cw; cx++) {
            l.desk[cy * l.cw + cx] = layout_desk_cell(&l, cx, cy);
        }
    }
    qemu_pointer_get(con, &px, &py, &pm);
    label = l.label = g_new0(int, l.cw * l.ch);
    for (cy = 0; cy < l.ch; cy++) {
        for (cx = 0; cx < l.cw; cx++) {
            if (!l.label[cy * l.cw + cx] && !l.desk[cy * l.cw + cx]) {
                layout_item(&l, ++id, cx, cy, items);
            }
        }
    }
    /* the pointer, where lemu put it, is not a thing on the desktop */
    for (i = (int)items->len - 1; i >= 0; i--) {
        LayoutItem *it = &g_array_index(items, LayoutItem, i);

        if (px >= it->x0 - 2 && px <= it->x1 + 2 && py >= it->y0 - 2 &&
            py <= it->y1 + 2 && it->x1 - it->x0 < LAYOUT_POINTER &&
            it->y1 - it->y0 < LAYOUT_POINTER) {
            g_array_remove_index(items, i);
        }
    }
    g_array_sort(items, layout_item_cmp);

    /* free areas: desktop cells, biggest rectangle first */
    free_cell = g_memdup2(l.desk, l.cw * l.ch);
    ftail = &res->free;
    for (i = 0; i < LAYOUT_FREE; i++) {
        int rx = 0, ry = 0, rw = 0, rh = 0, y;
        ScreenRegion *r;

        if (!layout_free_rect(&l, free_cell, &rx, &ry, &rw, &rh) ||
            rw * LAYOUT_CELL < LAYOUT_FREE_MIN ||
            rh * LAYOUT_CELL < LAYOUT_FREE_MIN) {
            break;
        }
        for (y = ry; y < ry + rh; y++) {
            memset(free_cell + y * l.cw + rx, 0, rw);
        }
        r = g_new0(ScreenRegion, 1);
        r->x = rx * LAYOUT_CELL;
        r->y = ry * LAYOUT_CELL;
        r->w = MIN(l.w, (rx + rw) * LAYOUT_CELL) - r->x;
        r->h = MIN(l.h, (ry + rh) * LAYOUT_CELL) - r->y;
        QAPI_LIST_APPEND(ftail, r);
        res->has_free = true;
    }

    itail = &res->items;
    for (i = 0; i < MIN(items->len, LAYOUT_ITEMS); i++) {
        McpLayoutItem *o = layout_item_out(&g_array_index(items, LayoutItem,
                                                          i), l.w, l.h, s);

        nwin += !strcmp(o->kind, "window");
        nsmall += !strcmp(o->kind, "small");
        nbar += !strcmp(o->kind, "bar");
        QAPI_LIST_APPEND(itail, o);
        res->has_items = true;
    }
    if (items->len > LAYOUT_ITEMS) {
        g_string_append_printf(s, "\nand %u smaller ones",
                               items->len - LAYOUT_ITEMS);
    }
    if (res->has_free) {
        ScreenRegionList *f;

        g_string_append(s, "\nfree:");
        for (f = res->free; f; f = f->next) {
            g_string_append_printf(s, " %" PRId64 ",%" PRId64 " %" PRId64
                                   "x%" PRId64 "%s", f->value->x,
                                   f->value->y, f->value->w, f->value->h,
                                   f->next ? ";" : "");
        }
    }
    res->summary = g_strdup_printf("screen %dx%d, desktop %s #%06x: %d"
                                   " window%s, %d small, %d bar%s%s",
                                   l.w, l.h, plain ? "colour" : "pattern of",
                                   colour, nwin, nwin == 1 ? "" : "s",
                                   nsmall, nbar, nbar == 1 ? "" : "s",
                                   s->str);
    return res;
}
