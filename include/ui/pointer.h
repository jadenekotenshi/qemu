/*
 * Pointer model: put the guest's mouse pointer on a given pixel
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef UI_POINTER_H
#define UI_POINTER_H

#include "ui/console.h"
#include "ui/input.h"

typedef enum QemuPointerMethod {
    QEMU_POINTER_AUTO,
    QEMU_POINTER_ABSOLUTE,      /* an absolute device: exact */
    QEMU_POINTER_CLOSED_LOOP,   /* relative, steered by the card's cursor */
    QEMU_POINTER_OPEN_LOOP,     /* relative, homed, small paced steps */
} QemuPointerMethod;

typedef enum QemuPointerHome {
    QEMU_POINTER_HOME_AUTO,     /* when the position is unknown or old */
    QEMU_POINTER_HOME_ALWAYS,
    QEMU_POINTER_HOME_NEVER,
} QemuPointerHome;

typedef struct QemuPointerOpts {
    QemuPointerMethod method;
    QemuPointerHome home;
    int step_px;                /* open loop: largest step */
    bool step_auto;             /* step_px is the default: calibrate */
    int step_delay_ms;          /* open loop: time between steps */
    bool step_delay_set;        /* ... as the caller asked */
    /*
     * Move like a hand, so a video of it looks natural: along a curve,
     * faster at first than at the end, often stopping short or past
     * the target and correcting, with a small tremor; never twice alike
     */
    bool natural;
    int duration_ms;            /* natural: how long; 0: from the distance */
    int scatter_px;             /* natural: land up to this far off */
    bool dragging;              /* natural: a button is held, as in a
                                   drag or a menu: slower, and close to
                                   the straight line */
    /*
     * Open loop, before a click: after long travel, find the pointer on
     * the screen and correct, since some guests lose motion
     */
    bool check;
    /*
     * ... only while a look may tell whether the gain calibration
     * measured is right, as for a move with no click
     */
    bool check_unsure;
    /*
     * Open loop, natural motion: look where the pointer is in the last
     * part of the move, and aim the rest from there
     */
    bool look;
} QemuPointerOpts;

typedef struct QemuPointerResult {
    QemuPointerMethod method;
    bool homed;
    bool stale_looked;          /* the position was old: a look found it */
    int stale_dx, stale_dy;     /* stale_looked: px from where lemu had it */
    int steps;
    int step_px;                /* open loop: the largest step it used */
    /*
     * open loop: the biggest step the guest speeds up, that a long move
     * went most of the way in, and the looks between its parts (0: none).
     * fast_recal: the first part went this many times as far as meant,
     * so it measured again; fast_lost: the look after it found nothing,
     * so it measured again; fast_unsure: a later look found nothing, so
     * small steps went on from where the pointer should be.
     */
    int fast_step;
    int fast_looks;
    bool fast_blind;            /* such a look failed: it homed again */
    double fast_recal;
    bool fast_lost;
    bool fast_unsure;
    double gain_x, gain_y;      /* open loop: px a count moves */
    double gain_was;            /* looks changed the gain from this
                                   (across); 0: they did not */
    bool calibrated;            /* the step and gain were measured now */
    char cal_error[256];        /* calibrated: why they could not be */
    bool cal_kept;              /* ... so what was measured before stays */
    /*
     * the guess of a failed calibration (cal_error, without cal_kept)
     * was in use: a count was taken as a pixel
     */
    bool cal_guess;
    /*
     * open loop: a look found the pointer this far (px) from where the
     * gain put it, so lemu measures again at the next move; 0: no
     */
    int recal_miss;
    /* closed loop: the hotspot of the cursor image at the end is a guess */
    bool hot_guess;
    bool known;
    int x, y;
    bool checked;               /* check: it looked where the pointer is */
    int check_dx, check_dy;     /* checked: how far off it was, in px */
    bool check_over;            /* checked: further than meant, not short */
    bool check_stayed;          /* checked: and left it there */
    char check_error[256];      /* check: why it could not look */
} QemuPointerResult;

void qemu_pointer_opts_init(QemuPointerOpts *o);
const char *qemu_pointer_method_str(QemuPointerMethod m);

/*
 * With @o->check, before a click where the pointer is: check it, as a
 * move to there would (see QemuPointerOpts)
 */
bool coroutine_fn qemu_pointer_co_check(QemuConsole *con, QemuInputCtx *ctx,
                                        const QemuPointerOpts *o,
                                        QemuPointerResult *res,
                                        Error **errp);
/* Move the pointer of @con to @x, @y (framebuffer pixels) */
bool coroutine_fn qemu_pointer_co_move(QemuConsole *con, QemuInputCtx *ctx,
                                       int x, int y,
                                       const QemuPointerOpts *o,
                                       QemuPointerResult *res, Error **errp);
/* Move by @dx, @dy in small steps; the position stays known if it was */
bool coroutine_fn qemu_pointer_co_move_by(QemuConsole *con, QemuInputCtx *ctx,
                                          int dx, int dy,
                                          const QemuPointerOpts *o,
                                          QemuPointerResult *res,
                                          Error **errp);
/*
 * A click, a key or the wheel may have made the guest busy (a window
 * opens, a menu closes): a busy guest loses mouse motion, so the next
 * natural move looks where the pointer went.
 */
void qemu_pointer_stir(QemuConsole *con);
/*
 * The pointer is at @x, @y, as the user saw it: take that, and do not
 * look.  Fails on an absolute mouse, and off the screen.
 */
bool qemu_pointer_tell(QemuConsole *con, int x, int y,
                       QemuPointerResult *res, Error **errp);
/*
 * Find where the pointer really is and re-sync the model: from the
 * card's cursor if it has one, else by nudging the mouse and looking
 * for what moved.  *@how says which, for the user.
 */
bool coroutine_fn qemu_pointer_co_locate(QemuConsole *con, QemuInputCtx *ctx,
                                         QemuPointerResult *res,
                                         const char **how, Error **errp);
/*
 * Where the pointer is now, also in the middle of a move, as far as
 * lemu knows: the card's cursor in the closed loop, else where lemu's
 * steps took it.  *@seen: the place is known (an absolute mouse, the
 * card's cursor), not lemu's idea in the open loop.  For a video's
 * pointer path.
 */
bool qemu_pointer_live(QemuConsole *con, int *x, int *y, bool *seen);
/*
 * The count of looks in the open loop that found the pointer, and how
 * far off the last one found lemu's idea: *@dx, *@dy, from where lemu
 * thought the pointer was to where it is.  0: none yet.
 */
unsigned qemu_pointer_looks(QemuConsole *con, int *dx, int *dy);
/* Where lemu thinks the pointer is */
bool qemu_pointer_get(QemuConsole *con, int *x, int *y,
                      QemuPointerMethod *method);
/* Forget the position, for example after a mode change */
void qemu_pointer_forget(QemuConsole *con);

/*
 * True the first time it is asked after the pointer position became
 * unknown (start, reset, someone else moved the mouse, a new screen
 * size), so a key tool can warn once that keys may go to the window
 * under a pointer lemu did not place.
 */
bool qemu_pointer_unknown_once(QemuConsole *con);

#endif
