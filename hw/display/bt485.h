/*
 * Brooktree Bt485 RAMDAC
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_BT485_H
#define HW_DISPLAY_BT485_H

#include "migration/vmstate.h"
#include "ui/console.h"

/*
 * The VGA core keeps the colour palette and the pixel mask (registers 0 to
 * 3); this holds the rest: the command registers, the cursor and the address
 * register that the cursor memories use.
 */
typedef struct Bt485State {
    uint8_t command[4];
    uint8_t cursor_color[4 * 3];
    uint8_t cursor32[256];
    uint8_t cursor64[1024];
    uint16_t addr;
    uint8_t component;
    uint16_t cursor_x;
    uint16_t cursor_y;
} Bt485State;

extern const VMStateDescription vmstate_bt485;

void bt485_reset(Bt485State *d);

/* @reg is the value on the RS3-RS0 pins, 4 to 15. */
uint8_t bt485_read(Bt485State *d, unsigned reg);
/* Returns true for a command register, which can change the picture's format */
bool bt485_write(Bt485State *d, unsigned reg, uint8_t val);
/* A write to register 0 or 3 also sets the address of the cursor memories. */
void bt485_set_addr(Bt485State *d, uint8_t val);

/* Whether the palette holds 8 bits per colour instead of 6 */
bool bt485_dac_8bit(const Bt485State *d);
/* Whether the picture comes from the pixel port, not from the VGA port */
bool bt485_pixel_port(const Bt485State *d);
/* Bits per pixel in display memory while the pixel port is in use */
int bt485_bpp(const Bt485State *d);
/* Whether 15, 16 and 32 bpp pixels are looked up in the palette */
bool bt485_palette_lookup(const Bt485State *d);
/* Whether the pixel clock is doubled inside the chip */
bool bt485_clock_doubled(const Bt485State *d);

bool bt485_cursor_enabled(const Bt485State *d);
void bt485_cursor_state(const Bt485State *d, QemuCursorState *cs);
/* Draw the cursor over line @y of a 32-bit picture that is @width wide. */
void bt485_cursor_draw_line(const Bt485State *d, uint32_t *line, int width,
                            int y);

#endif
