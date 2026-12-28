#ifndef CONSOLE_H
#define CONSOLE_H

#include "ui/qemu-pixman.h"
#include "qom/object.h"
#include "qemu/notify.h"
#include "qapi/qapi-types-ui.h"
#include "ui/input.h"
#include "ui/surface.h"
#include "ui/dmabuf.h"

#define TYPE_QEMU_CONSOLE "qemu-console"
OBJECT_DECLARE_TYPE(QemuConsole, QemuConsoleClass, QEMU_CONSOLE)

#define TYPE_QEMU_GRAPHIC_CONSOLE "qemu-graphic-console"
OBJECT_DECLARE_SIMPLE_TYPE(QemuGraphicConsole, QEMU_GRAPHIC_CONSOLE)

#define TYPE_QEMU_TEXT_CONSOLE "qemu-text-console"
OBJECT_DECLARE_SIMPLE_TYPE(QemuTextConsole, QEMU_TEXT_CONSOLE)

#define TYPE_QEMU_FIXED_TEXT_CONSOLE "qemu-fixed-text-console"
OBJECT_DECLARE_SIMPLE_TYPE(QemuFixedTextConsole, QEMU_FIXED_TEXT_CONSOLE)

#define QEMU_IS_GRAPHIC_CONSOLE(c) \
    object_dynamic_cast(OBJECT(c), TYPE_QEMU_GRAPHIC_CONSOLE)

#define QEMU_IS_TEXT_CONSOLE(c) \
    object_dynamic_cast(OBJECT(c), TYPE_QEMU_TEXT_CONSOLE)

#define QEMU_IS_FIXED_TEXT_CONSOLE(c) \
    object_dynamic_cast(OBJECT(c), TYPE_QEMU_FIXED_TEXT_CONSOLE)

/* identical to the ps/2 keyboard bits */
#define QEMU_SCROLL_LOCK_LED (1 << 0)
#define QEMU_NUM_LOCK_LED    (1 << 1)
#define QEMU_CAPS_LOCK_LED   (1 << 2)

/* in ms */
#define GUI_REFRESH_INTERVAL_DEFAULT    30
#define GUI_REFRESH_INTERVAL_IDLE     3000

/* Color number is match to standard vga palette */
enum qemu_color_names {
    QEMU_COLOR_BLACK   = 0,
    QEMU_COLOR_BLUE    = 1,
    QEMU_COLOR_GREEN   = 2,
    QEMU_COLOR_CYAN    = 3,
    QEMU_COLOR_RED     = 4,
    QEMU_COLOR_MAGENTA = 5,
    QEMU_COLOR_YELLOW  = 6,
    QEMU_COLOR_WHITE   = 7
};
/* Convert to curses char attributes */
#define ATTR2CHTYPE(c, fg, bg, bold) \
    ((bold) << 21 | (bg) << 11 | (fg) << 8 | (c))

bool qemu_mouse_set(int index, Error **errp);

/* keysym is a unicode code except for special keys (see QEMU_KEY_xxx
   constants) */
#define QEMU_KEY_ESC1(c) ((c) | 0xe100)
#define QEMU_KEY_TAB        0x0009
#define QEMU_KEY_BACKSPACE  0x007f
#define QEMU_KEY_UP         QEMU_KEY_ESC1('A')
#define QEMU_KEY_DOWN       QEMU_KEY_ESC1('B')
#define QEMU_KEY_RIGHT      QEMU_KEY_ESC1('C')
#define QEMU_KEY_LEFT       QEMU_KEY_ESC1('D')
#define QEMU_KEY_HOME       QEMU_KEY_ESC1(1)
#define QEMU_KEY_END        QEMU_KEY_ESC1(4)
#define QEMU_KEY_PAGEUP     QEMU_KEY_ESC1(5)
#define QEMU_KEY_PAGEDOWN   QEMU_KEY_ESC1(6)
#define QEMU_KEY_DELETE     QEMU_KEY_ESC1(3)

#define QEMU_KEY_CTRL_UP         0xe400
#define QEMU_KEY_CTRL_DOWN       0xe401
#define QEMU_KEY_CTRL_LEFT       0xe402
#define QEMU_KEY_CTRL_RIGHT      0xe403
#define QEMU_KEY_CTRL_HOME       0xe404
#define QEMU_KEY_CTRL_END        0xe405
#define QEMU_KEY_CTRL_PAGEUP     0xe406
#define QEMU_KEY_CTRL_PAGEDOWN   0xe407

void qemu_text_console_put_keysym(QemuTextConsole *s, int keysym);
bool qemu_text_console_put_linux(QemuTextConsole *s, unsigned int lnx,
                                 bool ctrl);
void qemu_text_console_put_string(QemuTextConsole *s, const char *str, int len);
/* A key of a US keyboard; for input that comes as key events only */
void qemu_text_console_key_event(QemuTextConsole *s, unsigned int lnx,
                                 bool down);

/* consoles */

struct QemuConsoleClass {
    ObjectClass parent_class;

    char * (*get_label)(const QemuConsole *con);
};

typedef struct ScanoutTexture {
    uint32_t backing_id;
    bool backing_y_0_top;
    uint32_t backing_width;
    uint32_t backing_height;
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
    void *d3d_tex2d;
} ScanoutTexture;

typedef struct QemuUIInfo {
    /* physical dimension */
    uint16_t width_mm;
    uint16_t height_mm;
    /* geometry */
    int       xoff;
    int       yoff;
    uint32_t  width;
    uint32_t  height;
    uint32_t  refresh_rate;
} QemuUIInfo;

/* cursor data format is 32bit RGBA */
typedef struct QEMUCursor {
    uint16_t            width, height;
    int                 hot_x, hot_y;
    int                 refcount;
    uint32_t            data[];
} QEMUCursor;

QEMUCursor *cursor_alloc(uint16_t width, uint16_t height);

/*
 * A cursor may be shared between the main loop, a vCPU thread and a
 * display backend's own thread, so the refcount is atomic and these two
 * may be called from any of them.  The object itself is not otherwise
 * thread-safe: take a reference before publishing the pointer anywhere
 * another thread can reach it, and never dereference a cursor you do
 * not hold a reference to.
 */
QEMUCursor *cursor_ref(QEMUCursor *c);
void cursor_unref(QEMUCursor *c);
QEMUCursor *cursor_builtin_hidden(void);
QEMUCursor *cursor_builtin_left_ptr(void);
void cursor_print_ascii_art(QEMUCursor *c, const char *prefix);
int cursor_get_mono_bpl(QEMUCursor *c);
void cursor_set_mono(QEMUCursor *c,
                     uint32_t foreground, uint32_t background, uint8_t *image,
                     int transparent, uint8_t *mask);
void cursor_get_mono_mask(QEMUCursor *c, int transparent, uint8_t *mask);

typedef void *QEMUGLContext;
typedef struct QEMUGLParams QEMUGLParams;

struct QEMUGLParams {
    int major_ver;
    int minor_ver;
};

enum display_scanout {
    SCANOUT_NONE,
    SCANOUT_SURFACE,
    SCANOUT_TEXTURE,
    SCANOUT_DMABUF,
};

typedef struct DisplayScanout {
    enum display_scanout kind;
    union {
        /* DisplaySurface *surface; is kept in QemuConsole */
        ScanoutTexture texture;
        QemuDmaBuf *dmabuf;
    };
} DisplayScanout;

typedef struct DisplayState DisplayState;
typedef struct DisplayGLCtx DisplayGLCtx;

/* The window on the host that shows a console */
typedef struct QemuConsoleWindow {
    const char *title;          /* the display's: copy it to keep it */
    int x, y, w, h;             /* on the host's desktop, without its frame */
    bool hidden;
    bool minimized;
    bool focused;               /* it has the host's keyboard */
} QemuConsoleWindow;

typedef struct DisplayChangeListenerOps {
    const char *dpy_name;

    /* optional */
    void (*dpy_refresh)(DisplayChangeListener *dcl);

    /* optional */
    void (*dpy_gfx_update)(DisplayChangeListener *dcl,
                           int x, int y, int w, int h);
    /* optional */
    void (*dpy_gfx_switch)(DisplayChangeListener *dcl,
                           struct DisplaySurface *new_surface);
    /* optional */
    bool (*dpy_gfx_check_format)(DisplayChangeListener *dcl,
                                 pixman_format_code_t format);

    /* optional */
    void (*dpy_text_cursor)(DisplayChangeListener *dcl,
                            int x, int y);
    /* optional */
    void (*dpy_text_resize)(DisplayChangeListener *dcl,
                            int w, int h);
    /* optional */
    void (*dpy_text_update)(DisplayChangeListener *dcl,
                            int x, int y, int w, int h);

    /* optional */
    void (*dpy_mouse_set)(DisplayChangeListener *dcl,
                          int x, int y, bool on);
    /* optional */
    void (*dpy_cursor_define)(DisplayChangeListener *dcl,
                              QEMUCursor *cursor);
    /* optional: see qemu_console_window(); false if it has no window */
    bool (*dpy_window)(DisplayChangeListener *dcl, bool raise,
                       QemuConsoleWindow *win);

    /* required if GL */
    void (*dpy_gl_scanout_disable)(DisplayChangeListener *dcl);
    /* required if GL */
    void (*dpy_gl_scanout_texture)(DisplayChangeListener *dcl,
                                   uint32_t backing_id,
                                   bool backing_y_0_top,
                                   uint32_t backing_width,
                                   uint32_t backing_height,
                                   uint32_t x, uint32_t y,
                                   uint32_t w, uint32_t h,
                                   void *d3d_tex2d);
    /* optional (default to true if has dpy_gl_scanout_dmabuf) */
    bool (*dpy_has_dmabuf)(DisplayChangeListener *dcl);
    /* optional */
    void (*dpy_gl_scanout_dmabuf)(DisplayChangeListener *dcl,
                                  QemuDmaBuf *dmabuf);
    /* optional */
    void (*dpy_gl_cursor_dmabuf)(DisplayChangeListener *dcl,
                                 QemuDmaBuf *dmabuf, bool have_hot,
                                 uint32_t hot_x, uint32_t hot_y);
    /* optional */
    void (*dpy_gl_cursor_position)(DisplayChangeListener *dcl,
                                   uint32_t pos_x, uint32_t pos_y);
    /* optional */
    void (*dpy_gl_release_dmabuf)(DisplayChangeListener *dcl,
                                  QemuDmaBuf *dmabuf);
    /* required if GL */
    void (*dpy_gl_update)(DisplayChangeListener *dcl,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h);

} DisplayChangeListenerOps;

struct DisplayChangeListener {
    uint64_t update_interval;
    const DisplayChangeListenerOps *ops;
    DisplayState *ds;
    QemuConsole *con;

    QLIST_ENTRY(DisplayChangeListener) next;
};

typedef struct DisplayGLCtxOps {
    bool (*dpy_gl_ctx_is_compatible_dcl)(DisplayGLCtx *dgc,
                                         DisplayChangeListener *dcl);
    QEMUGLContext (*dpy_gl_ctx_create)(DisplayGLCtx *dgc,
                                       QEMUGLParams *params);
    void (*dpy_gl_ctx_destroy)(DisplayGLCtx *dgc,
                               QEMUGLContext ctx);
    int (*dpy_gl_ctx_make_current)(DisplayGLCtx *dgc,
                                   QEMUGLContext ctx);
    void (*dpy_gl_ctx_create_texture)(DisplayGLCtx *dgc,
                                      DisplaySurface *surface);
    void (*dpy_gl_ctx_destroy_texture)(DisplayGLCtx *dgc,
                                      DisplaySurface *surface);
    void (*dpy_gl_ctx_update_texture)(DisplayGLCtx *dgc,
                                      DisplaySurface *surface,
                                      int x, int y, int w, int h);
} DisplayGLCtxOps;

struct DisplayGLCtx {
    const DisplayGLCtxOps *ops;
#ifdef CONFIG_OPENGL
    QemuGLShader *gls; /* optional shared shader */
#endif
};

DisplayState *init_displaystate(void);

void qemu_console_register_listener(QemuConsole *con,
                                    DisplayChangeListener *dcl,
                                    const DisplayChangeListenerOps *ops);
void qemu_console_listener_set_refresh(DisplayChangeListener *dcl,
                                       uint64_t interval);
void qemu_console_unregister_listener(DisplayChangeListener *dcl);

bool qemu_console_ui_info_supported(const QemuConsole *con);
const QemuUIInfo *qemu_console_get_ui_info(const QemuConsole *con);
int qemu_console_set_ui_info(QemuConsole *con, QemuUIInfo *info, bool delay);

void qemu_console_update(QemuConsole *con, int x, int y, int w, int h);
void qemu_console_update_full(QemuConsole *con);
void qemu_console_set_surface(QemuConsole *con,
                              DisplaySurface *surface);
void qemu_console_text_set_cursor(QemuConsole *con, int x, int y);
void qemu_console_text_update(QemuConsole *con, int x, int y, int w, int h);
void qemu_console_text_resize(QemuConsole *con, int w, int h);
void qemu_console_set_mouse(QemuConsole *con, int x, int y, bool on);
void qemu_console_set_cursor(QemuConsole *con, QEMUCursor *cursor);
bool qemu_console_check_format(QemuConsole *con,
                               pixman_format_code_t format);

void qemu_console_gl_scanout_disable(QemuConsole *con);
void qemu_console_gl_scanout_texture(QemuConsole *con,
                                     uint32_t backing_id, bool backing_y_0_top,
                                     uint32_t backing_width, uint32_t backing_height,
                                     uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                     void *d3d_tex2d);
void qemu_console_gl_scanout_dmabuf(QemuConsole *con,
                                    QemuDmaBuf *dmabuf);
void qemu_console_gl_cursor_dmabuf(QemuConsole *con, QemuDmaBuf *dmabuf,
                                   bool have_hot, uint32_t hot_x, uint32_t hot_y);
void qemu_console_gl_cursor_position(QemuConsole *con,
                                     uint32_t pos_x, uint32_t pos_y);
void qemu_console_gl_release_dmabuf(QemuConsole *con,
                                    QemuDmaBuf *dmabuf);
void qemu_console_gl_update(QemuConsole *con,
                            uint32_t x, uint32_t y, uint32_t w, uint32_t h);

QEMUGLContext qemu_console_gl_ctx_create(QemuConsole *con,
                                         QEMUGLParams *params);
void qemu_console_gl_ctx_destroy(QemuConsole *con, QEMUGLContext ctx);
int qemu_console_gl_ctx_make_current(QemuConsole *con, QEMUGLContext ctx);

bool qemu_console_has_gl(QemuConsole *con);

enum {
    GRAPHIC_FLAGS_NONE     = 0,
    /* require a console/display with GL callbacks */
    GRAPHIC_FLAGS_GL       = 1 << 0,
    /* require a console/display with DMABUF import */
    GRAPHIC_FLAGS_DMABUF   = 1 << 1,
};

/*
 * Where a display card draws its hardware cursor.  @x, @y is the
 * top-left corner of the cursor image in framebuffer pixels; @w, @h is
 * its size.  The hotspot inside the image is not known to the card.
 * @shape tells cursor images apart: it changes when the guest loads
 * another image, which may have its hotspot elsewhere.  0 if the card
 * does not say; cards fill it with qemu_cursor_shape().
 */
typedef struct QemuCursorState {
    bool visible;
    int x, y;
    int w, h;
    uint32_t shape;
    /*
     * Not a cursor image but the pointer itself: the hotspot is at @x,
     * @y, and @w x @h is one guest pixel (more than one framebuffer
     * pixel on a screen that shows its pixels doubled), so there is no
     * hotspot to learn and a target anywhere in the box is reached.
     */
    bool exact;
} QemuCursorState;

/*
 * Fold @len bytes of a cursor image into @shape (start with 0), for
 * QemuCursorState.shape.  Never returns 0.
 */
uint32_t qemu_cursor_shape(uint32_t shape, const void *data, size_t len);

typedef struct GraphicHwOps {
    int (*get_flags)(void *opaque); /* optional, default 0 */
    void (*invalidate)(void *opaque);
    /*
     * Returns true if the update is handled synchronously, false if deferred
     * and graphic_hw_update_done() will be called when ready (to resume waiting
     * tasks/coroutines).
     * Optional.
     */
    bool (*gfx_update)(void *opaque);
    void (*text_update)(void *opaque, uint32_t *text);
    void (*ui_info)(void *opaque, uint32_t head, QemuUIInfo *info);
    void (*gl_block)(void *opaque, bool block);
    /*
     * Optional: report the hardware cursor.  Returns false if the card
     * has no hardware cursor in use.  Must not change any state.
     */
    bool (*cursor_state)(void *opaque, QemuCursorState *cs);
} GraphicHwOps;

QemuConsole *qemu_graphic_console_create(DeviceState *dev, uint32_t head,
                                         const GraphicHwOps *ops,
                                         void *opaque);
void qemu_graphic_console_set_hwops(QemuConsole *con,
                                    const GraphicHwOps *hw_ops,
                                    void *opaque);
void qemu_graphic_console_get_hwops(QemuConsole *con,
                                    const GraphicHwOps **hw_ops,
                                    void **opaque);
void qemu_graphic_console_close(QemuConsole *con);

void qemu_console_hw_update(QemuConsole *con);
void qemu_console_hw_update_done(QemuConsole *con);
void qemu_console_hw_invalidate(QemuConsole *con);
void qemu_console_hw_text_update(QemuConsole *con, uint32_t *chardata);
bool qemu_console_hw_cursor_state(QemuConsole *con, QemuCursorState *cs);

/*
 * Where the guest's own software draws the pointer on a card that has
 * no hardware cursor, as the board knows it (TOS's Line-A variables on
 * the Atari TT's VME graphics card): asked when the card's cursor_state
 * has nothing.  The same rules as GraphicHwOps.cursor_state.
 */
typedef bool (*QemuCursorSource)(void *opaque, QemuConsole *con,
                                 QemuCursorState *cs);
void qemu_console_set_cursor_source(QemuConsole *con, QemuCursorSource fn,
                                    void *opaque);
void qemu_console_hw_gl_block(QemuConsole *con, bool block);

void qemu_console_early_init(void);

void qemu_console_set_display_gl_ctx(QemuConsole *con, DisplayGLCtx *ctx);

QemuConsole *qemu_console_lookup_default(void);
QemuConsole *qemu_console_lookup_by_index(unsigned int index);
QemuConsole *qemu_console_lookup_by_device(DeviceState *dev, uint32_t head);
QemuConsole *qemu_console_lookup_by_device_name(const char *device_id,
                                                uint32_t head, Error **errp);
QEMUCursor *qemu_console_get_cursor(QemuConsole *con);
bool qemu_console_is_graphic(QemuConsole *con);
bool qemu_console_is_fixedsize(QemuConsole *con);
bool qemu_console_is_gl_blocked(QemuConsole *con);
char *qemu_console_get_label(QemuConsole *con);
/*
 * Fill @win with the state of the window on the host that shows @con, and
 * bring it to the front first if @raise. The host may take a moment to do
 * that. Returns false if no display has a window for @con.
 */
bool qemu_console_window(QemuConsole *con, bool raise, QemuConsoleWindow *win);
/*
 * The start of a display window's title: "LEMU/<ui> <width>x<height>
 * <target>", such as "LEMU/SDL 1024x768 alpha". A size of 0 leaves the
 * size out.
 */
char *qemu_display_title(const char *ui, int width, int height);
int qemu_console_get_index(QemuConsole *con);
uint32_t qemu_console_get_head(QemuConsole *con);
int qemu_console_get_width(QemuConsole *con, int fallback);
int qemu_console_get_height(QemuConsole *con, int fallback);
/* Return the low-level window id for the console */
int qemu_console_get_window_id(QemuConsole *con);
/* Set the low-level window id for the console */
void qemu_console_set_window_id(QemuConsole *con, int window_id);

void qemu_console_resize(QemuConsole *con, int width, int height);
DisplaySurface *qemu_console_surface(QemuConsole *con);
void coroutine_fn qemu_console_co_wait_update(QemuConsole *con);
#ifdef CONFIG_PIXMAN
pixman_image_t *coroutine_fn
qemu_console_co_capture(QemuConsole *con, const ScreenRegion *region,
                        double scale, Error **errp);
char *qemu_console_save_screenshot(QemuConsole *con, Error **errp);
#endif

/* console-gl.c */
#ifdef CONFIG_OPENGL
bool console_gl_check_format(DisplayChangeListener *dcl,
                             pixman_format_code_t format);
void surface_gl_create_texture(QemuGLShader *gls,
                               DisplaySurface *surface);
bool surface_gl_create_texture_from_fd(DisplaySurface *surface,
                                       int fd, uint32_t *texture,
                                       uint32_t *mem_obj);
void surface_gl_update_texture(QemuGLShader *gls,
                               DisplaySurface *surface,
                               int x, int y, int w, int h);
void surface_gl_render_texture(QemuGLShader *gls,
                               DisplaySurface *surface);
void surface_gl_destroy_texture(QemuGLShader *gls,
                               DisplaySurface *surface);
void surface_gl_setup_viewport(QemuGLShader *gls,
                               DisplaySurface *surface,
                               int ww, int wh);
#endif

typedef struct QemuDisplay QemuDisplay;

struct QemuDisplay {
    DisplayType type;
    void (*early_init)(DisplayOptions *opts);
    void (*init)(DisplayState *ds, DisplayOptions *opts);
    void (*cleanup)(void);
    const char *vc;
};

void qemu_display_register(QemuDisplay *ui);
bool qemu_display_find_default(DisplayOptions *opts);
void qemu_display_early_init(DisplayOptions *opts);
void qemu_display_init(DisplayState *ds, DisplayOptions *opts);
const char *qemu_display_get_vc(DisplayOptions *opts);
void qemu_display_cleanup(void);
void qemu_display_help(void);

/*
 * Console notifications:
 * Handlers must be idempotent, it may notify multiple times.
 */
typedef enum {
    QEMU_CONSOLE_ADDED,
    QEMU_CONSOLE_REMOVED,
} QemuConsoleEventType;

typedef struct QemuConsoleEvent {
    QemuConsoleEventType type;
    QemuConsole *con;
} QemuConsoleEvent;

void qemu_console_add_notifier(Notifier *notifier);
void qemu_console_remove_notifier(Notifier *notifier);
void qemu_console_notify(QemuConsoleEventType type, QemuConsole *con);

/* vnc.c */
void vnc_display_add_client(const char *id, int csock, bool skipauth);
int vnc_display_password(const char *id, const char *password, Error **errp);
int vnc_display_pw_expire(const char *id, time_t expires);
void vnc_parse(const char *str);
int vnc_init_func(void *opaque, QemuOpts *opts, Error **errp);
bool vnc_display_reload_certs(const char *id,  Error **errp);
bool vnc_display_update(DisplayUpdateOptionsVNC *arg, Error **errp);
void vnc_cleanup(void);

#ifdef CONFIG_LINUX
/* udmabuf.c */
int udmabuf_fd(void);
#endif

/* util.c */
bool qemu_console_fill_device_address(QemuConsole *con,
                                      char *device_address,
                                      size_t size,
                                      Error **errp);

#endif
