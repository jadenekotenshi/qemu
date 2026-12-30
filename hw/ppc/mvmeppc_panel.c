/*
 * Motorola MVME1603/MVME1604 front panel
 *
 * The front panel has six LEDs, in this order: CHS (checkstop), BFL (board
 * failure), CPU, PCI (bus activity), FUS (power) and SYS (VMEbus system
 * controller). CHS and BFL are yellow, the other four are green.
 *
 * BFL follows the BRDFAIL output of the Z8536 CIO, Port A bit 6, which
 * software sets. FUS and SYS are on while the board has power and is the
 * VMEbus system controller. CHS stays dark: the model has no checkstop.
 * The two activity lights follow what the model can see: the CPU light is
 * on while the CPU runs and the PCI light while a PCI SCSI device moves
 * data, because the DBB and IRDY bus signals are not modelled.
 *
 * The panel has a window of its own, as does the RS/6000 one, which is
 * the exact same one from where this code is derived from.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/cpu.h"
#include "hw/core/status-text.h"
#include "hw/core/sysbus.h"
#include "hw/ppc/mvmeppc_panel.h"
#include "system/block-backend.h"
#include "system/blockdev.h"
#include "system/cpus.h"
#include "system/system.h"
#include "ui/console.h"
#include "ui/vgafont.h"
#include "trace.h"

OBJECT_DECLARE_SIMPLE_TYPE(MvmeppcPanelState, MVMEPPC_PANEL)

struct MvmeppcPanelState {
    SysBusDevice parent_obj;

    bool led[MVMEPPC_LED_COUNT];
    uint64_t pci_ops;
    int64_t pci_until;
    QemuConsole *con;
    Notifier machine_done;
    QEMUTimer *timer;
    bool redraw;
};

#define PANEL_W     440
#define PANEL_H     96

/* lights: centre and radius, label below */
#define LED_X       44
#define LED_Y       34
#define LED_STEP    70
#define LED_R       10

/* the activity lights are sampled, and a PCI access stays visible */
#define LED_TICK_MS 50
#define PCI_HOLD_MS 100

#define COL_CASE        0x2a2a2a
#define COL_BEZEL       0x121212
#define COL_EDGE        0x5a5a5a
#define COL_LABEL       0x9a9a9a
#define COL_YELLOW_ON   0xffd020
#define COL_YELLOW_OFF  0x3a3208
#define COL_GREEN_ON    0x30e030
#define COL_GREEN_OFF   0x0e2a0e

static const char *const led_names[MVMEPPC_LED_COUNT] = {
    "CHS", "BFL", "CPU", "PCI", "FUS", "SYS",
};

static const bool led_yellow[MVMEPPC_LED_COUNT] = {
    true, true, false, false, false, false,
};

static void panel_fill(uint32_t *fb, int x, int y, int w, int h, uint32_t c)
{
    for (int j = y; j < y + h; j++) {
        for (int i = x; i < x + w; i++) {
            fb[j * PANEL_W + i] = c;
        }
    }
}

static void panel_text(uint32_t *fb, int x, int y, const char *s, uint32_t c)
{
    for (; *s; s++, x += FONT_WIDTH) {
        const uint8_t *glyph = vgafont16 +
                               (uint8_t)g_ascii_toupper(*s) * FONT_HEIGHT;

        for (int j = 0; j < FONT_HEIGHT; j++) {
            for (int i = 0; i < FONT_WIDTH; i++) {
                if (glyph[j] & (0x80 >> i)) {
                    fb[(y + j) * PANEL_W + x + i] = c;
                }
            }
        }
    }
}

static void panel_light(uint32_t *fb, int x, const char *label, bool on,
                        bool yellow)
{
    uint32_t c = on ? (yellow ? COL_YELLOW_ON : COL_GREEN_ON) :
                      (yellow ? COL_YELLOW_OFF : COL_GREEN_OFF);
    int label_x = x - (int)strlen(label) * FONT_WIDTH / 2;

    for (int dy = -LED_R; dy <= LED_R; dy++) {
        for (int dx = -LED_R; dx <= LED_R; dx++) {
            int r2 = dx * dx + dy * dy;

            if (r2 <= LED_R * LED_R) {
                fb[(LED_Y + dy) * PANEL_W + x + dx] =
                    r2 > (LED_R - 2) * (LED_R - 2) ? COL_EDGE : c;
            }
        }
    }
    panel_text(fb, label_x, LED_Y + LED_R + 8, label, COL_LABEL);
}

static void panel_draw(MvmeppcPanelState *s, uint32_t *fb)
{
    panel_fill(fb, 0, 0, PANEL_W, PANEL_H, COL_CASE);
    panel_fill(fb, 12, 10, PANEL_W - 24, PANEL_H - 20, COL_BEZEL);
    for (int i = 0; i < MVMEPPC_LED_COUNT; i++) {
        panel_light(fb, LED_X + i * LED_STEP, led_names[i], s->led[i],
                    led_yellow[i]);
    }
}

static bool panel_update_display(void *opaque)
{
    MvmeppcPanelState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);

    if (!s->redraw || surface_bits_per_pixel(surface) != 32) {
        return true;
    }
    panel_draw(s, (uint32_t *)surface_data(surface));
    qemu_console_update(s->con, 0, 0, PANEL_W, PANEL_H);
    s->redraw = false;
    return true;
}

static void panel_invalidate_display(void *opaque)
{
    MvmeppcPanelState *s = opaque;

    s->redraw = true;
}

static const GraphicHwOps panel_gfx_ops = {
    .gfx_update = panel_update_display,
    .invalidate = panel_invalidate_display,
};

static void panel_set(MvmeppcPanelState *s, int led, bool on)
{
    if (s->led[led] != on) {
        trace_mvmeppc_panel_led(led_names[led], on);
        s->led[led] = on;
        s->redraw = true;
    }
}

static void panel_led_line(void *opaque, int line, int level)
{
    panel_set(opaque, line, level);
}

/* The SCSI controller is on the PCI bus, so its traffic is PCI traffic */
static uint64_t panel_pci_ops(void)
{
    uint64_t ops = 0;

    for (BlockBackend *blk = blk_next(NULL); blk; blk = blk_next(blk)) {
        DeviceState *dev = blk_get_attached_dev(blk);

        if (dev && (object_dynamic_cast(OBJECT(dev), "scsi-hd") ||
                    object_dynamic_cast(OBJECT(dev), "scsi-cd"))) {
            BlockAcctStats *stats = blk_get_stats(blk);

            ops += stats->nr_ops[BLOCK_ACCT_READ] +
                   stats->nr_ops[BLOCK_ACCT_WRITE];
        }
    }
    return ops;
}

static void panel_tick(void *opaque)
{
    MvmeppcPanelState *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    uint64_t ops = panel_pci_ops();

    if (ops != s->pci_ops) {
        s->pci_ops = ops;
        s->pci_until = now + PCI_HOLD_MS;
    }
    panel_set(s, MVMEPPC_LED_CPU, first_cpu && !first_cpu->halted);
    panel_set(s, MVMEPPC_LED_PCI, now < s->pci_until);
    timer_mod(s->timer, now + LED_TICK_MS);
}

/* The window follows the graphics adapter, which stays the main display */
static void panel_machine_done(Notifier *notifier, void *data)
{
    MvmeppcPanelState *s = container_of(notifier, MvmeppcPanelState,
                                        machine_done);
    DeviceState *dev = DEVICE(s);

    s->con = qemu_graphic_console_create(dev, 0, &panel_gfx_ops, s);
    qemu_console_resize(s->con, PANEL_W, PANEL_H);
}

static void panel_reset(DeviceState *dev)
{
    MvmeppcPanelState *s = MVMEPPC_PANEL(dev);

    memset(s->led, 0, sizeof(s->led));
    /* The board has power and, as shipped, is the system controller */
    s->led[MVMEPPC_LED_FUS] = true;
    s->led[MVMEPPC_LED_SYS] = true;
    s->pci_ops = 0;
    s->pci_until = 0;
    s->redraw = true;
    if (s->timer) {
        timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                  LED_TICK_MS);
    }
}

static void panel_realize(DeviceState *dev, Error **errp)
{
    MvmeppcPanelState *s = MVMEPPC_PANEL(dev);

    qdev_init_gpio_in(dev, panel_led_line, MVMEPPC_LED_COUNT);
    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, panel_tick, s);
    s->machine_done.notify = panel_machine_done;
    qemu_add_machine_init_done_notifier(&s->machine_done);
}

static char *panel_get_status_text(Object *obj)
{
    MvmeppcPanelState *s = MVMEPPC_PANEL(obj);
    GString *str = g_string_new(NULL);

    for (int i = 0; i < MVMEPPC_LED_COUNT; i++) {
        g_string_append_printf(str, "%s%s %s", i ? ", " : "",
                               led_names[i], s->led[i] ? "on" : "off");
    }
    return g_string_free(str, false);
}

static void panel_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Motorola MVME1603/1604 front panel";
    dc->realize = panel_realize;
    device_class_set_legacy_reset(dc, panel_reset);
    /* The machine wires the LEDs and names the window */
    dc->user_creatable = false;
    STATUS_TEXT_CLASS(klass)->get_status_text = panel_get_status_text;
}

static const TypeInfo panel_info = {
    .name = TYPE_MVMEPPC_PANEL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MvmeppcPanelState),
    .class_init = panel_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_STATUS_TEXT },
        { }
    },
};

static void panel_register_types(void)
{
    type_register_static(&panel_info);
}

type_init(panel_register_types)
