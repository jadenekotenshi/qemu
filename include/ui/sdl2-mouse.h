/*
 * SDL display: where a mouse event points on the guest's screen
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SDL2_MOUSE_H
#define SDL2_MOUSE_H

#include <SDL.h>

/*
 * A renderer with a logical size (the 2D renderer sets the guest's size)
 * makes SDL give mouse events in that size already: scaled to it, with the
 * bars of a letterboxed window taken off, and relative motion scaled too.
 * Over the bars the positions fall outside the guest's screen. Without a
 * logical size (OpenGL) the events are in window pixels.
 */
static inline bool sdl2_mouse_in_guest_pixels(SDL_Renderer *renderer)
{
    int w = 0, h = 0;

    if (renderer) {
        SDL_RenderGetLogicalSize(renderer, &w, &h);
    }
    return w > 0 && h > 0;
}

/*
 * Turn the position of a mouse event in @window into a position on the
 * guest's screen, @surf_w x @surf_h, without clamping it to that screen.
 */
static inline void sdl2_mouse_to_guest(SDL_Window *window,
                                       SDL_Renderer *renderer,
                                       int surf_w, int surf_h,
                                       int *x, int *y)
{
    int win_w, win_h;

    if (sdl2_mouse_in_guest_pixels(renderer)) {
        return;
    }
    SDL_GetWindowSize(window, &win_w, &win_h);
    if (win_w > 0 && win_h > 0) {
        *x = (int64_t)*x * surf_w / win_w;
        *y = (int64_t)*y * surf_h / win_h;
    }
}

#endif
