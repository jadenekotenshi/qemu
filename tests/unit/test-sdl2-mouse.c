/*
 * Mouse positions of the SDL display (include/ui/sdl2-mouse.h)
 *
 * SDL's dummy video driver gives a window and a software renderer without
 * a screen. Events pushed in window pixels come back as the SDL display
 * sees them, and must land on the right guest pixel in a window of the
 * guest's size, a scaled window and a letterboxed one.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#define SDL_MAIN_HANDLED
#include "ui/sdl2-mouse.h"

#define GUEST_W 640
#define GUEST_H 480

static SDL_Window *window;
static SDL_Renderer *renderer;

/* push a motion event at window pixel wx, wy; return it as SDL gives it */
static SDL_MouseMotionEvent push_motion(int wx, int wy, int xrel, int yrel)
{
    SDL_Event ev = { 0 };
    SDL_Event out;

    while (SDL_PollEvent(&out)) {
        /* drop the window events of a resize */
    }
    ev.type = SDL_MOUSEMOTION;
    ev.motion.windowID = SDL_GetWindowID(window);
    ev.motion.x = wx;
    ev.motion.y = wy;
    ev.motion.xrel = xrel;
    ev.motion.yrel = yrel;
    g_assert_cmpint(SDL_PushEvent(&ev), ==, 1);
    while (SDL_PollEvent(&out)) {
        if (out.type == SDL_MOUSEMOTION) {
            return out.motion;
        }
    }
    g_assert_not_reached();
}

static void check(int win_w, int win_h, int wx, int wy, int gx, int gy)
{
    SDL_MouseMotionEvent m;
    int x, y;

    SDL_SetWindowSize(window, win_w, win_h);
    m = push_motion(wx, wy, 0, 0);
    x = m.x;
    y = m.y;
    sdl2_mouse_to_guest(window, renderer, GUEST_W, GUEST_H, &x, &y);
    g_assert_cmpint(x, ==, gx);
    g_assert_cmpint(y, ==, gy);
}

static bool setup(void)
{
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "dummy");
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        return false;
    }
    window = SDL_CreateWindow("test", 0, 0, GUEST_W, GUEST_H,
                              SDL_WINDOW_HIDDEN);
    if (!window) {
        return false;
    }
    renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    return renderer != NULL;
}

/* the 2D renderer: its logical size is the guest's */
static void test_logical(void)
{
    SDL_MouseMotionEvent m;

    if (!setup()) {
        g_test_skip("no SDL dummy video driver");
        return;
    }
    SDL_RenderSetLogicalSize(renderer, GUEST_W, GUEST_H);
    g_assert_true(sdl2_mouse_in_guest_pixels(renderer));

    check(GUEST_W, GUEST_H, 100, 100, 100, 100);
    /* half size: one window pixel is two guest pixels, not four */
    check(GUEST_W / 2, GUEST_H / 2, 100, 100, 200, 200);
    check(GUEST_W / 2, GUEST_H / 2, 0, 0, 0, 0);
    /* twice as wide: the picture is 320x240 in the middle */
    check(GUEST_W, GUEST_H / 2, 160, 120, 0, 240);
    check(GUEST_W, GUEST_H / 2, 320, 120, 320, 240);
    check(GUEST_W, GUEST_H / 2, 479, 239, 638, 478);
    /* over the bar on the left: off the guest's screen */
    check(GUEST_W, GUEST_H / 2, 80, 120, -160, 240);

    /* relative motion comes scaled too */
    SDL_SetWindowSize(window, GUEST_W / 2, GUEST_H / 2);
    m = push_motion(100, 100, 10, 5);
    g_assert_cmpint(m.xrel, ==, 20);
    g_assert_cmpint(m.yrel, ==, 10);

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
}

/* OpenGL: no logical size, the events are in window pixels */
static void test_window_pixels(void)
{
    if (!setup()) {
        g_test_skip("no SDL dummy video driver");
        return;
    }
    SDL_DestroyRenderer(renderer);
    renderer = NULL;
    g_assert_false(sdl2_mouse_in_guest_pixels(renderer));

    check(GUEST_W, GUEST_H, 100, 100, 100, 100);
    check(GUEST_W / 2, GUEST_H / 2, 100, 100, 200, 200);
    check(GUEST_W * 2, GUEST_H * 2, 100, 100, 50, 50);

    SDL_DestroyWindow(window);
    SDL_Quit();
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/sdl2-mouse/logical", test_logical);
    g_test_add_func("/sdl2-mouse/window-pixels", test_window_pixels);
    return g_test_run();
}
