/*
 * Brooktree Bt485 RAMDAC
 *
 * A colour chip of the mid-1990s: palette, 32x32 or 64x64 cursor with three
 * colours, clock doubler, and a wide pixel port for display memory with 8,
 * 16 or 32 bits per pixel.
 *
 * Register behaviour was checked against 86Box,
 * src/video/ramdac/vid_ramdac_bt48x.c.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "ui/pixel_ops.h"
#include "bt485.h"

enum {
    BT485_CURSOR_COLOR_WADDR = 4,
    BT485_CURSOR_COLOR = 5,
    BT485_COMMAND0 = 6,
    BT485_CURSOR_COLOR_RADDR = 7,
    BT485_COMMAND1 = 8,
    BT485_COMMAND2 = 9,
    BT485_STATUS = 10,          /* command register 3 when it is unlocked */
    BT485_CURSOR_RAM = 11,
    BT485_CURSOR_X_LOW = 12,
    BT485_CURSOR_X_HIGH = 13,
    BT485_CURSOR_Y_LOW = 14,
    BT485_CURSOR_Y_HIGH = 15,
};

#define CMD0_8BIT_DAC       0x02
#define CMD0_COMMAND3       0x80
#define CMD1_RGB565         0x08
#define CMD1_BYPASS         0x10
#define CMD1_DEPTH_MASK     0x60
#define CMD1_DEPTH_24       0x00
#define CMD1_DEPTH_16       0x20
#define CMD1_DEPTH_8        0x40
#define CMD2_CURSOR_MASK    0x03
#define CMD2_PIXEL_PORT     0x20
#define CMD3_ADDR_HIGH      0x03
#define CMD3_CURSOR64       0x04
#define CMD3_CLOCK_DOUBLE   0x08

#define STATUS_ID           0x60

static int bt485_cursor_size(const Bt485State *d)
{
    return d->command[3] & CMD3_CURSOR64 ? 64 : 32;
}

static uint8_t *bt485_cursor_byte(Bt485State *d)
{
    if (d->command[3] & CMD3_CURSOR64) {
        return &d->cursor64[d->addr % sizeof(d->cursor64)];
    }
    return &d->cursor32[d->addr % sizeof(d->cursor32)];
}

static bool bt485_command3_selected(const Bt485State *d)
{
    return (d->command[0] & CMD0_COMMAND3) && (d->addr & 0x3f) == 1;
}

void bt485_reset(Bt485State *d)
{
    memset(d, 0, sizeof(*d));
}

void bt485_set_addr(Bt485State *d, uint8_t val)
{
    d->addr = val | ((d->command[3] & CMD3_ADDR_HIGH) << 8);
    d->component = 0;
}

static uint8_t *bt485_cursor_color(Bt485State *d)
{
    return &d->cursor_color[(d->addr & 3) * 3 + d->component];
}

static void bt485_next_color(Bt485State *d)
{
    if (++d->component == 3) {
        d->component = 0;
        d->addr = (d->addr + 1) & 0x3ff;
    }
}

uint8_t bt485_read(Bt485State *d, unsigned reg)
{
    uint8_t val;

    switch (reg) {
    case BT485_CURSOR_COLOR_WADDR:
    case BT485_CURSOR_COLOR_RADDR:
        return d->addr;
    case BT485_CURSOR_COLOR:
        val = *bt485_cursor_color(d);
        bt485_next_color(d);
        return val;
    case BT485_COMMAND0:
        return d->command[0];
    case BT485_COMMAND1:
        return d->command[1];
    case BT485_COMMAND2:
        return d->command[2];
    case BT485_STATUS:
        return bt485_command3_selected(d) ? d->command[3] : STATUS_ID;
    case BT485_CURSOR_RAM:
        val = *bt485_cursor_byte(d);
        d->addr = (d->addr + 1) & 0x3ff;
        return val;
    case BT485_CURSOR_X_LOW:
        return d->cursor_x;
    case BT485_CURSOR_X_HIGH:
        return d->cursor_x >> 8;
    case BT485_CURSOR_Y_LOW:
        return d->cursor_y;
    case BT485_CURSOR_Y_HIGH:
        return d->cursor_y >> 8;
    default:
        g_assert_not_reached();
    }
}

bool bt485_write(Bt485State *d, unsigned reg, uint8_t val)
{
    switch (reg) {
    case BT485_CURSOR_COLOR_WADDR:
    case BT485_CURSOR_COLOR_RADDR:
        bt485_set_addr(d, val);
        break;
    case BT485_CURSOR_COLOR:
        *bt485_cursor_color(d) = val;
        bt485_next_color(d);
        break;
    case BT485_COMMAND0:
        d->command[0] = val;
        return true;
    case BT485_COMMAND1:
        d->command[1] = val;
        return true;
    case BT485_COMMAND2:
        d->command[2] = val;
        return true;
    case BT485_STATUS:
        if (bt485_command3_selected(d)) {
            d->command[3] = val;
            d->addr = (d->addr & 0xff) | ((val & CMD3_ADDR_HIGH) << 8);
            return true;
        }
        break;
    case BT485_CURSOR_RAM:
        *bt485_cursor_byte(d) = val;
        d->addr = (d->addr + 1) & 0x3ff;
        break;
    case BT485_CURSOR_X_LOW:
        d->cursor_x = (d->cursor_x & 0xf00) | val;
        break;
    case BT485_CURSOR_X_HIGH:
        d->cursor_x = (d->cursor_x & 0xff) | ((val & 0xf) << 8);
        break;
    case BT485_CURSOR_Y_LOW:
        d->cursor_y = (d->cursor_y & 0xf00) | val;
        break;
    case BT485_CURSOR_Y_HIGH:
        d->cursor_y = (d->cursor_y & 0xff) | ((val & 0xf) << 8);
        break;
    default:
        g_assert_not_reached();
    }
    return false;
}

bool bt485_dac_8bit(const Bt485State *d)
{
    return d->command[0] & CMD0_8BIT_DAC;
}

bool bt485_pixel_port(const Bt485State *d)
{
    return d->command[2] & CMD2_PIXEL_PORT;
}

int bt485_bpp(const Bt485State *d)
{
    switch (d->command[1] & CMD1_DEPTH_MASK) {
    case CMD1_DEPTH_24:
        return 32; /* the top byte is not used */
    case CMD1_DEPTH_16:
        return d->command[1] & CMD1_RGB565 ? 16 : 15;
    case CMD1_DEPTH_8:
    default:
        return 8;
    }
}

bool bt485_palette_lookup(const Bt485State *d)
{
    return bt485_pixel_port(d) && bt485_bpp(d) > 8 &&
           !(d->command[1] & CMD1_BYPASS);
}

bool bt485_clock_doubled(const Bt485State *d)
{
    return d->command[3] & CMD3_CLOCK_DOUBLE;
}

bool bt485_cursor_enabled(const Bt485State *d)
{
    return d->command[2] & CMD2_CURSOR_MASK;
}

static const uint8_t *bt485_cursor_image(const Bt485State *d)
{
    return d->command[3] & CMD3_CURSOR64 ? d->cursor64 : d->cursor32;
}

void bt485_cursor_state(const Bt485State *d, QemuCursorState *cs)
{
    int size = bt485_cursor_size(d);
    uint8_t mode = d->command[2] & CMD2_CURSOR_MASK;

    /* The position registers hold the corner below and right of the image. */
    cs->visible = mode != 0;
    cs->x = d->cursor_x - size;
    cs->y = d->cursor_y - size;
    cs->w = size;
    cs->h = size;
    cs->shape = qemu_cursor_shape(0, bt485_cursor_image(d), size * size / 4);
    cs->shape = qemu_cursor_shape(cs->shape, &mode, 1);
}

static uint32_t bt485_cursor_rgb(const Bt485State *d, unsigned index)
{
    const uint8_t *c = &d->cursor_color[index * 3];

    if (bt485_dac_8bit(d)) {
        return rgb_to_pixel32(c[0], c[1], c[2]);
    }
    /* Six bits per colour, repeated to fill eight */
    return rgb_to_pixel32((c[0] & 0x3f) << 2 | (c[0] & 0x3f) >> 4,
                          (c[1] & 0x3f) << 2 | (c[1] & 0x3f) >> 4,
                          (c[2] & 0x3f) << 2 | (c[2] & 0x3f) >> 4);
}

void bt485_cursor_draw_line(const Bt485State *d, uint32_t *line, int width,
                            int y)
{
    int size = bt485_cursor_size(d);
    int row = y - (d->cursor_y - size);
    int left = d->cursor_x - size;
    const uint8_t *plane0, *plane1;
    int i;

    if (!bt485_cursor_enabled(d) || row < 0 || row >= size) {
        return;
    }
    plane0 = bt485_cursor_image(d) + row * size / 8;
    plane1 = plane0 + size * size / 8;

    for (i = MAX(0, -left); i < size && left + i < width; i++) {
        unsigned bit = 7 - (i & 7);
        unsigned p0 = (plane0[i / 8] >> bit) & 1;
        unsigned p1 = (plane1[i / 8] >> bit) & 1;
        uint32_t *pixel = &line[left + i];

        switch (d->command[2] & CMD2_CURSOR_MASK) {
        case 1: /* three colours */
            if (p0 || p1) {
                *pixel = bt485_cursor_rgb(d, p1 << 1 | p0);
            }
            break;
        case 2: /* two colours, transparent and inverted, as in Windows */
            if (!p1) {
                *pixel = bt485_cursor_rgb(d, p0 + 1);
            } else if (p0) {
                *pixel ^= 0x00ffffff;
            }
            break;
        case 3: /* two colours and a mask, as in the X Window System */
            if (p1) {
                *pixel = bt485_cursor_rgb(d, p0 + 1);
            }
            break;
        }
    }
}

const VMStateDescription vmstate_bt485 = {
    .name = "bt485",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(command, Bt485State, 4),
        VMSTATE_UINT8_ARRAY(cursor_color, Bt485State, 4 * 3),
        VMSTATE_UINT8_ARRAY(cursor32, Bt485State, 256),
        VMSTATE_UINT8_ARRAY(cursor64, Bt485State, 1024),
        VMSTATE_UINT16(addr, Bt485State),
        VMSTATE_UINT8(component, Bt485State),
        VMSTATE_UINT16(cursor_x, Bt485State),
        VMSTATE_UINT16(cursor_y, Bt485State),
        VMSTATE_END_OF_LIST()
    },
};
