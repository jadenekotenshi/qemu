/*
 * Pointer model: put the guest's mouse pointer on a given pixel
 *
 * Old guests have relative mice with acceleration, so "move to x,y"
 * has no direct meaning there.  Three ways to get there anyway:
 *
 * - absolute: the device takes absolute positions.  Exact.
 * - closed loop: the display card reports where it draws its hardware
 *   cursor.  Send a move, read the cursor back, correct, repeat.
 *   Acceleration does not matter.
 * - open loop: push the pointer into the top-left corner, where guests
 *   clamp it, then step to the target in moves small enough to stay
 *   below guest acceleration, paced so the mouse device does not merge
 *   them into bigger moves.  The first open loop move measures how the
 *   guest moves the pointer, by finding it on the screen: the biggest
 *   step it does not speed up (some speed up any move bigger than one
 *   count, others none at all), and how many pixels a count moves (some scale all motion,
 *   so 100 counts may move 35 pixels or 200).
 *
 * The model forgets the position when something else moves the mouse,
 * when the screen size changes, and on reset.
 *
 * Natural motion, for videos, moves the pointer the way a hand moves a
 * mouse, on top of any of the three: in the time Fitts' law gives a
 * person, along a curve, faster at first than at the end, mostly
 * stopping a little short or past and then correcting, with a small
 * tremor.  No two moves are alike.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qapi/error.h"
#include "qemu/queue.h"
#include "qemu/timer.h"
#include "system/reset.h"
#include "ui/frames.h"
#include "ui/pointer.h"
#include "trace.h"

#define POINTER_HOME_PACKET     100     /* counts per homing packet */
#define POINTER_HOME_TAKEN_MS   10000   /* the guest may read them slowly */
#define POINTER_STEP_TAKEN_MS   200     /* ... and a step */
#define POINTER_HOME_ROUNDS     8       /* closed loop: homing rounds at most */
#define POINTER_STALE_MS        10000
#define POINTER_LOOP_CAP        40      /* largest closed-loop move */
#define POINTER_LOOP_MAX        300     /* closed-loop iterations */
#define POINTER_POLL_MS         10
#define POINTER_SETTLE_MS       150
#define POINTER_IMAGE_HOLD_MS   60      /* a new cursor image holds this long */
#define POINTER_IMAGE_SETTLE_MS 600     /* and settles in this time at most */
#define POINTER_SHOW_WAIT_MS    500     /* a hidden cursor may come back */
#define POINTER_CAL_DIST        48      /* counts each step test covers */
#define POINTER_CAL_SLACK       2       /* px two travels may differ */
#define POINTER_CAL_BAND        0.2     /* ... and a part of the travel, more
                                           or less, before a step is too big */
#define POINTER_CAP_LOSS        0.25    /* a look off by this part of the
                                           travel since the last halves the
                                           open loop step */
#define POINTER_CAP_MIN         8       /* ... but not below: smaller steps
                                           lose less, but not much less */
#define POINTER_CAP_CLEAN       8       /* looks that find little lost
                                           before it doubles again */
#define POINTER_CAL_MIN_PX      4       /* px the step test must travel */
#define POINTER_CAL_MAX_MOVES   150     /* moves of the gain test at most */
#define POINTER_CAL_STEP_MAX    16      /* counts; 800 px/s at 1 px a count */
#define POINTER_CAL_SPLIT       96      /* counts of the test of steps along
                                           one axis (see QemuPointer.split) */
#define POINTER_SPLIT_MIN       0.4     /* ... which go this part as far
                                           as across both, at least */
/*
 * Long moves on a guest that speeds up big steps (see pointer_co_fast):
 * a move that would take POINTER_FAST_FROM small steps or more goes in
 * at most POINTER_FAST_PARTS parts of big ones, until POINTER_FAST_FINE
 * small ones are left.  A first part of POINTER_FAST_RECAL_PX or more
 * that went POINTER_FAST_RECAL times as far as meant, or that part of
 * it: the guest's mouse speed changed, so lemu measures again.  A look
 * POINTER_FAST_TRUST_PX, or POINTER_FAST_TRUST of the part, from where
 * the part should end looks again.
 */
#define POINTER_FAST_SIZES      3       /* big steps a guest speeds up, kept */
#define POINTER_FAST_FROM       48
#define POINTER_FAST_FINE       16
#define POINTER_FAST_MIN        3       /* big steps a part takes at least */
#define POINTER_FAST_PARTS      4
#define POINTER_FAST_RECAL      1.8
#define POINTER_FAST_RECAL_PX   150
#define POINTER_FAST_LEARN_PX   64      /* px of a part a look learns from */
#define POINTER_FAST_TRUST_PX   16
#define POINTER_FAST_TRUST      0.35
#define POINTER_DRIFT_SLACK     1.0     /* px of drift that homing must save */
#define POINTER_CHECK_EVERY     300     /* px of open loop travel per check */
#define POINTER_WAY_SPREAD      0.1     /* first guess of the spread of what
                                           a guest makes of a long natural
                                           move */
#define POINTER_WAY_LONG        200     /* px of a part that teaches it */
#define POINTER_HELD_LONG       80      /* ... with a button held */
#define POINTER_WAY_ERR_PX      4       /* a natural move looks when it may
                                           end this far off */
#define POINTER_LOSE_TRAVEL     40      /* px of travel a look learns from */
#define POINTER_LOSE_FLOOR      0.03    /* a guest that lost nothing yet may
                                           start to lose this much a px */
#define POINTER_HELD_NUDGE      10      /* px: a held move's last part, to
                                           the side, looked at */
#define POINTER_HELD_AGAIN_PX   16      /* this far off after a held look:
                                           look again */
#define POINTER_CHECK_MIN       150     /* ... while checks find it off */
#define POINTER_CHECK_MAX       4000    /* ... while they find it right */
#define POINTER_CHECK_ROUNDS    3       /* looks in one check, at most */
#define POINTER_CHECK_SLACK     1       /* px off that needs no hop */
#define POINTER_CHECK_CORNER    8       /* ... found by its corner */
#define POINTER_GAIN_MIN        0.05    /* px per count we believe */
#define POINTER_GAIN_MAX        20.0
#define POINTER_GAIN_FIRST      0.25    /* the first homing covers this */
#define POINTER_GAIN_LEARN_PX   160     /* px of travel on an axis a look
                                           checks the gain by */
#define POINTER_GAIN_AGREE      0.03    /* a part the gain may be off, and
                                           what the looks see, for it to
                                           agree */
#define POINTER_GAIN_FIX_MAX    1.25    /* looks change it this much at most */
#define POINTER_GAIN_SNAP       0.01    /* ... to a simple fraction this near */
#define POINTER_GAIN_LOOKS      4       /* looks that check it, at most */
#define POINTER_SHAPES          16      /* cursor images it keeps hotspots of */
#define POINTER_PROBES          4       /* closed loop: steps sent again */
#define POINTER_HOT_HOMINGS     2       /* closed loop: homings in one move */
#define POINTER_GLIDE_TICK_MS   16      /* natural: time between moves */
#define POINTER_ABS_DRAG_PX     16      /* absolute, a button held: px a step */
#define POINTER_ABS_DRAG_REST_MS 100    /* ... and a rest at the end */
/*
 * ... in the open loop: 4 or 2 moves each frame of a 30 fps video, so
 * the pointer goes as far in each frame and does not judder
 */
#define POINTER_GLIDE_FAST_MS   (1000.0 / 120)
#define POINTER_GLIDE_SLOW_MS   (1000.0 / 60)   /* when the guest loses
                                                   motion, or a button is
                                                   held */

/* Closed loop: the hotspot of a cursor image, from its top-left corner */
typedef struct PointerHot {
    uint32_t shape;
    int x, y;
} PointerHot;

/*
 * A pointer image seen whole, by a look that found it clear of where it
 * had been: its pixels that differed from what was under them, with
 * their colours, and its hotspot.  A look that sees only a part of the
 * pointer, as after a short move, fits it to the screen and takes its
 * hotspot from it, which a guess from that part may miss.
 */
#define POINTER_KEPT            8       /* images kept, the oldest replaced */
#define POINTER_SHAPE_MAX       40      /* px: the most a kept image spans */
typedef struct PointerShape {
    int w, h, n;                /* its box, and its pixels (0: none) */
    int hx, hy;                 /* its hotspot, in the box */
    bool middle, bar, side;     /* as pointer_hotspot_guess() told it */
    /*
     * times more of it was seen and the hotspot stayed within a px or
     * two: a desktop of the pointer's own colours, or a pattern, may
     * leave too little of it to tell the hotspot, so looks take it
     * only from an image seen twice alike
     */
    int agree;
    int64_t ms;                 /* when last seen */
    /* colour | POINTER_SHAPE_PX for its pixels, else 0 */
    uint32_t px[POINTER_SHAPE_MAX * POINTER_SHAPE_MAX];
} PointerShape;
#define POINTER_SHAPE_PX        (1u << 24)


typedef struct QemuPointer {
    QemuConsole *con;
    bool known;
    int x, y;
    int64_t sync_ms;
    int fb_w, fb_h;
    uint64_t foreign;
    QemuPointerMethod method;
    bool unknown_told;          /* qemu_pointer_unknown_once() said so */
    bool cursor_shown;          /* the card's cursor showed at the last look */
    /*
     * Closed loop: the hotspot of each cursor image seen.  A guest
     * may load another image, with its hotspot elsewhere, for each
     * window.
     */
    PointerHot hot[POINTER_SHAPES];
    int n_hot;
    int next_hot;               /* the one to replace when all are used */
    /* open loop: the biggest step the guest takes as it is; 0: unknown */
    bool cal_done;
    int cal_step;
    double gain_x, gain_y;      /* px one count moves; 0: unknown */
    double err_x, err_y;        /* how far off the gain may be, as a part */
    double drift;               /* px the position may be off, from that */
    int cal_w, cal_h;           /* the screen size it was measured at */
    /*
     * open loop: bigger steps the guest speeds up (Mac OS, X), biggest
     * first, and how much further a count went in each (both axes at
     * once) than in steps of one, as calibration measured; long moves
     * go most of the way in them.  fast_n 0: none.
     */
    /*
     * open loop: the guest speeds up a step of one count across both
     * axes at once, as it does steps of 2 (Mac OS takes one of 1,1 half
     * again as far as one of 1,0): small steps go one axis at a time,
     * and the gain is theirs
     */
    bool split;
    int fast_n;
    int fast_step[POINTER_FAST_SIZES];
    double fast_k[POINTER_FAST_SIZES];  /* ... as a part of the gain */
    /*
     * looks after big steps that found nothing in a row: from
     * POINTER_FAST_FAILS on, moves go in small steps, until a look finds
     * the pointer again
     */
    int fast_fails;
    /*
     * calibration could not measure, and nothing measured before was
     * kept: the gain is a guess (a count is a pixel), so moves look
     */
    bool cal_failed;
    int cal_fails;              /* calibrations in a row that failed so */
    /* measure again at the next move that may: a look found it far off */
    bool recal;
    /*
     * a calibration again after big steps lost the pointer failed: that
     * does not measure again, till a look after big steps finds it
     */
    bool recal_lost_failed;
    /*
     * open loop: the moves since the pointer was at a known place, for
     * a look to check the gain by: that place, px it may be off, and the
     * counts sent since, added up with and without their sign.  False
     * once anything else moved the pointer, as a hop or a natural move.
     */
    bool meas;
    int meas_x, meas_y, meas_slack;
    int meas_nx, meas_ny, meas_ax, meas_ay;
    double meas_g;              /* px a count across that the last look
                                   which disagreed saw; 0: none */
    bool gain_sure;             /* a look agreed with the gain */
    int gain_looks;             /* looks that checked it */
    bool stale_blind;           /* a look for an old position failed:
                                   home without one, till a look works */
    /*
     * closed loop: px a count moved, across and down, in steps whose
     * bigger axis had n counts; 0: not seen.  A guest that speeds up
     * big steps moves them further.
     */
    float step_gain[2][POINTER_LOOP_CAP + 1];
    /* open loop: px travelled since the last check, and checks' rhythm */
    int check_travel, check_every, check_clean;
    /*
     * The last move went to a place the caller named; a move by an
     * amount or pointer-locate goes where the pointer is, which is all
     * the place there is
     */
    bool aimed;
    /*
     * open loop: the biggest step while looks find motion lost (0: no
     * limit), and looks since one did; natural moves go at the slow
     * tick once a look found motion lost
     */
    int step_cap, cap_clean;
    bool tick_slow;
    /*
     * natural moves in the open loop: how far the guest takes a long
     * fast part for each px lemu meant, and how much that varies, at
     * the fast and at the slow tick: a guest may speed up a fast mouse
     * (X does) or lose motion while busy; [2]: with a button held
     */
    double way_ratio[3], way_spread[3];
    /*
     * the last move was a natural one that looks on the way: a press
     * after it does not look again, as a wiggle would show
     */
    bool way;
    /* where it is now, also during a move (see qemu_pointer_live) */
    bool live_known;
    int live_x, live_y;
    /* open loop: looks that found it, and how far off the last was */
    unsigned looks;
    int look_dx, look_dy;
    int unseen;                 /* open loop: px travelled since one did */
    /*
     * open loop: px the pointer was off for each px of travel before a
     * look, as the looks of natural moves found it: what the guest
     * loses, or adds, while busy
     */
    double lose;
    /* a click or a key since the last look: the guest may be busy */
    bool stirred;
    /*
     * what the guest made of the part the last look saw, as a part of
     * it (1: all), or 0 if that look saw nothing: what it makes of the
     * next few px there
     */
    double look_got;
    /*
     * looks: when each POINTER_CELL cell last moved by itself, as ico
     * or a clock (0: never), so the next look knows it at once
     */
    int64_t *anim_ms;
    size_t anim_cells;
    /*
     * looks: when each cell last held something that moved with the
     * mouse but was not the pointer, as the eyes of xeyes (0: never):
     * later looks leave out what changes there
     */
    int64_t *follow_ms;
    size_t follow_cells;
    /* looks: pointer images seen whole, for the looks that see a part */
    PointerShape shapes[POINTER_KEPT];
    /*
     * a natural move: the screen before it, and around where the
     * pointer was then, @ref_x0, @ref_y0 to @ref_x1, @ref_y1, the part
     * that does not count (see pointer_find_ref)
     */
    pixman_image_t *ref;
    int ref_x0, ref_y0, ref_x1, ref_y1;
    bool ref_kept;              /* its pointer image is kept (shapes) */
    QLIST_ENTRY(QemuPointer) node;
} QemuPointer;

static QLIST_HEAD(, QemuPointer) pointers = QLIST_HEAD_INITIALIZER(pointers);

static void pointer_reset(void *opaque)
{
    QemuPointer *p;

    QLIST_FOREACH(p, &pointers, node) {
        p->known = false;
        p->n_hot = 0;
        p->cal_done = false;    /* another guest may boot */
        p->recal = p->recal_lost_failed = false;
        p->cal_fails = 0;
        memset(p->step_gain, 0, sizeof(p->step_gain));
        p->unknown_told = false;
    }
}

static QemuPointer *pointer_find(QemuConsole *con, bool create)
{
    QemuPointer *p;

    QLIST_FOREACH(p, &pointers, node) {
        if (p->con == con) {
            return p;
        }
    }
    if (!create) {
        return NULL;
    }
    if (QLIST_EMPTY(&pointers)) {
        qemu_register_reset(pointer_reset, NULL);
    }
    p = g_new0(QemuPointer, 1);
    p->con = con;
    p->check_every = POINTER_CHECK_EVERY;
    QLIST_INSERT_HEAD(&pointers, p, node);
    return p;
}

static bool pointer_valid(QemuPointer *p, int w, int h)
{
    return p->known && p->fb_w == w && p->fb_h == h &&
           p->foreign == qemu_input_foreign_mouse_count();
}

static void pointer_set(QemuPointer *p, int x, int y, int w, int h,
                        QemuPointerMethod method)
{
    p->known = true;
    p->unknown_told = false;
    p->drift = 0;
    p->x = x;
    p->y = y;
    p->fb_w = w;
    p->fb_h = h;
    p->method = method;
    p->sync_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    p->foreign = qemu_input_foreign_mouse_count();
    p->live_known = true;
    p->live_x = x;
    p->live_y = y;
    p->meas = false;
}

/*
 * The pointer is at @x, @y, give or take @slack px: moves from here
 * count for checking the gain
 */
static void pointer_meas_start(QemuPointer *p, int x, int y, int slack)
{
    p->meas = true;
    p->meas_x = x;
    p->meas_y = y;
    p->meas_slack = slack;
    p->meas_nx = p->meas_ny = p->meas_ax = p->meas_ay = 0;
}

/* A batch got to a step that should have put the pointer at @x, @y */
static void pointer_note(QemuConsole *con, int x, int y)
{
    QemuPointer *p = pointer_find(con, false);

    if (p) {
        p->live_known = true;
        p->live_x = x;
        p->live_y = y;
    }
}

/* In @b, after a step: the pointer should now be at @x, @y */
static void pointer_add_note(QemuInputBatch *b, double x, double y, int w,
                             int h)
{
    qemu_input_batch_note(b, pointer_note,
                          MAX(0, MIN(w - 1, (int)lround(x))),
                          MAX(0, MIN(h - 1, (int)lround(y))));
}

bool qemu_pointer_live(QemuConsole *con, int *x, int *y, bool *seen)
{
    QemuPointer *p = pointer_find(con, false);

    if (!p || !p->live_known) {
        return false;
    }
    *x = p->live_x;
    *y = p->live_y;
    *seen = p->method != QEMU_POINTER_OPEN_LOOP;
    return true;
}

unsigned qemu_pointer_looks(QemuConsole *con, int *dx, int *dy)
{
    QemuPointer *p = pointer_find(con, false);

    if (!p) {
        return 0;
    }
    *dx = p->look_dx;
    *dy = p->look_dy;
    return p->looks;
}

/* A look found the pointer at @x, @y: set it there, and count the look */
static void pointer_found(QemuPointer *p, int x, int y, int w, int h)
{
    p->look_dx = p->live_known ? x - p->live_x : 0;
    p->look_dy = p->live_known ? y - p->live_y : 0;
    p->looks++;
    p->unseen = 0;
    p->stale_blind = false;
    pointer_set(p, x, y, w, h, QEMU_POINTER_OPEN_LOOP);
    pointer_meas_start(p, x, y, POINTER_CHECK_CORNER);
}

/*
 * px a look may find the pointer from where lemu thinks it is, after
 * @travel px of open loop moves without a look: what a busy guest may
 * lose, and some
 */
#define POINTER_NEAR_LOST       0.6
#define POINTER_NEAR_PX         32

static int pointer_near_r(int travel)
{
    return (int)(travel * POINTER_NEAR_LOST) + POINTER_NEAR_PX;
}

void qemu_pointer_opts_init(QemuPointerOpts *o)
{
    o->method = QEMU_POINTER_AUTO;
    o->home = QEMU_POINTER_HOME_AUTO;
    o->step_px = 4;
    o->step_auto = true;
    o->step_delay_ms = 20;
    o->step_delay_set = false;
    o->natural = false;
    o->duration_ms = 0;
    o->scatter_px = 0;
    o->dragging = false;
    o->check = false;
    o->check_unsure = false;
    o->look = true;
}

/* Natural motion: random numbers, from GLib's generator, seeded at start */
static double pointer_rand(void)
{
    return g_random_double();
}

static double pointer_rand_in(double lo, double hi)
{
    return g_random_double_range(lo, hi);
}

/* A normal random number, mean 0, deviation 1, cut at 3 */
static double pointer_gauss(void)
{
    double u = MAX(pointer_rand(), 1e-9), v = pointer_rand();

    return MAX(-3.0, MIN(3.0, sqrt(-2 * log(u)) * cos(2 * M_PI * v)));
}

/*
 * One submovement of a natural move: a cubic Bezier curve from @x0,@y0
 * to @x1,@y1, run in @ms from @start_ms.  The hand speeds up faster
 * than it slows down: minimum jerk on time warped by t^@warp puts the
 * peak speed at 38 to 46% of the time.
 */
typedef struct PointerSub {
    double x0, y0, c1x, c1y, c2x, c2y, x1, y1;
    double warp;
    double sway;                /* px it sways across its way, at most */
    int start_ms, ms;
} PointerSub;

/*
 * A natural move, as people make them (Meyer's stochastic optimized
 * submovement model): a fast primary submovement that mostly stops a
 * little short of the target, sometimes past it, and a little off the
 * line, then one or two slow corrections, with a short stop between.
 * Long moves sometimes hesitate halfway and turn.  Every part bends, by
 * a random amount, mostly the way a wrist turns.  A small tremor shakes
 * the hand all the way, and dies out at the target.
 */
#define POINTER_SUBS            5

typedef struct PointerPath {
    PointerSub sub[POINTER_SUBS];
    int n;
    int ms;                     /* in all */
    int w, h;
    double x1, y1;              /* the target */
    double trem_amp, trem_hz[2], trem_ph[2];
    double wob_hz, wob_ph;      /* a slow sway across the way */
    bool careful;               /* a button is held: keep to the line */
    int look_sub;               /* the correction to look in; 0: none */
} PointerPath;

/* Fitts' law: how long a person's primary move over @d px takes */
static int pointer_fitts_ms(double d)
{
    double width = pointer_rand_in(12, 32);     /* of the target, guessed */

    return (int)((110 + 115 * log2(1 + d / width)) *
                 pointer_rand_in(0.85, 1.25));
}

/*
 * With a button held, as in a press-and-hold menu, a person stays on
 * the row: no part of the way bows out more than about this far
 */
#define POINTER_CAREFUL_PX      4

static bool pointer_on_screen(double x, double y, int w, int h)
{
    return x >= 0 && y >= 0 && x <= w - 1 && y <= h - 1;
}

/* px from @x, @y to the nearest edge of the screen */
static double pointer_edge_room(double x, double y, int w, int h)
{
    return MIN(MIN(x, y), MIN(w - 1 - x, h - 1 - y));
}

/*
 * Add a submovement to @x1,@y1 that starts @pause_ms after the last
 * one ends and takes @ms; @bend: how far it bows out, as a part of its
 * length, signed; @s_curve: the second half bows the other way
 */
static void pointer_path_add(PointerPath *pp, double x1, double y1, int ms,
                             int pause_ms, double bend, bool s_curve)
{
    PointerSub *s = &pp->sub[pp->n];
    const PointerSub *prev = pp->n ? &pp->sub[pp->n - 1] : NULL;
    double x0 = prev ? prev->x1 : pp->x1, y0 = prev ? prev->y1 : pp->y1;
    double dx, dy, d, nx, ny, k1, k2, f1, f2;
    int tries;

    if (pp->n == POINTER_SUBS) {
        return;
    }
    x1 = MAX(0, MIN(pp->w - 1, x1));
    y1 = MAX(0, MIN(pp->h - 1, y1));
    dx = x1 - x0;
    dy = y1 - y0;
    d = hypot(dx, dy);
    nx = d > 0 ? -dy / d : 0;   /* across the way */
    ny = d > 0 ? dx / d : 0;
    f1 = pointer_rand_in(0.18, 0.42);
    f2 = pointer_rand_in(0.58, 0.85);
    k1 = bend * d;
    k2 = s_curve ? -k1 * pointer_rand_in(0.3, 0.9)
                 : k1 * pointer_rand_in(0.4, 1.3);
    if (pp->careful) {
        k1 = MAX(-POINTER_CAREFUL_PX, MIN(POINTER_CAREFUL_PX, k1));
        k2 = MAX(-POINTER_CAREFUL_PX, MIN(POINTER_CAREFUL_PX, k2));
    }
    /* bow inward rather than off the screen, where the guest clamps it */
    for (tries = 0; tries < 4; tries++) {
        s->c1x = x0 + dx * f1 + nx * k1;
        s->c1y = y0 + dy * f1 + ny * k1;
        s->c2x = x0 + dx * f2 + nx * k2;
        s->c2y = y0 + dy * f2 + ny * k2;
        if (pointer_on_screen(s->c1x, s->c1y, pp->w, pp->h) &&
            pointer_on_screen(s->c2x, s->c2y, pp->w, pp->h)) {
            break;
        }
        k1 = tries ? k1 / 2 : -k1;
        k2 = tries ? k2 / 2 : -k2;
    }
    s->x0 = x0;
    s->y0 = y0;
    s->x1 = x1;
    s->y1 = y1;
    s->warp = pointer_rand_in(0.78, 0.95);
    s->sway = d > 60 && !pp->careful ?
              MIN(10, d * pointer_rand_in(0.003, 0.012)) : 0;
    s->start_ms = (prev ? prev->start_ms + prev->ms : 0) + pause_ms;
    s->ms = MAX(POINTER_GLIDE_TICK_MS, ms);
    pp->ms = s->start_ms + s->ms;
    pp->n++;
}

/* A correction: slow, short, nearly straight */
static void pointer_path_correct(PointerPath *pp, double x1, double y1)
{
    const PointerSub *prev = &pp->sub[pp->n - 1];
    double e = hypot(x1 - prev->x1, y1 - prev->y1);

    if (e < 0.5) {
        return;
    }
    pointer_path_add(pp, x1, y1,
                     (int)((80 + 55 * log2(1 + e / 6)) *
                           pointer_rand_in(0.8, 1.25)),
                     (int)pointer_rand_in(20, 90),
                     pointer_gauss() * 0.08, false);
}

/* Slow every part of @pp down by @k (more than 1) */
static void pointer_path_stretch(PointerPath *pp, double k)
{
    int i;

    for (i = 0; i < pp->n; i++) {
        pp->sub[i].start_ms = (int)ceil(pp->sub[i].start_ms * k);
        pp->sub[i].ms = (int)ceil(pp->sub[i].ms * k);
    }
    pp->ms = pp->n ? pp->sub[pp->n - 1].start_ms + pp->sub[pp->n - 1].ms : 0;
}

/*
 * A natural move that will look where the pointer is on the way ends
 * its primary submovement this far from the target at least, so the
 * correction moves far enough to be seen, as a person's mostly does
 */
#define POINTER_LOOK_LEG        64      /* px of a move that looks */
#define POINTER_LOOK_OFF        32      /* more than a pointer is wide, so
                                           the pointer before and after the
                                           correction do not overlap */
#define POINTER_LOOK_EDGE       32      /* px from the screen's edges */

static void pointer_path_plan(PointerPath *pp, double x0, double y0,
                              double x1, double y1, int w, int h,
                              const QemuPointerOpts *o, bool look)
{
    double dx = x1 - x0, dy = y1 - y0, d = hypot(dx, dy);
    double ux = d > 0 ? dx / d : 0, uy = d > 0 ? dy / d : 0;
    double bend, r, along, across, ax, ay;
    int i;

    memset(pp, 0, sizeof(*pp));
    pp->w = w;
    pp->h = h;
    pp->careful = o->dragging;
    pp->x1 = x0;                /* where the first part starts */
    pp->y1 = y0;
    pp->trem_amp = pointer_rand_in(0.3, 0.8);
    for (i = 0; i < 2; i++) {
        pp->trem_hz[i] = pointer_rand_in(8, 12);
        pp->trem_ph[i] = pointer_rand_in(0, 2 * M_PI);
    }
    pp->wob_hz = pointer_rand_in(1.5, 3.5);
    pp->wob_ph = pointer_rand_in(0, 2 * M_PI);
    if (d < 0.5) {
        pp->x1 = x1;
        pp->y1 = y1;
        return;
    }

    /*
     * mostly the way a right wrist turns: bowing up, a little; long
     * moves vary more, so that trips to one place are not alike
     */
    bend = (d > 400 ? 0.02 + fabs(pointer_gauss()) * 0.08
                    : 0.035 + fabs(pointer_gauss()) * 0.06) *
           (pointer_rand() < (d > 400 ? 0.6 : 0.7) ? 1 : -1) *
           (dx < 0 ? -1 : 1);
    bend = MAX(-0.22, MIN(0.22, bend));
    if (fabs(bend) * d > 150) {
        bend = copysign(150 / d, bend);
    }

    if (d < 14) {
        pointer_path_add(pp, x1, y1, (int)pointer_rand_in(90, 170), 0,
                         bend / 2, false);
        goto done;
    }

    r = pointer_rand();
    if (d > 300 && r < 0.10 && !pp->careful) {
        /* hesitate: stop off the line part of the way, then go on */
        double f = pointer_rand_in(0.35, 0.65);
        double off = pointer_gauss() * 0.06 * d;

        pointer_path_add(pp, x0 + dx * f - uy * off, y0 + dy * f + ux * off,
                         pointer_fitts_ms(d * f), 0, bend, false);
        r = pointer_rand_in(0.10, 1);       /* then as any other move */
        x0 = pp->sub[0].x1;
        y0 = pp->sub[0].y1;
        dx = x1 - x0;
        dy = y1 - y0;
        d = hypot(dx, dy);
        ux = d > 0 ? dx / d : 0;
        uy = d > 0 ? dy / d : 0;
        bend = -bend * pointer_rand_in(0.2, 0.8);
    }

    /* where the primary submovement ends */
    if (d > 150 && r < 0.28) {
        along = MIN(45, d * pointer_rand_in(0.02, 0.07));   /* past it */
    } else if (r < 0.48) {
        along = 0;                                          /* on it */
    } else {
        along = -MIN(80, d * pointer_rand_in(0.03, 0.11));  /* short */
    }
    across = MAX(-25, MIN(25, pointer_gauss() * 0.025 * d));
    if (along == 0) {
        across = 0;
    }
    look = look && d >= POINTER_LOOK_LEG;
    if (look && hypot(along, across) < POINTER_LOOK_OFF) {
        /* mostly short, as people stop */
        along = along > 0 ? POINTER_LOOK_OFF
                          : -POINTER_LOOK_OFF * pointer_rand_in(1, 1.5);
    }
    if (pp->careful) {
        /* in a menu: off the row or past its end closes it */
        along = look ? -MAX(POINTER_LOOK_OFF, MIN(40, fabs(along)))
                     : MAX(-40, MIN(12, along));
        across = MAX(-2, MIN(2, across));
    }
    ax = x1 + ux * along - uy * across;
    ay = y1 + uy * along + ux * across;
    for (i = 0; look && i < 3 &&
                pointer_edge_room(ax, ay, w, h) < POINTER_LOOK_EDGE; i++) {
        /*
         * the stop it looks from must show the whole pointer: from
         * another side, rather than past the target off the screen
         */
        static const int flip_along[] = { -1, 1, -1 };
        static const int flip_across[] = { 1, -1, -1 };
        double bx = x1 + ux * along * flip_along[i] -
                    uy * across * flip_across[i];
        double by = y1 + uy * along * flip_along[i] +
                    ux * across * flip_across[i];

        if (pointer_edge_room(bx, by, w, h) >
            pointer_edge_room(ax, ay, w, h)) {
            ax = bx;
            ay = by;
        }
    }
    pointer_path_add(pp, ax, ay, pointer_fitts_ms(d), pp->n ?
                     (int)pointer_rand_in(60, 220) : 0, bend,
                     d > 200 && pointer_rand() < 0.12 && !pp->careful);

    if (look) {
        /*
         * lemu looks at what moved with the correction, and corrects
         * again from where it saw the pointer, if the guest lost some
         */
        pp->look_sub = pp->n;
    } else if (hypot(x1 - ax, y1 - ay) > 25 && pointer_rand() < 0.4) {
        /* corrections: a big error may need two */
        pointer_path_correct(pp, x1 + (ax - x1) * pointer_rand_in(0.1, 0.3) +
                                 pointer_gauss() * 2,
                             y1 + (ay - y1) * pointer_rand_in(0.1, 0.3) +
                                 pointer_gauss() * 2);
    }
    pointer_path_correct(pp, x1, y1);

done:
    pp->x1 = x1;
    pp->y1 = y1;
    if (o->dragging) {
        pointer_path_stretch(pp, 1.25);  /* people drag more slowly */
    }
    if (o->duration_ms > 0 && pp->ms > 0) {
        double k = (double)o->duration_ms / pp->ms;

        for (i = 0; i < pp->n; i++) {
            pp->sub[i].start_ms = (int)(pp->sub[i].start_ms * k);
            pp->sub[i].ms = MAX(1, (int)(pp->sub[i].ms * k));
        }
        pp->ms = o->duration_ms;
    }
}

/* Where the hand of @pp is @t ms into the move, in px */
static void pointer_path_at(const PointerPath *pp, double t, double *x,
                            double *y)
{
    const PointerSub *s = NULL;
    double px = pp->x1, py = pp->y1, env = 0;
    int i;

    if (t < pp->ms) {
        for (i = 0; i < pp->n; i++) {
            if (t < pp->sub[i].start_ms) {
                /* stopped between two parts */
                px = i ? pp->sub[i - 1].x1 : pp->sub[0].x0;
                py = i ? pp->sub[i - 1].y1 : pp->sub[0].y0;
                break;
            }
            if (t < pp->sub[i].start_ms + pp->sub[i].ms) {
                s = &pp->sub[i];
                break;
            }
        }
    }
    if (s) {
        double f = (double)(t - s->start_ms) / s->ms;
        double u = pow(f, s->warp);
        double b = u * u * u * (10 - u * (15 - 6 * u));
        double a = 1 - b;
        double dx = s->x1 - s->x0, dy = s->y1 - s->y0, d = hypot(dx, dy);

        px = a * a * a * s->x0 + 3 * a * a * b * s->c1x +
             3 * a * b * b * s->c2x + b * b * b * s->x1;
        py = a * a * a * s->y0 + 3 * a * a * b * s->c1y +
             3 * a * b * b * s->c2y + b * b * b * s->y1;
        if (d > 0 && s->sway) {
            /* a long part sways a little across its way, not at its ends */
            double sway = sin(M_PI * f) * s->sway *
                          sin(2 * M_PI * pp->wob_hz * t / 1000.0 +
                              pp->wob_ph);

            px += -dy / d * sway;
            py += dx / d * sway;
        }
    }
    if (t < pp->ms && pp->ms > 0) {
        double ts = t / 1000.0;

        /* the shake fades out over the last fifth, to land exactly */
        env = MIN(1, (1 - (double)t / pp->ms) * 5);
        px += env * pp->trem_amp * sin(2 * M_PI * pp->trem_hz[0] * ts +
                                       pp->trem_ph[0]);
        py += env * pp->trem_amp * sin(2 * M_PI * pp->trem_hz[1] * ts +
                                       pp->trem_ph[1]);
    }
    *x = MAX(0, MIN(pp->w - 1, px));
    *y = MAX(0, MIN(pp->h - 1, py));
}

static void pointer_path_at_px(const PointerPath *pp, int t, int *x, int *y)
{
    double fx, fy;

    pointer_path_at(pp, t, &fx, &fy);
    *x = (int)lround(fx);
    *y = (int)lround(fy);
}

/*
 * A relative mouse moves @cap counts a @tick at most, a count @gx, @gy
 * px: slow down each part of @pp that is faster than that, though not
 * all the way, so the hand holds its top speed for a while.  The stops
 * between the parts stay as they are.
 */
static void pointer_path_fit(PointerPath *pp, double gx, double gy,
                             int cap, int tick)
{
    int i, shift = 0;

    pp->ms = INT_MAX / 2;       /* while the parts move: not ended */
    for (i = 0; i < pp->n; i++) {
        PointerSub *s = &pp->sub[i];
        double top = 0, lx = s->x0 / gx, ly = s->y0 / gy;
        int t, ms;

        s->start_ms += shift;
        for (t = tick; t <= s->ms; t += tick) {
            double x, y;

            pointer_path_at(pp, s->start_ms + t, &x, &y);
            top = MAX(top, MAX(fabs(x / gx - lx), fabs(y / gy - ly)));
            lx = x / gx;
            ly = y / gy;
        }
        ms = s->ms;
        if (top > cap) {
            /* with a button held, never so fast that the hand lags */
            s->ms = (int)ceil(s->ms * MAX(1.0, top / cap *
                                          (pp->careful ? 1.0 : 0.65)));
        }
        shift += s->ms - ms;
    }
    pp->ms = pp->n ? pp->sub[pp->n - 1].start_ms + pp->sub[pp->n - 1].ms : 0;
}

const char *qemu_pointer_method_str(QemuPointerMethod m)
{
    switch (m) {
    case QEMU_POINTER_ABSOLUTE:
        return "absolute";
    case QEMU_POINTER_CLOSED_LOOP:
        return "closed-loop";
    case QEMU_POINTER_OPEN_LOOP:
        return "open-loop";
    default:
        return "auto";
    }
}

bool qemu_pointer_get(QemuConsole *con, int *x, int *y,
                      QemuPointerMethod *method)
{
    QemuPointer *p = pointer_find(con, false);

    if (!p || !pointer_valid(p, qemu_console_get_width(con, 0),
                             qemu_console_get_height(con, 0))) {
        return false;
    }
    *x = p->x;
    *y = p->y;
    *method = p->method;
    return true;
}

bool qemu_pointer_unknown_once(QemuConsole *con)
{
    QemuPointer *p = pointer_find(con, true);

    if (pointer_valid(p, qemu_console_get_width(con, 0),
                      qemu_console_get_height(con, 0))) {
        p->unknown_told = false;    /* tell again once it is lost */
        return false;
    }
    if (p->unknown_told) {
        return false;
    }
    p->unknown_told = true;
    return true;
}

void qemu_pointer_forget(QemuConsole *con)
{
    QemuPointer *p = pointer_find(con, false);

    if (p) {
        p->known = false;
        p->live_known = false;
        p->n_hot = 0;
    }
}

/* The hotspot of the cursor image @shape, if it was measured */
static bool pointer_hot_get(QemuPointer *p, uint32_t shape, PointerHot *hot)
{
    int i;

    for (i = 0; i < p->n_hot; i++) {
        if (p->hot[i].shape == shape) {
            *hot = p->hot[i];
            return true;
        }
    }
    return false;
}

static void pointer_hot_set(QemuPointer *p, const PointerHot *hot,
                            const char *how)
{
    int i;

    for (i = 0; i < p->n_hot; i++) {
        if (p->hot[i].shape == hot->shape) {
            break;
        }
    }
    if (i == p->n_hot) {
        if (p->n_hot < POINTER_SHAPES) {
            p->n_hot++;
        } else {
            i = p->next_hot;
            p->next_hot = (p->next_hot + 1) % POINTER_SHAPES;
        }
    }
    p->hot[i] = *hot;
    trace_pointer_hotspot(qemu_console_get_index(p->con), hot->shape,
                          hot->x, hot->y, how);
}

static int clamp_step(int d, int cap)
{
    return MAX(-cap, MIN(cap, d));
}

/*
 * Closed loop: the hotspot of the cursor @cs, if known.  A card that
 * reports the pointer itself (exact) has it at the box's corner.
 */
static bool pointer_cursor_hot(QemuPointer *p, const QemuCursorState *cs,
                               PointerHot *hot)
{
    if (cs->exact) {
        hot->shape = cs->shape;
        hot->x = hot->y = 0;
        return true;
    }
    return pointer_hot_get(p, cs->shape, hot);
}

/*
 * Closed loop: how far @t is from the hotspot at @c along one axis, 0
 * when an exact cursor's box of @size px covers it
 */
static int pointer_off(const QemuCursorState *cs, int t, int c, int size)
{
    return cs->exact && t >= c && t < c + MAX(size, 1) ? 0 : t - c;
}

/* ... and the counts that take an exact cursor there, one per box */
static int pointer_off_counts(const QemuCursorState *cs, int d, int size)
{
    size = cs->exact ? MAX(size, 1) : 1;
    return d >= 0 ? d / size : -((-d + size - 1) / size);
}

/*
 * One step of a move that lemu counts on.  An ADB mouse that gets two
 * steps between the guest's polls passes them on as one, and a guest
 * that speeds up big steps (A/UX) moves that one further: so the next
 * step waits until the guest has this one.
 */
static void pointer_add_step(QemuInputBatch *b, int sx, int sy)
{
    qemu_input_batch_move(b, INPUT_EVENT_KIND_REL, sx, sy);
    qemu_input_batch_taken(b, POINTER_STEP_TAKEN_MS);
}

/*
 * Steps for @nx, @ny counts, @step at most, each followed by a pause of
 * @delay_ms; with @split one axis at a time, in the order a straight
 * line takes, as a step across both is bigger on such a guest.  After
 * each, note where it should put the pointer: from @x0, @y0 at @gx, @gy
 * px a count (@gx 0: do not).  Returns the count of steps.
 */
static int pointer_add_line(QemuInputBatch *b, int nx, int ny, int step,
                            bool split, int delay_ms, double x0, double y0,
                            double gx, double gy, int w, int h)
{
    int sx = 0, sy = 0, n = 0;

    while (sx != nx || sy != ny) {
        int dx = clamp_step(nx - sx, step);
        int dy = clamp_step(ny - sy, step);

        if (split && dx && dy) {
            /* the axis that is further behind the line */
            if (fabs((double)(sx + dx) / nx - (double)sy / ny) <=
                fabs((double)(sy + dy) / ny - (double)sx / nx)) {
                dy = 0;
            } else {
                dx = 0;
            }
        }
        pointer_add_step(b, dx, dy);
        sx += dx;
        sy += dy;
        if (gx > 0) {
            pointer_add_note(b, x0 + sx * gx, y0 + sy * gy, w, h);
        }
        qemu_input_batch_delay(b, delay_ms);
        n++;
    }
    return n;
}

/*
 * Push toward a corner, twice the screen for a guest moving @gain px/count.
 * Across first, then along the side edge: a push into both at once runs
 * along the top edge, over a menu bar, and GEM opens a menu on hover.
 */
static void pointer_add_homing(QemuInputBatch *b, int w, int h,
                               int dir, double gain, int delay_ms)
{
    double g = MAX(gain, POINTER_GAIN_MIN);
    int nx = DIV_ROUND_UP((int)(2 * w / g), POINTER_HOME_PACKET);
    int ny = DIV_ROUND_UP((int)(2 * h / g), POINTER_HOME_PACKET);
    int i;

    for (i = 0; i < nx; i++) {
        qemu_input_batch_move(b, INPUT_EVENT_KIND_REL,
                              dir * POINTER_HOME_PACKET, 0);
        qemu_input_batch_delay(b, delay_ms);
    }
    for (i = 0; i < ny; i++) {
        qemu_input_batch_move(b, INPUT_EVENT_KIND_REL, 0,
                              dir * POINTER_HOME_PACKET);
        qemu_input_batch_delay(b, delay_ms);
    }
    /*
     * An ADB mouse gives the guest 63 counts a poll: the next steps
     * would take from what it still holds, and be lost at the corner
     */
    qemu_input_batch_taken(b, POINTER_HOME_TAKEN_MS);
}

static void pointer_add_abs(QemuInputBatch *b, int x, int y, int w, int h)
{
    qemu_input_batch_move(b, INPUT_EVENT_KIND_ABS,
                          qemu_input_scale_axis(x, 0, MAX(w - 1, 1),
                                                INPUT_EVENT_ABS_MIN,
                                                INPUT_EVENT_ABS_MAX),
                          qemu_input_scale_axis(y, 0, MAX(h - 1, 1),
                                                INPUT_EVENT_ABS_MIN,
                                                INPUT_EVENT_ABS_MAX));
    pointer_add_note(b, x, y, w, h);
}

static bool coroutine_fn pointer_co_absolute(QemuPointer *p,
                                             QemuInputCtx *ctx, int x, int y,
                                             int w, int h,
                                             const QemuPointerOpts *o,
                                             QemuPointerResult *res,
                                             Error **errp)
{
    QemuInputBatch *b = qemu_input_batch_new(p->con);
    bool rest = false;

    /* natural: glide from where it is; from nowhere known, it jumps */
    if (o->natural && pointer_valid(p, w, h) && (p->x != x || p->y != y)) {
        PointerPath pp;
        int t, gx, gy, lx = p->x, ly = p->y;

        pointer_path_plan(&pp, p->x, p->y, x, y, w, h, o, false);
        for (t = POINTER_GLIDE_TICK_MS; t < pp.ms;
             t += POINTER_GLIDE_TICK_MS) {
            pointer_path_at_px(&pp, t, &gx, &gy);
            if (gx != lx || gy != ly) {
                pointer_add_abs(b, gx, gy, w, h);
                res->steps++;
                lx = gx;
                ly = gy;
            }
            qemu_input_batch_delay(b, POINTER_GLIDE_TICK_MS);
        }
    } else if (o->dragging && pointer_valid(p, w, h) &&
               (p->x != x || p->y != y)) {
        /*
         * direct, with a button held: a straight line, a step each tick,
         * then a rest. A guest that follows the pointer while a button is
         * down may take one jump for no move at all: olvwm under MachTen
         * moves no window, Mac OS opens no submenu
         */
        int n = DIV_ROUND_UP(MAX(abs(x - p->x), abs(y - p->y)),
                             POINTER_ABS_DRAG_PX);
        int i;

        for (i = 1; i < n; i++) {
            pointer_add_abs(b, p->x + (x - p->x) * i / n,
                            p->y + (y - p->y) * i / n, w, h);
            res->steps++;
            qemu_input_batch_delay(b, POINTER_GLIDE_TICK_MS);
        }
        rest = true;
    }
    pointer_add_abs(b, x, y, w, h);
    if (rest) {
        qemu_input_batch_delay(b, POINTER_ABS_DRAG_REST_MS);
    }
    if (!qemu_input_co_run(ctx, b, errp)) {
        p->known = false;
        return false;
    }
    pointer_set(p, x, y, w, h, QEMU_POINTER_ABSOLUTE);
    res->method = QEMU_POINTER_ABSOLUTE;
    res->steps++;
    return true;
}

#define POINTER_WIGGLE          12      /* counts for wiggle-and-diff */
#define POINTER_WIGGLE_STEP     4       /* ... sent this many at a time */
#define POINTER_WIGGLE_STEP_MS  10
#define POINTER_WIGGLE_MAX_BOX  128     /* a bigger change is not the pointer */
#define POINTER_CELL            8       /* px per cell, to group changes */
#define POINTER_CELL_GAP        1       /* cells between changes of a group */
#define POINTER_SHIFT_MAX       96      /* px the wiggle may move the pointer */
#define POINTER_MOVED_MIN       4       /* pixels that must move with it */
#define POINTER_MOVED_PART      4       /* a change that a move fits in less
                                           than 1/this of its pixels ... */
#define POINTER_UNFIT_PART      20      /* ... and leaves more than 1/this
                                           unfit, changed in place */
#define POINTER_DRAW_MAX_MS     1000    /* a busy guest may draw this late */
#define POINTER_DRAWN_AROUND_PX 32      /* a look waits for a change this far
                                           past where the pointer may be */
#define POINTER_DRAW_POLL_MS    10
#define POINTER_DRAWN_MAX_MS    120     /* drawing the pointer takes less */
#define POINTER_SHIFT_LO        0.2     /* of the wiggle's px: guests lose */
#define POINTER_SHIFT_MIN       3       /* px: less may be xeyes' eyes */
#define POINTER_SHIFT_HI        2.5     /* ... or speed it up, as X does */
#define POINTER_FIND_TRIES      3
#define POINTER_STILL_MS        60      /* a look waits for the screen to */
#define POINTER_STILL_MAX_MS    1000    /* ... hold still, up to this long */
#define POINTER_ANIM_TIMES      3       /* a part that changed in this many
                                           of the looks is an animation */
#define POINTER_ANIM_KEEP_MS    4000    /* ... and stays one this long */
#define POINTER_FOLLOW_KEEP_MS  30000   /* a cell where something followed
                                           the pointer stays one this long */
#define POINTER_SHAPE_MIN_PX    12      /* a kept image has at least this many
                                           pixels */
#define POINTER_SHAPE_SLACK     4       /* px a kept image may lie past what
                                           moved, which shows less of it on
                                           a desktop of its own colours */
#define POINTER_SHAPE_FIT       0.92    /* the part of its pixels the screen
                                           must show where it is fitted */
#define POINTER_SHAPE_CLEAR     0.12    /* ... the more than at any other
                                           place more than a px away */
#define POINTER_PARTS           8       /* parts of a group looked at */
#define POINTER_SEEK_CELLS      64      /* cells changed, at most, where a
                                           look seeks a kept image */
#define POINTER_STILL_AROUND_PX 64      /* a look waits for no change further
                                           than this past where the pointer
                                           may be: it cannot take it for
                                           the pointer */
#define POINTER_SYMMETRIC       0.6     /* of the image matches its mirror */
#define POINTER_CENTRED         0.12    /* its weight off the middle, at most */
#define POINTER_EDGE_PX         1.5     /* its margins differ from their mirror
                                           images by this much on average */
#define POINTER_EDGE_PART       0.12    /* or this part of its size */
#define POINTER_DIAG_DEG        12      /* an X's stroke runs this near 45
                                           degrees, in a box ... */
#define POINTER_DIAG_BOX        1.5     /* ... no longer one way than this */
#define POINTER_STROKE_ENDS     0.6     /* its ends as wide, this near */
#define POINTER_ROUND           0.7     /* a whole image spread this evenly
                                           (least over most spread), as an
                                           X, is no one stroke */
#define POINTER_TIP_ROWS        3       /* an arrow's tip: in its top rows */
#define POINTER_BAR_BAND        3       /* px from its edge a bar is in */
#define POINTER_BAR_PART        0.9     /* of that side a bar runs along */
#define POINTER_BAR_MIN         10      /* px: the shortest side with one */

/* Two screens, before and after the wiggle */
typedef struct PointerDiff {
    int w, h, sa, sb;
    uint32_t *da, *db;
} PointerDiff;

/*
 * How far, in px, a wiggle may move the pointer on each axis, and
 * about how many px down for one across, signed (0: any).  With
 * @near_r, the pointer must be no further than that from @near_x,
 * @near_y in the first screen: where lemu thinks it is, give or take
 * what the guest may have lost since the last look.
 */
typedef struct PointerRange {
    int x_lo, x_hi, y_lo, y_hi;
    double ratio;
    int near_x, near_y, near_r;
    bool away;                  /* it may move further than its size */
    const uint8_t *busy;        /* cells that changed while the mouse
                                   stood still, or NULL */
    const uint8_t *skip;        /* cells whose changes do not count, as
                                   they follow the pointer, or NULL */
    uint8_t *others;            /* if not NULL: set for the cells of what
                                   else moved with the mouse, apart from
                                   the pointer */
    PointerShape *shapes;       /* POINTER_KEPT images seen whole, to
                                   learn and fit, or NULL */
} PointerRange;

/* What moved with a wiggle */
typedef struct PointerMoved {
    int x0, y0, x1, y1;         /* the box of its changed pixels */
    int dx, dy;                 /* how far it moved */
    int hx, hy;                 /* hot: its hotspot, else the box corner */
    bool middle;                /* the hotspot is in the image's middle */
    bool bar;                   /* ... on the bars of a resize pointer */
    bool side;                  /* ... in the middle of one side */
    /*
     * it moved as the pointer does; else it is one small change, taken
     * for the pointer without @hot, and @dx, @dy are 0
     */
    bool moved;
    /*
     * not found: the pointer may have changed its shape on the way, or
     * what it went onto changed (a window's frame lights up), so a
     * wiggle another way may find it
     */
    bool turn;
} PointerMoved;

static inline uint32_t pointer_old(const PointerDiff *d, int x, int y)
{
    return d->da[y * d->sa + x] & 0xffffff;
}

static inline uint32_t pointer_new(const PointerDiff *d, int x, int y)
{
    return d->db[y * d->sb + x] & 0xffffff;
}

/*
 * The @k-th amount to try on an axis whose range is @lo to @hi, the
 * small ones first: 0, 1, 2 ... on a range that goes one way, 0, 1,
 * -1, 2, -2 ... on one that goes both ways (a move nearly along the
 * other axis may lose a little either way)
 */
static int pointer_try(int k, int lo, int hi)
{
    if (lo > 0) {
        return k;
    }
    if (hi < 0) {
        return -k;
    }
    return k & 1 ? (k + 1) / 2 : -k / 2;
}

/*
 * How well do the changed pixels in @x0,@y0-@x1,@y1 show up in the new
 * screen moved by one amount, up to as far as @r goes on either axis,
 * the way @r goes, as the pointer does when the mouse moves that way?
 * Each one that
 * lands on its colour counts one up, each that does not one down: the
 * pointer's own move fits them all, while a tall bar moved sideways
 * also fits a move down a little, but worse.  A text cursor that
 * blinks fits no move.  *@bdx, *@bdy: the amount that fits best.
 */
static int pointer_moved_score(const PointerDiff *d, int x0, int y0,
                               int x1, int y1, const PointerRange *r,
                               int *bdx, int *bdy)
{
    int max = MAX(MAX(abs(r->x_lo), abs(r->x_hi)),
                  MAX(abs(r->y_lo), abs(r->y_hi)));
    int nx = r->x_lo > 0 || r->x_hi < 0 ? max + 1 : 2 * max + 1;
    int ny = r->y_lo > 0 || r->y_hi < 0 ? max + 1 : 2 * max + 1;
    int best = 0, i, j, x, y;

    *bdx = *bdy = 0;
    for (j = 0; j < ny; j++) {
        for (i = !j; i < nx; i++) {
            int dx = pointer_try(i, r->x_lo, r->x_hi);
            int dy = pointer_try(j, r->y_lo, r->y_hi), n = 0;

            for (y = MAX(y0, -dy); y <= y1 && y + dy < d->h; y++) {
                for (x = MAX(x0, -dx); x <= x1 && x + dx < d->w; x++) {
                    uint32_t old = pointer_old(d, x, y);
                    uint32_t to = pointer_new(d, x + dx, y + dy);

                    /*
                     * It counts where it went only if that changed: on a
                     * two-colour checkerboard (a Mac's grey desktop) a
                     * pixel that changed is the colour of its neighbour
                     * on the plain screen, so an odd shift would fit
                     * every one
                     */
                    if (old != pointer_new(d, x, y)) {
                        n += old != to ? -1 :
                             pointer_old(d, x + dx, y + dy) != to;
                    }
                }
            }
            if (n > best) {
                best = n;
                *bdx = dx;
                *bdy = dy;
            }
        }
    }
    return best;
}

/*
 * How many pixels of @x0,@y0-@x1,@y1 left with a move by @dx, @dy: they
 * changed, show up moved, and were not there before.  Where a pointer
 * moved further than its size, the place it went to also fits the
 * move, as a plain screen fits it: but nothing left from there.
 */
static int pointer_moved_away(const PointerDiff *d, int x0, int y0, int x1,
                              int y1, int dx, int dy)
{
    int n = 0, x, y;

    for (y = MAX(y0, -dy); y <= y1 && y + dy < d->h; y++) {
        for (x = MAX(x0, -dx); x <= x1 && x + dx < d->w; x++) {
            uint32_t old = pointer_old(d, x, y);

            n += old != pointer_new(d, x, y) &&
                 old == pointer_new(d, x + dx, y + dy) &&
                 old != pointer_old(d, x + dx, y + dy);
        }
    }
    return n;
}

/*
 * Did @x0,@y0-@x1,@y1 change in place, as a label that shows a window's
 * size while mwm resizes it, rather than move by @dx, @dy, the move that
 * fits it best with @score?  A pointer image that moved fits that move
 * in every changed pixel: where it was, its pixels show up moved; where
 * it went, they came from there.  A label that changes in place fits
 * some move by chance, but in few of its pixels (a small @score), and
 * leaves many it does not fit either way.
 */
static bool pointer_in_place(const PointerDiff *d, int x0, int y0, int x1,
                             int y1, int score, int dx, int dy)
{
    int changed = 0, unfit = 0, x, y;

    for (y = y0; y <= y1; y++) {
        for (x = x0; x <= x1; x++) {
            uint32_t old = pointer_old(d, x, y), now = pointer_new(d, x, y);
            bool fwd, rev;

            if (old == now) {
                continue;
            }
            changed++;
            fwd = x + dx < 0 || x + dx >= d->w || y + dy < 0 ||
                  y + dy >= d->h || old == pointer_new(d, x + dx, y + dy);
            rev = x - dx < 0 || x - dx >= d->w || y - dy < 0 ||
                  y - dy >= d->h || now == pointer_old(d, x - dx, y - dy);
            unfit += !fwd && !rev;
        }
    }
    return score * POINTER_MOVED_PART < changed &&
           unfit * POINTER_UNFIT_PART > changed;
}

/*
 * Could the pointer, in @x0,@y0-@x1,@y1, have moved by @dx, @dy with
 * the wiggle?  Both axes must move, by about @r->ratio: what moves
 * along one only, as the marks on a drawing program's rulers, or a
 * little, as the eyes of xeyes, is not the pointer.  A pointer stopped
 * by an edge touches it, and does not move that way.
 */
static bool pointer_shift_ok(const PointerDiff *d, const PointerRange *r,
                             int x0, int y0, int x1, int y1, int dx, int dy)
{
    bool edge_x = r->x_lo > 0 ? x1 >= d->w - 2 : x0 <= 1;
    double ex;
    bool edge_y = r->y_lo > 0 ? y1 >= d->h - 2 : y0 <= 1;

    if ((dx < r->x_lo || dx > r->x_hi) && !(edge_x && !dx)) {
        return false;
    }
    if ((dy < r->y_lo || dy > r->y_hi) && !(edge_y && !dy)) {
        return false;
    }
    /* a busy guest may lose more on one axis than on the other */
    ex = dx * r->ratio;
    return !dx || !dy || !r->ratio ||
           (dy * ex > 0 && abs(dy) <= fabs(ex) * 2 + 2 &&
            fabs(ex) <= abs(dy) * 2 + 2);
}

/* Is pixel @x, @y of the @w x @h mask @m, or one next to it, set? */
static bool pointer_mask_near(const uint8_t *m, int w, int h, int x, int y)
{
    int i, j;

    for (j = MAX(0, y - 1); j <= MIN(h - 1, y + 1); j++) {
        for (i = MAX(0, x - 1); i <= MIN(w - 1, x + 1); i++) {
            if (m[j * w + i]) {
                return true;
            }
        }
    }
    return false;
}

/*
 * Do the margins of mask @m (@w wide) in @mx0,@my0-@mx1,@my1 match
 * their mirror images: for each row, the margin on the left that on the
 * right (@rows), else for each column, the margin on top that at the
 * bottom?  An arrow's left edge is straight and its right one slants,
 * so it fails, even where only every other pixel of it shows, which
 * the test of each pixel cannot tell.  On a patterned desktop a row may
 * show only a part of the pointer: take each row with the ones next to
 * it.
 */
static bool pointer_mask_mirrors(const uint8_t *m, int w, int mx0, int my0,
                                 int mx1, int my1, bool rows)
{
    int a0 = rows ? my0 : mx0, a1 = rows ? my1 : mx1;
    int b0 = rows ? mx0 : my0, b1 = rows ? mx1 : my1;
    double off = 0;
    int a, b, n = 0;

    for (a = a0; a <= a1; a++) {
        int lo = -1, hi = -1, c;

        for (c = MAX(a0, a - 1); c <= MIN(a1, a + 1); c++) {
            for (b = b0; b <= b1; b++) {
                if (rows ? m[c * w + b] : m[b * w + c]) {
                    lo = lo < 0 ? b : MIN(lo, b);
                    hi = MAX(hi, b);
                }
            }
        }
        if (lo >= 0) {
            off += abs((lo - b0) - (b1 - hi));
            n++;
        }
    }
    return n && off / n <= MAX(POINTER_EDGE_PX,
                               (b1 - b0 + 1) * POINTER_EDGE_PART);
}

/*
 * Do the margins of mask @m (@w wide) in @mx0,@my0-@mx1,@my1 match
 * those of the mask turned half round: for each row, the margin on the
 * left that on the right of the row as far from the bottom as this one
 * is from the top?  An X that moves along one of its strokes shows only
 * the other, which still matches itself turned; an arrow does not.  As
 * in pointer_mask_mirrors(), take each row with the ones next to it.
 */
static bool pointer_mask_turns(const uint8_t *m, int w, int mx0, int my0,
                               int mx1, int my1)
{
    int rows = my1 - my0 + 1;
    g_autofree int *lo = g_new(int, rows);
    g_autofree int *hi = g_new(int, rows);
    double off = 0;
    int a, b, c, n = 0;

    for (a = 0; a < rows; a++) {
        lo[a] = hi[a] = -1;
        for (c = MAX(0, a - 1); c <= MIN(rows - 1, a + 1); c++) {
            for (b = mx0; b <= mx1; b++) {
                if (m[(my0 + c) * w + b]) {
                    lo[a] = lo[a] < 0 ? b : MIN(lo[a], b);
                    hi[a] = MAX(hi[a], b);
                }
            }
        }
    }
    for (a = 0; a < rows; a++) {
        if (lo[a] >= 0 && lo[rows - 1 - a] >= 0) {
            off += abs((lo[a] - mx0) - (mx1 - hi[rows - 1 - a]));
            n++;
        }
    }
    return n && off / n <= MAX(POINTER_EDGE_PX,
                               (mx1 - mx0 + 1) * POINTER_EDGE_PART);
}

/*
 * How many rows from the top of mask @m (@w wide) in @mx0,@my0-@mx1,
 * @my1 keep about the width of the top row, @run[0], and from the
 * bottom that of the bottom one, @run[1]?  With @rows false, columns
 * from the left and the right.  From its tip an arrow widens at once,
 * while its tail keeps the width of its stem for a while; the two ends
 * of an X, an I-beam or a box are alike.  As in pointer_mask_mirrors(),
 * take each row with the ones next to it.
 */
static void pointer_mask_ends(const uint8_t *m, int w, int mx0, int my0,
                              int mx1, int my1, bool rows, int run[2])
{
    int a0 = rows ? my0 : mx0, a1 = rows ? my1 : mx1;
    int b0 = rows ? mx0 : my0, b1 = rows ? mx1 : my1;
    int len = a1 - a0 + 1, a, b, c, e, i;
    g_autofree int *wide = g_new0(int, len);

    for (a = 0; a < len; a++) {
        int lo = -1, hi = -1;

        for (c = MAX(0, a - 1); c <= MIN(len - 1, a + 1); c++) {
            for (b = b0; b <= b1; b++) {
                if (rows ? m[(a0 + c) * w + b] : m[b * w + a0 + c]) {
                    lo = lo < 0 ? b : MIN(lo, b);
                    hi = MAX(hi, b);
                }
            }
        }
        wide[a] = lo < 0 ? 0 : hi - lo + 1;
    }
    for (e = 0; e < 2; e++) {
        int base = wide[e ? len - 1 : 0];

        for (i = 1; i < len && wide[e ? len - 1 - i : i] <= base + 2; i++) {
            /* the same width: the stem */
        }
        run[e] = i;
    }
}

/* Are the two ends of mask @m alike (see pointer_mask_ends())? */
static bool pointer_mask_ends_alike(const uint8_t *m, int w, int mx0,
                                    int my0, int mx1, int my1, bool rows)
{
    int run[2];

    pointer_mask_ends(m, w, mx0, my0, mx1, my1, rows, run);
    return abs(run[0] - run[1]) <=
           MAX(2, ((rows ? my1 - my0 : mx1 - mx0) + 1) / 8);
}

/*
 * Which end of mask @m does an arrow that points straight along it
 * point to (see pointer_mask_ends()): the top (@rows; else the left),
 * false, or the bottom (else the right), true?
 */
static bool pointer_mask_points(const uint8_t *m, int w, int mx0, int my0,
                                int mx1, int my1, bool rows)
{
    int run[2];

    pointer_mask_ends(m, w, mx0, my0, mx1, my1, rows, run);
    return run[1] < run[0];
}

/*
 * Does a bar run along side @side (0 top, 1 bottom, 2 left, 3 right) of
 * the pointer image in mask @f, @w x @h: is a pixel in the band next to
 * that side in nearly each column (or row) of it?  The bars of a resize
 * pointer run along whole sides; the left edge of an arrow does not.
 * On a patterned desktop a bar shows in every other pixel, the band
 * takes it all the same.
 */
static bool pointer_mask_bar(const uint8_t *f, int w, int h, int side)
{
    bool across = side < 2;
    int len = across ? w : h, n = 0, i, j;

    if (len < POINTER_BAR_MIN) {
        return false;
    }
    for (i = 0; i < len; i++) {
        for (j = 0; j < MIN(POINTER_BAR_BAND, across ? h : w); j++) {
            int x = across ? i : side == 2 ? j : w - 1 - j;
            int y = !across ? i : side == 0 ? j : h - 1 - j;

            if (f[y * w + x]) {
                n++;
                break;
            }
        }
    }
    return n >= len * POINTER_BAR_PART;
}

/*
 * Is the old pointer image, @ow x @oh at @ox,@oy in @d's old screen
 * before it moved by @dx,@dy, a resize pointer of a window frame, an
 * arrow that points at a bar along one or two sides?  Then *@hx, *@hy:
 * its hotspot, where the two bars meet, else in the middle of the one.
 * A bar on a line of its colour, as a frame's border, does not show: a
 * lone bar of an image that the screen's edge cuts off is a corner's,
 * the corner at that edge.
 * Which of its pixels differ from the desktop: where only one of the
 * two images is, the other screen shows the desktop there; where both
 * are, after a short move, @m (@mw wide, from @mx,@my), what moved.
 */
static bool pointer_bars(const PointerDiff *d, int ox, int oy, int ow,
                         int oh, int dx, int dy, const uint8_t *m, int mw,
                         int mx, int my, bool lr, bool tb, int *hx, int *hy)
{
    g_autofree uint8_t *f = NULL;
    g_autofree uint8_t *t = NULL;
    int fx0 = ow, fy0 = oh, fx1 = -1, fy1 = -1, fw, fh, x, y;
    bool top, bottom, left, right;

    if (ow < POINTER_BAR_MIN && oh < POINTER_BAR_MIN) {
        return false;
    }
    f = g_new0(uint8_t, ow * oh);
    for (y = 0; y < oh; y++) {
        for (x = 0; x < ow; x++) {
            int qx = ox + x, qy = oy + y, nx = qx + dx, ny = qy + dy;
            bool set;

            if (x - dx < 0 || x - dx >= ow || y - dy < 0 || y - dy >= oh) {
                set = pointer_old(d, qx, qy) != pointer_new(d, qx, qy);
            } else if ((x + dx < 0 || x + dx >= ow || y + dy < 0 ||
                        y + dy >= oh) &&
                       nx >= 0 && nx < d->w && ny >= 0 && ny < d->h) {
                set = pointer_new(d, nx, ny) != pointer_old(d, nx, ny);
            } else {
                set = m[(qy - my) * mw + qx - mx];
            }
            if (set) {
                f[y * ow + x] = 1;
                fx0 = MIN(fx0, x);
                fy0 = MIN(fy0, y);
                fx1 = MAX(fx1, x);
                fy1 = MAX(fy1, y);
            }
        }
    }
    if (fx1 < 0) {
        return false;
    }
    /* the image's own box */
    fw = fx1 - fx0 + 1;
    fh = fy1 - fy0 + 1;
    t = g_new(uint8_t, fw * fh);
    for (y = 0; y < fh; y++) {
        memcpy(t + y * fw, f + (fy0 + y) * ow + fx0, fw);
    }
    top = pointer_mask_bar(t, fw, fh, 0);
    bottom = pointer_mask_bar(t, fw, fh, 1);
    left = pointer_mask_bar(t, fw, fh, 2);
    right = pointer_mask_bar(t, fw, fh, 3);
    if (top == bottom && left == right) {
        return false;           /* none, or a box: not a resize pointer */
    }
    if (top != bottom && left != right) {
        *hx = left ? fx0 : fx1;
        *hy = top ? fy0 : fy1;
    } else if (top != bottom) {
        bool edge = ox + fx0 == 0 || ox + fx1 == d->w - 1;

        /*
         * one bar: an arrow points at its middle, so the image is its
         * own mirror image across it, unless the screen's edge cuts it
         */
        if (left || right || (!lr && !edge)) {
            return false;
        }
        *hx = ox + fx0 == 0 ? fx0 : ox + fx1 == d->w - 1 ? fx1 :
              (fx0 + fx1 + 1) / 2;
        *hy = top ? fy0 : fy1;
    } else {
        bool edge = oy + fy0 == 0 || oy + fy1 == d->h - 1;

        /* the straight left edge of an arrow whose tail does not show */
        if (top || bottom || (!tb && !edge)) {
            return false;
        }
        *hx = left ? fx0 : fx1;
        *hy = oy + fy0 == 0 ? fy0 : oy + fy1 == d->h - 1 ? fy1 :
              (fy0 + fy1 + 1) / 2;
    }
    *hx += ox;
    *hy += oy;
    return true;
}

/*
 * Is mask @m (@w wide) in @mx0,@my0-@mx1,@my1 about as wide across its
 * axis, at angle @t through @cx,@cy, at its two ends, the thirds of its
 * length at either end?  A stroke is, while an arrow's head is two or
 * three times as wide as its tail.
 */
static bool pointer_mask_ends_across(const uint8_t *m, int w, int mx0,
                                     int my0, int mx1, int my1, double cx,
                                     double cy, double t)
{
    double c = cos(t), s = sin(t), pmin = INFINITY, pmax = -INFINITY;
    double qmin[2] = { INFINITY, INFINITY };
    double qmax[2] = { -INFINITY, -INFINITY };
    double third, wa, wb;
    int x, y, e;

    for (y = my0; y <= my1; y++) {
        for (x = mx0; x <= mx1; x++) {
            if (m[y * w + x]) {
                double p = (x - cx) * c + (y - cy) * s;

                pmin = MIN(pmin, p);
                pmax = MAX(pmax, p);
            }
        }
    }
    third = (pmax - pmin) / 3;
    for (y = my0; y <= my1; y++) {
        for (x = mx0; x <= mx1; x++) {
            double p = (x - cx) * c + (y - cy) * s;
            double q = (y - cy) * c - (x - cx) * s;

            if (!m[y * w + x] || (p > pmin + third && p < pmax - third)) {
                continue;
            }
            e = p >= pmax - third;
            qmin[e] = MIN(qmin[e], q);
            qmax[e] = MAX(qmax[e], q);
        }
    }
    if (qmax[0] < qmin[0] || qmax[1] < qmin[1]) {
        return false;
    }
    wa = qmax[0] - qmin[0] + 1;
    wb = qmax[1] - qmin[1] + 1;
    return MIN(wa, wb) >= MAX(wa, wb) * POINTER_STROKE_ENDS;
}

/*
 * Where in the old pointer image, the pixels of @x0,@y0-@x1,@y1 that
 * moved by @dx,@dy, is its hotspot?  A pointer whose weight is in the
 * middle and that matches its mirror images both ways (an X, an
 * I-beam, a cross, a box), or itself turned half round (an X that moved
 * along one stroke, so only the other shows), has it in the middle
 * (*@middle).  One that matches its mirror image one way only has it
 * in the middle across that way (*@side): at the edge of the screen if
 * the image touches it, as an I-beam whose top the screen cuts off,
 * else at the tip of an arrow that points straight up, down or
 * sideways, as the resize pointer at the top of a window frame whose
 * bar has the frame's colour.  Else take the top-left
 * corner, the tip of an arrow, or the top-right one when the image's
 * top rows lie at its right, the tip of X's own arrow, unless it is a
 * resize pointer (*@bar, see pointer_bars()).  Pixels of the pointer that have the
 * colour of the desktop under them do not show, and a patterned
 * desktop hides them in a pattern, so a mirrored pixel may match one
 * next to it.
 */
static void pointer_hotspot_guess(const PointerDiff *d, int x0, int y0,
                                  int x1, int y1, int dx, int dy, int *hx,
                                  int *hy, bool *middle, bool *bar,
                                  bool *side)
{
    int w = x1 - x0 + 1, h = y1 - y0 + 1;
    g_autofree uint8_t *m = g_new0(uint8_t, w * h);
    int mx0 = x1, my0 = y1, mx1 = x0, my1 = y0, n = 0, sh = 0, sv = 0;
    int st = 0;
    /*
     * moved clear of where it was: each pixel that changed there is
     * the pointer's.  Else only those that show up moved, and not on
     * a pixel of the same colour: on a patterned desktop that leaves
     * out half of the pointer.
     */
    bool apart = abs(dx) > x1 - x0 || abs(dy) > y1 - y0;
    double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
    bool diag;
    bool lr, tb;
    int x, y;

    for (y = apart ? y0 : MAX(y0, -dy);
         y <= y1 && (apart || y + dy < d->h); y++) {
        for (x = apart ? x0 : MAX(x0, -dx);
             x <= x1 && (apart || x + dx < d->w); x++) {
            uint32_t old = pointer_old(d, x, y);

            if (old != pointer_new(d, x, y) &&
                (apart || (old == pointer_new(d, x + dx, y + dy) &&
                           old != pointer_old(d, x + dx, y + dy)))) {
                m[(y - y0) * w + x - x0] = 1;
                sx += x;
                sy += y;
                sxx += (double)(x - x0) * (x - x0);
                syy += (double)(y - y0) * (y - y0);
                sxy += (double)(x - x0) * (y - y0);
                mx0 = MIN(mx0, x);
                my0 = MIN(my0, y);
                mx1 = MAX(mx1, x);
                my1 = MAX(my1, y);
                n++;
            }
        }
    }
    *middle = *bar = *side = false;
    *hx = x0;
    *hy = y0;
    if (!n) {
        return;
    }
    for (y = my0; y <= my1; y++) {
        for (x = mx0; x <= mx1; x++) {
            if (m[(y - y0) * w + x - x0]) {
                sh += pointer_mask_near(m, w, h, mx0 + mx1 - x - x0, y - y0);
                sv += pointer_mask_near(m, w, h, x - x0, my0 + my1 - y - y0);
                st += pointer_mask_near(m, w, h, mx0 + mx1 - x - x0,
                                        my0 + my1 - y - y0);
            }
        }
    }
    /* the same as its mirror image left to right, upside down */
    lr = sh >= n * POINTER_SYMMETRIC &&
         fabs(sx / n - (mx0 + mx1) / 2.0) <=
         (mx1 - mx0 + 1) * POINTER_CENTRED &&
         pointer_mask_mirrors(m, w, mx0 - x0, my0 - y0, mx1 - x0, my1 - y0,
                              true) &&
         pointer_mask_ends_alike(m, w, mx0 - x0, my0 - y0, mx1 - x0,
                                 my1 - y0, false);
    tb = sv >= n * POINTER_SYMMETRIC &&
         fabs(sy / n - (my0 + my1) / 2.0) <=
         (my1 - my0 + 1) * POINTER_CENTRED &&
         pointer_mask_mirrors(m, w, mx0 - x0, my0 - y0, mx1 - x0, my1 - y0,
                              false) &&
         pointer_mask_ends_alike(m, w, mx0 - x0, my0 - y0, mx1 - x0,
                                 my1 - y0, true);
    {
        /*
         * one stroke of an X runs at 45 degrees, corner to corner of a
         * square, and is as wide at its two ends: the band along the
         * steep edge of an arrow that moved sideways, which matches
         * itself turned half round as well, does not, nor X's own
         * arrow, which points up and to the right.  Seen whole, an X
         * is both strokes, its weight spread evenly: X's arrow seen
         * whole, its outline too, passes for one stroke.
         */
        double mx = sx / n - x0, my = sy / n - y0;
        double cxx = sxx / n - mx * mx, cyy = syy / n - my * my;
        double cxy = sxy / n - mx * my;
        double t = 0.5 * atan2(2 * cxy, cxx - cyy);
        double bw = mx1 - mx0 + 1, bh = my1 - my0 + 1;
        double ca = (cxx + cyy) / 2;
        double cb = sqrt((cxx - cyy) * (cxx - cyy) / 4 + cxy * cxy);

        diag = apart ?
               ca > 0 && ca - cb >= (ca + cb) * POINTER_ROUND :
               fabs(fabs(t) * 180 / M_PI - 45) <= POINTER_DIAG_DEG &&
               bw <= bh * POINTER_DIAG_BOX && bh <= bw * POINTER_DIAG_BOX &&
               pointer_mask_ends_across(m, w, mx0 - x0, my0 - y0, mx1 - x0,
                                        my1 - y0, mx, my, t);
    }
    /*
     * half round: one stroke of an X matches itself turned better than
     * its mirror image, which may pass by chance; an arrow that points
     * up, or a cut I-beam, matches its mirror image better
     */
    *middle = (lr && tb) ||
              (st > (lr ? sh : tb ? sv : 0) && diag &&
               fabs(sx / n - (mx0 + mx1) / 2.0) <=
               (mx1 - mx0 + 1) * POINTER_CENTRED &&
               fabs(sy / n - (my0 + my1) / 2.0) <=
               (my1 - my0 + 1) * POINTER_CENTRED &&
               st >= n * POINTER_SYMMETRIC &&
               pointer_mask_turns(m, w, mx0 - x0, my0 - y0, mx1 - x0,
                                  my1 - y0));
    *hx = *middle ? (mx0 + mx1 + 1) / 2 : mx0;
    *hy = *middle ? (my0 + my1 + 1) / 2 : my0;
    if (*middle) {
        return;
    }
    /* cut off by the edge of the screen: what is left touches it */
    if (lr && (my0 == 0 || my1 == d->h - 1)) {
        *hx = (mx0 + mx1 + 1) / 2;
        *hy = my0 == 0 ? 0 : d->h - 1;
        *side = true;
        return;
    }
    if (tb && (mx0 == 0 || mx1 == d->w - 1)) {
        *hx = mx0 == 0 ? 0 : d->w - 1;
        *hy = (my0 + my1 + 1) / 2;
        *side = true;
        return;
    }
    {
        /* the old image alone: the box less the move, unless apart */
        int ox = apart ? x0 : x0 + MAX(0, -dx);
        int oy = apart ? y0 : y0 + MAX(0, -dy);
        int ow = apart ? w : w - abs(dx), oh = apart ? h : h - abs(dy);

        *bar = ow > 0 && oh > 0 &&
               pointer_bars(d, ox, oy, ow, oh, dx, dy, m, w, x0, y0, lr, tb,
                            hx, hy);
    }
    if (*bar) {
        return;
    }
    if (lr == tb) {
        /*
         * an arrow: its tip is the top-left corner, or the top-right
         * one of X's own arrow, which points up and to the right, as in
         * X's menus.  Then its top rows lie at the right.
         */
        int tx0 = mx1, tx1 = mx0;

        for (y = my0; y <= MIN(my1, my0 + POINTER_TIP_ROWS - 1); y++) {
            for (x = mx0; x <= mx1; x++) {
                if (m[(y - y0) * w + x - x0]) {
                    tx0 = MIN(tx0, x);
                    tx1 = MAX(tx1, x);
                }
            }
        }
        if (tx0 - mx0 > mx1 - tx1) {
            *hx = tx1;
        }
        return;
    }
    *side = true;
    if (lr) {
        *hx = (mx0 + mx1 + 1) / 2;
        *hy = pointer_mask_points(m, w, mx0 - x0, my0 - y0, mx1 - x0,
                                  my1 - y0, true) ? my1 : my0;
    } else {
        *hx = pointer_mask_points(m, w, mx0 - x0, my0 - y0, mx1 - x0,
                                  my1 - y0, false) ? mx1 : mx0;
        *hy = (my0 + my1 + 1) / 2;
    }
}

/*
 * How many of the pixels of @s show on the screen with its box at
 * @ox,@oy in the old screen of @d and, if @moved, moved by @dx,@dy in
 * the new one; *@all: how many could
 */
static int pointer_shape_score(const PointerShape *s, const PointerDiff *d,
                               int ox, int oy, bool moved, int dx, int dy,
                               int *all)
{
    int x, y, n = 0;

    *all = 0;
    for (y = 0; y < s->h; y++) {
        for (x = 0; x < s->w; x++) {
            uint32_t c = s->px[y * s->w + x];
            int ax = ox + x, ay = oy + y;

            if (!c) {
                continue;
            }
            c &= 0xffffff;
            if (ax >= 0 && ay >= 0 && ax < d->w && ay < d->h) {
                (*all)++;
                n += pointer_old(d, ax, ay) == c;
            }
            ax += dx;
            ay += dy;
            if (moved && ax >= 0 && ay >= 0 && ax < d->w && ay < d->h) {
                (*all)++;
                n += pointer_new(d, ax, ay) == c;
            }
        }
    }
    return n;
}

/*
 * Which of the kept images @shapes is the pointer that was in
 * @rx0,@ry0-@rx1,@ry1 of the old screen of @d and, if @moved, moved by
 * @dx,@dy in the new one: it shows there, and clearly better than at
 * any other place near.  With @sure, only those seen twice alike.  The
 * index, with its box's place in *@ox, *@oy, else -1.
 */
static int pointer_shape_find(PointerShape *shapes, const PointerDiff *d,
                              int rx0, int ry0, int rx1, int ry1, bool moved,
                              int dx, int dy, bool sure, int *ox, int *oy)
{
    int i, best = -1;

    for (i = 0; i < POINTER_KEPT; i++) {
        const PointerShape *s = &shapes[i];
        /*
         * wherever its box overlaps what moved, a few px past it: what
         * moved may be any part of it, the rest hidden by a desktop of
         * its own colours or by what follows the pointer
         */
        int ox0 = rx0 - POINTER_SHAPE_SLACK - s->w + 1;
        int oy0 = ry0 - POINTER_SHAPE_SLACK - s->h + 1;
        int nx = rx1 - rx0 + 2 * POINTER_SHAPE_SLACK + s->w;
        int ny = ry1 - ry0 + 2 * POINTER_SHAPE_SLACK + s->h;
        g_autofree double *fit = NULL;
        double top = 0, next = 0;
        int x, y, tx = 0, ty = 0;

        if (!s->n || (sure && !s->agree)) {
            continue;
        }
        fit = g_new0(double, nx * ny);
        for (y = 0; y < ny; y++) {
            for (x = 0; x < nx; x++) {
                int all, n = pointer_shape_score(s, d, ox0 + x, oy0 + y,
                                                 moved, dx, dy, &all);

                fit[y * nx + x] = all >= s->n ? (double)n / all : 0;
                if (fit[y * nx + x] > top) {
                    top = fit[y * nx + x];
                    tx = x;
                    ty = y;
                }
            }
        }
        for (y = 0; y < ny; y++) {
            for (x = 0; x < nx; x++) {
                if (abs(x - tx) > 1 || abs(y - ty) > 1) {
                    next = MAX(next, fit[y * nx + x]);
                }
            }
        }
        trace_pointer_shape_fit(i, s->w, s->h, (int)lround(top * 100),
                                (int)lround(next * 100));
        if (top >= POINTER_SHAPE_FIT && top - next >= POINTER_SHAPE_CLEAR &&
            (best < 0 || shapes[i].n > shapes[best].n)) {
            best = i;
            *ox = ox0 + tx;
            *oy = oy0 + ty;
        }
    }
    return best;
}

/*
 * A look that saw no pointer move, as when the pointer takes another
 * shape on its way into a window or onto a frame: which of the kept
 * images @shapes, seen twice alike, shows in the new screen of @d where
 * that changed, within @r px of @nx,@ny?  It must fit there, and clearly
 * better than at any other such place; a part of it must have changed
 * there, so a picture of a pointer on the screen does not count (on a
 * desktop of its outline's colour, its outline does not change).  The
 * index, with its hotspot in *@hx, *@hy, else -1.
 */
static int pointer_shape_seek(PointerShape *shapes, const PointerDiff *d,
                              const uint8_t *busy, int nx, int ny, int r,
                              int *hx, int *hy)
{
    PointerDiff nd = {
        .w = d->w, .h = d->h, .sa = d->sb, .sb = d->sa,
        .da = d->db, .db = d->da,
    };
    int rx0 = MAX(0, nx - r), ry0 = MAX(0, ny - r);
    int rx1 = MIN(d->w - 1, nx + r), ry1 = MIN(d->h - 1, ny + r);
    int gw = DIV_ROUND_UP(d->w, POINTER_CELL), x, y, i, best = -1;
    int gh = DIV_ROUND_UP(d->h, POINTER_CELL);
    g_autofree uint8_t *ch = g_new0(uint8_t, gw * gh);
    int cells = 0, cx0 = INT_MAX, cy0 = INT_MAX, cx1 = -1, cy1 = -1;

    if (rx1 < rx0 || ry1 < ry0) {
        return -1;
    }
    for (y = ry0; y <= ry1; y++) {
        for (x = rx0; x <= rx1; x++) {
            int c = (y / POINTER_CELL) * gw + x / POINTER_CELL;

            if (!ch[c] && !(busy && busy[c]) &&
                pointer_old(d, x, y) != pointer_new(d, x, y)) {
                ch[c] = 1;
                cells++;
                cx0 = MIN(cx0, x);
                cy0 = MIN(cy0, y);
                cx1 = MAX(cx1, x);
                cy1 = MAX(cy1, y);
            }
        }
    }
    /* a few pointers' worth; more is a window drawn, and slow to search */
    if (!cells || cells > POINTER_SEEK_CELLS) {
        return -1;
    }
    for (i = 0; i < POINTER_KEPT; i++) {
        const PointerShape *s = &shapes[i];
        double top = 0, next = 0;
        int tx = 0, ty = 0, ox, oy, pass;

        if (!s->n || !s->agree) {
            continue;
        }
        /* the best place, then the best of the others */
        for (pass = 0; pass < 2; pass++) {
            /* its hotspot within @r, its box on what changed */
            for (oy = MAX(ry0 - s->hy, cy0 - s->h + 1);
                 oy <= MIN(ry1 - s->hy, cy1); oy++) {
                for (ox = MAX(rx0 - s->hx, cx0 - s->w + 1);
                     ox <= MIN(rx1 - s->hx, cx1); ox++) {
                    int gx0 = MAX(0, ox) / POINTER_CELL;
                    int gy0 = MAX(0, oy) / POINTER_CELL;
                    int gx1 = MIN(d->w - 1, ox + s->w - 1) / POINTER_CELL;
                    int gy1 = MIN(d->h - 1, oy + s->h - 1) / POINTER_CELL;
                    int all, n, moved = 0, gx, gy, sx, sy;
                    bool on = false;
                    double fit;

                    if (pass && abs(ox - tx) <= 1 && abs(oy - ty) <= 1) {
                        continue;
                    }
                    for (gy = gy0; gy <= gy1 && !on; gy++) {
                        for (gx = gx0; gx <= gx1 && !on; gx++) {
                            on = ch[gy * gw + gx];
                        }
                    }
                    if (!on) {
                        continue;
                    }
                    n = pointer_shape_score(s, &nd, ox, oy, false, 0, 0, &all);
                    if (all < s->n) {
                        continue;
                    }
                    fit = (double)n / all;
                    if (fit <= (pass ? next : top)) {
                        continue;
                    }
                    for (sy = 0; sy < s->h; sy++) {
                        for (sx = 0; sx < s->w; sx++) {
                            moved += s->px[sy * s->w + sx] &&
                                     pointer_old(d, ox + sx, oy + sy) !=
                                     pointer_new(d, ox + sx, oy + sy);
                        }
                    }
                    if (4 * moved < s->n) {
                        continue;
                    }
                    if (pass) {
                        next = fit;
                    } else {
                        top = fit;
                        tx = ox;
                        ty = oy;
                    }
                }
            }
        }
        trace_pointer_shape_seek(i, s->w, s->h, (int)lround(top * 100),
                                 (int)lround(next * 100));
        if (top >= POINTER_SHAPE_FIT && top - next >= POINTER_SHAPE_CLEAR &&
            (best < 0 || s->n > shapes[best].n)) {
            best = i;
            *hx = tx + s->hx;
            *hy = ty + s->hy;
        }
    }
    return best;
}

/*
 * A look saw the whole pointer, @x0,@y0-@x1,@y1 of the old screen of
 * @d, clear of where it went (by @dx,@dy if @moved, else unknown).
 * Keep its image in @shapes: where it is one kept already, add what
 * this desktop shows of it, for a desktop of the pointer's own colours
 * hides some of its pixels.  Its hotspot, as pointer_hotspot_guess()
 * finds it in all of the image kept, in *@hx, *@hy, once two views of
 * it agree on that.
 */
static void pointer_shape_learn(PointerShape *shapes, const PointerDiff *d,
                                int x0, int y0, int x1, int y1, bool moved,
                                int dx, int dy, int *hx, int *hy,
                                bool *middle, bool *bar, bool *side)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int mx0 = x1, my0 = y1, mx1 = x0, my1 = y0, n = 0, x, y, i, ox, oy;
    int ux0, uy0, uw, uh;
    /* a margin, so that the image does not touch the edge of a screen */
    enum { M = 2, SW = POINTER_SHAPE_MAX + 2 * M };
    uint32_t bg = 0x010203, img[SW * SW], nobg[SW];
    PointerDiff sd;
    PointerShape *s, old;

    x0 = MAX(x0, 0);
    y0 = MAX(y0, 0);
    x1 = MIN(x1, d->w - 1);
    y1 = MIN(y1, d->h - 1);
    for (y = y0; y <= y1; y++) {
        for (x = x0; x <= x1; x++) {
            if (pointer_old(d, x, y) != pointer_new(d, x, y)) {
                mx0 = MIN(mx0, x);
                my0 = MIN(my0, y);
                mx1 = MAX(mx1, x);
                my1 = MAX(my1, y);
                n++;
            }
        }
    }
    if (n < POINTER_SHAPE_MIN_PX || mx1 - mx0 >= POINTER_SHAPE_MAX ||
        my1 - my0 >= POINTER_SHAPE_MAX) {
        return;
    }
    i = pointer_shape_find(shapes, d, mx0, my0, mx1, my1, moved, dx, dy, false,
                           &ox, &oy);
    if (i >= 0) {
        old = shapes[i];
        ux0 = MIN(ox, mx0);
        uy0 = MIN(oy, my0);
        uw = MAX(ox + old.w, mx1 + 1) - ux0;
        uh = MAX(oy + old.h, my1 + 1) - uy0;
        if (old.agree) {
            /*
             * one seen twice alike is all there: what else changed next
             * to it now, as an eye of xeyes, is not part of it
             */
            ux0 = ox;
            uy0 = oy;
            uw = old.w;
            uh = old.h;
        }
        if (uw > POINTER_SHAPE_MAX || uh > POINTER_SHAPE_MAX) {
            i = -1;
        }
    }
    if (i < 0) {
        /* a new image: in place of the oldest */
        for (i = 0, x = 1; x < POINTER_KEPT; x++) {
            if (shapes[x].ms < shapes[i].ms) {
                i = x;
            }
        }
        old.n = 0;
        ux0 = ox = mx0;
        uy0 = oy = my0;
        uw = mx1 - mx0 + 1;
        uh = my1 - my0 + 1;
    }
    s = &shapes[i];
    memset(s, 0, sizeof(*s));
    s->w = uw;
    s->h = uh;
    s->ms = now;
    for (y = 0; old.n && y < old.h; y++) {
        for (x = 0; x < old.w; x++) {
            s->px[(oy - uy0 + y) * uw + ox - ux0 + x] = old.px[y * old.w + x];
        }
    }
    for (y = MAX(my0, uy0); y <= MIN(my1, uy0 + uh - 1); y++) {
        for (x = MAX(mx0, ux0); x <= MIN(mx1, ux0 + uw - 1); x++) {
            if (pointer_old(d, x, y) != pointer_new(d, x, y)) {
                s->px[(y - uy0) * uw + x - ux0] =
                    pointer_old(d, x, y) | POINTER_SHAPE_PX;
            }
        }
    }
    for (x = 0; x < uw * uh; x++) {
        s->n += !!s->px[x];
    }
    /*
     * its hotspot: the image kept, on a colour of none of its pixels,
     * then gone, as if it moved far
     */
    for (x = 0; x < uw * uh; x++) {
        if (s->px[x] && (s->px[x] & 0xffffff) == bg) {
            bg++;
            x = -1;
        }
    }
    for (x = 0; x < SW * SW; x++) {
        img[x] = bg;
    }
    for (x = 0; x < SW; x++) {
        nobg[x] = bg;
    }
    for (y = 0; y < uh; y++) {
        for (x = 0; x < uw; x++) {
            if (s->px[y * uw + x]) {
                img[(y + M) * SW + x + M] = s->px[y * uw + x] & 0xffffff;
            }
        }
    }
    sd = (PointerDiff) { .w = uw + 2 * M, .h = uh + 2 * M, .sa = SW,
                         .sb = 0, .da = img, .db = nobg };
    pointer_hotspot_guess(&sd, M, M, uw + M - 1, uh + M - 1, uw + M, 0,
                          &s->hx, &s->hy, &s->middle, &s->bar, &s->side);
    s->hx -= M;
    s->hy -= M;
    s->agree = old.n && abs(s->hx - (ox - ux0 + old.hx)) <= 2 &&
               abs(s->hy - (oy - uy0 + old.hy)) <= 2 ? old.agree + 1 : 0;
    if (old.agree && !s->agree) {
        /* a view that moves the hotspot of one seen twice alike: not it */
        *s = old;
        s->ms = now;
        ux0 = ox;
        uy0 = oy;
    }
    if (s->agree) {
        *hx = ux0 + s->hx;
        *hy = uy0 + s->hy;
        *middle = s->middle;
        *bar = s->bar;
        *side = s->side;
    }
    trace_pointer_shape_learn(i, s->w, s->h, s->n, s->hx, s->hy, s->agree,
                              old.n > 0);
}

/*
 * Where in the old pointer image, the pixels of @x0,@y0-@x1,@y1 that
 * moved by @dx,@dy, is its hotspot?  A look that sees only a part of
 * it fits an image kept in @shapes (if not NULL), seen whole before, to
 * the screen; else pointer_hotspot_guess() guesses from what it sees,
 * and keeps the image when it is whole.
 */
static void pointer_hotspot(const PointerDiff *d, int x0, int y0, int x1,
                            int y1, int dx, int dy, PointerShape *shapes,
                            int *hx, int *hy, bool *middle, bool *bar,
                            bool *side)
{
    bool apart = abs(dx) > x1 - x0 || abs(dy) > y1 - y0;
    int i, ox, oy;

    if (shapes && !apart) {
        i = pointer_shape_find(shapes, d, x0 + MAX(0, -dx), y0 + MAX(0, -dy),
                               x1 - MAX(0, dx), y1 - MAX(0, dy), true, dx, dy,
                               true, &ox, &oy);
        if (i >= 0) {
            shapes[i].ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
            *hx = ox + shapes[i].hx;
            *hy = oy + shapes[i].hy;
            *middle = shapes[i].middle;
            *bar = shapes[i].bar;
            *side = shapes[i].side;
            return;
        }
    }
    pointer_hotspot_guess(d, x0, y0, x1, y1, dx, dy, hx, hy, middle, bar,
                          side);
    if (shapes && apart) {
        pointer_shape_learn(shapes, d, x0, y0, x1, y1, true, dx, dy, hx, hy,
                            middle, bar, side);
    }
}

/*
 * Mark in @busy (one byte a POINTER_CELL cell) where @a and @b, two
 * screens of the same size, differ
 */
static void pointer_mark_busy(uint8_t *busy, pixman_image_t *a,
                              pixman_image_t *b)
{
    int w = pixman_image_get_width(a), h = pixman_image_get_height(a);
    int gw = DIV_ROUND_UP(w, POINTER_CELL), x, y;
    int sa = pixman_image_get_stride(a) / 4;
    int sb = pixman_image_get_stride(b) / 4;
    const uint32_t *da = pixman_image_get_data(a);
    const uint32_t *db = pixman_image_get_data(b);

    if (w != pixman_image_get_width(b) || h != pixman_image_get_height(b)) {
        return;
    }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            if ((da[y * sa + x] ^ db[y * sb + x]) & 0xffffff) {
                busy[(y / POINTER_CELL) * gw + x / POINTER_CELL] = 1;
            }
        }
    }
}

/*
 * Do cells @cx0,@cy0-@cx1,@cy1 of a grid @gw x @gh all lie next to
 * cells that @m marks?  What follows the pointer moves a little past
 * where it was seen.
 */
static bool pointer_cells_by(const uint8_t *m, int gw, int gh, int cx0,
                             int cy0, int cx1, int cy1)
{
    int x, y, i, j;

    for (y = cy0; y <= cy1; y++) {
        for (x = cx0; x <= cx1; x++) {
            bool by = false;

            for (j = MAX(0, y - 1); !by && j <= MIN(gh - 1, y + 1); j++) {
                for (i = MAX(0, x - 1); !by && i <= MIN(gw - 1, x + 1);
                     i++) {
                    by = m[j * gw + i];
                }
            }
            if (!by) {
                return false;
            }
        }
    }
    return true;
}

/*
 * The changed pixels of group @g (in @cell, @gw cells a row) in
 * @x0,@y0-@x1,@y1 of @d, split where they lie more than a pixel apart:
 * the pointer and what follows it next to it, as an eye of xeyes, make
 * one group.  Up to @max boxes of at least POINTER_MOVED_MIN pixels in
 * @box; how many.
 */
typedef struct PointerPart {
    int x0, y0, x1, y1;
} PointerPart;

static int pointer_group_parts(const PointerDiff *d, const int *cell, int gw,
                               int g, int x0, int y0, int x1, int y1,
                               PointerPart *box, int max)
{
    int w = x1 - x0 + 1, h = y1 - y0 + 1, n = 0, i;
    g_autofree int *lab = g_new0(int, w * h);   /* 0: no, -1: to do */
    g_autofree int *queue = g_new(int, w * h);
    int x, y;

    for (y = y0; y <= y1; y++) {
        for (x = x0; x <= x1; x++) {
            if (cell[(y / POINTER_CELL) * gw + x / POINTER_CELL] == g &&
                pointer_old(d, x, y) != pointer_new(d, x, y)) {
                lab[(y - y0) * w + x - x0] = -1;
            }
        }
    }
    for (i = 0; i < w * h && n < max; i++) {
        int head = 0, tail = 0, px = 0;
        PointerPart b = { x1, y1, x0, y0 };

        if (lab[i] != -1) {
            continue;
        }
        lab[i] = 1;
        queue[tail++] = i;
        while (head < tail) {
            int c = queue[head++], cx = c % w, cy = c / w, nx, ny;

            px++;
            b.x0 = MIN(b.x0, x0 + cx);
            b.y0 = MIN(b.y0, y0 + cy);
            b.x1 = MAX(b.x1, x0 + cx);
            b.y1 = MAX(b.y1, y0 + cy);
            for (ny = MAX(0, cy - 2); ny <= MIN(h - 1, cy + 2); ny++) {
                for (nx = MAX(0, cx - 2); nx <= MIN(w - 1, cx + 2); nx++) {
                    if (lab[ny * w + nx] == -1) {
                        lab[ny * w + nx] = 1;
                        queue[tail++] = ny * w + nx;
                    }
                }
            }
        }
        if (px >= POINTER_MOVED_MIN) {
            box[n++] = b;
        }
    }
    return n;
}

/*
 * Find the pointer in what changed between @a and @b while the mouse
 * moved by an amount in @r.  Changes near each other make a group, and
 * the pointer's group is the one whose pixels moved with the mouse, so
 * a blinking text cursor elsewhere is not taken for part of it.  True
 * with @m, its hotspot as pointer_hotspot() guesses it with @hot, else
 * the top-left corner of where it was; else @why says what was seen,
 * and @m->turn whether the pointer may have changed its shape.
 */
static bool pointer_find_moved(pixman_image_t *a, pixman_image_t *b,
                               bool hot, const PointerRange *r,
                               PointerMoved *m, char *why, size_t why_size)
{
    PointerDiff d = {
        .w = pixman_image_get_width(a),
        .h = pixman_image_get_height(a),
        .sa = pixman_image_get_stride(a) / 4,
        .sb = pixman_image_get_stride(b) / 4,
        .da = pixman_image_get_data(a),
        .db = pixman_image_get_data(b),
    };
    int gw = DIV_ROUND_UP(d.w, POINTER_CELL);
    int gh = DIV_ROUND_UP(d.h, POINTER_CELL);
    g_autofree int *cell = NULL;        /* 0: same, -1: changed, n: group */
    g_autofree int *queue = NULL;
    int groups = 0, big = 0, moved_wrong = 0, far_off = 0, busy = 0, best = -1;
    int in_place = 0;
    int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0, bdx = 0, bdy = 0, x, y, i;
    int bdist = INT_MAX, bg = 0, cands = 0, part, np;
    PointerPart parts[POINTER_PARTS];
    /* what moved as a whole: the pointer, and what follows it */
    struct { int id, x0, y0, x1, y1; } mg;
    g_autoptr(GArray) moved = g_array_new(false, false, sizeof(mg));

    if (d.w != pixman_image_get_width(b) || d.h != pixman_image_get_height(b)) {
        g_strlcpy(why, "the screen size changed while the mouse moved",
                  why_size);
        return false;
    }
    cell = g_new0(int, gw * gh);
    queue = g_new(int, gw * gh);
    for (y = 0; y < d.h; y++) {
        for (x = 0; x < d.w; x++) {
            int c = (y / POINTER_CELL) * gw + x / POINTER_CELL;

            if (pointer_old(&d, x, y) != pointer_new(&d, x, y) &&
                !(r->skip && r->skip[c])) {
                cell[c] = -1;
            }
        }
    }
    for (i = 0; i < gw * gh; i++) {
        int head = 0, tail = 0, cx0, cy0, cx1, cy1, score, dx = 0, dy = 0;
        int x0 = d.w, y0 = d.h, x1 = -1, y1 = -1;

        if (cell[i] != -1) {
            continue;
        }
        cell[i] = ++groups;
        queue[tail++] = i;
        cx0 = cx1 = i % gw;
        cy0 = cy1 = i / gw;
        while (head < tail) {
            int c = queue[head++], nx, ny;

            for (ny = MAX(0, c / gw - POINTER_CELL_GAP);
                 ny <= MIN(gh - 1, c / gw + POINTER_CELL_GAP); ny++) {
                for (nx = MAX(0, c % gw - POINTER_CELL_GAP);
                     nx <= MIN(gw - 1, c % gw + POINTER_CELL_GAP); nx++) {
                    if (cell[ny * gw + nx] == -1) {
                        cell[ny * gw + nx] = groups;
                        queue[tail++] = ny * gw + nx;
                        cx0 = MIN(cx0, nx);
                        cx1 = MAX(cx1, nx);
                        cy0 = MIN(cy0, ny);
                        cy1 = MAX(cy1, ny);
                    }
                }
            }
        }
        if (r->busy) {
            int c;

            for (c = 0; c < tail && !r->busy[queue[c]]; c++) {
                /* look for a cell that moves by itself */
            }
            if (c < tail) {
                /* an animation, as a clock's hand or ico */
                busy++;
                continue;
            }
        }
        /* the box of the group's changed pixels */
        for (y = cy0 * POINTER_CELL;
             y < MIN(d.h, (cy1 + 1) * POINTER_CELL); y++) {
            for (x = cx0 * POINTER_CELL;
                 x < MIN(d.w, (cx1 + 1) * POINTER_CELL); x++) {
                if (cell[(y / POINTER_CELL) * gw + x / POINTER_CELL] ==
                    groups && pointer_old(&d, x, y) != pointer_new(&d, x, y)) {
                    x0 = MIN(x0, x);
                    y0 = MIN(y0, y);
                    x1 = MAX(x1, x);
                    y1 = MAX(y1, y);
                }
            }
        }
        if (x1 - x0 >= POINTER_WIGGLE_MAX_BOX ||
            y1 - y0 >= POINTER_WIGGLE_MAX_BOX) {
            trace_pointer_group(x0, y0, x1, y1, 0, 0, 0, "big");
            big++;
            continue;
        }
        if (r->others) {
            mg.id = groups;
            mg.x0 = x0;
            mg.y0 = y0;
            mg.x1 = x1;
            mg.y1 = y1;
            g_array_append_val(moved, mg);
        }
        if (r->skip && pointer_cells_by(r->skip, gw, gh, x0 / POINTER_CELL,
                                        y0 / POINTER_CELL, x1 / POINTER_CELL,
                                        y1 / POINTER_CELL)) {
            trace_pointer_group(x0, y0, x1, y1, 0, 0, 0, "follows");
            far_off++;          /* what follows the pointer, a little on */
            continue;
        }
        if (r->skip && r->away) {
            /*
             * on the way, the pointer next to what follows it: only its
             * own part, away from there
             */
            int tx0 = d.w, ty0 = d.h, tx1 = -1, ty1 = -1;

            for (y = y0; y <= y1; y++) {
                for (x = x0; x <= x1; x++) {
                    if (cell[(y / POINTER_CELL) * gw + x / POINTER_CELL] ==
                        groups &&
                        pointer_old(&d, x, y) != pointer_new(&d, x, y) &&
                        !pointer_cells_by(r->skip, gw, gh, x / POINTER_CELL,
                                          y / POINTER_CELL, x / POINTER_CELL,
                                          y / POINTER_CELL)) {
                        tx0 = MIN(tx0, x);
                        ty0 = MIN(ty0, y);
                        tx1 = MAX(tx1, x);
                        ty1 = MAX(ty1, y);
                    }
                }
            }
            x0 = tx0;
            y0 = ty0;
            x1 = tx1;
            y1 = ty1;
        }
        for (part = 0, np = 0; part <= np; part++) {
            if (part) {
                x0 = parts[part - 1].x0;
                y0 = parts[part - 1].y0;
                x1 = parts[part - 1].x1;
                y1 = parts[part - 1].y1;
            }
            score = pointer_moved_score(&d, x0, y0, x1, y1, r, &dx, &dy);
            if (score >= POINTER_MOVED_MIN &&
                !pointer_shift_ok(&d, r, x0, y0, x1, y1, dx, dy)) {
                trace_pointer_group(x0, y0, x1, y1, score, dx, dy, "wrong");
                if (!part) {
                    moved_wrong++;
                    /*
                     * on the way, what moved another way may lie next to
                     * the pointer, as an eye of xeyes: each part apart
                     */
                    np = r->away ? pointer_group_parts(&d, cell, gw, groups, x0,
                                                       y0, x1, y1, parts,
                                                       POINTER_PARTS) : 0;
                    np = np >= 2 ? np : 0;
                }
                continue;
            }
            if (r->away && score >= POINTER_MOVED_MIN &&
                pointer_moved_away(&d, x0, y0, x1, y1, dx, dy) <
                POINTER_MOVED_MIN) {
                trace_pointer_group(x0, y0, x1, y1, score, dx, dy, "not away");
                continue;           /* where it went, not where it was */
            }
            if (score >= POINTER_MOVED_MIN &&
                pointer_in_place(&d, x0, y0, x1, y1, score, dx, dy)) {
                trace_pointer_group(x0, y0, x1, y1, score, dx, dy,
                                    "in place");
                in_place += !part;
                score = 0;
                dx = dy = 0;
            }
            if (r->near_r > 0 &&
                (r->near_x < x0 - r->near_r || r->near_x > x1 + r->near_r ||
                 r->near_y < y0 - r->near_r || r->near_y > y1 + r->near_r)) {
                /* something else that moved the same way, as a menu's mark */
                trace_pointer_group(x0, y0, x1, y1, score, dx, dy, "far");
                far_off++;
                continue;
            }
            if (score >= POINTER_MOVED_MIN) {
                trace_pointer_group(x0, y0, x1, y1, score, dx, dy, "took");
                cands++;
            }
            /*
             * A look on the way takes what moved nearest to where the
             * pointer should be: other things follow the pointer too, such
             * as the eyes of xeyes, and may have more pixels
             */
            if (r->away && score >= POINTER_MOVED_MIN) {
                int dist = MAX(0, MAX(x0 - r->near_x, r->near_x - x1)) +
                           MAX(0, MAX(y0 - r->near_y, r->near_y - y1));

                if (best >= POINTER_MOVED_MIN &&
                    (dist > bdist || (dist == bdist && score <= best))) {
                    continue;
                }
                bdist = dist;
            } else if (score <= best) {
                continue;
            }
            best = score;
            bg = groups;
            bx0 = x0;
            by0 = y0;
            bx1 = x1;
            by1 = y1;
            bdx = dx;
            bdy = dy;
        }
    }

    /*
     * One small change that did not move as such may be a pointer too,
     * when only its corner is wanted (calibration on a bare desktop)
     */
    if (best >= POINTER_MOVED_MIN || (!hot && best >= 0 && groups == 1)) {
        guint k;

        /*
         * When only it moved as the pointer would, what else changed
         * apart from it follows it, as the eyes of xeyes
         */
        for (k = 0; r->others && cands == 1 && k < moved->len; k++) {
            bool own = false;
            int j;

            mg = g_array_index(moved, typeof(mg), k);
            /*
             * where the pointer was, or where it went: after a long
             * move its new image is a group of its own
             */
            for (j = 0; j < 2 && !own; j++) {
                own = mg.id == bg ||
                      (mg.x1 >= bx0 + j * bdx - POINTER_CELL &&
                       mg.x0 <= bx1 + j * bdx + POINTER_CELL &&
                       mg.y1 >= by0 + j * bdy - POINTER_CELL &&
                       mg.y0 <= by1 + j * bdy + POINTER_CELL);
            }
            if (own) {
                continue;
            }
            for (i = 0; i < gw * gh; i++) {
                if (cell[i] == mg.id) {
                    r->others[i] = 1;
                }
            }
        }
        *m = (PointerMoved) {
            .x0 = bx0, .y0 = by0, .x1 = bx1, .y1 = by1,
            .moved = best >= POINTER_MOVED_MIN,
        };
        if (m->moved) {
            m->dx = bdx;
            m->dy = bdy;
        }
        /* the group spans where it was and where it went */
        m->hx = bx0 - MIN(0, m->dx);
        m->hy = by0 - MIN(0, m->dy);
        if (hot) {
            pointer_hotspot(&d, bx0, by0, bx1, by1, bdx, bdy, r->shapes,
                            &m->hx, &m->hy, &m->middle, &m->bar, &m->side);
        }
        return true;
    }
    m->turn = groups && (big || moved_wrong || (!far_off && busy < groups));
    if (!groups) {
        g_strlcpy(why, "nothing on the screen moved with the mouse",
                  why_size);
    } else if (big) {
        g_strlcpy(why, "too much of the screen changed with the mouse to"
                  " find the pointer, as when a window's outline follows it"
                  " (a move or resize) or the screen was not still",
                  why_size);
    } else if (moved_wrong) {
        g_strlcpy(why, "what moved with the mouse moved another way than"
                  " the pointer would, or the pointer changed its shape"
                  " there", why_size);
    } else if (far_off) {
        g_strlcpy(why, "what moved with the mouse was further from where"
                  " the pointer should be than the guest could have lost",
                  why_size);
    } else if (busy == groups) {
        g_strlcpy(why, "all that changed also moves by itself, as an"
                  " animation", why_size);
    } else if (in_place) {
        g_strlcpy(why, "what changed with the mouse changed in place, as a"
                  " label that shows a size or a position, and did not"
                  " move as the pointer would", why_size);
    } else {
        snprintf(why, why_size, "%d place%s on the screen changed while"
                 " the mouse moved, and none moved with it; the pointer may"
                 " have changed its shape there", groups,
                 groups == 1 ? "" : "s");
    }
    return false;
}

/* Are @a and @b the same in @x0,@y0-@x1,@y1 (in both)? */
static bool pointer_same_box(pixman_image_t *a, pixman_image_t *b, int x0,
                             int y0, int x1, int y1)
{
    int sa = pixman_image_get_stride(a) / 4;
    int sb = pixman_image_get_stride(b) / 4;
    uint32_t *da = pixman_image_get_data(a), *db = pixman_image_get_data(b);
    int x, y;

    for (y = y0; y <= y1; y++) {
        for (x = x0; x <= x1; x++) {
            if ((da[y * sa + x] ^ db[y * sb + x]) & 0xffffff) {
                return false;
            }
        }
    }
    return true;
}

static bool pointer_same_screen(pixman_image_t *a, pixman_image_t *b)
{
    int w = pixman_image_get_width(a), h = pixman_image_get_height(a);
    int sa = pixman_image_get_stride(a) / 4;
    int sb = pixman_image_get_stride(b) / 4;
    uint32_t *da = pixman_image_get_data(a), *db = pixman_image_get_data(b);
    int x, y;

    if (w != pixman_image_get_width(b) || h != pixman_image_get_height(b)) {
        return false;
    }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            if ((da[y * sa + x] ^ db[y * sb + x]) & 0xffffff) {
                return false;
            }
        }
    }
    return true;
}

/* A part of the screen, in px: x0, y0 in it, x1, y1 not */
typedef struct PointerBox {
    int x0, y0, x1, y1;
} PointerBox;

/* @a and @b are the same in @box, or all over without one */
static bool pointer_same_in(pixman_image_t *a, pixman_image_t *b,
                            const PointerBox *box)
{
    int w = pixman_image_get_width(a), h = pixman_image_get_height(a);
    int sa = pixman_image_get_stride(a) / 4;
    int sb = pixman_image_get_stride(b) / 4;
    uint32_t *da = pixman_image_get_data(a), *db = pixman_image_get_data(b);
    int x, y, x0, y0, x1, y1;

    if (!box) {
        return pointer_same_screen(a, b);
    }
    if (w != pixman_image_get_width(b) || h != pixman_image_get_height(b)) {
        return false;
    }
    x0 = MAX(0, box->x0);
    y0 = MAX(0, box->y0);
    x1 = MIN(w, box->x1);
    y1 = MIN(h, box->y1);
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            if ((da[y * sa + x] ^ db[y * sb + x]) & 0xffffff) {
                return false;
            }
        }
    }
    return true;
}

/*
 * After a move of the mouse, take the screen as soon as it
 * differs from @ref (the screen before) and holds still for a moment,
 * so the pointer is drawn whole where the move took it.  The guest
 * draws the pointer first; a program
 * that redraws where the pointer goes, as a button that lights up, does
 * so a little later, and its redraw could hide the pointer's move.  A
 * guest that is busy, as X can be over a window, may draw the pointer a
 * good while later.  After @max_ms without a change, the screen as it
 * is.  With @box, only changes in it count: where the pointer may be,
 * as other things, as ico, change all the time.
 */
static pixman_image_t *coroutine_fn
pointer_co_drawn(QemuInputCtx *ctx, QemuConsole *con, pixman_image_t *ref,
                 const PointerBox *box, int max_ms, Error **errp)
{
    int64_t end = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + max_ms;

    for (;;) {
        pixman_image_t *img;
        bool changed;

        qemu_co_sleep_ns_wakeable(&ctx->sleep, QEMU_CLOCK_REALTIME,
                                  POINTER_DRAW_POLL_MS * SCALE_MS);
        if (ctx->cancelled) {
            error_setg(errp, "cancelled");
            return NULL;
        }
        img = qemu_console_co_capture(con, NULL, 1.0, errp);
        if (!img) {
            return NULL;
        }
        changed = !pointer_same_in(img, ref, box);
        if (!changed && qemu_clock_get_ms(QEMU_CLOCK_REALTIME) < end) {
            pixman_image_unref(img);
            continue;
        }
        if (!changed) {
            return img;
        }
        /* the rest of the pointer's way: until two looks agree */
        end = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + POINTER_DRAWN_MAX_MS;
        for (;;) {
            pixman_image_t *next;

            qemu_co_sleep_ns_wakeable(&ctx->sleep, QEMU_CLOCK_REALTIME,
                                      POINTER_DRAW_POLL_MS * SCALE_MS);
            if (ctx->cancelled) {
                pixman_image_unref(img);
                error_setg(errp, "cancelled");
                return NULL;
            }
            next = qemu_console_co_capture(con, NULL, 1.0, errp);
            if (!next || pointer_same_in(img, next, box) ||
                qemu_clock_get_ms(QEMU_CLOCK_REALTIME) >= end) {
                pixman_image_unref(img);
                return next;
            }
            pixman_image_unref(img);
            img = next;
        }
    }
}

/*
 * Move by @dx, @dy in steps of @step counts at most, @delay_ms apart,
 * and return the screen once the guest drew it
 */
static pixman_image_t *coroutine_fn
pointer_co_nudge(QemuInputCtx *ctx, QemuConsole *con, int dx, int dy,
                 int step, int delay_ms, pixman_image_t *ref, int max_ms,
                 Error **errp)
{
    QemuInputBatch *b = qemu_input_batch_new(con);

    /* in small steps, as a hand moves: some guests drop a big one */
    while (dx || dy) {
        int sx = clamp_step(dx, step);
        int sy = clamp_step(dy, step);

        pointer_add_step(b, sx, sy);
        dx -= sx;
        dy -= sy;
        if ((dx || dy) && delay_ms) {
            qemu_input_batch_delay(b, delay_ms);
        }
    }
    if (!qemu_input_co_run(ctx, b, errp)) {
        return NULL;
    }
    return pointer_co_drawn(ctx, con, ref, NULL, max_ms, errp);
}

/*
 * The screen, once it holds still for POINTER_STILL_MS, so that a
 * window still being drawn is not taken for the pointer; after
 * @max_ms, as it is.  With @busy, parts that change again and again as
 * it looks, as ico or a clock, are animations: the screen counts as
 * still when only they change, and *@busy marks those that still
 * change at the end, one byte a POINTER_CELL cell (NULL if none).  The
 * pointer, which a busy guest may still be moving, slowly, is not one
 * of them: changes within @near_r px of @near_x, @near_y, where it may
 * be, never are, and changes further than POINTER_STILL_AROUND_PX past
 * that do not count at all: a look does not take them for the pointer.
 * @known, if given, marks the cells that earlier looks saw move by
 * itself: they count as animations from the start.
 */
static pixman_image_t *coroutine_fn pointer_co_still(QemuInputCtx *ctx,
                                                     QemuConsole *con,
                                                     int max_ms,
                                                     uint8_t **busy,
                                                     const uint8_t *known,
                                                     size_t known_cells,
                                                     int near_x, int near_y,
                                                     int near_r,
                                                     Error **errp)
{
    int64_t end = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + max_ms;
    pixman_image_t *a = qemu_console_co_capture(con, NULL, 1.0, errp);
    g_autofree uint8_t *count = NULL;
    g_autofree uint8_t *last = NULL;
    size_t cells = 0;

    if (busy) {
        *busy = NULL;
    }
    while (a) {
        pixman_image_t *b;
        bool only = false;
        size_t i;

        qemu_co_sleep_ns_wakeable(&ctx->sleep, QEMU_CLOCK_REALTIME,
                                  POINTER_STILL_MS * SCALE_MS);
        if (ctx->cancelled) {
            pixman_image_unref(a);
            error_setg(errp, "cancelled");
            return NULL;
        }
        b = qemu_console_co_capture(con, NULL, 1.0, errp);
        if (!b || pointer_same_screen(a, b)) {
            pixman_image_unref(a);
            return b;
        }
        if (busy) {
            int gw = DIV_ROUND_UP(pixman_image_get_width(b), POINTER_CELL);
            size_t n = (size_t)gw * DIV_ROUND_UP(pixman_image_get_height(b),
                                                 POINTER_CELL);

            if (n != cells) {
                g_free(count);
                g_free(last);
                count = g_new0(uint8_t, n);
                last = g_new0(uint8_t, n);
                cells = n;
                for (i = 0; known && known_cells == n && i < n; i++) {
                    count[i] = known[i] ? POINTER_ANIM_TIMES : 0;
                }
            }
            memset(last, 0, cells);
            pointer_mark_busy(last, a, b);
            only = true;
            for (i = 0; i < cells; i++) {
                int cx = (int)(i % gw) * POINTER_CELL + POINTER_CELL / 2;
                int cy = (int)(i / gw) * POINTER_CELL + POINTER_CELL / 2;

                int ax = abs(cx - near_x), ay = abs(cy - near_y);

                if (ax <= near_r + POINTER_CELL &&
                    ay <= near_r + POINTER_CELL) {
                    count[i] = 0;       /* the pointer may be here */
                }
                if (last[i]) {
                    count[i] = MIN(255, count[i] + 1);
                    only = only &&
                           (count[i] >= POINTER_ANIM_TIMES ||
                            ax > near_r + POINTER_STILL_AROUND_PX ||
                            ay > near_r + POINTER_STILL_AROUND_PX);
                }
            }
        }
        pixman_image_unref(a);
        if (only || qemu_clock_get_ms(QEMU_CLOCK_REALTIME) >= end) {
            if (busy) {
                for (i = 0; i < cells; i++) {
                    last[i] = last[i] && count[i] >= POINTER_ANIM_TIMES;
                    if (last[i]) {
                        *busy = last;
                    }
                }
                if (*busy) {
                    last = NULL;
                }
            }
            return b;
        }
        a = b;
    }
    return NULL;
}

/*
 * A wiggle did not bring the pointer back to where it was (@m forward,
 * @mb back, in @r): the guest lost a part of it, or still draws it, a
 * part at a time, as X on a slow machine that reads the mouse now and
 * then.  A moment later, if the screen around there changed, *@back is
 * the screen then and *@late is true.  False only on error.
 */
static bool coroutine_fn pointer_co_late(QemuInputCtx *ctx, QemuConsole *con,
                                         pixman_image_t **back,
                                         const PointerMoved *m,
                                         const PointerMoved *mb,
                                         const PointerRange *r, bool *late,
                                         Error **errp)
{
    int w = pixman_image_get_width(*back), h = pixman_image_get_height(*back);
    int px = MAX(abs(r->x_lo), abs(r->x_hi));
    int py = MAX(abs(r->y_lo), abs(r->y_hi));
    pixman_image_t *later;

    *late = false;
    qemu_co_sleep_ns_wakeable(&ctx->sleep, QEMU_CLOCK_REALTIME,
                              POINTER_DRAWN_MAX_MS * SCALE_MS);
    if (ctx->cancelled) {
        error_setg(errp, "cancelled");
        return false;
    }
    later = qemu_console_co_capture(con, NULL, 1.0, errp);
    if (!later) {
        return false;
    }
    if (pixman_image_get_width(later) != w ||
        pixman_image_get_height(later) != h ||
        pointer_same_box(*back, later, MAX(0, MIN(m->x0, mb->x0) - px),
                         MAX(0, MIN(m->y0, mb->y0) - py),
                         MIN(w - 1, MAX(m->x1, mb->x1) + px),
                         MIN(h - 1, MAX(m->y1, mb->y1) + py))) {
        pixman_image_unref(later);
        return true;
    }
    pixman_image_unref(*back);
    *back = later;
    *late = true;
    return true;
}

/* How far a wiggle of @counts moves the pointer at @gain px a count */
static void pointer_wiggle_range(int counts, double gain, int *lo, int *hi)
{
    if (gain <= 0) {
        *lo = 1;
        *hi = POINTER_SHIFT_MAX;
        return;
    }
    /* a guest that loses most of it still moves the pointer a little */
    *lo = MAX(POINTER_SHIFT_MIN, (int)(counts * gain * POINTER_SHIFT_LO));
    *hi = MIN(POINTER_SHIFT_MAX,
              (int)ceil(counts * gain * POINTER_SHIFT_HI) + 1);
}

/*
 * Find the pointer without the card's cursor: from the display's cursor
 * if it reports one, else wiggle the mouse down-right and back and look
 * at what moved there and back.  @gx, @gy: px a count, if known (else
 * 0).  With @hot, where its hotspot is as pointer_hotspot() guesses it;
 * else the top-left corner of the pointer image.  Either is where the
 * pointer is after the wiggle: a guest may lose a part of it.
 * *@sure_out: the image's shape told the hotspot; else it is a guess.
 *
 * A guest that speeds up steps of POINTER_WIGGLE_STEP counts (Mac OS
 * does, by how fast they come) does not take them back alike, so the
 * wiggle would move the pointer a few px: there it goes in the steps
 * calibration found the guest takes as they are, as far as
 * POINTER_WIGGLE_PX.  With a button held, as down a menu, it wiggles
 * sideways only, so the pointer stays on the row.
 *
 * Where the pointer changes its shape on the way, as from an I-beam
 * over text to a resize pointer on a window's frame in X, or what it
 * goes onto changes (a frame that lights up), the wiggle shows no image
 * that moved: then it wiggles half as far, the other way, up and left,
 * then across the other diagonal, then down and right again, as one of
 * them stays on what the pointer is over, even on a small button.
 */
#define POINTER_WIGGLE_PX       8       /* px a wiggle in small steps goes */
#define POINTER_WIGGLE_COUNTS   48      /* ... in this many counts at most */

static const int pointer_turns[][2] = { { 1, 1 }, { -1, -1 }, { 1, -1 },
                                        { -1, 1 }, { 1, 1 } };

static bool coroutine_fn pointer_co_find(QemuConsole *con, QemuInputCtx *ctx,
                                         bool hot, double gx, double gy,
                                         int near_x, int near_y, int near_r,
                                         const uint8_t *skip,
                                         int *x, int *y, bool *sure_out,
                                         const char **how, Error **errp)
{
    int w = qemu_console_get_width(con, 0);
    int h = qemu_console_get_height(con, 0);
    QemuPointer *p = pointer_find(con, false);
    PointerShape *shapes = p ? p->shapes : NULL;
    PointerRange fwd, rev;
    char why[160];
    bool on, flat = qemu_input_button_held(con);
    int wig_counts = POINTER_WIGGLE, wig_step = POINTER_WIGGLE_STEP;
    int wig_ms = POINTER_WIGGLE_STEP_MS, dir = 1;
    int grow = 0, turn = 0, turns = flat ? 3 : ARRAY_SIZE(pointer_turns);
    bool found, waited, late;

    if (sure_out) {
        *sure_out = false;
    }
    if (qemu_frames_get_hw_cursor(qemu_console_frames(con), x, y, &on) &&
        on) {
        *how = "display cursor";
        return true;
    }
    if (p && p->cal_done && p->cal_w == w && p->cal_h == h &&
        p->cal_step && p->cal_step < POINTER_WIGGLE_STEP && gx > 0 &&
        gy > 0) {
        wig_step = p->cal_step;
        if (qemu_input_rel_paced(con)) {
            wig_ms = 0;         /* each step waits for the guest to take it */
        }
        wig_counts = MAX(POINTER_WIGGLE,
                         MIN(POINTER_WIGGLE_COUNTS,
                             (int)ceil(POINTER_WIGGLE_PX /
                                       (flat ? gx : MIN(gx, gy)))));
        wig_counts = QEMU_ALIGN_UP(wig_counts, wig_step);
    }
    /* sideways, where there is room */
    if (flat && near_r && near_x >= w - POINTER_WIGGLE_MAX_BOX) {
        dir = -1;
    }
    g_strlcpy(why, "nothing on the screen moved with the mouse", sizeof(why));
    /*
     * Look again if something else changed just then, or the guest lags
     * or loses most of the wiggle: longer each time; another way if the
     * pointer may have changed its shape
     */
    while (grow < POINTER_FIND_TRIES && turn < turns) {
        int wig = (turn ? MAX(1, wig_counts / 2) : wig_counts) * (grow + 1);
        int lo, hi;
        int sx = dir * pointer_turns[turn][0];
        int sy = flat ? 0 : pointer_turns[turn][1];
        g_autoptr(pixman_image_t) before = NULL;
        g_autoptr(pixman_image_t) after = NULL;
        g_autoptr(pixman_image_t) back = NULL;
        int max_ms = POINTER_DRAW_MAX_MS * (grow + 1);
        PointerMoved m = { 0 }, mb = { 0 };
        char why_back[160];

        fwd = (PointerRange) { 0 };
        pointer_wiggle_range(wig, gx, &lo, &hi);
        fwd.x_lo = sx > 0 ? lo : -hi;
        fwd.x_hi = sx > 0 ? hi : -lo;
        if (flat) {
            fwd.y_lo = -POINTER_CAL_SLACK;
            fwd.y_hi = POINTER_CAL_SLACK;
            fwd.ratio = 0;
        } else {
            pointer_wiggle_range(wig, gy, &lo, &hi);
            fwd.y_lo = sy > 0 ? lo : -hi;
            fwd.y_hi = sy > 0 ? hi : -lo;
            fwd.ratio = (gx > 0 && gy > 0 ? gy / gx : 1) * sx * sy;
        }
        fwd.near_x = near_x;
        fwd.near_y = near_y;
        fwd.near_r = near_r;
        fwd.away = false;
        fwd.skip = skip;
        fwd.shapes = shapes;
        rev = (PointerRange) { -fwd.x_hi, -fwd.x_lo, -fwd.y_hi, -fwd.y_lo,
                               fwd.ratio };
        rev.skip = skip;

        before = pointer_co_still(ctx, con, POINTER_STILL_MAX_MS, NULL, NULL,
                                  0, 0, 0, 0, errp);
        if (!before) {
            return false;
        }
        after = pointer_co_nudge(ctx, con, sx * wig, sy * wig,
                                 wig_step, wig_ms, before, max_ms, errp);
        if (!after) {
            return false;
        }
        back = pointer_co_nudge(ctx, con, -sx * wig, -sy * wig,
                                wig_step, wig_ms, after, max_ms, errp);
        if (!back) {
            return false;
        }
        found = pointer_find_moved(before, after, hot, &fwd, &m, why,
                                   sizeof(why));
        if (found && !m.moved && (sx < 0 || sy < 0)) {
            /* one change that did not move: which corner is where it was? */
            g_strlcpy(why, "what changed with the mouse did not move as the"
                      " pointer would; the pointer may have changed its"
                      " shape there", sizeof(why));
            found = false;
            m.turn = true;
        }
        if (!found) {
            trace_pointer_look_why(near_x, near_y, fwd.x_lo, fwd.x_hi,
                                   fwd.y_lo, fwd.y_hi, why);
            /*
             * after a turn, any way may fail (an edge stops the pointer
             * there): the next
             */
            if (m.turn || turn) {
                turn++;
            } else {
                grow++;
            }
            continue;
        }
        waited = false;
back_again:
        /* the same image must go back: else it was not the pointer */
        if (!pointer_find_moved(after, back, false, &rev, &mb, why_back,
                                sizeof(why_back))) {
            trace_pointer_look_why(near_x, near_y, rev.x_lo, rev.x_hi,
                                   rev.y_lo, rev.y_hi, why_back);
            g_strlcpy(why, pointer_same_screen(after, back) ?
                      "the pointer did not come back from the wiggle in"
                      " time; the guest is busy" :
                      "what moved with the mouse did not move back with it",
                      sizeof(why));
            grow++;
            continue;
        }
        /* where the pointer was in @after must be in what moved back */
        if (m.hx + m.dx < mb.x0 - 3 || m.hx + m.dx > mb.x1 + 3 ||
            m.hy + m.dy < mb.y0 - 3 || m.hy + m.dy > mb.y1 + 3) {
            g_strlcpy(why, "what moved with the mouse did not move back"
                      " with it", sizeof(why));
            grow++;
            continue;
        }
        if (pointer_same_box(before, back, MIN(m.x0, mb.x0),
                             MIN(m.y0, mb.y0), MAX(m.x1, mb.x1),
                             MAX(m.y1, mb.y1))) {
            /* it came back to where it was */
            *x = m.hx;
            *y = m.hy;
        } else {
            if (!waited) {
                waited = true;
                if (!pointer_co_late(ctx, con, &back, &m, &mb, &fwd, &late,
                                     errp)) {
                    return false;
                }
                if (late) {
                    goto back_again;    /* it moved on: go by the screen now */
                }
            }
            if (!mb.moved) {
                /*
                 * it did not come back, and what changed did not move as
                 * the pointer does: where it is now is not known (the
                 * shape changed), so it must not count as where it went
                 */
                g_strlcpy(why, "what moved with the mouse did not move back"
                          " with it", sizeof(why));
                trace_pointer_look_why(near_x, near_y, rev.x_lo, rev.x_hi,
                                       rev.y_lo, rev.y_hi, why);
                grow++;
                continue;
            }
            /* the guest lost a part of a wiggle */
            *x = MAX(0, MIN(w - 1, m.hx + m.dx + mb.dx));
            *y = MAX(0, MIN(h - 1, m.hy + m.dy + mb.dy));
        }
        if (sure_out) {
            *sure_out = m.middle || m.bar || m.side;
        }
        *how = m.middle ?
            "screen diff, the middle of the pointer image (it is"
            " symmetric, as an X or an I-beam)" :
            m.bar ?
            "screen diff, where the bars of a resize pointer meet, or"
            " the middle of its one bar" :
            m.side ?
            "screen diff, the tip of an arrow that points straight up,"
            " down or sideways, or the middle of what the screen's edge"
            " leaves of a pointer" :
            "screen diff, pointer image corner (the tip of an arrow;"
            " approximate for other shapes)";
        return true;
    }
    error_setg(errp, "%s; the guest may draw no pointer here, or be too"
               " busy to move it; if a screenshot shows the pointer, give"
               " pointer-locate its x and y", why);
    return false;
}

static bool pointer_cal_valid(QemuPointer *p, int w, int h)
{
    return p->cal_done && p->cal_w == w && p->cal_h == h;
}

/* The step to send in the open loop, when the caller left it to lemu */
static int pointer_auto_step(QemuPointer *p)
{
    return p->step_cap ? MIN(p->cal_step, p->step_cap) : p->cal_step;
}

/* px per count on one axis: as measured, else 1 */
static double pointer_gain(QemuPointer *p, int w, int h, bool vertical)
{
    double g = vertical ? p->gain_y : p->gain_x;

    return pointer_cal_valid(p, w, h) && g > 0 ? g : 1.0;
}

/* Do steps of @step counts go one axis at a time (see QemuPointer.split)? */
static bool pointer_split(QemuPointer *p, int w, int h, int step)
{
    return step == 1 && p->split && pointer_cal_valid(p, w, h);
}

/*
 * The pause after each step of @step counts: steps along one axis on a
 * guest that speeds up others need none on a mouse that waits for the
 * guest to take each step (ADB), as Mac OS does not speed them up
 */
static int pointer_line_delay(QemuPointer *p, int w, int h, int step,
                              const QemuPointerOpts *o)
{
    return pointer_split(p, w, h, step) && !o->step_delay_set &&
           qemu_input_rel_paced(p->con) ? 0 : o->step_delay_ms;
}

/* Step @n counts down and right, @step at a time; where did it land? */
static bool coroutine_fn pointer_co_cal_move(QemuPointer *p,
                                             QemuInputCtx *ctx, int n,
                                             int step,
                                             const QemuPointerOpts *o,
                                             int *x, int *y, Error **errp)
{
    QemuInputBatch *b = qemu_input_batch_new(p->con);
    const char *how;
    int i;

    for (i = 0; i < n / step; i++) {
        pointer_add_step(b, step, step);
        qemu_input_batch_delay(b, o->step_delay_ms);
    }
    qemu_input_batch_delay(b, POINTER_SETTLE_MS);
    return qemu_input_co_run(ctx, b, errp) &&
           pointer_co_find(p->con, ctx, false, 0, 0, 0, 0, 0, NULL, x, y, NULL,
                           &how, errp);
}

/*
 * As pointer_co_cal_move, in steps of one count, with @split along one
 * axis at a time; the look moves at about @gx, @gy px a count
 */
static bool coroutine_fn pointer_co_cal_line(QemuPointer *p,
                                             QemuInputCtx *ctx, int n,
                                             bool split, double gx,
                                             double gy,
                                             const QemuPointerOpts *o,
                                             int *x, int *y, Error **errp)
{
    QemuInputBatch *b = qemu_input_batch_new(p->con);
    const char *how;

    pointer_add_line(b, n, n, 1, split,
                     !o->step_delay_set && qemu_input_rel_paced(p->con) ?
                     0 : o->step_delay_ms, 0, 0, 0, 0, 1, 1);
    qemu_input_batch_delay(b, POINTER_SETTLE_MS);
    return qemu_input_co_run(ctx, b, errp) &&
           pointer_co_find(p->con, ctx, false, gx, gy, 0, 0, 0, NULL, x, y,
                           NULL, &how, errp);
}

/*
 * Did @px over @n counts go about as far per count as @d1 px over
 * POINTER_CAL_DIST?  If not, the pointer found was not the pointer, or
 * the guest clamped it at an edge.
 */
static bool pointer_cal_agrees(int px, int n, int d1)
{
    double g = (double)px / n, g1 = (double)d1 / POINTER_CAL_DIST;

    return fabs(g - g1) <= g1 * (3.0 / d1 + 0.05);
}

/*
 * @px over @n counts, as a simple fraction such as 1/2 or 3 if one is
 * as close as the landings can tell (a pixel each).  @err is how far
 * off it may be, as a part of it: none for a simple fraction.
 */
static double pointer_cal_gain(int px, int n, double *err)
{
    double g = (double)px / n;
    int q;

    *err = 2.0 / MAX(px, 1);
    for (q = 1; q <= 4; q++) {
        double f = (double)lround(g * q) / q;

        if (f > 0 && fabs(f - g) <= *err * g) {
            *err = 0;
            g = f;
            break;
        }
    }
    return MAX(POINTER_GAIN_MIN, MIN(POINTER_GAIN_MAX, g));
}

/* Steps of @step counts went @k times as far as steps of one: keep them */
static void pointer_fast_add(QemuPointer *p, int step, double k)
{
    int i;

    if (p->fast_n == POINTER_FAST_SIZES) {
        return;
    }
    for (i = p->fast_n++; i > 0 && p->fast_step[i - 1] < step; i--) {
        p->fast_step[i] = p->fast_step[i - 1];
        p->fast_k[i] = p->fast_k[i - 1];
    }
    p->fast_step[i] = step;
    p->fast_k[i] = k;
}

/*
 * What calibration measured, kept while it measures again: a
 * calibration that fails (the pointer has a shape a look cannot follow,
 * as an I-beam over a text field) does not replace a good one
 */
typedef struct PointerCalSaved {
    bool done, split;
    int w, h, step, fast_n, fast_step[POINTER_FAST_SIZES];
    double gain_x, gain_y, err_x, err_y, fast_k[POINTER_FAST_SIZES];
    double way_ratio[3], way_spread[3], lose;
    bool gain_sure;
    int gain_looks;
} PointerCalSaved;

static void pointer_cal_save(QemuPointer *p, PointerCalSaved *c)
{
    c->done = p->cal_done && p->cal_step && !p->cal_failed &&
              p->gain_x > 0 && p->gain_y > 0;
    c->w = p->cal_w;
    c->h = p->cal_h;
    c->step = p->cal_step;
    c->split = p->split;
    c->fast_n = p->fast_n;
    memcpy(c->fast_step, p->fast_step, sizeof(c->fast_step));
    memcpy(c->fast_k, p->fast_k, sizeof(c->fast_k));
    c->gain_x = p->gain_x;
    c->gain_y = p->gain_y;
    c->err_x = p->err_x;
    c->err_y = p->err_y;
    memcpy(c->way_ratio, p->way_ratio, sizeof(c->way_ratio));
    memcpy(c->way_spread, p->way_spread, sizeof(c->way_spread));
    c->lose = p->lose;
    c->gain_sure = p->gain_sure;
    c->gain_looks = p->gain_looks;
}

/* Calibration failed: go back to @c if it is good for @w x @h */
static bool pointer_cal_restore(QemuPointer *p, const PointerCalSaved *c,
                                int w, int h)
{
    if (!c->done || c->w != w || c->h != h) {
        return false;
    }
    p->cal_step = c->step;
    p->split = c->split;
    p->fast_n = c->fast_n;
    memcpy(p->fast_step, c->fast_step, sizeof(c->fast_step));
    memcpy(p->fast_k, c->fast_k, sizeof(c->fast_k));
    p->gain_x = c->gain_x;
    p->gain_y = c->gain_y;
    p->err_x = c->err_x;
    p->err_y = c->err_y;
    memcpy(p->way_ratio, c->way_ratio, sizeof(c->way_ratio));
    memcpy(p->way_spread, c->way_spread, sizeof(c->way_spread));
    p->lose = c->lose;
    p->gain_sure = c->gain_sure;
    p->gain_looks = c->gain_looks;
    return true;
}

/*
 * Measure how the guest moves the pointer: the biggest step that
 * travels as far as steps of one count (so the guest does not speed it
 * up), and how many pixels a count moves.  Steps grow from 4 counts to
 * POINTER_CAL_STEP_MAX, enough for a hand's speed and small enough for
 * a busy guest to lose little, while they travel as far as steps of
 * one count, give
 * or take POINTER_CAL_BAND: further, the guest speeds them up; less, it
 * loses them, as a busy guest may lose a big step more than a small
 * one.  Travels off by more than a few pixels do not count for the
 * gain.  Sizes the guest speeds up are kept, with how much further a
 * count went in them, for long moves (see pointer_co_fast).  On a guest
 * that speeds up steps of 2, the gain is measured in steps along one
 * axis (see QemuPointer.split).  From the corner it steps down
 * and right, finding the pointer after each part.  Travels are
 * differences of landings found the same way, so the hotspot's place in
 * the pointer image cancels out.  If the pointer cannot be found, what
 * an earlier calibration measured stays (*@kept), else the default
 * step stays and a count is taken as a pixel; @why says what went
 * wrong.  False only if cancelled.
 */
static bool coroutine_fn pointer_co_calibrate(QemuPointer *p,
                                              QemuInputCtx *ctx,
                                              int w, int h,
                                              const QemuPointerOpts *o,
                                              char *why, size_t why_size,
                                              bool *kept, Error **errp)
{
    PointerCalSaved saved;
    static const int steps[] = { 4, POINTER_CAL_STEP_MAX, 2 };
    QemuInputBatch *b = qemu_input_batch_new(p->con);
    Error *local_err = NULL;
    int ax, ay, bx, by, x, y, d1x, d1y, i, n, step = 1;
    int skip_x = 0, skip_y = 0, skip_n = 0; /* travels that were off */
    const char *how;
    int since_a = POINTER_CAL_DIST;         /* counts from A to B */
    bool sped = false;                      /* 4 counts were sped up */

    *kept = false;
    pointer_cal_save(p, &saved);
    p->cal_done = true;
    p->split = false;
    p->cal_failed = false;
    p->recal = false;
    p->fast_fails = 0;
    p->cal_w = w;
    p->cal_h = h;
    p->cal_step = 0;
    p->fast_n = 0;
    p->step_cap = p->cap_clean = 0;
    p->tick_slow = false;
    p->way_ratio[0] = p->way_ratio[1] = p->way_ratio[2] = 1;
    p->way_spread[0] = p->way_spread[1] = p->way_spread[2] =
        POINTER_WAY_SPREAD;
    p->lose = 0;
    p->gain_x = p->gain_y = 0;
    p->err_x = p->err_y = 0;
    p->meas_g = 0;
    p->gain_sure = false;
    p->gain_looks = 0;
    p->stale_blind = false;

    /*
     * A lands POINTER_CAL_DIST counts from the corner, B as far again.
     * To A down the left edge, then across: a diagonal from the corner
     * crosses the first menu title, and GEM opens a menu on hover.
     */
    pointer_add_homing(b, w, h, -1, POINTER_GAIN_FIRST, o->step_delay_ms);
    pointer_add_line(b, 0, POINTER_CAL_DIST, 1, false, o->step_delay_ms,
                     0, 0, 0, 0, 1, 1);
    pointer_add_line(b, POINTER_CAL_DIST, 0, 1, false, o->step_delay_ms,
                     0, 0, 0, 0, 1, 1);
    qemu_input_batch_delay(b, POINTER_SETTLE_MS);
    if (!qemu_input_co_run(ctx, b, &local_err) ||
        !pointer_co_find(p->con, ctx, false, 0, 0, 0, 0, 0, NULL, &ax, &ay,
                         NULL, &how, &local_err) ||
        !pointer_co_cal_move(p, ctx, POINTER_CAL_DIST, 1, o, &bx, &by,
                             &local_err)) {
        goto out;
    }
    d1x = bx - ax;
    d1y = by - ay;
    if (d1x < POINTER_CAL_MIN_PX || d1y < POINTER_CAL_MIN_PX) {
        error_setg(&local_err, "%d counts moved the pointer only %d,%d px",
                   POINTER_CAL_DIST, d1x, d1y);
        goto out;
    }

    /*
     * 4, then 16 if 4 went as it is; else 2.  After 4 was sped up, 16
     * too, for the long moves only (see pointer_co_fast).
     */
    for (i = 0; i < ARRAY_SIZE(steps); i++) {
        int s = steps[i];
        bool faster, lost, off;

        if (s == POINTER_CAL_STEP_MAX ? step != 4 && !sped
                                      : s == 2 && step > 1) {
            continue;
        }
        if (!pointer_co_cal_move(p, ctx, POINTER_CAL_DIST, s, o,
                                 &x, &y, &local_err)) {
            goto out;
        }
        faster = x - bx - d1x > MAX(POINTER_CAL_SLACK, d1x * POINTER_CAL_BAND) ||
                 y - by - d1y > MAX(POINTER_CAL_SLACK, d1y * POINTER_CAL_BAND);
        lost = d1x - (x - bx) > MAX(POINTER_CAL_SLACK, d1x * POINTER_CAL_BAND) ||
               d1y - (y - by) > MAX(POINTER_CAL_SLACK, d1y * POINTER_CAL_BAND);
        off = abs(x - bx - d1x) > POINTER_CAL_SLACK ||
              abs(y - by - d1y) > POINTER_CAL_SLACK;
        if (faster && !lost && (s == 4 || sped)) {
            pointer_fast_add(p, s, ((double)(x - bx) / d1x +
                                    (double)(y - by) / d1y) / 2);
        }
        if (s == 4) {
            sped = faster && !lost;
        }
        if (off) {
            skip_x += x - bx;
            skip_y += y - by;
            skip_n += POINTER_CAL_DIST;
        }
        since_a += POINTER_CAL_DIST;
        bx = x;
        by = y;
        if (!faster && !lost && (s != POINTER_CAL_STEP_MAX || step == 4)) {
            step = s;
        }
    }
    p->cal_step = step;

    /*
     * A guest that speeds up steps of 2 may speed up one of one count
     * across both axes too (Mac OS does), and the looks so far may have
     * moved the pointer a little: measure the gain again with looks that
     * do not move it, in steps along one axis, then across both.  If the
     * first go clearly less far, small steps go one axis at a time, and
     * theirs is the gain.  The big steps went that much further than
     * these.
     */
    n = (int)MIN((w * 0.75 - bx) * POINTER_CAL_DIST / d1x,
                 (h * 0.75 - by) * POINTER_CAL_DIST / d1y);
    if (step == 1 && n >= 2 * POINTER_CAL_SPLIT) {
        double g1x = (double)d1x / POINTER_CAL_DIST;
        double g1y = (double)d1y / POINTER_CAL_DIST;
        double kx, ky;
        const char *how;
        int sx = bx, sy = by, lx, ly;

        /*
         * the looks so far wiggled in steps the guest speeds up, which
         * may leave the pointer a few px off; from here they do not
         * (see pointer_co_find), so look again where it starts
         */
        n = POINTER_CAL_SPLIT;
        if (!pointer_co_find(p->con, ctx, false, g1x, g1y, 0, 0, 0, NULL,
                             &sx, &sy, NULL, &how, &local_err) ||
            !pointer_co_cal_line(p, ctx, n, true, g1x, g1y, o, &lx, &ly,
                                 &local_err) ||
            !pointer_co_cal_line(p, ctx, n, false, g1x, g1y, o, &x, &y,
                                 &local_err)) {
            if (ctx->cancelled) {
                goto out;
            }
            g_clear_pointer(&local_err, error_free);
            x = lx = sx;
            y = ly = sy;
        }
        kx = (double)(lx - sx) * POINTER_CAL_DIST / (n * d1x);
        ky = (double)(ly - sy) * POINTER_CAL_DIST / (n * d1y);
        trace_pointer_cal_split(sx - bx, sy - by, lx - sx, ly - sy,
                                x - lx, y - ly, n);
        if (kx >= POINTER_SPLIT_MIN && ky >= POINTER_SPLIT_MIN &&
            kx <= 1 + POINTER_CAL_BAND && ky <= 1 + POINTER_CAL_BAND &&
            x - lx >= POINTER_CAL_MIN_PX && y - ly >= POINTER_CAL_MIN_PX) {
            p->split = lx - sx < (x - lx) * (1 - POINTER_CAL_BAND / 2) &&
                       ly - sy < (y - ly) * (1 - POINTER_CAL_BAND / 2);
            if (!p->split) {
                /* both alike: the gain is of both */
                kx = (double)(x - sx) * POINTER_CAL_DIST / (2 * n * d1x);
                ky = (double)(y - sy) * POINTER_CAL_DIST / (2 * n * d1y);
                lx = x;
                ly = y;
                n *= 2;
            }
            /*
             * as measured: a simple fraction near it may be further off
             * than the looks, as 1/3 for 0.31
             */
            p->gain_x = (double)(lx - sx) / n;
            p->gain_y = (double)(ly - sy) / n;
            p->err_x = 2.0 / (lx - sx);
            p->err_y = 2.0 / (ly - sy);
            for (i = 0; i < p->fast_n; i++) {
                p->fast_k[i] *= 2 / (kx + ky);
            }
            goto out;
        }
        /* not for the gain */
        skip_x += x - bx;
        skip_y += y - by;
        skip_n += 2 * n;
        since_a += 2 * n;
        bx = x;
        by = y;
    }

    /*
     * Go on to 3/4 of the smaller side for a longer travel, so the gain
     * is good to a fraction of a percent; at most POINTER_CAL_MAX_MOVES
     * moves, so a slow guest does not take long.  A guest that speeds
     * up bigger steps gets at most POINTER_FAST_FROM small ones in a
     * move (see pointer_co_fast): as many do here.
     */
    n = (int)MIN((w * 0.75 - bx) * POINTER_CAL_DIST / d1x,
                 (h * 0.75 - by) * POINTER_CAL_DIST / d1y);
    n = MIN(n, (p->fast_n ? POINTER_FAST_FROM : POINTER_CAL_MAX_MOVES) *
               step) / step * step;
    if (n >= POINTER_CAL_DIST) {
        if (pointer_co_cal_move(p, ctx, n, step, o, &x, &y, &local_err) &&
            pointer_cal_agrees(x - bx, n, d1x) &&
            pointer_cal_agrees(y - by, n, d1y)) {
            since_a += n;
            bx = x;
            by = y;
        } else if (ctx->cancelled) {
            goto out;
        } else {
            g_clear_pointer(&local_err, error_free); /* the shorter one */
        }
    }
    p->gain_x = pointer_cal_gain(bx - ax - skip_x, since_a - skip_n,
                                 &p->err_x);
    p->gain_y = pointer_cal_gain(by - ay - skip_y, since_a - skip_n,
                                 &p->err_y);

out:
    trace_pointer_calibrate(qemu_console_get_index(p->con), p->cal_step,
                            (int)lround(p->gain_x * 1000),
                            (int)lround(p->gain_y * 1000),
                            local_err ? error_get_pretty(local_err) : "");
    if (local_err && ctx->cancelled) {
        error_propagate(errp, local_err);
        return false;
    }
    if (local_err) {
        p->cal_step = 0;
        p->split = false;
        p->fast_n = 0;
        p->gain_x = p->gain_y = 0;
        p->err_x = p->err_y = 0;
        *kept = pointer_cal_restore(p, &saved, w, h);
        p->cal_failed = !*kept;
        p->cal_fails += p->cal_failed;
        g_strlcpy(why, error_get_pretty(local_err), why_size);
    } else {
        p->cal_fails = 0;
    }
    error_free(local_err);
    return true;
}

/* A natural move of a relative mouse, under way */
typedef struct PointerGlide {
    QemuInputBatch *b;
    PointerPath pp;
    int fx, fy;                 /* px where the counts start */
    double gx, gy;
    int nx, ny;                 /* counts to send in all */
    int step, w, h;
    double tick;                /* ms between moves */
    double t;                   /* ms into the path */
    double hx, hy;              /* where the hand is, in counts */
    int sx, sy;                 /* counts sent */
    int moves;
} PointerGlide;

/*
 * Plan a natural move of @nx, @ny counts from @fx, @fy to @x, @y, at
 * most @step counts a tick, into @b; with @look, one that lemu can
 * look in on the way
 */
static double pointer_fast_tick(QemuPointer *p)
{
    return p->tick_slow ? POINTER_GLIDE_SLOW_MS : POINTER_GLIDE_FAST_MS;
}

static void pointer_glide_init(PointerGlide *g, QemuInputBatch *b, int fx,
                               int fy, int x, int y, int nx, int ny,
                               double gx, double gy, int step, double fast,
                               int w, int h, const QemuPointerOpts *o,
                               bool look)
{
    memset(g, 0, sizeof(*g));
    g->b = b;
    g->fx = fx;
    g->fy = fy;
    g->gx = gx;
    g->gy = gy;
    g->nx = nx;
    g->ny = ny;
    g->step = step;
    g->w = w;
    g->h = h;
    pointer_path_plan(&g->pp, fx, fy, x, y, w, h, o, look);
    /*
     * A hand speeds up on a long way: small steps, often (@fast ms
     * apart), as a mouse reports them, so the guest sees no bigger step
     * than it was measured with.  With a button held, as in a menu,
     * slower.
     */
    g->tick = o->step_delay_set && o->step_delay_ms > 0 ? o->step_delay_ms :
              g->pp.careful ? POINTER_GLIDE_SLOW_MS : fast;
    if (o->duration_ms <= 0) {
        pointer_path_fit(&g->pp, gx, gy, step, (int)lround(g->tick));
    }
}

/*
 * Natural motion with a relative mouse: add the hand's moves to the
 * batch, one a tick, until @t_end ms into the path; with @finish, also
 * until all counts are sent.  A move holds @step counts at most, so the
 * guest does not speed it up.  Parts of the path faster than that slow
 * down, though not all the way (pointer_path_fit): the hand then holds
 * its top speed for a while, with the counts it could not send coming
 * in the next ticks.  It goes straight for the point of the path it
 * should be at, in fractions of a count that add up, so a hand that
 * lags still keeps to the path and does not cut across in steps of 45
 * degrees.  The top speed varies a little from tick to tick.
 */
static void pointer_glide_run(PointerGlide *g, int t_end, bool finish)
{
    for (;;) {
        double t = g->t + g->tick;
        double ex = g->nx, ey = g->ny, m;
        int cx, cy, cap = g->step;

        if (t >= t_end && (!finish || (g->sx == g->nx && g->sy == g->ny))) {
            break;
        }
        g->t = t;
        if (t < g->pp.ms) {
            double px, py;

            pointer_path_at(&g->pp, t, &px, &py);
            ex = (px - g->fx) / g->gx;
            ey = (py - g->fy) / g->gy;
        }
        if (g->step > 2 && pointer_rand() < 0.3) {
            cap = g->step - 1;
        }
        ex -= g->hx;
        ey -= g->hy;
        m = MAX(fabs(ex), fabs(ey));
        if (m > cap) {
            /* both axes in proportion, so the way keeps its direction */
            ex *= cap / m;
            ey *= cap / m;
        }
        g->hx += ex;
        g->hy += ey;
        cx = clamp_step((int)lround(g->hx) - g->sx, cap);
        cy = clamp_step((int)lround(g->hy) - g->sy, cap);
        g->sx += cx;
        g->sy += cy;
        if (cx || cy) {
            qemu_input_batch_move(g->b, INPUT_EVENT_KIND_REL, cx, cy);
            pointer_add_note(g->b, g->fx + g->sx * g->gx,
                             g->fy + g->sy * g->gy, g->w, g->h);
            g->moves++;
        }
        /* whole ms that add up to the tick */
        qemu_input_batch_delay(g->b, (int)(lround(t) - lround(t - g->tick)));
    }
}

static void pointer_cap_step(QemuPointer *p, int travel, int off);

#define POINTER_LOOK_STILL_MS   600     /* a look on the way waits this long
                                           at most for the screen to hold
                                           still, as a hand stops */
#define POINTER_LOOK_MIN_PX     8       /* the part it looks at moves this
                                           far at least */
#define POINTER_LOOK_NUDGE      12      /* px: the last part, looked at */
#define POINTER_LOOK_TRIES      6       /* looks as it homes in, at most */
#define POINTER_LAG_MAX         2       /* a correction sends twice what it
                                           needs, at most */
#define POINTER_REF_R           48      /* px around where a natural move
                                           starts: the pointer was there */
#define POINTER_REF_FAR         96      /* ... if it goes this far */
#define POINTER_REF_MAX         40      /* px: a change bigger than this, in
                                           width or height, is not it */
#define POINTER_LOOK_TRUST_PX   40      /* a look that finds it further off
                                           is made sure of with another */
#define POINTER_LOOK_SURE_PX    24      /* ... after a move this long */
#define POINTER_LOOK_DONE_PX    3       /* this near after a look: go on */
#define POINTER_LOOK_MIN_LEG    24      /* px of a move that looks at all */
#define POINTER_LOOK_SLACK      2       /* px off that a look takes as on */
#define POINTER_LOOK_QUICK_PX   2.5     /* after a look, the rest goes without
                                           another when it loses less */

/*
 * The range of a move by @e px on one axis: the way it goes, less what
 * a busy guest loses or more as one speeds it up; either way for a
 * move nearly across that axis
 */
static void pointer_look_range(double e, int *lo, int *hi)
{
    int reach = (int)ceil(fabs(e) * POINTER_SHIFT_HI) + 2;

    if (fabs(e) < 6) {
        *lo = -reach;
        *hi = reach;
    } else if (e > 0) {
        *lo = MAX(2, (int)(e * POINTER_SHIFT_LO));
        *hi = MIN(POINTER_SHIFT_MAX, reach);
    } else {
        *lo = -MIN(POINTER_SHIFT_MAX, reach);
        *hi = -MAX(2, (int)(-e * POINTER_SHIFT_LO));
    }
}

/*
 * One look on the way: send @g up to @t_stop ms into its path, wait
 * for the screen to hold still, send it on from @t_from to @t_to, and
 * find the pointer in what moved with that part.  @travel: px moved
 * since the last look found the pointer.  *@found then, with where it
 * is now in *@fx, *@fy, and how far it was off before the part in
 * *@offx, *@offy.  @g's
 * batch is sent; on success it has a new one for what comes next.
 */
static size_t pointer_cells(QemuPointer *p)
{
    return (size_t)DIV_ROUND_UP(p->fb_w, POINTER_CELL) *
           DIV_ROUND_UP(p->fb_h, POINTER_CELL);
}

/* The cells that moved by themselves lately, or NULL if none */
static uint8_t *pointer_anim_known(QemuPointer *p)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    uint8_t *known = NULL;
    size_t i;

    if (p->anim_cells != pointer_cells(p)) {
        return NULL;
    }
    for (i = 0; i < p->anim_cells; i++) {
        if (p->anim_ms[i] && now - p->anim_ms[i] < POINTER_ANIM_KEEP_MS) {
            if (!known) {
                known = g_new0(uint8_t, p->anim_cells);
            }
            known[i] = 1;
        }
    }
    return known;
}

/* A look saw the cells in @busy move by themselves, on screen @img */
static void pointer_anim_note(QemuPointer *p, const uint8_t *busy,
                              pixman_image_t *img)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    size_t i, n = (size_t)DIV_ROUND_UP(pixman_image_get_width(img),
                                       POINTER_CELL) *
                  DIV_ROUND_UP(pixman_image_get_height(img), POINTER_CELL);

    if (!busy) {
        return;
    }
    if (p->anim_cells != n) {
        g_free(p->anim_ms);
        p->anim_ms = g_new0(int64_t, n);
        p->anim_cells = n;
    }
    for (i = 0; i < n; i++) {
        if (busy[i]) {
            p->anim_ms[i] = now;
        }
    }
}

/* The cells where something followed the pointer lately, or NULL */
static uint8_t *pointer_follow_known(QemuPointer *p)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    uint8_t *known = NULL;
    size_t i;

    if (p->follow_cells != pointer_cells(p)) {
        return NULL;
    }
    for (i = 0; i < p->follow_cells; i++) {
        if (p->follow_ms[i] && now - p->follow_ms[i] < POINTER_FOLLOW_KEEP_MS) {
            if (!known) {
                known = g_new0(uint8_t, p->follow_cells);
            }
            known[i] = 1;
        }
    }
    return known;
}

/* A look saw the cells @others (@n of them) follow the pointer */
static void pointer_follow_note(QemuPointer *p, const uint8_t *others,
                                size_t n)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    size_t i;

    if (p->follow_cells != n) {
        g_free(p->follow_ms);
        p->follow_ms = g_new0(int64_t, n);
        p->follow_cells = n;
    }
    for (i = 0; i < n; i++) {
        if (others[i]) {
            p->follow_ms[i] = now;
        }
    }
}

/*
 * Find the pointer in @now by what differs from @p->ref, the screen
 * before the move: within @near_r px of @near_x, @near_y, less where
 * the pointer was then, the cells @busy marks (animations) and those
 * next to the cells @skip marks (what follows the pointer).  That is the whole pointer image, whatever
 * its shape, as when it moves far: a look on the way sees nothing when
 * the pointer changes its shape, as at a window's frame.  True with its
 * hotspot, as pointer_hotspot() guesses it, in *@m, and its image kept
 * (see pointer_shape_learn()); false when nothing, or more than a
 * pointer, changed there.
 */
static bool pointer_find_ref(QemuPointer *p, pixman_image_t *now,
                             const uint8_t *busy, const uint8_t *skip,
                             int near_x, int near_y, int near_r,
                             PointerMoved *m)
{
    PointerDiff d = {
        .w = pixman_image_get_width(now),
        .h = pixman_image_get_height(now),
        .sa = pixman_image_get_stride(now) / 4,
        .da = pixman_image_get_data(now),
    };
    int gw = DIV_ROUND_UP(d.w, POINTER_CELL), x, y, x0, y0, x1, y1;
    int gh = DIV_ROUND_UP(d.h, POINTER_CELL);
    int bx0 = INT_MAX, by0 = INT_MAX, bx1 = -1, by1 = -1;

    if (!p->ref || pixman_image_get_width(p->ref) != d.w ||
        pixman_image_get_height(p->ref) != d.h) {
        return false;
    }
    d.sb = pixman_image_get_stride(p->ref) / 4;
    d.db = pixman_image_get_data(p->ref);
    x0 = MAX(0, near_x - near_r - POINTER_REF_MAX);
    y0 = MAX(0, near_y - near_r - POINTER_REF_MAX);
    x1 = MIN(d.w, near_x + near_r + POINTER_REF_MAX + 1);
    y1 = MIN(d.h, near_y + near_r + POINTER_REF_MAX + 1);
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            int c = (y / POINTER_CELL) * gw + x / POINTER_CELL;

            if ((busy && busy[c]) ||
                (skip && pointer_cells_by(skip, gw, gh, x / POINTER_CELL,
                                          y / POINTER_CELL, x / POINTER_CELL,
                                          y / POINTER_CELL)) ||
                (x >= p->ref_x0 && x < p->ref_x1 && y >= p->ref_y0 &&
                 y < p->ref_y1) ||
                pointer_old(&d, x, y) == pointer_new(&d, x, y)) {
                continue;
            }
            bx0 = MIN(bx0, x);
            by0 = MIN(by0, y);
            bx1 = MAX(bx1, x);
            by1 = MAX(by1, y);
        }
    }
    /*
     * one pointer, whole: not cut off by the area looked in, except at
     * the edge of the screen, nor by where the pointer was
     */
    if (bx1 < 0 || bx1 - bx0 >= POINTER_REF_MAX ||
        by1 - by0 >= POINTER_REF_MAX ||
        (bx0 == x0 && x0 > 0) ||
        (by0 == y0 && y0 > 0) || (bx1 == x1 - 1 && x1 < d.w) ||
        (by1 == y1 - 1 && y1 < d.h) ||
        (bx0 <= p->ref_x1 && bx1 >= p->ref_x0 - 1 &&
         by0 <= p->ref_y1 && by1 >= p->ref_y0 - 1)) {
        return false;
    }
    memset(m, 0, sizeof(*m));
    m->x0 = bx0;
    m->y0 = by0;
    m->x1 = bx1;
    m->y1 = by1;
    /* as if it moved far: all of the image is the pointer */
    pointer_hotspot(&d, bx0, by0, bx1, by1, bx1 - bx0 + 1, 0, p->shapes,
                    &m->hx, &m->hy, &m->middle, &m->bar, &m->side);
    return true;
}

/*
 * The screen before a natural move showed all of the pointer where the
 * move started.  Once the pointer, at @bx,@by in @now, is well away
 * from there, what differs there from @now is its image, if nothing
 * else changed: keep it, once a move.  @bx,@by may be a little off.
 */
static void pointer_shape_from_ref(QemuPointer *p, pixman_image_t *now,
                                   int bx, int by)
{
    PointerDiff d = {
        .w = pixman_image_get_width(now),
        .h = pixman_image_get_height(now),
        .sb = pixman_image_get_stride(now) / 4,
        .db = pixman_image_get_data(now),
    };
    int x0 = MAX(0, p->ref_x0), y0 = MAX(0, p->ref_y0);
    int x1 = MIN(d.w, p->ref_x1), y1 = MIN(d.h, p->ref_y1);
    int bx0 = INT_MAX, by0 = INT_MAX, bx1 = -1, by1 = -1, n = 0, x, y;
    int hx, hy;
    bool middle, bar, side;

    if (!p->ref || p->ref_kept || pixman_image_get_width(p->ref) != d.w ||
        pixman_image_get_height(p->ref) != d.h ||
        hypot(bx - (p->ref_x0 + POINTER_REF_R),
              by - (p->ref_y0 + POINTER_REF_R)) < POINTER_REF_R) {
        return;
    }
    d.sa = pixman_image_get_stride(p->ref) / 4;
    d.da = pixman_image_get_data(p->ref);
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            if (pointer_old(&d, x, y) != pointer_new(&d, x, y)) {
                bx0 = MIN(bx0, x);
                by0 = MIN(by0, y);
                bx1 = MAX(bx1, x);
                by1 = MAX(by1, y);
                n++;
            }
        }
    }
    /*
     * one pointer, whole: not cut off by the box, as the pointer's new
     * image may be, but by the screen; two images span more
     */
    if (n < POINTER_SHAPE_MIN_PX || bx1 - bx0 >= POINTER_SHAPE_MAX ||
        by1 - by0 >= POINTER_SHAPE_MAX || (bx0 == x0 && x0 > 0) ||
        (by0 == y0 && y0 > 0) || (bx1 == x1 - 1 && x1 < d.w) ||
        (by1 == y1 - 1 && y1 < d.h)) {
        return;
    }
    p->ref_kept = true;
    pointer_hotspot_guess(&d, bx0, by0, bx1, by1, bx1 - bx0 + 1, 0, &hx, &hy,
                          &middle, &bar, &side);
    pointer_shape_learn(p->shapes, &d, bx0, by0, bx1, by1, false, 0, 0, &hx,
                        &hy, &middle, &bar, &side);
}

/* Forget the screen kept from before a natural move */
static void pointer_ref_drop(QemuPointer *p)
{
    if (p->ref) {
        pixman_image_unref(p->ref);
        p->ref = NULL;
    }
}

static bool coroutine_fn pointer_co_look_part(QemuPointer *p,
                                              QemuInputCtx *ctx,
                                              PointerGlide *g, int t_stop,
                                              int t_from, int t_to,
                                              int travel, bool *found,
                                              int *fx, int *fy, int *offx,
                                              int *offy, Error **errp)
{
    g_autoptr(pixman_image_t) before = NULL;
    g_autoptr(pixman_image_t) after = NULL;
    g_autofree uint8_t *busy = NULL;
    g_autofree uint8_t *busy_b = NULL;
    g_autofree uint8_t *known = pointer_anim_known(p);
    g_autofree uint8_t *follow = pointer_follow_known(p);
    g_autofree uint8_t *others = NULL;
    size_t cells = pointer_cells(p);
    PointerRange r = { 0 };
    PointerBox box;
    PointerMoved m;
    char why[160];
    int sx, sy, bx, by, around;
    double vx, vy;

    *found = false;
    p->look_got = 0;
    pointer_glide_run(g, t_stop, false);
    if (!qemu_input_co_run(ctx, g->b, errp)) {
        g->b = NULL;
        return false;
    }
    g->b = NULL;
    sx = g->sx;
    sy = g->sy;
    bx = (int)lround(g->fx + sx * g->gx);
    by = (int)lround(g->fy + sy * g->gy);
    travel += abs(bx - g->fx) + abs(by - g->fy);
    before = pointer_co_still(ctx, p->con, POINTER_LOOK_STILL_MS, &busy,
                              known, cells, bx, by, pointer_near_r(travel),
                              errp);
    if (!before) {
        return false;
    }

    /* the part, the stop before it already made */
    g->b = qemu_input_batch_new(p->con);
    g->t = MAX(g->t, t_from - g->tick);
    pointer_glide_run(g, t_to, false);
    vx = (g->sx - sx) * g->gx;
    vy = (g->sy - sy) * g->gy;
    if (!qemu_input_co_run(ctx, g->b, errp)) {
        g->b = NULL;
        return false;
    }
    g->b = NULL;
    if (hypot(vx, vy) < POINTER_LOOK_MIN_PX) {
        g->b = qemu_input_batch_new(p->con);
        return true;
    }
    /*
     * once the guest draws the part, and has drawn all of it, where the
     * pointer may be: a busy guest may move it late
     */
    around = pointer_near_r(travel) + POINTER_DRAWN_AROUND_PX;
    box = (PointerBox) {
        .x0 = (int)lround(bx + MIN(0, vx)) - around,
        .y0 = (int)lround(by + MIN(0, vy)) - around,
        .x1 = (int)lround(bx + MAX(0, vx)) + around + 1,
        .y1 = (int)lround(by + MAX(0, vy)) + around + 1,
    };
    after = pointer_co_drawn(ctx, p->con, before, &box, POINTER_DRAW_MAX_MS,
                             errp);
    if (after) {
        pixman_image_unref(after);
        after = pointer_co_still(ctx, p->con, POINTER_LOOK_STILL_MS,
                                 &busy_b, known, cells, (int)lround(bx + vx),
                                 (int)lround(by + vy), pointer_near_r(travel),
                                 errp);
    }
    if (!after) {
        return false;
    }
    g->b = qemu_input_batch_new(p->con);
    pointer_anim_note(p, busy, before);
    pointer_anim_note(p, busy_b, after);
    pointer_shape_from_ref(p, before, bx, by);
    /* what moves by itself is not the pointer */
    if (busy && busy_b &&
        pixman_image_get_width(before) == pixman_image_get_width(after) &&
        pixman_image_get_height(before) == pixman_image_get_height(after)) {
        size_t i, n = (size_t)DIV_ROUND_UP(pixman_image_get_width(after),
                                           POINTER_CELL) *
                      DIV_ROUND_UP(pixman_image_get_height(after),
                                   POINTER_CELL);

        for (i = 0; i < n; i++) {
            busy[i] |= busy_b[i];
        }
    }
    r.busy = busy ? busy : busy_b;
    pointer_look_range(vx, &r.x_lo, &r.x_hi);
    pointer_look_range(vy, &r.y_lo, &r.y_hi);
    r.ratio = fabs(vx) >= 6 && fabs(vy) >= 6 ? vy / vx : 0;
    r.near_x = bx;
    r.near_y = by;
    r.near_r = pointer_near_r(travel);
    r.away = true;
    r.skip = follow;
    r.shapes = p->shapes;
    if (pixman_image_get_width(after) == p->fb_w &&
        pixman_image_get_height(after) == p->fb_h) {
        others = g_new0(uint8_t, cells);
        r.others = others;
    }
    if (!pointer_find_moved(before, after, true, &r, &m, why, sizeof(why))) {
        int nx = (int)lround(bx + vx), ny = (int)lround(by + vy);

        trace_pointer_look_on_way(bx, by, false, 0, 0);
        trace_pointer_look_why(bx, by, r.x_lo, r.x_hi, r.y_lo, r.y_hi, why);
        /*
         * a pointer image seen before, where the screen changed: it may
         * have taken that shape on the way, as into a window
         */
        if (pixman_image_get_width(before) == pixman_image_get_width(after) &&
            pixman_image_get_height(before) ==
            pixman_image_get_height(after)) {
            PointerDiff d = {
                .w = pixman_image_get_width(after),
                .h = pixman_image_get_height(after),
                .sa = pixman_image_get_stride(before) / 4,
                .sb = pixman_image_get_stride(after) / 4,
                .da = pixman_image_get_data(before),
                .db = pixman_image_get_data(after),
            };
            int hx, hy;

            if (pointer_shape_seek(p->shapes, &d, r.busy, nx, ny, r.near_r,
                                   &hx, &hy) >= 0) {
                trace_pointer_look_seek(hx, hy, nx, ny);
                *found = true;
                *fx = hx;
                *fy = hy;
                *offx = hx - nx;
                *offy = hy - ny;
                return true;
            }
        }
        /* what differs from the screen before the move, near the target */
        if (pointer_find_ref(p, after, r.busy, follow, nx, ny, r.near_r,
                             &m)) {
            trace_pointer_look_ref(m.hx, m.hy, nx, ny);
            *found = true;
            *fx = m.hx;
            *fy = m.hy;
            *offx = m.hx - nx;
            *offy = m.hy - ny;
        }
        return true;
    }
    *found = true;
    /*
     * found where it should be: what else moved with it follows it, as
     * the eyes of xeyes, and is not taken for it again
     */
    if (others && hypot(m.hx - bx, m.hy - by) <= POINTER_LOOK_TRUST_PX) {
        pointer_follow_note(p, others, cells);
    }
    p->look_got = (m.dx * vx + m.dy * vy) / (vx * vx + vy * vy);
    *fx = MAX(0, MIN(g->w - 1, m.hx + m.dx));
    *fy = MAX(0, MIN(g->h - 1, m.hy + m.dy));
    *offx = m.hx - bx;
    *offy = m.hy - by;
    trace_pointer_look_on_way(m.hx, m.hy, true, *offx, *offy);
    return true;
}

/*
 * A look found the pointer: take it, and say so.  @first: the first
 * look of a move, which tells what the guest lost of it; the looks
 * after it, as it homes in, find little lost.  @wx, @wy: the way the
 * move goes.
 */
static void pointer_look_found(QemuPointer *p, const QemuPointerOpts *o,
                               QemuPointerResult *res, int fx, int fy,
                               int offx, int offy, int travel, bool first,
                               int wx, int wy)
{
    p->stirred = false;
    if (!res->checked || abs(offx) + abs(offy) >
                         abs(res->check_dx) + abs(res->check_dy)) {
        res->checked = true;
        res->check_dx = offx;
        res->check_dy = offy;
        /* past where it should be, on the way @wx, @wy */
        res->check_over = offx * wx + offy * wy > 0;
    }
    if (o->step_auto && p->cal_step) {
        pointer_cap_step(p, travel, abs(offx) + abs(offy));
    }
    if (first && travel >= POINTER_LOSE_TRAVEL) {
        /* a px or two off is how well a look sees */
        double rate = MAX(0, abs(offx) + abs(offy) -
                             2 * POINTER_LOOK_SLACK) / (double)travel;

        p->lose = MIN(0.5, 0.6 * p->lose + 0.4 * rate);
    }
    /* looks that find it where it should be come further apart */
    if (!first) {
        /* as it homes in */
    } else if (abs(offx) <= POINTER_LOOK_SLACK &&
               abs(offy) <= POINTER_LOOK_SLACK) {
        if (++p->check_clean >= 3) {
            p->check_every = MIN(POINTER_CHECK_MAX, p->check_every * 2);
            p->check_clean = 0;
        }
    } else {
        p->check_clean = 0;
        p->check_every = MAX(POINTER_CHECK_MIN, p->check_every / 2);
    }
    pointer_found(p, fx, fy, p->fb_w, p->fb_h);
    p->check_travel = 0;
}

/*
 * A slow natural move from *@cx, *@cy to @tx, @ty that looks at what
 * moves with it (see pointer_co_look_part); *@cx, *@cy: then where it
 * should be, had the guest lost nothing.  *@bp: the batch so far, then
 * what is left to send.
 */
static bool coroutine_fn pointer_co_look_leg(QemuPointer *p,
                                             QemuInputCtx *ctx,
                                             QemuInputBatch **bp, int *cx,
                                             int *cy, int tx, int ty,
                                             double gx, double gy, int step,
                                             int travel,
                                             const QemuPointerOpts *o,
                                             QemuPointerResult *res,
                                             bool *seen, int *lx, int *ly,
                                             int *ox, int *oy, Error **errp)
{
    int w = p->fb_w, h = p->fb_h;
    PointerGlide g;

    pointer_glide_init(&g, *bp, *cx, *cy, tx, ty,
                       (int)lround((tx - *cx) / gx),
                       (int)lround((ty - *cy) / gy), gx, gy, MIN(step, 4),
                       pointer_fast_tick(p), w, h, o, false);
    *bp = NULL;
    if (!pointer_co_look_part(p, ctx, &g, 0, 0, g.pp.ms, travel, seen, lx,
                              ly, ox, oy, errp)) {
        *bp = g.b;
        return false;
    }
    if (!*seen) {
        pointer_glide_run(&g, g.pp.ms, true);
    }
    res->steps += g.moves;
    *bp = g.b;
    *cx = MAX(0, MIN(w - 1, (int)lround(*cx + g.nx * gx)));
    *cy = MAX(0, MIN(h - 1, (int)lround(*cy + g.ny * gy)));
    return true;
}

/*
 * A look found where a long fast part from @fx, @fy, meant to end at
 * @tx, @ty, really ended: @lx, @ly.  Learn how far the guest takes such
 * a part at tick speed @k (2: with a button held), and how much that
 * varies.
 */
static void pointer_way_learn(QemuPointer *p, int k, int fx, int fy, int tx,
                              int ty, int lx, int ly)
{
    double px = tx - fx, py = ty - fy, n = px * px + py * py, got;
    int len = k == 2 ? POINTER_HELD_LONG : POINTER_WAY_LONG;

    if (n < len * len) {
        return;
    }
    /* of what it meant, along the way */
    got = ((lx - fx) * px + (ly - fy) * py) / n;
    p->way_spread[k] = MAX(0.05, MIN(0.4, 0.7 * p->way_spread[k] +
                                          0.3 * fabs(got - 1)));
    p->way_ratio[k] = MAX(0.5, MIN(2.5, p->way_ratio[k] *
                                        (0.6 + 0.4 * got)));
}

/*
 * Keep the screen before a natural move from @fx,@fy to @x,@y: when a
 * look on the way sees nothing, as the pointer changes its shape at a
 * window frame, what differs from it, away from where the pointer was,
 * is the pointer; and it shows the whole pointer where it was (not
 * after homing: the pointer was elsewhere then)
 */
static void coroutine_fn pointer_co_ref_take(QemuPointer *p,
                                             const QemuPointerResult *res,
                                             int fx, int fy, int x, int y)
{
    pointer_ref_drop(p);
    if (!res->homed && hypot(x - fx, y - fy) >= POINTER_REF_FAR) {
        p->ref = qemu_console_co_capture(p->con, NULL, 1.0, NULL);
        p->ref_kept = false;
        p->ref_x0 = fx - POINTER_REF_R;
        p->ref_y0 = fy - POINTER_REF_R;
        p->ref_x1 = fx + POINTER_REF_R + 1;
        p->ref_y1 = fy + POINTER_REF_R + 1;
    }
}

/*
 * How many times the px it needs a correction sends, as a hand pushes
 * harder on a mouse that lags: the last look saw the guest make only a
 * part of what it was sent there, as X does while a window is busy
 * drawing, and the next few px there go the same way
 */
static double pointer_lag(const QemuPointer *p)
{
    return p->look_got > 0 ?
           MAX(1, MIN(POINTER_LAG_MAX, 1 / p->look_got)) : 1;
}

/*
 * A natural move from @fx, @fy to @x, @y that looks where the pointer
 * is on the way, as a person's eyes follow it, and lands though the
 * guest loses motion; no wiggle shows.  A long one: the primary
 * submovement, a stop, then the correction, and lemu finds the pointer
 * in what moved with that.  When that look saw it near, and the guest
 * made almost all of that correction, the rest goes in one quick
 * correction, with no look: it loses too little of it to miss, and a
 * person's hand does not stop twice.  Else it homes in, as a person
 * does: it
 * stops a few px before the target and looks at what moves with the
 * last few px, slowly, in the window the target is in, where the
 * pointer has the shape it has there; from where it saw the pointer it
 * goes on.  A look that finds it far from where it should be may have
 * seen something else move with the mouse, and a long correction from
 * there would throw the pointer far past the target: such a look is
 * made sure of with a short move and another look first, and one that
 * stays unsure counts for nothing.  When a look sees nothing, and no
 * look of the move saw the pointer or the guest may have lost a few px
 * since one did, it looks again after a short move on, as a person
 * looks for a pointer lost.  Up to POINTER_LOOK_TRIES looks.
 * *@bp: the batch so far, then what is left to send; *@ex, *@ey: where
 * the pointer should be at the end.
 */
static bool coroutine_fn pointer_co_glide_look(QemuPointer *p,
                                               QemuInputCtx *ctx,
                                               QemuInputBatch **bp, int fx,
                                               int fy, int x, int y,
                                               double gx, double gy, int step,
                                               const QemuPointerOpts *o,
                                               QemuPointerResult *res,
                                               int *ex, int *ey, Error **errp)
{
    int w = p->fb_w, h = p->fb_h, cx = fx, cy = fy, tx, ty, lx, ly, ox, oy;
    int travel = p->unseen, ax, ay, ax0, ay0, i, k, px = 0, py = 0;
    QemuInputBatch *b = *bp;
    bool found = false, unsure = false, counted = false, learn = false;
    PointerGlide g;
    double d, ratio, aim, lag = 1;

    *bp = NULL;
    pointer_co_ref_take(p, res, fx, fy, x, y);
    /*
     * The primary submovement, and a look at the correction after it.
     * It aims as far as the guest took such moves, and short of the
     * target by as much as that varies, so the pointer stops before the
     * target, not past it, and the correction goes on the same way.
     */
    d = hypot(x - fx, y - fy);
    k = p->tick_slow;
    ratio = p->way_ratio[k];
    aim = MIN(d / 2, POINTER_LOOK_NUDGE + d * p->way_spread[k]);
    tx = (int)lround(x - (x - fx) / d * aim);
    ty = (int)lround(y - (y - fy) / d * aim);
    pointer_glide_init(&g, b, fx, fy, tx, ty,
                       (int)lround((tx - fx) / (gx * ratio)),
                       (int)lround((ty - fy) / (gy * ratio)), gx * ratio,
                       gy * ratio, step, pointer_fast_tick(p), w, h, o,
                       true);
    b = NULL;
    if (g.pp.look_sub) {
        const PointerSub *c = &g.pp.sub[g.pp.look_sub];
        const PointerSub *pre = &g.pp.sub[g.pp.look_sub - 1];

        if (!pointer_co_look_part(p, ctx, &g, pre->start_ms + pre->ms,
                                  c->start_ms, c->start_ms + c->ms, travel,
                                  &found, &lx, &ly, &ox, &oy, errp)) {
            b = g.b;
            goto fail;
        }
    }
    if (!found) {
        pointer_glide_run(&g, g.pp.ms, true);
    }
    res->steps += g.moves;
    b = g.b;
    travel += abs(tx - fx) + abs(ty - fy);
    /* ax, ay: where it should be, had the guest lost nothing */
    ax = cx = ax0 = tx;
    ay = cy = ay0 = ty;
    if (found && hypot(lx - ax, ly - ay) > POINTER_LOOK_TRUST_PX) {
        /* learn from it once another look made sure */
        unsure = learn = true;
        px = cx = lx;
        py = cy = ly;
    } else if (found) {
        pointer_way_learn(p, k, fx, fy, tx, ty, lx, ly);
        pointer_look_found(p, o, res, lx, ly, lx - ax, ly - ay, travel,
                           true, x - fx, y - fy);
        counted = true;
        travel = 0;
        lag = pointer_lag(p);
        ax = cx = lx;
        ay = cy = ly;
    }

    /* home in: the last few px of each try, slowly, looked at */
    for (i = 0; i < POINTER_LOOK_TRIES; i++) {
        int bx = cx, by = cy, sx = x, sy = y;
        bool seen;

        d = hypot(x - cx, y - cy);
        if (!unsure && d < POINTER_LOOK_DONE_PX) {
            break;
        }
        if (counted && !unsure && d < 2 * POINTER_LOOK_NUDGE &&
            p->look_got > 0 &&
            MAX(p->lose, fabs(1 - p->look_got)) * d <
            POINTER_LOOK_QUICK_PX) {
            /*
             * a look saw it near: the rest in one quick correction, as a
             * person's, since the guest loses too little of it to miss
             */
            break;
        }
        if (unsure) {
            /* a short way toward the target, to make sure */
            double len = MAX(POINTER_LOOK_NUDGE,
                             MIN(d, POINTER_LOOK_SURE_PX));
            double way = hypot(x - fx, y - fy);
            /* at the target: on past it, the way the move went */
            double ux = d >= 1 ? (x - cx) / d : (x - fx) / way;
            double uy = d >= 1 ? (y - cy) / d : (y - fy) / way;

            sx = (int)lround(cx + ux * len);
            sy = (int)lround(cy + uy * len);
            if (sx < 0 || sx >= w || sy < 0 || sy >= h) {
                sx = (int)lround(cx - ux * len);
                sy = (int)lround(cy - uy * len);
            }
        } else if (d >= 2 * POINTER_LOOK_NUDGE) {
            /* a correction, to a few px before the target */
            PointerGlide g2;

            tx = (int)lround(x - (x - cx) / d * POINTER_LOOK_NUDGE);
            ty = (int)lround(y - (y - cy) / d * POINTER_LOOK_NUDGE);
            pointer_glide_init(&g2, b, cx, cy, tx, ty,
                               (int)lround((tx - cx) * lag / gx),
                               (int)lround((ty - cy) * lag / gy), gx / lag,
                               gy / lag, step, pointer_fast_tick(p), w, h, o,
                               false);
            /* a short pause, as between a person's corrections */
            qemu_input_batch_delay(g2.b, (int)pointer_rand_in(20, 90));
            pointer_glide_run(&g2, g2.pp.ms, true);
            res->steps += g2.moves;
            b = g2.b;
            cx = tx;
            cy = ty;
        }
        travel += abs(cx - bx) + abs(cy - by);
        ax += cx - bx;
        ay += cy - by;
        bx = cx;
        by = cy;
        if (!pointer_co_look_leg(p, ctx, &b, &cx, &cy, sx, sy, gx / lag,
                                 gy / lag, step, travel, o, res, &seen, &lx,
                                 &ly, &ox, &oy, errp)) {
            goto fail;
        }
        travel += abs(cx - bx) + abs(cy - by);
        ax += cx - bx;
        ay += cy - by;
        if (!seen) {
            if (unsure) {
                continue;
            }
            if ((!counted ||
                 MAX(p->lose, POINTER_LOSE_FLOOR) * travel >=
                 POINTER_WAY_ERR_PX) && i + 2 < POINTER_LOOK_TRIES) {
                /*
                 * no look of this move saw it, as when it took another
                 * shape on the way into a window, or the guest may have
                 * lost a few px since one did: look again, a short way
                 * on, as a person looks for a pointer lost
                 */
                unsure = true;
                continue;
            }
            break;              /* it moves on as if it got there */
        }
        if (hypot(lx - cx, ly - cy) > POINTER_LOOK_TRUST_PX) {
            /* far from where it should be: make sure first */
            unsure = true;
            learn = false;      /* the one before it was wrong */
            cx = lx;
            cy = ly;
            continue;
        }
        if (learn) {
            pointer_way_learn(p, k, fx, fy, ax0, ay0, px, py);
            learn = false;
        }
        pointer_look_found(p, o, res, lx, ly, lx - ax, ly - ay, travel,
                           !counted, x - fx, y - fy);
        counted = true;
        unsure = false;
        travel = 0;
        lag = pointer_lag(p);
        ax = cx = lx;
        ay = cy = ly;
    }
    if (unsure) {
        /* never made sure: as if no look had seen it */
        cx = ax;
        cy = ay;
    }
    if (cx != x || cy != y) {
        /* what is left: a few px, slowly */
        PointerGlide g4;

        pointer_glide_init(&g4, b, cx, cy, x, y,
                           (int)lround((x - cx) * lag / gx),
                           (int)lround((y - cy) * lag / gy), gx / lag,
                           gy / lag, MIN(step, 4), pointer_fast_tick(p), w, h,
                           o, false);
        if (g4.nx || g4.ny) {
            qemu_input_batch_delay(g4.b, (int)pointer_rand_in(20, 90));
        }
        pointer_glide_run(&g4, g4.pp.ms, true);
        res->steps += g4.moves;
        cx = MAX(0, MIN(w - 1, (int)lround(cx + g4.nx * gx / lag)));
        cy = MAX(0, MIN(h - 1, (int)lround(cy + g4.ny * gy / lag)));
        b = g4.b;
    }
    pointer_ref_drop(p);
    *bp = b;
    *ex = cx;
    *ey = cy;
    return true;

fail:
    pointer_ref_drop(p);
    if (b) {
        qemu_input_batch_free(b);
    }
    return false;
}

/*
 * Should a natural move of @leg px (as the crow flies; @run px across
 * and down) look where the pointer is?  Always with a button held
 * (@held), as down a menu, and after a click or a key; else when it may
 * end a few px off, from what the guest lost of it and of the moves
 * before it, and once in a while, to learn what the guest loses.  A
 * guest that lost nothing so far may start to, as X does over a busy
 * window: a long way always looks.
 */
static bool pointer_way_look(QemuPointer *p, double leg, int run, bool held)
{
    /*
     * what it may lose: looks find little lost once the fast parts aim
     * further, but a move that does not look aims as far as it needs
     */
    double lose = MAX(MAX(p->lose, POINTER_LOSE_FLOOR),
                      1 - p->way_ratio[held ? 2 : p->tick_slow]);

    if (leg < POINTER_LOOK_MIN_LEG) {
        return false;
    }
    /*
     * a menu row is small; and a guest that a click or a key made busy
     * loses much more than it did before
     */
    if (held || p->stirred || lose * (p->unseen + run) >= POINTER_WAY_ERR_PX) {
        return true;
    }
    return p->unseen + run >= p->check_every;
}

/*
 * A natural move with a button held, as down a press-and-hold menu,
 * from @fx, @fy to @x, @y, that looks where the pointer is.  It stops
 * a few px to the side of the target, on the side it comes from, and
 * the last few px go sideways onto it, so the pointer stays on one row
 * of the menu and the row that lights up does not move with it: else a
 * look could take that row for the pointer.  A look that finds
 * the pointer far off is made sure of first, with another few px
 * sideways, and one that does not find it is done again so, once.
 * Then it goes to the target, as a hand does, and looks
 * again if that was far.  The move aims as far as the guest took such
 * moves, which it learns from the first look.  *@ex, *@ey: where the
 * pointer should be at the end; *@bp: the batch so far, then what is
 * left to send.
 */
static bool coroutine_fn pointer_co_held_look(QemuPointer *p,
                                              QemuInputCtx *ctx,
                                              QemuInputBatch **bp, int fx,
                                              int fy, int x, int y,
                                              double gx, double gy, int step,
                                              const QemuPointerOpts *o,
                                              QemuPointerResult *res,
                                              int *ex, int *ey, Error **errp)
{
    int w = p->fb_w, h = p->fb_h, cx = fx, cy = fy, travel = p->unseen;
    int ax = fx, ay = fy, px = 0, py = 0, i;
    QemuInputBatch *b = *bp;
    bool counted = false, unsure = false, again = true, learn = false;
    bool blind = false;

    *bp = NULL;
    pointer_co_ref_take(p, res, fx, fy, x, y);
    for (i = 0; i < POINTER_LOOK_TRIES && (again || unsure); i++) {
        int bx = cx, by = cy, tx = x, ty = y, lx, ly, ox, oy;
        bool seen;

        if (unsure) {
            /* a few px sideways where it seems to be, to make sure */
            tx = cx + (x >= cx ? 1 : -1) * POINTER_HELD_NUDGE;
            if (tx < 0 || tx >= w) {
                tx = cx - (x >= cx ? 1 : -1) * POINTER_HELD_NUDGE;
            }
            ty = cy;
        } else {
            /* short of the target, on the side the move comes from */
            int side = x < cx ? 1 : -1;
            int sx = x + side * POINTER_HELD_NUDGE;
            double r = i ? 1 : p->way_ratio[2];
            PointerGlide g;

            if (sx < 0 || sx >= w) {
                sx = x - side * POINTER_HELD_NUDGE;
            }
            pointer_glide_init(&g, b, cx, cy, sx, y,
                               (int)lround((sx - cx) / (gx * r)),
                               (int)lround((y - cy) / (gy * r)), gx * r,
                               gy * r, step, pointer_fast_tick(p), w, h, o,
                               false);
            if (i) {
                /* a short pause, as between a person's corrections */
                qemu_input_batch_delay(g.b, (int)pointer_rand_in(20, 90));
            }
            pointer_glide_run(&g, g.pp.ms, true);
            res->steps += g.moves;
            b = g.b;
            cx = MAX(0, MIN(w - 1, (int)lround(cx + g.nx * gx * r)));
            cy = MAX(0, MIN(h - 1, (int)lround(cy + g.ny * gy * r)));
        }
        travel += abs(cx - bx) + abs(cy - by);
        ax += cx - bx;
        ay += cy - by;
        bx = cx;
        by = cy;
        if (!pointer_co_look_leg(p, ctx, &b, &cx, &cy, tx, ty, gx, gy, step,
                                 travel, o, res, &seen, &lx, &ly, &ox, &oy,
                                 errp)) {
            goto fail;
        }
        travel += abs(cx - bx) + abs(cy - by);
        ax += cx - bx;
        ay += cy - by;
        if (!seen) {
            /*
             * The guest lost a little of the move, so the pointer may be
             * where two rows meet, and the row that lit up hid it: look
             * once more, a few px sideways.  Then go on as if it got
             * there.
             */
            again = false;
            if (!counted && !unsure && !blind) {
                blind = true;
                unsure = true;
            } else if (blind) {
                unsure = false;
            }
            continue;
        }
        if (hypot(lx - cx, ly - cy) > POINTER_LOOK_TRUST_PX) {
            /* far from where it should be: make sure first */
            learn = !unsure && !counted;
            unsure = true;
            px = cx = lx;
            py = cy = ly;
            continue;
        }
        if (learn) {
            /* the first look was right */
            pointer_way_learn(p, 2, fx, fy, x, y, px, py);
        } else if (!unsure && !counted) {
            pointer_way_learn(p, 2, fx, fy, x, y, lx, ly);
        }
        learn = false;
        pointer_look_found(p, o, res, lx, ly, lx - ax, ly - ay, travel,
                           !counted, x - fx, y - fy);
        counted = true;
        unsure = false;
        travel = 0;
        ax = cx = lx;
        ay = cy = ly;
        again = hypot(x - cx, y - cy) >= POINTER_HELD_AGAIN_PX;
    }
    if (unsure) {
        /* never made sure: as if no look had seen it */
        cx = ax;
        cy = ay;
    }
    if (cx != x || cy != y) {
        /* what is left: a few px, slowly */
        PointerGlide g4;

        pointer_glide_init(&g4, b, cx, cy, x, y, (int)lround((x - cx) / gx),
                           (int)lround((y - cy) / gy), gx, gy, MIN(step, 4),
                           pointer_fast_tick(p), w, h, o, false);
        if (g4.nx || g4.ny) {
            qemu_input_batch_delay(g4.b, (int)pointer_rand_in(20, 90));
        }
        pointer_glide_run(&g4, g4.pp.ms, true);
        res->steps += g4.moves;
        cx = MAX(0, MIN(w - 1, (int)lround(cx + g4.nx * gx)));
        cy = MAX(0, MIN(h - 1, (int)lround(cy + g4.ny * gy)));
        b = g4.b;
    }
    pointer_ref_drop(p);
    *bp = b;
    *ex = cx;
    *ey = cy;
    return true;

fail:
    pointer_ref_drop(p);
    if (b) {
        qemu_input_batch_free(b);
    }
    return false;
}

/*
 * lemu placed the pointer long ago, and the guest may have moved it
 * since: look where it is.  That is quicker than homing on a guest
 * that reads homing packets slowly (A/UX takes 10 s).  *@found false:
 * the look failed, so home.
 */
static bool coroutine_fn pointer_co_stale_look(QemuPointer *p,
                                               QemuInputCtx *ctx,
                                               int w, int h,
                                               double gx, double gy,
                                               QemuPointerResult *res,
                                               bool *found, Error **errp)
{
    g_autofree uint8_t *follow = pointer_follow_known(p);
    Error *local_err = NULL;
    const char *how;
    bool sure;
    int fx, fy;

    *found = false;
    if (!pointer_co_find(p->con, ctx, true, gx, gy, p->x, p->y, 0, follow,
                         &fx, &fy, &sure, &how, &local_err)) {
        if (ctx->cancelled) {
            error_propagate(errp, local_err);
            return false;
        }
        trace_pointer_stale_look(p->x, p->y, -1, -1);
        error_free(local_err);
        p->stale_blind = true;
        return true;
    }
    trace_pointer_stale_look(p->x, p->y, fx, fy);
    res->stale_looked = true;
    res->stale_dx = fx - p->x;
    res->stale_dy = fy - p->y;
    pointer_found(p, fx, fy, w, h);
    p->meas_slack = sure ? 2 : POINTER_CHECK_CORNER;
    *found = true;
    return true;
}

/*
 * Should a plain move from @fx, @fy to @x, @y go most of the way in big
 * steps the guest speeds up?  In small steps it would take more than
 * POINTER_FAST_FROM, and each waits for the guest to read it: across
 * a Mac OS screen, 2000 steps of 1 count took 90 s.  Only where lemu
 * may look, since the guest's speed-up varies: also with a button held,
 * as down a menu (a look there wiggles sideways, along the row), but not
 * in a drag, where what is dragged moves with the pointer.  Not after
 * POINTER_FAST_FAILS looks in a row found nothing.
 */
#define POINTER_FAST_FAILS      2

static bool pointer_fast_want(QemuPointer *p, const QemuPointerOpts *o,
                              int fx, int fy, int x, int y, int w, int h,
                              double gx, double gy, int step)
{
    return p->fast_n && p->fast_fails < POINTER_FAST_FAILS &&
           o->step_auto && (o->dragging ? o->look : o->check) &&
           o->method == QEMU_POINTER_AUTO && !o->natural &&
           pointer_cal_valid(p, w, h) &&
           MAX(abs(x - fx) / gx, abs(y - fy) / gy) > POINTER_FAST_FROM * step;
}

/*
 * A long plain move on a guest that speeds up big steps (see
 * pointer_fast_want): most of the way in those, in parts, with a look
 * after each.  How far the guest takes a big step depends on its
 * direction (one across both axes is bigger) and on how fast they
 * come, so each part goes along the line from where the last look found
 * the pointer, in steps all alike, and learns from the look how far
 * they went; it takes the biggest steps of which a few are left.  The
 * caller sends the last few px in small steps.  *@bp: the batch so far
 * (homing), sent with the first part; then a new one, or NULL if this
 * fails.  *@fx, *@fy: where the pointer is, then where the last look
 * found it.  When the first part goes far more or less than meant,
 * or a look fails (the pointer may be stuck in a corner), the guest's
 * mouse speed may have changed: it stops, and the caller calibrates
 * again (@res says why).  After calibration, or after such a
 * calibration failed, a look that fails sets *@blind: the caller homes,
 * and after POINTER_FAST_FAILS in a row the guest gets no more big
 * steps till a look finds the pointer.  With a button held it never
 * calibrates or homes, as that would drag to the corner: it goes on
 * from where the steps should have taken the pointer.  False if
 * cancelled.
 */
static bool coroutine_fn pointer_co_fast(QemuPointer *p, QemuInputCtx *ctx,
                                         QemuInputBatch **bp, int *fx,
                                         int *fy, int x, int y, int w, int h,
                                         double gx, double gy, int step,
                                         const QemuPointerOpts *o,
                                         QemuPointerResult *res, bool *blind,
                                         Error **errp)
{
    /* once a move, and not just after calibration */
    bool recal = !res->calibrated && o->home != QEMU_POINTER_HOME_NEVER &&
                 !o->dragging;
    double ratio[POINTER_FAST_SIZES];
    int part, k;

    *blind = false;
    for (k = 0; k < p->fast_n; k++) {
        ratio[k] = 1;
    }
    for (part = 0; part < POINTER_FAST_PARTS; part++) {
        g_autofree uint8_t *follow = NULL;
        Error *local_err = NULL;
        QemuInputBatch *b = *bp;
        int rx = x - *fx, ry = y - *fy, sx = 0, sy = 0, nx, ny, n, i;
        int lx, ly, ox, oy;
        double kx, ky, d2;
        const char *how;
        bool found, sure, edge;

        /* a few small steps left: the caller sends them */
        if (MAX(abs(rx) / gx, abs(ry) / gy) <= POINTER_FAST_FINE * step) {
            break;
        }
        /* the biggest steps of which a few are left, else the smallest */
        for (k = 0; k < p->fast_n; k++) {
            double c = p->fast_step[k] * p->fast_k[k] * ratio[k];
            double left = MAX(abs(rx) / (gx * c), abs(ry) / (gy * c));

            if (left >= POINTER_FAST_MIN ||
                (k == p->fast_n - 1 && left >= 1)) {
                break;
            }
        }
        if (k == p->fast_n) {
            break;
        }
        kx = gx * p->fast_k[k] * ratio[k];
        ky = gy * p->fast_k[k] * ratio[k];
        nx = (int)lround(rx / kx);
        ny = (int)lround(ry / ky);
        n = DIV_ROUND_UP(MAX(abs(nx), abs(ny)), p->fast_step[k]);
        for (i = 1; i <= n; i++) {
            /* spread evenly, so the steps are alike */
            int tx = (int)lround((double)nx * i / n);
            int ty = (int)lround((double)ny * i / n);

            pointer_add_step(b, tx - sx, ty - sy);
            sx = tx;
            sy = ty;
            pointer_add_note(b, *fx + sx * kx, *fy + sy * ky, w, h);
            qemu_input_batch_delay(b, o->step_delay_ms);
            res->steps++;
        }
        *bp = NULL;
        if (!qemu_input_co_run(ctx, b, errp)) {
            return false;
        }
        *bp = qemu_input_batch_new(p->con);
        res->fast_step = MAX(res->fast_step, p->fast_step[k]);
        lx = MAX(0, MIN(w - 1, (int)lround(*fx + nx * kx)));
        ly = MAX(0, MIN(h - 1, (int)lround(*fy + ny * ky)));
        d2 = (double)(lx - *fx) * (lx - *fx) + (double)(ly - *fy) * (ly - *fy);
        follow = pointer_follow_known(p);
        found = pointer_co_find(p->con, ctx, true, gx, gy, lx, ly,
                                pointer_near_r(abs(lx - *fx) + abs(ly - *fy)),
                                follow, &ox, &oy, &sure, &how, &local_err);
        trace_pointer_fast(n, p->fast_step[k], lx, ly, found ? ox : -1,
                           found ? oy : -1);
        /*
         * Far from where the part was meant to end: a look over a busy
         * place, such as a striped title bar, may take something else
         * for the pointer, so another look must find it there too
         */
        if (found &&
            hypot(ox - lx, oy - ly) > MAX(POINTER_FAST_TRUST_PX,
                                          sqrt(d2) * POINTER_FAST_TRUST)) {
            int ox2, oy2;

            res->fast_looks++;
            found = pointer_co_find(p->con, ctx, true, gx, gy, ox, oy,
                                    POINTER_NEAR_PX, follow, &ox2, &oy2, &sure,
                                    &how, &local_err) &&
                    abs(ox2 - ox) <= POINTER_CHECK_CORNER &&
                    abs(oy2 - oy) <= POINTER_CHECK_CORNER;
            trace_pointer_fast_again(ox, oy, found ? ox2 : -1,
                                     found ? oy2 : -1);
            ox = ox2;
            oy = oy2;
        }
        if (!found) {
            if (ctx->cancelled) {
                error_propagate(errp, local_err);
                return false;
            }
            error_free(local_err);
            if (part || o->dragging) {
                /* small steps on from where these should have taken it */
                res->fast_unsure = true;
                pointer_set(p, lx, ly, w, h, QEMU_POINTER_OPEN_LOOP);
                p->check_travel = MAX(p->check_travel, p->check_every);
                *fx = lx;
                *fy = ly;
            } else if (recal && !p->recal_lost_failed) {
                /* it may be in a corner, past where it was meant to go */
                res->fast_lost = true;
                p->recal = true;
            } else {
                p->fast_fails++;
                *blind = true;
            }
            return true;
        }
        res->fast_looks++;
        p->fast_fails = 0;
        p->recal_lost_failed = false;
        pointer_found(p, ox, oy, w, h);
        p->meas_slack = sure ? 2 : POINTER_CHECK_CORNER;
        /* the small steps at the end may lose motion: a click still looks */
        p->check_travel += abs(ox - *fx) + abs(oy - *fy);
        /*
         * how far the steps went along the line, for the next part; an
         * edge may have stopped them short
         */
        edge = ox <= 0 || ox >= w - 1 || oy <= 0 || oy >= h - 1;
        if (d2 > 0) {
            double r = ((double)(ox - *fx) * (lx - *fx) +
                        (double)(oy - *fy) * (ly - *fy)) / d2;

            /*
             * far more or less than the guest's pace and the direction
             * make of it: its mouse speed changed (Mac OS's Mouse
             * control panel), and the small steps are off too
             */
            if (recal && !part &&
                d2 >= POINTER_FAST_RECAL_PX * POINTER_FAST_RECAL_PX &&
                (r > POINTER_FAST_RECAL ||
                 (!edge && r < 1 / POINTER_FAST_RECAL))) {
                res->fast_recal = r;
                p->recal = true;
                return true;
            }
            /* a look may be off by a few px: learn from long parts */
            if (!edge && d2 >= POINTER_FAST_LEARN_PX * POINTER_FAST_LEARN_PX &&
                r <= POINTER_FAST_RECAL && r >= 1 / POINTER_FAST_RECAL) {
                ratio[k] *= r;
            }
        }
        *fx = ox;
        *fy = oy;
    }
    return true;
}

/* Step from the model's position (homing first if needed) to @x, @y */
static bool coroutine_fn pointer_co_open_loop(QemuPointer *p,
                                              QemuInputCtx *ctx,
                                              int x, int y, int w, int h,
                                              const QemuPointerOpts *o,
                                              QemuPointerResult *res,
                                              Error **errp)
{
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    bool valid = pointer_valid(p, w, h);
    int step = MAX(1, o->step_px);
    QemuInputBatch *b;
    double gx, gy, ex, ey, drift;
    int fx, fy, nx, ny, cnx, cny;
    bool meas, corner, stale = false;

    p->way = false;
    switch (o->home) {
    case QEMU_POINTER_HOME_ALWAYS:
        res->homed = true;
        break;
    case QEMU_POINTER_HOME_NEVER:
        if (!valid) {
            error_setg(errp, "pointer position is unknown; move with home "
                       "set to auto or always");
            return false;
        }
        break;
    default:
        /*
         * A natural move trusts an old position: homing would show on
         * the video, and a recording that freezes the guest between
         * tool calls makes every position old.  So does a move with a
         * button held: homing would drag to the corner.
         */
        stale = valid && !o->natural && !o->dragging &&
                now - p->sync_ms > POINTER_STALE_MS;
        res->homed = !valid || stale;
        break;
    }

    /*
     * not with a button held: calibration's trips to the corner would
     * drag what is held there
     */
    if (o->step_auto && o->home != QEMU_POINTER_HOME_NEVER &&
        !o->dragging && (!pointer_cal_valid(p, w, h) || p->recal)) {
        if (!pointer_co_calibrate(p, ctx, w, h, o, res->cal_error,
                                  sizeof(res->cal_error), &res->cal_kept,
                                  errp)) {
            p->known = false;
            return false;
        }
        res->calibrated = true;
        res->homed = true;      /* it left the pointer somewhere else */
    }
    res->cal_guess = pointer_cal_valid(p, w, h) && p->cal_failed;
    if (o->step_auto && pointer_cal_valid(p, w, h) && p->cal_step) {
        step = pointer_auto_step(p);
    }
    gx = pointer_gain(p, w, h, false);
    gy = pointer_gain(p, w, h, true);
    res->step_px = step;
    res->gain_x = gx;
    res->gain_y = gy;
    if (stale && !res->calibrated && o->method == QEMU_POINTER_AUTO &&
        !p->stale_blind) {
        bool found;

        if (!pointer_co_stale_look(p, ctx, w, h, gx, gy, res, &found,
                                   errp)) {
            p->known = false;
            return false;
        }
        res->homed = !found;
    }
    ex = pointer_cal_valid(p, w, h) ? p->err_x : 0;
    ey = pointer_cal_valid(p, w, h) ? p->err_y : 0;
    /* moves from moves add up the gain's error; from the corner they don't */
    drift = x * ex + y * ey;
    if (!res->homed) {
        double chained = p->drift + abs(x - p->x) * ex + abs(y - p->y) * ey;

        /*
         * natural: a trip to the corner would show on the video; a
         * button held: it would drag there; big steps: their looks find
         * where it is
         */
        if (o->home == QEMU_POINTER_HOME_AUTO && !o->natural &&
            !o->dragging && chained > drift + POINTER_DRIFT_SLACK &&
            !pointer_fast_want(p, o, p->x, p->y, x, y, w, h, gx, gy, step)) {
            res->homed = true;
        } else {
            drift = chained;
        }
    }

    b = qemu_input_batch_new(p->con);
    if (res->homed) {
        pointer_add_homing(b, w, h, -1, MIN(gx, gy), o->step_delay_ms);
        fx = fy = 0;
    } else {
        fx = p->x;
        fy = p->y;
    }
    corner = res->homed;
    if (pointer_fast_want(p, o, fx, fy, x, y, w, h, gx, gy, step)) {
        bool blind;

        if (!pointer_co_fast(p, ctx, &b, &fx, &fy, x, y, w, h, gx, gy, step,
                             o, res, &blind, errp)) {
            qemu_input_batch_free(b);
            p->known = false;
            return false;
        }
        if (res->fast_recal || res->fast_lost) {
            qemu_input_batch_free(b);   /* the caller measures again */
            res->method = QEMU_POINTER_OPEN_LOOP;
            return true;
        }
        if (blind) {
            /* the corner is a place it knows: small steps from there */
            res->fast_blind = res->homed = corner = true;
            pointer_add_homing(b, w, h, -1, MIN(gx, gy), o->step_delay_ms);
            fx = fy = 0;
            drift = x * ex + y * ey;
        } else if (res->fast_looks) {
            corner = false;     /* the last look found it */
            drift = abs(x - fx) * ex + abs(y - fy) * ey;
        }
    }
    /*
     * The guest moves the pointer gx, gy px per count, so it lands on
     * the nearest pixel it can reach
     */
    nx = (int)lround((x - fx) / gx);
    ny = (int)lround((y - fy) / gy);
    x = MAX(0, MIN(w - 1, (int)lround(fx + nx * gx)));
    y = MAX(0, MIN(h - 1, (int)lround(fy + ny * gy)));
    /*
     * a plain move's counts add up, for a look to check the gain; not
     * to an edge, where the guest may stop the pointer short
     */
    meas = !o->natural && !o->dragging && (corner || p->meas) &&
           !(nx && (x == 0 || x == w - 1)) && !(ny && (y == 0 || y == h - 1));
    cnx = nx;
    cny = ny;
    if (o->natural && (nx || ny)) {
        unsigned looks = p->looks;
        bool look = o->look && o->method == QEMU_POINTER_AUTO;
        double leg = hypot(x - fx, y - fy);
        int run = abs(x - fx) + abs(y - fy);
        bool ok = true, looked = false;

        if (res->homed) {
            p->unseen = 0;      /* it starts from the corner */
        }
        /*
         * the looks on the way plan on this screen: before the first
         * move, or after the guest changed its mode, lemu knew another
         */
        p->fb_w = w;
        p->fb_h = h;
        p->way = look && !o->dragging;
        if (p->way && pointer_way_look(p, leg, run, false)) {
            ok = pointer_co_glide_look(p, ctx, &b, fx, fy, x, y, gx, gy,
                                       step, o, res, &x, &y, errp);
            looked = true;
        } else if (look && o->dragging && pointer_way_look(p, leg, run, true)) {
            ok = pointer_co_held_look(p, ctx, &b, fx, fy, x, y, gx, gy, step,
                                      o, res, &x, &y, errp);
            looked = true;
        }
        if (!ok) {
            p->known = false;
            return false;
        }
        if (looked) {
            if (p->looks != looks) {
                /* from where it last saw the pointer */
                fx = p->x;
                fy = p->y;
                drift = 0;
            }
        } else {
            PointerGlide g;

            pointer_glide_init(&g, b, fx, fy, x, y, nx, ny, gx, gy, step,
                               pointer_fast_tick(p), w, h, o, false);
            pointer_glide_run(&g, g.pp.ms, true);
            res->steps += g.moves;
        }
        nx = ny = 0;
    }
    if (corner && nx && ny > 0) {
        /*
         * from the top-left corner: down the left edge first, then
         * across.  A diagonal start crosses the first menu title, and
         * GEM opens a menu on hover.
         */
        int delay = pointer_line_delay(p, w, h, step, o);

        res->steps += pointer_add_line(b, 0, ny, step, false, delay,
                                       x - nx * gx, y - ny * gy, gx, gy,
                                       w, h);
        res->steps += pointer_add_line(b, nx, 0, step, false, delay,
                                       x - nx * gx, y, gx, gy, w, h);
    } else {
        res->steps += pointer_add_line(b, nx, ny, step,
                                       pointer_split(p, w, h, step),
                                       pointer_line_delay(p, w, h, step, o),
                                       x - nx * gx, y - ny * gy, gx, gy,
                                       w, h);
    }
    if (!qemu_input_co_run(ctx, b, errp)) {
        p->known = false;
        return false;
    }
    if (meas && corner) {
        pointer_meas_start(p, 0, 0, 2);
    }
    pointer_set(p, x, y, w, h, QEMU_POINTER_OPEN_LOOP);
    if (meas) {
        p->meas = true;
        p->meas_nx += cnx;
        p->meas_ny += cny;
        p->meas_ax += abs(cnx);
        p->meas_ay += abs(cny);
    }
    p->drift = drift;
    p->check_travel += abs(x - fx) + abs(y - fy);
    p->unseen = (corner ? 0 : p->unseen) + abs(x - fx) + abs(y - fy);
    res->method = QEMU_POINTER_OPEN_LOOP;
    return true;
}

/*
 * A look found the pointer @off px from where it should be, after
 * @travel px of open loop moves since the last look (both across plus
 * down).  A guest that is
 * busy, as X with xeyes running, may lose big steps much more than
 * small ones: then halve the step, or more as more was lost, down to
 * POINTER_CAP_MIN counts.  After POINTER_CAP_CLEAN looks in a row that
 * find little lost, double it again, up to the calibrated step: the
 * guest may be less busy now.
 */
static void pointer_cap_step(QemuPointer *p, int travel, int off)
{
    int cur = pointer_auto_step(p);

    if (!p->cal_step || travel < POINTER_CHECK_MIN) {
        return;
    }
    if (off > travel * POINTER_CAP_LOSS + POINTER_CHECK_CORNER) {
        p->cap_clean = 0;
        double kept = 1 - MIN(1.0, (double)off / travel);

        /* fewer steps a second first, then smaller ones */
        if (!p->tick_slow) {
            p->tick_slow = true;
        } else if (cur > POINTER_CAP_MIN) {
            p->step_cap = MAX(POINTER_CAP_MIN,
                              MIN(cur / 2, (int)(cur * kept)));
        }
    } else if ((p->step_cap || p->tick_slow) &&
               off <= travel * POINTER_CAP_LOSS / 3 + POINTER_CHECK_SLACK &&
               ++p->cap_clean >= POINTER_CAP_CLEAN) {
        p->cap_clean = 0;
        if (p->step_cap) {
            p->step_cap = p->step_cap * 2 >= p->cal_step ? 0
                                                         : p->step_cap * 2;
        } else {
            p->tick_slow = false;
        }
    }
}

/*
 * Travel of the plain moves since the pointer was at a known place, in
 * px, on axis @a (1: down), as lemu meant it; 0 if a look cannot check
 * the gain by it: too short, or back and forth
 */
static double pointer_meas_px(QemuPointer *p, int a)
{
    int n = a ? p->meas_ny : p->meas_nx;
    int all = a ? p->meas_ay : p->meas_ax;
    double px = fabs(n * (a ? p->gain_y : p->gain_x));

    return p->meas && px >= POINTER_GAIN_LEARN_PX && abs(n) * 10 >= all * 9 ?
           px : 0;
}

/* A look now could check the gain */
static bool pointer_gain_unsure(QemuPointer *p, int w, int h)
{
    return pointer_cal_valid(p, w, h) && p->cal_step && !p->gain_sure &&
           p->gain_looks < POINTER_GAIN_LOOKS &&
           (pointer_meas_px(p, 0) > 0 || pointer_meas_px(p, 1) > 0);
}

/*
 * A sure look found the pointer at @fx, @fy after plain moves alone
 * since a known place: does the gain agree with how far it went?
 * Calibration may measure a guest that speeds the pointer up just then
 * (X that merges packets while busy), and then each move falls short,
 * or goes too far, by a part of its length.  A look that agrees makes
 * the gain sure.  Two looks in a row that disagree, but agree with
 * each other, set it to what the last saw, across and down alike, as
 * speeding up does; a guest that loses motion in one place (X busy over
 * a window) seldom shows the same in two.  At most POINTER_GAIN_LOOKS
 * looks.  True if the gain changed.
 */
static bool pointer_gain_check(QemuPointer *p, int fx, int fy, int w, int h,
                               QemuPointerResult *res)
{
    double r[2] = { 0, 0 }, px[2], sum = 0, ratio = 0, least = 0, tol;
    double seen, f, err;
    int a, n = 0;

    if (!pointer_gain_unsure(p, w, h)) {
        return false;
    }
    for (a = 0; a < 2; a++) {
        int got = a ? fy - p->meas_y : fx - p->meas_x;
        int at = a ? fy : fx, lim = a ? h : w;

        px[a] = pointer_meas_px(p, a);
        if (!px[a] || at <= 0 || at >= lim - 1) {
            continue;
        }
        r[a] = got / ((a ? p->meas_ny : p->meas_nx) *
                      (a ? p->gain_y : p->gain_x));
        ratio += r[a] * px[a];
        sum += px[a];
        least = n ? MIN(least, px[a]) : px[a];
        n++;
    }
    if (!n) {
        return false;
    }
    ratio /= sum;
    /* what the looks see, at both ends, on the shorter axis checked */
    tol = POINTER_GAIN_AGREE + (p->meas_slack + 2) / least;
    trace_pointer_gain_check((int)lround(ratio * 1000),
                             (int)lround(tol * 1000), n);
    if (n == 2 && fabs(r[0] - r[1]) > 2 * tol) {
        return false;           /* not as speeding up does */
    }
    if (fabs(ratio - 1) <= tol) {
        p->gain_sure = true;
        p->meas_g = 0;
        return false;
    }
    if (ratio < 1 / POINTER_GAIN_FIX_MAX || ratio > POINTER_GAIN_FIX_MAX) {
        p->meas_g = 0;          /* more than a calibration gets wrong */
        return false;
    }
    seen = ratio * p->gain_x;
    if (!p->meas_g || fabs(seen / p->meas_g - 1) > tol) {
        p->meas_g = seen;
        return false;
    }
    /*
     * what the last look saw: the guest may change as it gets less
     * busy; a simple fraction if it is one
     */
    f = seen;
    err = (p->meas_slack + 2) / least / 2;
    for (a = 1; a <= 4; a++) {
        double q = (double)lround(f * a) / a;

        if (q > 0 && fabs(q / f - 1) <= POINTER_GAIN_SNAP) {
            f = q;
            err = 0;
            break;
        }
    }
    f /= p->gain_x;
    res->gain_was = p->gain_x;
    p->gain_x = MAX(POINTER_GAIN_MIN, MIN(POINTER_GAIN_MAX, p->gain_x * f));
    p->gain_y = MAX(POINTER_GAIN_MIN, MIN(POINTER_GAIN_MAX, p->gain_y * f));
    p->err_x = p->err_y = err;
    p->meas_g = 0;
    /* the looks found a gain off, not motion lost */
    p->step_cap = p->cap_clean = 0;
    p->tick_slow = false;
    res->gain_x = p->gain_x;
    res->gain_y = p->gain_y;
    trace_pointer_gain_fix((int)lround(res->gain_was * 1000),
                           (int)lround(p->gain_x * 1000),
                           (int)lround(p->gain_y * 1000));
    return true;
}

/*
 * Open loop, before a click at @x, @y: after long travel, find the
 * pointer on the screen and hop to @x, @y if it is off, or with !@hop
 * just learn where it is.  Some guests
 * lose part of the motion while they are busy (X over a window), so the
 * idea of where the pointer is drifts.  Each hop also shows how far a
 * count moves there just now, for the next hop.  Checks that find the
 * pointer where it should be come further apart, so a guest that loses
 * nothing is seldom checked.  If the pointer cannot be found, the click
 * goes where it is thought to be and @res says why.  On a guest that
 * takes steps of one count only, a first look that finds it far from
 * where the gain put it, more than POINTER_RECAL_MISS of the way since
 * the last look found it, and a look after a failed calibration that
 * finds it off at all, make the next move measure again: the gain is
 * wrong.
 */
#define POINTER_RECAL_MISS_PX   48
#define POINTER_CAL_TRIES       3       /* failed calibrations in a row */
#define POINTER_RECAL_MISS      0.4

static bool coroutine_fn pointer_co_check(QemuPointer *p, QemuInputCtx *ctx,
                                          int x, int y, int w, int h,
                                          bool hop,
                                          const QemuPointerOpts *o,
                                          QemuPointerResult *res,
                                          Error **errp)
{
    double gx = pointer_gain(p, w, h, false);
    double gy = pointer_gain(p, w, h, true);
    int step = MAX(1, o->step_px), px = 0, py = 0, pnx = 0, pny = 0, round;
    int travel, unseen;
    bool unsure, gain_unsure;

    if (!o->check || !pointer_valid(p, w, h) ||
        p->method != QEMU_POINTER_OPEN_LOOP || p->way) {
        return true;
    }
    /*
     * a look now may tell whether the gain calibration measured is
     * right; after a failed calibration, every move looks
     */
    gain_unsure = pointer_gain_unsure(p, w, h);
    unsure = gain_unsure || (p->cal_failed && pointer_cal_valid(p, w, h));
    if (o->check_unsure ? !unsure :
        !unsure && p->check_travel < p->check_every) {
        return true;
    }
    if (o->step_auto && pointer_cal_valid(p, w, h) && p->cal_step) {
        step = pointer_auto_step(p);
    }
    travel = p->check_travel;
    unseen = p->unseen;
    p->check_travel = 0;
    if (gain_unsure) {
        p->gain_looks++;
    }
    for (round = 0; round < POINTER_CHECK_ROUNDS; round++) {
        Error *local_err = NULL;
        QemuInputBatch *b;
        const char *how;
        bool sure;
        int fx, fy, nx, ny;

        g_autofree uint8_t *follow = pointer_follow_known(p);

        if (!pointer_co_find(p->con, ctx, true, gx, gy, p->x, p->y,
                             round ? 0 : pointer_near_r(p->unseen), follow,
                             &fx, &fy, &sure,
                             &how, &local_err)) {
            if (ctx->cancelled) {
                error_propagate(errp, local_err);
                return false;
            }
            if (!o->check_unsure) {     /* a move did not ask to look */
                g_strlcpy(res->check_error, error_get_pretty(local_err),
                          sizeof(res->check_error));
            }
            error_free(local_err);
            if (gain_unsure) {
                p->gain_looks = POINTER_GAIN_LOOKS;     /* no use */
            }
            if (o->check_unsure) {
                p->check_travel = travel;   /* a click still looks */
            }
            break;
        }
        p->fast_fails = 0;              /* looks work here */
        if (!round && p->known && pointer_cal_valid(p, w, h)) {
            double miss = hypot(fx - p->x, fy - p->y);

            /*
             * a guest that takes bigger steps may have lost them: smaller
             * steps, below, are for that
             */
            if (p->cal_failed ? miss > POINTER_CHECK_CORNER &&
                                p->cal_fails < POINTER_CAL_TRIES :
                p->cal_step == 1 && miss > POINTER_RECAL_MISS_PX &&
                miss > unseen * POINTER_RECAL_MISS) {
                p->recal = true;
                res->recal_miss = (int)lround(miss);
            }
        }
        if (!round && sure && pointer_gain_check(p, fx, fy, w, h, res)) {
            gx = p->gain_x;
            gy = p->gain_y;
        } else if (!round && o->step_auto && p->cal_step) {
            /* a guest that lost much: smaller steps, also to hop */
            pointer_cap_step(p, travel, abs(fx - x) + abs(fy - y));
            step = MIN(step, pointer_auto_step(p));
        }
        if (!sure && abs(fx - x) <= POINTER_CHECK_CORNER &&
            abs(fy - y) <= POINTER_CHECK_CORNER) {
            res->checked = true;    /* close enough, as far as it can tell */
            if (!p->meas) {         /* a hop moved it: count from here */
                pointer_meas_start(p, p->x, p->y, POINTER_CHECK_CORNER);
            }
            break;
        }
        if (!hop) {
            res->checked = res->check_stayed = true;
            res->check_dx = fx - x;
            res->check_dy = fy - y;
            pointer_found(p, fx, fy, w, h);
            p->meas_slack = sure ? 2 : POINTER_CHECK_CORNER;
            break;
        }
        if (!round) {
            res->checked = true;
            res->check_dx = fx - x;
            res->check_dy = fy - y;
        } else {
            /* how far the last hop went: a count's px here, just now */
            if (abs(pnx) >= 4 && (fx - px) * pnx > 0) {
                gx = MAX(gx / 4, MIN(gx * 2, (double)(fx - px) / pnx));
            }
            if (abs(pny) >= 4 && (fy - py) * pny > 0) {
                gy = MAX(gy / 4, MIN(gy * 2, (double)(fy - py) / pny));
            }
        }
        pointer_found(p, fx, fy, w, h);
        p->meas_slack = sure ? 2 : POINTER_CHECK_CORNER;
        if (abs(fx - x) <= POINTER_CHECK_SLACK &&
            abs(fy - y) <= POINTER_CHECK_SLACK) {
            break;
        }
        nx = (int)lround((x - fx) / gx);
        ny = (int)lround((y - fy) / gy);
        px = fx;
        py = fy;
        pnx = nx;
        pny = ny;
        b = qemu_input_batch_new(p->con);
        res->steps += pointer_add_line(b, nx, ny, step,
                                       pointer_split(p, w, h, step),
                                       pointer_line_delay(p, w, h, step, o),
                                       fx, fy, gx, gy, w, h);
        qemu_input_batch_delay(b, POINTER_SETTLE_MS);
        if (!qemu_input_co_run(ctx, b, errp)) {
            p->known = false;
            return false;
        }
        pointer_set(p, MAX(0, MIN(w - 1, (int)lround(fx + pnx * gx))),
                    MAX(0, MIN(h - 1, (int)lround(fy + pny * gy))), w, h,
                    QEMU_POINTER_OPEN_LOOP);
    }
    if (!res->checked) {
        return true;
    }
    if (abs(res->check_dx) <= POINTER_CHECK_SLACK &&
        abs(res->check_dy) <= POINTER_CHECK_SLACK) {
        if (++p->check_clean >= 3) {
            p->check_every = MIN(POINTER_CHECK_MAX, p->check_every * 2);
            p->check_clean = 0;
        }
    } else {
        p->check_clean = 0;
        p->check_every = MAX(POINTER_CHECK_MIN, p->check_every / 2);
    }
    return true;
}

void qemu_pointer_stir(QemuConsole *con)
{
    QemuPointer *p = pointer_find(con, false);

    if (p) {
        p->stirred = true;
    }
}

bool coroutine_fn qemu_pointer_co_check(QemuConsole *con, QemuInputCtx *ctx,
                                        const QemuPointerOpts *o,
                                        QemuPointerResult *res,
                                        Error **errp)
{
    QemuPointer *p = pointer_find(con, true);
    int w = qemu_console_get_width(con, 0);
    int h = qemu_console_get_height(con, 0);
    bool ok;

    memset(res, 0, sizeof(*res));
    res->method = p->method;
    /* where the caller aimed, or where the pointer went */
    ok = pointer_co_check(p, ctx, p->x, p->y, w, h, p->aimed, o, res, errp);
    res->known = p->known;
    res->x = p->x;
    res->y = p->y;
    return ok;
}

static bool cursor_equal(const QemuCursorState *a, const QemuCursorState *b)
{
    return a->x == b->x && a->y == b->y && a->visible == b->visible &&
           a->shape == b->shape;
}

/*
 * Sleep until the card's cursor moves away from @old and settles: holds
 * still for one poll.  A new image, or a cursor shown or hidden, must
 * hold still longer, since the guest may load the image first and move
 * it later.  NT 3.51 on the G364 loads it, then waits for the next frame
 * (every 30 ms) before it moves it.
 */
static bool coroutine_fn pointer_co_await_cursor(QemuPointer *p,
                                                 QemuInputCtx *ctx,
                                                 const QemuCursorState *old,
                                                 QemuCursorState *cs)
{
    bool moved = false;
    int waited = 0, still = 0;

    for (;;) {
        QemuCursorState prev = *cs;
        bool image;

        qemu_co_sleep_ns_wakeable(&ctx->sleep, QEMU_CLOCK_REALTIME,
                                  POINTER_POLL_MS * SCALE_MS);
        if (ctx->cancelled) {
            return false;
        }
        waited += POINTER_POLL_MS;
        qemu_console_hw_cursor_state(p->con, cs);
        still = cursor_equal(&prev, cs) ? still + POINTER_POLL_MS : 0;
        image = cs->shape != old->shape || cs->visible != old->visible;
        if (moved &&
            still >= (image ? POINTER_IMAGE_HOLD_MS : POINTER_POLL_MS)) {
            break;          /* moved, then held still */
        }
        if (!cursor_equal(old, cs)) {
            moved = true;
        }
        if (waited >= (moved && image ? POINTER_IMAGE_SETTLE_MS :
                                        POINTER_SETTLE_MS)) {
            break;
        }
    }
    return moved;
}

/*
 * Natural motion: wait until @deadline_ms (one tick after the step) and
 * until the cursor has moved, so the steps come at an even pace and the
 * video shows the same number of them in every frame
 */
static bool coroutine_fn pointer_co_await_tick(QemuPointer *p,
                                               QemuInputCtx *ctx,
                                               const QemuCursorState *old,
                                               QemuCursorState *cs,
                                               int64_t deadline_ms)
{
    int64_t give_up = deadline_ms + POINTER_SETTLE_MS;

    for (;;) {
        int64_t now;

        qemu_co_sleep_ns_wakeable(&ctx->sleep, QEMU_CLOCK_REALTIME,
                                  2 * SCALE_MS);
        if (ctx->cancelled) {
            return false;
        }
        qemu_console_hw_cursor_state(p->con, cs);
        if (cs->shape != old->shape || cs->visible != old->visible) {
            /* a new image: let it settle as after any step */
            return pointer_co_await_cursor(p, ctx, old, cs);
        }
        now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        if (now >= deadline_ms && !cursor_equal(old, cs)) {
            return true;
        }
        if (now >= give_up) {
            return false;
        }
    }
}

/*
 * Push the pointer into the bottom-right corner (@dir 1) or the top-left
 * one (@dir -1) until the card's cursor stays put, so a guest that scales
 * mouse motion down gets there too.  @cs is where the cursor ends.
 */
static bool coroutine_fn pointer_co_corner_cursor(QemuPointer *p,
                                                  QemuInputCtx *ctx,
                                                  int w, int h, int dir,
                                                  const QemuPointerOpts *o,
                                                  QemuCursorState *cs,
                                                  Error **errp)
{
    int i;

    qemu_console_hw_cursor_state(p->con, cs);
    for (i = 0; i < POINTER_HOME_ROUNDS; i++) {
        QemuInputBatch *b = qemu_input_batch_new(p->con);
        QemuCursorState old = *cs;

        pointer_add_homing(b, w, h, dir, 1.0, o->step_delay_ms);
        if (!qemu_input_co_run(ctx, b, errp)) {
            return false;
        }
        if (!pointer_co_await_cursor(p, ctx, &old, cs)) {
            break;
        }
    }
    if (ctx->cancelled) {
        error_setg(errp, "cancelled");
        return false;
    }
    return true;
}

/* The hotspot of @cs, seen in the bottom-right corner of a @w x @h screen */
static void pointer_corner_hot(const QemuCursorState *cs, int w, int h,
                               PointerHot *hot)
{
    hot->shape = cs->shape;
    hot->x = (w - 1) - cs->x;
    hot->y = (h - 1) - cs->y;
    if (hot->x < 0 || hot->x >= MAX(cs->w, 1) ||
        hot->y < 0 || hot->y >= MAX(cs->h, 1)) {
        hot->x = hot->y = 0;
    }
}

/*
 * Learn the hotspot of the cursor image in the bottom-right corner:
 * guests clamp the hotspot to the last pixel, so there it shows how far
 * the hotspot is from the image's corner.
 *
 * A guest that keeps the whole image on the screen (Solaris's m64
 * driver at the bottom) leaves the image's last row or column on the
 * edge, whatever the hotspot: there the corner shows nothing.  Then the
 * top-left corner does, if the guest lets the image go past the screen
 * there by the hotspot, as cards with an offset into the image do; else
 * the hotspot is taken as 0 on that axis.  If the top-left corner has
 * another image, only that image's hotspot is learnt, and the pointer
 * stays there: the closed loop measures the other image on the way.
 */
static bool coroutine_fn pointer_co_home_hot(QemuPointer *p, QemuInputCtx *ctx,
                                             int w, int h,
                                             const QemuPointerOpts *o,
                                             QemuCursorState *cs,
                                             PointerHot *hot, Error **errp)
{
    QemuCursorState tl;
    bool edge_x, edge_y;

    if (!pointer_co_corner_cursor(p, ctx, w, h, 1, o, cs, errp)) {
        return false;
    }
    pointer_corner_hot(cs, w, h, hot);
    edge_x = cs->w > 1 && cs->x + cs->w == w;
    edge_y = cs->h > 1 && cs->y + cs->h == h;
    if (!edge_x && !edge_y) {
        pointer_hot_set(p, hot, "bottom-right corner");
        return true;
    }

    if (!pointer_co_corner_cursor(p, ctx, w, h, -1, o, &tl, errp)) {
        return false;
    }
    if (tl.shape != cs->shape) {
        hot->shape = tl.shape;
        edge_x = edge_y = true;
    }
    if (edge_x) {
        hot->x = tl.x < 0 && -tl.x < MAX(tl.w, 1) ? -tl.x : 0;
    }
    if (edge_y) {
        hot->y = tl.y < 0 && -tl.y < MAX(tl.h, 1) ? -tl.y : 0;
    }
    *cs = tl;
    pointer_hot_set(p, hot, "top-left corner");
    return true;
}

/*
 * Could the guest have stopped the pointer short at the screen's edge
 * on the step @sx, @sy that ended in the cursor image @cs?  The pointer
 * is somewhere in the image.
 */
static bool pointer_maybe_at_edge(const QemuCursorState *cs, int sx, int sy,
                                  int w, int h)
{
    return (sx < 0 && cs->x <= 0) ||
           (sx > 0 && cs->x + MAX(cs->w, 1) >= w) ||
           (sy < 0 && cs->y <= 0) ||
           (sy > 0 && cs->y + MAX(cs->h, 1) >= h);
}

/*
 * The step @sx, @sy took the pointer from where @old showed it, with
 * the hotspot @from, to where the guest shows another cursor image,
 * @cs, whose hotspot is not known: the guest loaded that image for the
 * window the pointer went into.  The image moved by the step plus the
 * difference of the two hotspots, so the hotspot is known once it is
 * known how far the step alone went.  Send the step again until the
 * image is the same twice in a row, which shows that, or a known one;
 * then each image on the way gets its hotspot.  Near the screen's
 * edges, where a step may go less far, it learns nothing.  Returns 1
 * with @hot set if the image at the end has a known hotspot, 0 if not,
 * -1 on error.
 */
static int coroutine_fn pointer_co_learn_hot(QemuPointer *p, QemuInputCtx *ctx,
                                             const QemuCursorState *old,
                                             const PointerHot *from,
                                             int sx, int sy, int w, int h,
                                             QemuCursorState *cs,
                                             PointerHot *hot,
                                             QemuPointerResult *res,
                                             Error **errp)
{
    QemuCursorState on[POINTER_PROBES + 1];     /* the image after each step */
    int x0 = old->x + from->x, y0 = old->y + from->y;
    int n = 1, dx = 0, dy = 0, i;
    bool learn = false;
    PointerHot k;

    on[0] = *cs;
    for (;;) {
        QemuInputBatch *b;

        if (pointer_maybe_at_edge(cs, sx, sy, w, h)) {
            break;
        }
        if (n > 1 && cs->shape == on[n - 2].shape) {
            /* the same image twice: it went as far as the pointer */
            dx = cs->x - on[n - 2].x;
            dy = cs->y - on[n - 2].y;
            learn = true;
            break;
        }
        if (n > 1 && pointer_hot_get(p, cs->shape, &k)) {
            /* a known image: @n equal steps took the pointer here */
            dx = cs->x + k.x - x0;
            dy = cs->y + k.y - y0;
            learn = !(dx % n) && !(dy % n);
            dx /= n;
            dy /= n;
            break;
        }
        if (n > POINTER_PROBES) {
            break;
        }
        b = qemu_input_batch_new(p->con);
        pointer_add_step(b, sx, sy);
        if (!qemu_input_co_run(ctx, b, errp)) {
            return -1;
        }
        res->steps++;
        if (!pointer_co_await_cursor(p, ctx, &on[n - 1], cs)) {
            if (ctx->cancelled) {
                error_setg(errp, "cancelled");
                return -1;
            }
            return 0;
        }
        trace_pointer_cursor(qemu_console_get_index(p->con), sx, sy,
                             cs->x, cs->y, cs->visible, cs->shape);
        if (!cs->visible) {
            return 0;
        }
        on[n++] = *cs;
    }

    /* the pointer went @dx, @dy with each step: measure each new image */
    for (i = 0; learn && i < n; i++) {
        PointerHot m = {
            .shape = on[i].shape,
            .x = x0 + (i + 1) * dx - on[i].x,
            .y = y0 + (i + 1) * dy - on[i].y,
        };

        if (pointer_hot_get(p, m.shape, &k)) {
            continue;
        }
        if (m.x < 0 || m.x >= MAX(on[i].w, 1) ||
            m.y < 0 || m.y >= MAX(on[i].h, 1)) {
            trace_pointer_hotspot(qemu_console_get_index(p->con), m.shape,
                                  m.x, m.y, "outside the image: dropped");
            continue;
        }
        pointer_hot_set(p, &m, "step sent again");
    }
    return pointer_hot_get(p, cs->shape, hot) ? 1 : 0;
}

/* Closed loop: px a count moves on @axis in steps of @m counts, if seen */
static double pointer_step_gain_seen(QemuPointer *p, int axis, int m)
{
    int i;

    /* the nearest size seen, the smaller one first */
    for (i = 0; i < POINTER_LOOP_CAP; i++) {
        if (m - i >= 1 && p->step_gain[axis][m - i] > 0) {
            return p->step_gain[axis][m - i];
        }
        if (m + i <= POINTER_LOOP_CAP && p->step_gain[axis][m + i] > 0) {
            return p->step_gain[axis][m + i];
        }
    }
    return 0;
}

static double pointer_step_gain(QemuPointer *p, int axis, int m)
{
    double g = pointer_step_gain_seen(p, axis, m);

    if (!g) {
        g = pointer_step_gain_seen(p, !axis, m);
    }
    return g ? g : 1.0;
}

/*
 * Closed loop, natural motion: the step that moves the pointer nearest
 * to @dx, @dy px away, from how far steps of each size moved it
 */
static void pointer_plan_step(QemuPointer *p, int dx, int dy,
                              int *sx, int *sy)
{
    int major = abs(dy) > abs(dx);
    int e = major ? abs(dy) : abs(dx);
    double best_err = e;
    int best = 0, m, minor;

    for (m = 1; m <= POINTER_LOOP_CAP; m++) {
        double err = fabs(m * pointer_step_gain(p, major, m) - e);

        if (err < best_err) {
            best_err = err;
            best = m;
        }
    }
    minor = clamp_step((int)lround((major ? dx : dy) /
                                   pointer_step_gain(p, !major, best)),
                       best);
    *sx = major ? minor : (dx > 0 ? best : -best);
    *sy = major ? (dy > 0 ? best : -best) : minor;
    if (!best) {
        *sx = *sy = 0;
    }
}

/*
 * Closed loop: remember that the step @sx, @sy moved the cursor by
 * @mx, @my px; @edge_x, @edge_y: it ended at the edge, which may have
 * stopped it
 */
static void pointer_learn_step(QemuPointer *p, int sx, int sy, int mx,
                               int my, bool edge_x, bool edge_y)
{
    int m = MAX(abs(sx), abs(sy));
    int n[2] = { sx, sy }, moved[2] = { mx, my };
    bool edge[2] = { edge_x, edge_y };
    int a;

    if (m < 1 || m > POINTER_LOOP_CAP) {
        return;
    }
    for (a = 0; a < 2; a++) {
        double g = n[a] ? (double)moved[a] / n[a] : 0;

        /* a count or two moves the pointer too little to tell */
        if (edge[a] || abs(n[a]) < MIN(2, m) || g < POINTER_GAIN_MIN ||
            g > POINTER_GAIN_MAX) {
            continue;
        }
        p->step_gain[a][m] = g;
    }
}

static bool coroutine_fn pointer_co_closed_loop(QemuPointer *p,
                                                QemuInputCtx *ctx,
                                                int x, int y, int w, int h,
                                                const QemuPointerOpts *o,
                                                QemuPointerResult *res,
                                                Error **errp)
{
    int capx = POINTER_LOOP_CAP, capy = POINTER_LOOP_CAP;
    int stuck = 0, homings = 0, glide_ms = 0, limit;
    int overshot = 0, crossed[2] = { 0, 0 };
    int64_t glide_start = 0;
    QemuCursorState cs;
    PointerHot hot;
    bool hot_known, plan = o->natural, settled[2] = { false, false };
    bool solo = false;
    PointerPath pp;
    int i;

    qemu_console_hw_cursor_state(p->con, &cs);
    hot_known = pointer_cursor_hot(p, &cs, &hot);
    if (!hot_known || o->home == QEMU_POINTER_HOME_ALWAYS) {
        if (!pointer_co_home_hot(p, ctx, w, h, o, &cs, &hot, errp)) {
            return false;
        }
        hot_known = true;
        homings++;
        res->homed = true;
    }
    if (o->natural) {
        /* steer toward a point that moves along the hand's path */
        pointer_path_plan(&pp, cs.x + hot.x, cs.y + hot.y, x, y, w, h, o,
                          false);
        glide_ms = pp.ms;
        glide_start = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    }
    limit = POINTER_LOOP_MAX + glide_ms / POINTER_GLIDE_TICK_MS;

    for (i = 0; i < limit; i++) {
        int tx = x, ty = y, dx, dy;
        QemuCursorState old = cs;
        PointerHot from = hot;
        QemuInputBatch *b;
        int sx, sy, ndx, ndy, r;
        int64_t tick_end;

        if (glide_ms) {
            int64_t t = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - glide_start;

            if (t < glide_ms) {
                pointer_path_at_px(&pp, t, &tx, &ty);
            } else {
                glide_ms = 0;       /* the rest as without it */
            }
        }
        dx = pointer_off(&cs, tx, cs.x + hot.x, cs.w);
        dy = pointer_off(&cs, ty, cs.y + hot.y, cs.h);
        if (settled[0]) {
            dx = 0;
        }
        if (settled[1]) {
            dy = 0;
        }
        if (!dx && !dy && (tx != x || ty != y)) {
            /* on the path: wait for the path to move on */
            qemu_co_sleep_ns_wakeable(&ctx->sleep, QEMU_CLOCK_REALTIME,
                                      POINTER_GLIDE_TICK_MS * SCALE_MS);
            if (ctx->cancelled) {
                error_setg(errp, "cancelled");
                p->known = false;
                return false;
            }
            continue;
        }
        if (!dx && !dy) {
            if (settled[0] || settled[1]) {
                /* as near as a count goes: say where it is */
                pointer_set(p, settled[0] ? cs.x + hot.x : x,
                            settled[1] ? cs.y + hot.y : y, w, h,
                            QEMU_POINTER_CLOSED_LOOP);
            } else {
                pointer_set(p, x, y, w, h, QEMU_POINTER_CLOSED_LOOP);
            }
            res->method = QEMU_POINTER_CLOSED_LOOP;
            res->hot_guess = !hot_known;
            return true;
        }
        if (plan) {
            /*
             * natural: a step the guest moves as far as the path wants,
             * as far as it is known how the guest speeds steps up
             */
            pointer_plan_step(p, dx, dy, &sx, &sy);
            if (!sx && !sy) {
                if (glide_ms) {
                    /* closer than a count moves: let the path move on */
                    qemu_co_sleep_ns_wakeable(&ctx->sleep,
                                              QEMU_CLOCK_REALTIME,
                                              POINTER_GLIDE_TICK_MS *
                                              SCALE_MS);
                    if (ctx->cancelled) {
                        error_setg(errp, "cancelled");
                        p->known = false;
                        return false;
                    }
                    continue;
                }
                plan = false;
            }
        }
        if (!plan) {
            sx = clamp_step(pointer_off_counts(&cs, dx, cs.w), capx);
            sy = clamp_step(pointer_off_counts(&cs, dy, cs.h), capy);
            if (solo && sx && abs(sx) <= 1 && abs(sy) <= 1) {
                sy = 0;         /* one axis at a time, see below */
            }
        }
        b = qemu_input_batch_new(p->con);
        pointer_add_step(b, sx, sy);
        tick_end = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                   POINTER_GLIDE_TICK_MS;
        if (!qemu_input_co_run(ctx, b, errp)) {
            p->known = false;
            return false;
        }
        res->steps++;
        if (!(glide_ms ? pointer_co_await_tick(p, ctx, &old, &cs, tick_end)
                       : pointer_co_await_cursor(p, ctx, &old, &cs))) {
            if (ctx->cancelled) {
                error_setg(errp, "cancelled");
                return false;
            }
            if (++stuck >= 3) {
                break;
            }
            continue;
        }
        stuck = 0;
        trace_pointer_cursor(qemu_console_get_index(p->con), sx, sy,
                             cs.x, cs.y, cs.visible, cs.shape);
        if (cs.visible) {
            pointer_note(p->con, MAX(0, MIN(w - 1, cs.x + hot.x)),
                         MAX(0, MIN(h - 1, cs.y + hot.y)));
        }
        if (cs.shape == old.shape && cs.visible && old.visible) {
            int hx = cs.x + hot.x, hy = cs.y + hot.y;

            pointer_learn_step(p, sx, sy, cs.x - old.x, cs.y - old.y,
                               hx <= 0 || hx >= w - 1,
                               hy <= 0 || hy >= h - 1);
        }

        if (cs.shape != old.shape) {
            /* another cursor image: is its hotspot known? */
            r = pointer_cursor_hot(p, &cs, &hot);
            if (!r && hot_known && old.visible && cs.visible) {
                r = pointer_co_learn_hot(p, ctx, &old, &from, sx, sy, w, h,
                                         &cs, &hot, res, errp);
            }
            if (r < 0) {
                p->known = false;
                return false;
            }
            if (r > 0) {
                hot_known = true;
            } else if (homings < POINTER_HOT_HOMINGS) {
                /* measure again, from the corner */
                if (!pointer_co_home_hot(p, ctx, w, h, o, &cs, &hot, errp)) {
                    return false;
                }
                hot_known = true;
                homings++;
                res->homed = true;
                capx = capy = POINTER_LOOP_CAP;
                continue;
            } else {
                /* go on with the hotspot of the old image: a guess */
                hot = from;
                hot.shape = cs.shape;
                hot_known = false;
            }
        }
        /* overshot: the guest accelerated the move, so move less */
        ndx = pointer_off(&cs, tx, cs.x + hot.x, cs.w);
        ndy = pointer_off(&cs, ty, cs.y + hot.y, cs.h);
        /*
         * A count went past the target: the guest sped the step up, as
         * across both axes, or a count moves the pointer further than
         * that.  From here small steps go along one axis at a time, and
         * once such a step has gone past twice, the pointer is as near
         * on that axis as a count takes it.
         */
        if (!glide_ms && abs(sx) == 1 && ndx && (ndx > 0) != (dx > 0)) {
            if (!sy && ++crossed[0] >= 2) {
                settled[0] = true;
            }
            solo = true;
        }
        if (!glide_ms && abs(sy) == 1 && ndy && (ndy > 0) != (dy > 0)) {
            if (!sx && ++crossed[1] >= 2) {
                settled[1] = true;
            }
            solo = true;
        }
        if ((ndx && (ndx > 0) != (dx > 0)) || (ndy && (ndy > 0) != (dy > 0))) {
            /* planned steps learn from it, but not for ever at the end */
            if (plan && !glide_ms && ++overshot >= 3) {
                plan = false;
            }
        }
        if (!plan && ndx && (ndx > 0) != (dx > 0)) {
            capx = MAX(1, capx / 2);
        }
        if (!plan && ndy && (ndy > 0) != (dy > 0)) {
            capy = MAX(1, capy / 2);
        }
    }

    /* the card's cursor stopped following: finish in open loop from here */
    pointer_set(p, cs.x + hot.x, cs.y + hot.y, w, h, QEMU_POINTER_OPEN_LOOP);
    res->hot_guess = !hot_known;
    {
        QemuPointerOpts oo = *o;

        oo.home = QEMU_POINTER_HOME_NEVER;
        return pointer_co_open_loop(p, ctx, x, y, w, h, &oo, res, errp);
    }
}

/*
 * The card's cursor, if it shows.  A guest hides it for a moment while
 * it draws under it (GEM around each redraw), so if it showed at the
 * last look, wait a little for it to come back before the caller falls
 * back to the open loop.  A card whose cursor the guest never shows
 * costs no wait.
 */
static bool coroutine_fn pointer_co_cursor_shown(QemuPointer *p,
                                                 QemuInputCtx *ctx,
                                                 QemuCursorState *cs)
{
    int waited = 0;

    while (qemu_console_hw_cursor_state(p->con, cs)) {
        if (cs->visible) {
            p->cursor_shown = true;
            return true;
        }
        if (!p->cursor_shown || waited >= POINTER_SHOW_WAIT_MS ||
            ctx->cancelled) {
            break;
        }
        qemu_co_sleep_ns_wakeable(&ctx->sleep, QEMU_CLOCK_REALTIME,
                                  POINTER_POLL_MS * SCALE_MS);
        waited += POINTER_POLL_MS;
    }
    p->cursor_shown = false;
    return false;
}

bool coroutine_fn qemu_pointer_co_move(QemuConsole *con, QemuInputCtx *ctx,
                                       int x, int y,
                                       const QemuPointerOpts *o,
                                       QemuPointerResult *res, Error **errp)
{
    QemuPointer *p = pointer_find(con, true);
    int w = qemu_console_get_width(con, 0);
    int h = qemu_console_get_height(con, 0);
    QemuPointerMethod m = o->method;
    QemuCursorState cs;
    bool ok;

    memset(res, 0, sizeof(*res));
    if (w <= 0 || h <= 0) {
        error_setg(errp, "the console has no screen");
        return false;
    }
    if (x < 0 || y < 0 || x >= w || y >= h) {
        error_setg(errp, "%d,%d is outside the %dx%d screen", x, y, w, h);
        return false;
    }
    if (o->natural && o->scatter_px > 0) {
        /* a hand never lands on the same pixel twice */
        x += clamp_step((int)lround(pointer_gauss() * o->scatter_px / 2),
                        o->scatter_px);
        y += clamp_step((int)lround(pointer_gauss() * o->scatter_px / 2),
                        o->scatter_px);
        x = MAX(0, MIN(w - 1, x));
        y = MAX(0, MIN(h - 1, y));
    }

    if (m == QEMU_POINTER_AUTO) {
        if (qemu_input_is_absolute(con)) {
            m = QEMU_POINTER_ABSOLUTE;
        } else if (pointer_co_cursor_shown(p, ctx, &cs)) {
            m = QEMU_POINTER_CLOSED_LOOP;
        } else {
            m = QEMU_POINTER_OPEN_LOOP;
        }
    }

    switch (m) {
    case QEMU_POINTER_ABSOLUTE:
        if (!qemu_input_is_absolute(con)) {
            error_setg(errp, "the mouse of this console is relative");
            return false;
        }
        ok = pointer_co_absolute(p, ctx, x, y, w, h, o, res, errp);
        break;
    case QEMU_POINTER_CLOSED_LOOP:
        if (!pointer_co_cursor_shown(p, ctx, &cs)) {
            error_setg(errp, "the display card shows no hardware cursor");
            return false;
        }
        ok = pointer_co_closed_loop(p, ctx, x, y, w, h, o, res, errp);
        break;
    default:
        ok = pointer_co_open_loop(p, ctx, x, y, w, h, o, res, errp);
        if (ok && (res->fast_recal || res->fast_lost)) {
            /* the guest's mouse speed changed: measure it again */
            QemuPointerResult first = *res;

            memset(res, 0, sizeof(*res));
            ok = pointer_co_open_loop(p, ctx, x, y, w, h, o, res, errp);
            res->steps += first.steps;
            res->fast_recal = first.fast_recal;
            res->fast_lost = first.fast_lost;
            /*
             * a look that could not see the pointer there may not see it
             * in calibration either: not again for that, till it can
             */
            p->recal_lost_failed = first.fast_lost && res->cal_error[0];
        }
        ok = ok && pointer_co_check(p, ctx, x, y, w, h, true, o, res, errp);
        break;
    }
    p->aimed = true;

    res->known = p->known;
    res->x = p->x;
    res->y = p->y;
    trace_pointer_move(qemu_console_get_index(con), x, y,
                       qemu_pointer_method_str(res->method), res->homed,
                       res->steps, ok);
    return ok;
}

bool coroutine_fn qemu_pointer_co_move_by(QemuConsole *con, QemuInputCtx *ctx,
                                          int dx, int dy,
                                          const QemuPointerOpts *o,
                                          QemuPointerResult *res,
                                          Error **errp)
{
    QemuPointer *p = pointer_find(con, true);
    int w = qemu_console_get_width(con, 0);
    int h = qemu_console_get_height(con, 0);
    int step = MAX(1, o->step_px);
    QemuInputBatch *b;
    int nx, ny;
    bool ok;

    if (pointer_valid(p, w, h)) {
        QemuPointerOpts oo = *o;
        int tx = MAX(0, MIN(w - 1, p->x + dx));
        int ty = MAX(0, MIN(h - 1, p->y + dy));
        int ox = p->x + dx - tx, oy = p->y + dy - ty;

        oo.home = QEMU_POINTER_HOME_NEVER;
        ok = qemu_pointer_co_move(con, ctx, tx, ty, &oo, res, errp);
        p->aimed = false;
        if (!ok) {
            return false;
        }
        if ((!ox && !oy) || res->method != QEMU_POINTER_OPEN_LOOP) {
            return true;
        }
        /*
         * Past the edge: the idea of where the pointer is may be wrong
         * (a guest that lost motion), so send the rest too.  It pushes
         * the pointer to the edge, where lemu thinks it is.
         */
        step = res->step_px ? res->step_px : step;
        p->meas = false;
        nx = (int)lround(ox / (res->gain_x > 0 ? res->gain_x : 1.0));
        ny = (int)lround(oy / (res->gain_y > 0 ? res->gain_y : 1.0));
        b = qemu_input_batch_new(con);
        while (nx || ny) {
            int sx = clamp_step(nx, step);
            int sy = clamp_step(ny, step);

            pointer_add_step(b, sx, sy);
            qemu_input_batch_delay(b, o->step_delay_ms);
            nx -= sx;
            ny -= sy;
            res->steps++;
        }
        return qemu_input_co_run(ctx, b, errp);
    }

    /* position unknown: just send the steps */
    memset(res, 0, sizeof(*res));
    p->aimed = false;
    if (o->step_auto && pointer_cal_valid(p, w, h) && p->cal_step) {
        step = pointer_auto_step(p);
    }
    res->step_px = step;
    res->gain_x = pointer_gain(p, w, h, false);
    res->gain_y = pointer_gain(p, w, h, true);
    nx = (int)lround(dx / res->gain_x);
    ny = (int)lround(dy / res->gain_y);
    b = qemu_input_batch_new(con);
    while (nx || ny) {
        int sx = clamp_step(nx, step);
        int sy = clamp_step(ny, step);

        pointer_add_step(b, sx, sy);
        qemu_input_batch_delay(b, o->step_delay_ms);
        nx -= sx;
        ny -= sy;
        res->steps++;
    }
    res->method = QEMU_POINTER_OPEN_LOOP;
    return qemu_input_co_run(ctx, b, errp);
}

bool qemu_pointer_tell(QemuConsole *con, int x, int y,
                       QemuPointerResult *res, Error **errp)
{
    int w = qemu_console_get_width(con, 0);
    int h = qemu_console_get_height(con, 0);
    QemuPointer *p;

    memset(res, 0, sizeof(*res));
    if (qemu_input_is_absolute(con)) {
        error_setg(errp, "the mouse is absolute: mouse-move puts the "
                   "pointer where you say");
        return false;
    }
    if (x < 0 || y < 0 || x >= w || y >= h) {
        error_setg(errp, "%d,%d is off the screen (0,0 to %d,%d)", x, y,
                   w - 1, h - 1);
        return false;
    }
    p = pointer_find(con, true);
    p->aimed = false;
    pointer_found(p, x, y, w, h);
    res->known = true;
    res->x = p->x;
    res->y = p->y;
    res->method = p->method;
    trace_pointer_move(qemu_console_get_index(con), p->x, p->y, "told",
                       false, 0, true);
    return true;
}

bool coroutine_fn qemu_pointer_co_locate(QemuConsole *con, QemuInputCtx *ctx,
                                         QemuPointerResult *res,
                                         const char **how, Error **errp)
{
    int w = qemu_console_get_width(con, 0);
    int h = qemu_console_get_height(con, 0);
    QemuPointer *p = pointer_find(con, true);
    g_autofree uint8_t *follow = NULL;
    QemuCursorState cs;
    int x, y;

    memset(res, 0, sizeof(*res));
    p->aimed = false;
    if (qemu_input_is_absolute(con)) {
        if (!pointer_valid(p, w, h)) {
            error_setg(errp, "the mouse is absolute, so it is wherever "
                       "it was last sent; use mouse-move to place it");
            return false;
        }
        *how = "absolute device, last position sent";
        goto found_model;
    }
    if (pointer_co_cursor_shown(p, ctx, &cs)) {
        PointerHot hot;

        if (pointer_cursor_hot(p, &cs, &hot)) {
            pointer_set(p, cs.x + hot.x, cs.y + hot.y, w, h,
                        QEMU_POINTER_CLOSED_LOOP);
            *how = "display card cursor";
        } else {
            /* without the hotspot, the image corner is the guess */
            pointer_set(p, cs.x, cs.y, w, h, QEMU_POINTER_CLOSED_LOOP);
            *how = p->n_hot ?
                "display card cursor, image corner (approximate: the hotspot"
                " of this cursor image is not measured yet; a mouse-move"
                " measures it)" :
                "display card cursor, image corner (approximate)";
        }
        goto found_model;
    }
    follow = p->fb_w == w && p->fb_h == h ? pointer_follow_known(p) : NULL;
    if (!pointer_co_find(con, ctx, true,
                         pointer_cal_valid(p, w, h) ?
                         pointer_gain(p, w, h, false) : 0,
                         pointer_cal_valid(p, w, h) ?
                         pointer_gain(p, w, h, true) : 0, 0, 0, 0, follow,
                         &x, &y, NULL, how, errp)) {
        return false;
    }
    pointer_found(p, x, y, w, h);

found_model:
    res->known = true;
    res->x = p->x;
    res->y = p->y;
    res->method = p->method;
    trace_pointer_move(qemu_console_get_index(con), p->x, p->y, *how,
                       false, 0, true);
    return true;
}
