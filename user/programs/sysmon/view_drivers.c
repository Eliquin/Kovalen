/*
 * view_drivers.c - the Drivers page: every driver built into the kernel
 * (HWINFO_DRIVERS), by kind - storage, input, network, ... - with its
 * state (a dot: running green, failed red, turned off amber, not used
 * grey), what it is for, and the devices it runs or why it could not
 * start one. What the drivers reported themselves, not a guess from the
 * devices' classes; a file system's devices are its mounted volumes.
 */
#include "sysmon.h"

#define ROW_H   54
#define HEAD_H  38

static int64_t drivers_total;

static const uint8_t kinds[] = {
    HWINFO_DRIVER_STORAGE, HWINFO_DRIVER_FILE_SYSTEM, HWINFO_DRIVER_INPUT,
    HWINFO_DRIVER_NETWORK, HWINFO_DRIVER_SOUND, HWINFO_DRIVER_DISPLAY, HWINFO_DRIVER_BUS,
    HWINFO_DRIVER_SYSTEM,
};

static uint32_t state_color(uint8_t state)
{
    switch (state) {
    case HWINFO_DRIVER_RUNNING: return LOOK_GOOD;
    case HWINFO_DRIVER_FAILED:  return LOOK_DANGER;
    case HWINFO_DRIVER_OFF:     return LOOK_WARNING;
    default:                    return COLOR_NONE;
    }
}

/* Draws (or only measures) the page from y; returns its height. */
static int32_t layout_list(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    const struct snapshot *snap = app.snap;
    int32_t start = y;
    char text[200];
    drivers_summary(snap->drivers, snap->driver_count, text, sizeof text);
    if (draw)
        gfx_draw_text_fit(s, fonts.normal, x + 2, y + 6, text, w, LOOK_TEXT_2);
    y += 30;
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        unsigned count = 0;
        for (uint32_t i = 0; i < snap->driver_count; i++)
            count += snap->drivers[i].kind == kinds[k];
        if (count == 0)
            continue;
        if (draw)
            gfx_draw_text(s, fonts.medium, x + 2, y + 8, driver_kind_name(kinds[k]), LOOK_TEXT);
        y += HEAD_H;
        /* One card per kind, a row per driver. */
        int32_t card_h = (int32_t)count * ROW_H;
        if (draw && y + card_h >= s->clip.y && y < s->clip.y + s->clip.h) {
            look_card(s, gfx_rect_make(x, y, w, card_h));
            int32_t ry = y;
            unsigned row = 0;
            for (uint32_t i = 0; i < snap->driver_count; i++) {
                const struct hwinfo_driver *d = &snap->drivers[i];
                if (d->kind != kinds[k])
                    continue;
                if (row++ > 0)
                    gfx_draw_hline(s, x + 14, ry, w - 28, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
                gfx_fill_circle(s, (float)x + 22.5f, (float)ry + 19.5f, 5.0f,
                                state_color(d->state));
                int32_t tx = x + 40;
                const char *state = driver_state_name(d->state);
                int32_t sw = gfx_text_width(fonts.small, state) + 18;
                struct gfx_rect pill = gfx_rect_make(x + w - 14 - sw, ry + 10, sw, 20);
                gfx_fill_round_rect(s, pill, 10, gfx_with_alpha(state_color(d->state), 0x30));
                gfx_draw_text_in(s, fonts.small, pill, state, GFX_ALIGN_CENTER, LOOK_TEXT);
                int32_t name_w = gfx_text_width(fonts.bold, d->name);
                gfx_draw_text(s, fonts.bold, tx, ry + 10, d->name, LOOK_TEXT);
                gfx_draw_text_fit(s, fonts.normal, tx + name_w + 10, ry + 10, d->what,
                                  pill.x - tx - name_w - 20, LOOK_TEXT_2);
                char devices[200];
                driver_devices_text(d, devices, sizeof devices);
                if (d->state == HWINFO_DRIVER_RUNNING && d->failures > 0) {
                    size_t n = strlen(devices);
                    snprintf(devices + n, sizeof devices - n,
                             " \xC2\xB7 %u could not be started (%s)", d->failures, d->message);
                }
                gfx_draw_text_fit(s, fonts.small, tx, ry + 32, devices, w - 54,
                                  d->state == HWINFO_DRIVER_FAILED ? LOOK_DANGER : LOOK_TEXT_3);
                ry += ROW_H;
            }
        }
        y += card_h + 10;
    }
    return y - start;
}

void drivers_draw(struct gfx_surface *s, const struct layout *l)
{
    if (app.snap == NULL) {
        gfx_draw_text_in(s, fonts.normal, l->body, "Measuring...", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    if (!app.snap->drivers_valid) {
        gfx_draw_text_in(s, fonts.normal, l->body, "This kernel does not list its drivers "
                         "(HWINFO_DRIVERS).", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    struct gfx_rect b = l->body;
    int32_t x = b.x + 12, w = b.w - 24 - LOOK_SCROLLBAR_SIZE;
    drivers_total = layout_list(s, x, 0, w, false) + 8;
    scroll_by(&app.drivers_scroll, 0, drivers_total, b.h);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, b);
    layout_list(s, x, b.y - (int32_t)app.drivers_scroll, w, true);
    s->clip = saved;
    struct look_scrollbar bar = {
        .rect = gfx_rect_make(b.x + b.w - LOOK_SCROLLBAR_SIZE, b.y, LOOK_SCROLLBAR_SIZE, b.h),
        .vertical = true, .total = drivers_total, .visible = b.h,
        .position = app.drivers_scroll,
    };
    look_scrollbar_draw(s, &bar);
}

bool drivers_pointer(const struct layout *l, const struct input_event *e)
{
    return page_scroll_pointer(&app.drivers_scroll, drivers_total, l, e);
}
