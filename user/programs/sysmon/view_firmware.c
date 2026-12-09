/*
 * view_firmware.c - the Firmware page: what the firmware's ACPI code
 * (AML, run by ACPICA in the kernel) describes and says, read only - the
 * same as root's `acpi`, `acpi devices` and `acpi events`, for anyone
 * (HWINFO_FIRMWARE, abi/hwinfo.h says why nothing in it is root's).
 *
 *   The interpreter   running or why not, ACPICA's version, the namespace's
 *                     size, errors, the SCI, the EC
 *   Devices           what each device worth knowing is, and its path
 *   Recent events     the firmware's last notifications, newest first:
 *                     what changed (Notify 0x80 "status changed"), EC
 *                     queries (_Qxx), the power button
 * Nothing here evaluates a method: the kernel's thread did that (_STA for
 * the list), and the events are what the kernel recorded.
 */
#include "sysmon.h"

#define ROW_H   22

static int64_t page_total;

/* The interpreter card's lines. */
size_t firmware_summary_rows(const struct snapshot *snap, char rows[][2][120], size_t max)
{
    size_t n = 0;
#define LINE(l, ...) do { if (n < max) { strlcpy(rows[n][0], (l), sizeof rows[n][0]);   \
                          snprintf(rows[n][1], sizeof rows[n][1], __VA_ARGS__); n++; } } while (0)
    const struct hwinfo_firmware *f = &snap->firmware;
    if (!snap->firmware_valid) {
        LINE("Interpreter", "not reported by this kernel (no HWINFO_FIRMWARE)");
        return n;
    }
    switch (f->aml_state) {
    case HWINFO_AML_RUNNING:
        LINE("Interpreter", "running \xC2\xB7 ACPICA %x \xC2\xB7 started in %lu ms", f->aml_version,
             (unsigned long)f->init_ms);
        break;
    case HWINFO_AML_OFF:
        LINE("Interpreter", "off (the boot option acpi=noaml)");
        return n;
    case HWINFO_AML_FAILED:
        LINE("Interpreter", "failed to start (%s)", f->why[0] ? f->why : "see the log");
        return n;
    case HWINFO_AML_NO_TABLES:
        LINE("Interpreter", "no ACPI tables");
        return n;
    default:
        LINE("Interpreter", "not started");
        return n;
    }
    LINE("Namespace", "%lu objects, %lu methods", (unsigned long)f->objects,
         (unsigned long)f->methods);
    LINE("Errors", "%lu error%s, %lu warning%s (logged, never fatal)", (unsigned long)f->errors,
         f->errors == 1 ? "" : "s", (unsigned long)f->warnings, f->warnings == 1 ? "" : "s");
    if (f->sci_irq >= 0)
        LINE("SCI", "line %d \xC2\xB7 %lu interrupt%s, %lu GPE%s, %lu notification%s",
             f->sci_irq, (unsigned long)f->sci, f->sci == 1 ? "" : "s", (unsigned long)f->gpes,
             f->gpes == 1 ? "" : "s", (unsigned long)f->notifies, f->notifies == 1 ? "" : "s");
    else
        LINE("SCI", "none: events found by polling the EC \xC2\xB7 %lu notification%s",
             (unsigned long)f->notifies, f->notifies == 1 ? "" : "s");
    if (f->ec[0] != '\0')
        LINE("Embedded controller", "%s \xC2\xB7 %lu timeout%s", f->ec,
             (unsigned long)f->ec_timeouts, f->ec_timeouts == 1 ? "" : "s");
    else
        LINE("Embedded controller", "none");
#undef LINE
    return n;
}

static int32_t card_top(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, int32_t h,
                        const char *title, const char *note, bool draw)
{
    if (draw) {
        look_card(s, gfx_rect_make(x, y, w, h));
        gfx_draw_text(s, fonts.medium, x + 16, y + 14, title, LOOK_TEXT);
        if (note != NULL)
            gfx_draw_text_fit(s, fonts.small, x + 16 + gfx_text_width(fonts.medium, title) + 12,
                              y + 18, note, w - 48 - gfx_text_width(fonts.medium, title),
                              LOOK_TEXT_3);
    }
    return y + 46;
}

static int32_t draw_summary(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    static char rows[8][2][120];
    size_t n = firmware_summary_rows(app.snap, rows, 8);
    int32_t h = 46 + (int32_t)n * ROW_H + 10;
    int32_t ry = card_top(s, x, y, w, h, "The firmware's code (AML)", NULL, draw);
    for (size_t i = 0; draw && i < n; i++)
        draw_key_value(s, x + 16, ry + (int32_t)i * ROW_H, w > 520 ? 160 : 130, w - 32,
                       rows[i][0], rows[i][1],
                       strncmp(rows[i][1], "not", 3) == 0 || strncmp(rows[i][1], "off", 3) == 0
                           ? COLOR_NONE : LOOK_TEXT);
    return h;
}

static int32_t draw_devices(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    const struct hwinfo_firmware *f = &app.snap->firmware;
    uint32_t n = app.snap->firmware_valid ? f->device_count : 0;
    if (n > HWINFO_FW_DEVICES_MAX)
        n = HWINFO_FW_DEVICES_MAX;
    int32_t h = 46 + (int32_t)(n > 0 ? n : 1) * ROW_H + 10;
    char note[80];
    snprintf(note, sizeof note, "%u present (their _STA)%s", n,
             (f->flags & HWINFO_FW_DEVICES_TRUNCATED) ? ", more than fit" : "");
    int32_t ry = card_top(s, x, y, w, h, "Devices", note, draw);
    if (!draw)
        return h;
    if (n == 0) {
        gfx_draw_text_fit(s, fonts.normal, x + 16, ry,
                          !app.snap->firmware_valid || f->aml_state != HWINFO_AML_RUNNING
                              ? "Not listed: the AML interpreter is not running."
                          : !(f->flags & HWINFO_FW_DEVICES_READ) ? "Not listed yet."
                                                                 : "None worth listing.",
                          w - 32, COLOR_NONE);
        return h;
    }
    int32_t kind_w = w > 620 ? 220 : 170;
    for (uint32_t i = 0; i < n; i++) {
        char kind[32], path[48];
        strlcpy(kind, f->devices[i].kind, sizeof kind);
        strlcpy(path, f->devices[i].path, sizeof path);
        gfx_draw_text_fit(s, fonts.normal, x + 16, ry + (int32_t)i * ROW_H, kind, kind_w - 8,
                          LOOK_TEXT_2);
        gfx_draw_text_fit(s, fonts.mono, x + 16 + kind_w, ry + (int32_t)i * ROW_H, path,
                          w - 32 - kind_w, LOOK_TEXT);
    }
    return h;
}

static int32_t draw_events(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    const struct snapshot *snap = app.snap;
    const struct hwinfo_firmware *f = &snap->firmware;
    uint32_t n = snap->firmware_valid ? f->event_count : 0;
    if (n > HWINFO_FW_EVENTS_MAX)
        n = HWINFO_FW_EVENTS_MAX;
    int32_t h = 46 + (int32_t)(n > 0 ? n : 1) * ROW_H + 10;
    char note[80];
    snprintf(note, sizeof note, "the last %u of %lu since boot, newest first", n,
             (unsigned long)f->event_sequence);
    int32_t ry = card_top(s, x, y, w, h, "Recent firmware events", note, draw);
    if (!draw)
        return h;
    if (n == 0) {
        gfx_draw_text_fit(s, fonts.normal, x + 16, ry, "None since boot.", w - 32, COLOR_NONE);
        return h;
    }
    int32_t when_w = 110, path_w = w > 700 ? 250 : 180;
    for (uint32_t k = 0; k < n; k++) {
        const struct hwinfo_fw_event *e = &f->events[n - 1 - k];
        int32_t ey = ry + (int32_t)k * ROW_H;
        char when[48], what[120], path[52];
        uint64_t ago = snap->uptime_system_ms > e->uptime_ms ? snap->uptime_system_ms - e->uptime_ms
                                                             : 0;
        format_duration(ago, when, sizeof when);
        size_t wl = strlen(when);
        snprintf(when + wl, sizeof when - wl, " ago");
        fw_event_text(e, what, sizeof what);
        strlcpy(path, e->path, sizeof path);
        gfx_draw_text_fit(s, fonts.normal, x + 16, ey, when, when_w - 8, LOOK_TEXT_3);
        gfx_draw_text_fit(s, fonts.mono, x + 16 + when_w, ey, path, path_w - 8, LOOK_TEXT);
        gfx_draw_text_fit(s, fonts.normal, x + 16 + when_w + path_w, ey, what,
                          w - 32 - when_w - path_w, LOOK_TEXT_2);
    }
    return h;
}

static int32_t layout(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, bool draw)
{
    bool wide = w >= 980;
    int32_t lw = wide ? (w - 12) * 45 / 100 : w, rw = wide ? w - lw - 12 : w;
    int32_t ly = y;
    ly += draw_summary(s, x, ly, lw, draw) + 12;
    ly += draw_devices(s, x, ly, lw, draw) + 12;
    if (!wide)
        return ly + draw_events(s, x, ly, w, draw) + 12 - y;
    int32_t ry = y + draw_events(s, x + lw + 12, y, rw, draw) + 12;
    return (ly > ry ? ly : ry) - y;
}

void firmware_draw(struct gfx_surface *s, const struct layout *l)
{
    if (app.snap == NULL) {
        gfx_draw_text_in(s, fonts.normal, l->body, "Measuring...", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        return;
    }
    struct gfx_rect b = l->body;
    int32_t x = b.x + 12, w = b.w - 24;
    page_total = layout(s, x, 0, w, false);
    scroll_by(&app.firmware_scroll, 0, page_total, b.h);
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, b);
    layout(s, x, b.y - (int32_t)app.firmware_scroll, w, true);
    s->clip = saved;
}

bool firmware_pointer(const struct layout *l, const struct input_event *e)
{
    return page_scroll_pointer(&app.firmware_scroll, page_total, l, e);
}
