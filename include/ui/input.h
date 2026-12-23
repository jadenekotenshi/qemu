#ifndef INPUT_H
#define INPUT_H

#include "qapi/qapi-types-ui.h"
#include "qemu/coroutine.h"
#include "qemu/notify.h"

#define INPUT_EVENT_MASK_KEY   (1<<INPUT_EVENT_KIND_KEY)
#define INPUT_EVENT_MASK_BTN   (1<<INPUT_EVENT_KIND_BTN)
#define INPUT_EVENT_MASK_REL   (1<<INPUT_EVENT_KIND_REL)
#define INPUT_EVENT_MASK_ABS   (1<<INPUT_EVENT_KIND_ABS)
#define INPUT_EVENT_MASK_MTT   (1<<INPUT_EVENT_KIND_MTT)

#define INPUT_EVENT_ABS_MIN    0x0000
#define INPUT_EVENT_ABS_MAX    0x7FFF
#define INPUT_EVENT_SLOTS_MIN  0x0
#define INPUT_EVENT_SLOTS_MAX  0xa

typedef struct QemuInputHandler QemuInputHandler;
typedef struct QemuInputHandlerState QemuInputHandlerState;

typedef struct QemuInputKeyEvent {
    unsigned int key;
    bool down;
} QemuInputKeyEvent;

typedef struct QemuInputEvent {
    InputEventKind type;
    union {
        QemuInputKeyEvent key;
        InputBtnEvent btn;
        InputMoveEvent rel;
        InputMoveEvent abs;
        InputMultiTouchEvent mtt;
    };
} QemuInputEvent;

typedef void (*QemuInputHandlerEvent)(DeviceState *dev, QemuConsole *src,
                                      QemuInputEvent *evt);
typedef void (*QemuInputHandlerSync)(DeviceState *dev);
/* Mouse counts the device holds that the guest has not read yet */
typedef int (*QemuInputHandlerBacklog)(DeviceState *dev);
/* Whether the keyboard has a key for the Linux key code @lnx */
typedef bool (*QemuInputHandlerHasKey)(DeviceState *dev, unsigned int lnx);

struct QemuInputHandler {
    const char             *name;
    uint32_t               mask;
    QemuInputHandlerEvent  event;
    QemuInputHandlerSync   sync;
    QemuInputHandlerBacklog backlog;    /* optional */
    QemuInputHandlerHasKey has_key;     /* optional: all keys if not */
};

G_GNUC_WARN_UNUSED_RESULT
QemuInputHandlerState *qemu_input_handler_register(DeviceState *dev,
                                            const QemuInputHandler *handler);
void qemu_input_handler_activate(QemuInputHandlerState *s);
void qemu_input_handler_deactivate(QemuInputHandlerState *s);
void qemu_input_handler_unregister(QemuInputHandlerState *s);
void qemu_input_handler_bind(QemuInputHandlerState *s,
                             const char *device_id, int head,
                             Error **errp);
void qemu_input_event_send(QemuConsole *src, QemuInputEvent *evt);
void qemu_input_event_send_impl(QemuConsole *src, QemuInputEvent *evt);
void qemu_input_event_sync(void);
void qemu_input_event_sync_impl(void);

void qemu_input_event_send_key_linux(QemuConsole *src, unsigned int lnx,
                                     bool down);
void qemu_input_event_send_key_number(QemuConsole *src, int num, bool down);
void qemu_input_event_send_key_delay(uint32_t delay_ms);

/*
 * The input scheduler: queue events with delays between them, in
 * order, and learn when they have been delivered.  Delays run on the
 * guest clock.
 */
typedef struct QemuInputBatch QemuInputBatch;
typedef void QemuInputBatchDone(void *opaque, bool cancelled);

QemuInputBatch *qemu_input_batch_new(QemuConsole *con);
void qemu_input_batch_free(QemuInputBatch *b);
void qemu_input_batch_event(QemuInputBatch *b, QemuInputEvent *evt);
void qemu_input_batch_sync(QemuInputBatch *b);
void qemu_input_batch_delay(QemuInputBatch *b, uint32_t delay_ms);
void qemu_input_batch_key(QemuInputBatch *b, unsigned int lnx, bool down);
void qemu_input_batch_btn(QemuInputBatch *b, InputButton btn, bool down);
void qemu_input_batch_move(QemuInputBatch *b, InputEventKind kind,
                           int x, int y);
/*
 * Wait until the relative mouse of the batch's console has passed on
 * all the motion it holds, up to @max_ms.  A device such as an ADB
 * mouse gives the guest a few counts per poll, so a big move it got
 * at once reaches the guest over many polls; motion sent before then
 * adds to it, or takes from it.
 */
void qemu_input_batch_taken(QemuInputBatch *b, uint32_t max_ms);
/*
 * Call @fn(@con, @x, @y) when the batch gets here, in step with its
 * input: for example to say where the pointer is now
 */
typedef void QemuInputNote(QemuConsole *con, int x, int y);
void qemu_input_batch_note(QemuInputBatch *b, QemuInputNote *fn, int x,
                           int y);
size_t qemu_input_batch_length(QemuInputBatch *b);
/*
 * Queue @b (and take ownership of it) behind the earlier input for its
 * console.  @done runs once the last event is delivered, or at once on
 * cancel.  Returns the batch id, or 0 with @errp set.
 */
uint64_t qemu_input_batch_submit(QemuInputBatch *b, void *owner,
                                 QemuInputBatchDone *done, void *opaque,
                                 Error **errp);
void qemu_input_batch_cancel(uint64_t id);
/* Cancel all batches of @owner and release every key and button it holds */
void qemu_input_release_owner(void *owner);
/* True while the scheduler itself is delivering an event */
bool qemu_input_scheduler_delivering(void);
/* True while a batch holds a mouse button of @con down */
bool qemu_input_button_held(QemuConsole *con);
/*
 * True if the relative mouse of @con says what it still holds for the
 * guest (an ADB mouse does), so qemu_input_batch_taken() paces steps
 */
bool qemu_input_rel_paced(QemuConsole *con);
/* Counts mouse events that did not come from the scheduler */
uint64_t qemu_input_foreign_mouse_count(void);

/*
 * One caller of the scheduler, for example one MCP tool call.  The
 * caller's coroutine sleeps on @sleep; qemu_input_ctx_cancel() stops
 * the batch in flight and wakes it.
 */
typedef struct QemuInputCtx {
    void *owner;
    QemuCoSleep sleep;
    bool cancelled;
    uint64_t batch;
    bool active;
    QLIST_ENTRY(QemuInputCtx) node;
} QemuInputCtx;

/*
 * A context is active from init to end, so qemu_input_cancel_all() can
 * stop it.  Without that, a command still waiting at exit would keep
 * the monitor, and so QEMU, from finishing.
 */
void qemu_input_ctx_init(QemuInputCtx *ctx, void *owner);
void qemu_input_ctx_end(QemuInputCtx *ctx);
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(QemuInputCtx, qemu_input_ctx_end)
void qemu_input_cancel_all(void);

/* Submit @b and sleep until it is delivered.  False on error or cancel. */
bool coroutine_fn qemu_input_co_run(QemuInputCtx *ctx, QemuInputBatch *b,
                                    Error **errp);
void qemu_input_ctx_cancel(QemuInputCtx *ctx);

int qemu_input_key_number_to_qcode(unsigned int nr);
unsigned int qemu_input_key_number_to_linux(unsigned int nr);
unsigned int qemu_input_key_value_to_linux(const KeyValue *value);
int qemu_input_linux_to_scancode(unsigned int lnx, bool down, int *codes);
int qemu_input_linux_to_qcode(unsigned int lnx);

void qemu_input_queue_btn(QemuConsole *src, InputButton btn, bool down);
void qemu_input_update_buttons(QemuConsole *src, uint32_t *button_map,
                               uint32_t button_old, uint32_t button_new);

bool qemu_input_is_absolute(const QemuConsole *con);
/*
 * Whether the keyboard of @con has a key for the Linux key code @lnx;
 * if not, @kbd is its name
 */
bool qemu_input_has_key(const QemuConsole *con, unsigned int lnx,
                        const char **kbd);
/* "absolute", "relative" or "none" */
const char *qemu_input_mouse_kind(const QemuConsole *con);
int qemu_input_scale_axis(int value,
                          int min_in, int max_in,
                          int min_out, int max_out);
void qemu_input_queue_rel(QemuConsole *src, InputAxis axis, int value);
void qemu_input_queue_abs(QemuConsole *src, InputAxis axis, int value,
                          int min_in, int max_in);
void qemu_input_queue_mtt(QemuConsole *src, InputMultiTouchType type, int slot,
                          int tracking_id);
void qemu_input_queue_mtt_abs(QemuConsole *src, InputAxis axis, int value,
                              int min_in, int max_in,
                              int slot, int tracking_id);

/* Touch devices */
typedef struct touch_slot {
    int x;
    int y;
    int tracking_id;
} touch_slot;

void qemu_input_touch_event(QemuConsole *con,
                            struct touch_slot touch_slots[INPUT_EVENT_SLOTS_MAX],
                            uint64_t num_slot,
                            int width, int height,
                            double x, double y,
                            InputMultiTouchType type,
                            Error **errp);

void qemu_add_mouse_mode_change_notifier(Notifier *notify);
void qemu_remove_mouse_mode_change_notifier(Notifier *notify);

extern const guint qemu_input_map_atset1_to_linux_len;
extern const guint16 qemu_input_map_atset1_to_linux[];

extern const guint qemu_input_map_linux_to_qcode_len;
extern const guint16 qemu_input_map_linux_to_qcode[];

extern const guint qemu_input_map_linux_to_atset1_len;
extern const guint16 qemu_input_map_linux_to_atset1[];

extern const guint qemu_input_map_linux_to_atset2_len;
extern const guint16 qemu_input_map_linux_to_atset2[];

extern const guint qemu_input_map_linux_to_atset3_len;
extern const guint16 qemu_input_map_linux_to_atset3[];

extern const guint qemu_input_map_qcode_to_linux_len;
extern const guint16 qemu_input_map_qcode_to_linux[];

extern const guint qemu_input_map_linux_to_qnum_len;
extern const guint16 qemu_input_map_linux_to_qnum[];

extern const guint qemu_input_map_linux_to_sun_len;
extern const guint16 qemu_input_map_linux_to_sun[];

extern const guint qemu_input_map_qnum_to_linux_len;
extern const guint16 qemu_input_map_qnum_to_linux[];

extern const guint qemu_input_map_usb_to_linux_len;
extern const guint16 qemu_input_map_usb_to_linux[];

extern const guint qemu_input_map_win32_to_linux_len;
extern const guint16 qemu_input_map_win32_to_linux[];

extern const guint qemu_input_map_x11_to_linux_len;
extern const guint16 qemu_input_map_x11_to_linux[];

extern const guint qemu_input_map_xorgkbd_to_linux_len;
extern const guint16 qemu_input_map_xorgkbd_to_linux[];

extern const guint qemu_input_map_xorgxquartz_to_linux_len;
extern const guint16 qemu_input_map_xorgxquartz_to_linux[];

extern const guint qemu_input_map_xorgxwin_to_linux_len;
extern const guint16 qemu_input_map_xorgxwin_to_linux[];

extern const guint qemu_input_map_osx_to_linux_len;
extern const guint16 qemu_input_map_osx_to_linux[];

/**
 * qemu_input_get_leds_mask() - get the LED mask for the given console
 * @con: a QemuConsole or NULL
 *
 * If @con is NULL, returns the LED state mask for the default console.
 */
uint32_t qemu_input_get_leds_mask(const QemuConsole *con);
void qemu_input_handler_set_leds_mask(QemuInputHandlerState *s, uint32_t leds_mask);
void qemu_input_led_notifier_add(Notifier *n);
void qemu_input_led_notifier_remove(Notifier *n);

#endif /* INPUT_H */
