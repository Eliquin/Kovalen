/*
 * sysmon - the System Monitor: every sensor the machine has, its
 * inventory, diagnostics and a report.
 *
 *   sysmon                 open it
 *   sysmon --report PATH   take two samples a second apart, read the
 *                          inventory and write the report to PATH; no
 *                          window (exit code 0, or 1 with the reason)
 *   sysmon --selftest      check its arithmetic without a window; exit
 *                          code = number of failed checks
 *
 * PAGES (the rail on the left; Ctrl+1 ... Ctrl+9 and Ctrl+0, Tab / Shift+Tab)
 *   Summary      what the machine is, and the verdict with its reasons
 *   Sensors      every sensor by device: current, min, max, average,
 *                expected range and status, with a sparkline; click one
 *                for its 10-minute graph and where its range comes from
 *   Thermal      every temperature as a card coloured by level: the
 *                processor's, the firmware's own sensors (ACPI thermal
 *                zones, INT3403) with their since-boot range; the fans
 *   Power        the battery in detail, the power drawn over ten minutes
 *                and the time left at that average, charger, lid,
 *                low-battery levels, the backlight as the firmware sees it
 *   Devices      the inventory, searchable (type to search)
 *   Firmware     ACPI, read only: the interpreter, its devices, the
 *                firmware's recent events
 *   Diagnostics  every check, its result, and what cannot be checked yet
 *   Events       sensors that left (or came back into) their range
 *   Drivers      every driver built into the kernel and its devices
 *   Services     the system services initk (process 1) runs: state,
 *                restarts, notes; click one (or Up/Down) for its details
 * The top bar: the refresh rate (250 ms to 5 s), Reset (min/max/average
 * and the events), Copy (the report to the clipboard) and Save report
 * (~/Documents/sysmon-YYYYMMDD-HHMMSS.txt). Ctrl+S saves, Ctrl+Shift+C
 * copies, F5 reads the inventory again, Ctrl+Q quits.
 *
 * TWO THREADS
 * The sampler thread (sample.c) does every system call and publishes
 * finished snapshots; this, the UI thread, only draws the newest one. It
 * waits for input with wm_wait_event's timeout set to when the next
 * snapshot is due, so it wakes at once for a key and on time for data,
 * and never blocks on the kernel. Only the parts of the window that
 * changed are drawn and presented (top bar, rail, page).
 */
#include "sysmon.h"
#include "golden.h"
#include "gfx/system.h"

#define VERSION "1.0"

struct app app;

#define NAV_WIDE       190
#define NAV_NARROW     52
#define NAV_ITEM_H     36
#define MESSAGE_MS     6000
#define WINDOW_W_DEFAULT 1060
#define WINDOW_H_DEFAULT 700

static const char *const page_names[PAGE_COUNT] = {
    "Summary", "Sensors", "Thermal", "Power", "Devices", "Firmware", "Diagnostics", "Events",
    "Drivers", "Services",
};
static const char *const page_keys[PAGE_COUNT] = {
    "summary", "sensors", "thermal", "power", "devices", "firmware", "diagnostics", "events",
    "drivers", "services",
};

enum { BUTTON_NONE = -1, BUTTON_RESET, BUTTON_COPY, BUTTON_SAVE, BUTTON_CLOSE };

/* ------------------------------------------------------------- layout -- */

void layout_compute(const struct gfx_surface *s, struct layout *l)
{
    int32_t w = s->width, h = s->height;
    memset(l, 0, sizeof *l);
    l->all = gfx_rect_make(0, 0, w, h);
    l->top = gfx_rect_make(0, 0, w, TOP_HEIGHT);
    l->close = wm_standalone() ? gfx_rect_make(w - 46, 0, 46, 40) : gfx_rect_make(0, 0, 0, 0);
    l->nav_labels = w >= 820;
    int32_t nav_w = l->nav_labels ? NAV_WIDE : NAV_NARROW;
    int32_t body_h = h - TOP_HEIGHT > 0 ? h - TOP_HEIGHT : 0;
    l->nav = gfx_rect_make(0, TOP_HEIGHT, nav_w, body_h);
    for (int i = 0; i < PAGE_COUNT; i++)
        l->nav_items[i] = gfx_rect_make(6, TOP_HEIGHT + 8 + i * (NAV_ITEM_H + 4), nav_w - 12,
                                        NAV_ITEM_H);
    /* Top bar, right to left: Save report, Copy, Reset; the refresh rates
     * after the title. */
    int32_t right = (l->close.w > 0 ? l->close.x : w) - 10;
    int32_t bw = look_button_width("Save report");
    l->save = gfx_rect_make(right - bw, 9, bw, LOOK_BUTTON_H);
    right = l->save.x - 8;
    bw = look_button_width("Copy");
    l->copy = gfx_rect_make(right - bw, 9, bw, LOOK_BUTTON_H);
    right = l->copy.x - 8;
    bw = look_button_width("Reset");
    l->reset = gfx_rect_make(right - bw, 9, bw, LOOK_BUTTON_H);
    int32_t x = (wm_standalone() ? 190 : nav_w + 24) + 70;      /* after "Refresh" */
    for (int i = 0; i < RATE_COUNT; i++) {
        int32_t rw = gfx_text_width(fonts.normal, rate_names[i]) + 20;
        l->rates[i] = gfx_rect_make(x, 11, rw, 26);
        x += rw + 2;
    }
    if (x > l->reset.x - 8)             /* too narrow: no rate choice in the bar */
        for (int i = 0; i < RATE_COUNT; i++)
            l->rates[i] = gfx_rect_make(0, 0, 0, 0);
    l->content = gfx_rect_make(nav_w, TOP_HEIGHT, w - nav_w > 0 ? w - nav_w : 0, body_h);
    l->header = gfx_rect_make(l->content.x + 24, l->content.y + 10,
                              l->content.w - 40 > 0 ? l->content.w - 40 : 0, 40);
    int32_t y = l->header.y + l->header.h + 4;
    if (app.message[0] != '\0') {
        l->message = gfx_rect_make(l->content.x + 16, y, l->content.w - 32, 34);
        y += 40;
    }
    int32_t bh = l->content.y + l->content.h - y - 6;
    l->body = gfx_rect_make(l->content.x + 12, y, l->content.w - 24 > 0 ? l->content.w - 24 : 0,
                            bh > 0 ? bh : 0);
}

/* -------------------------------------------------------------- state -- */

static unsigned dirty = DIRTY_ALL;

void app_invalidate(unsigned what)
{
    dirty |= what;
}

void app_message(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.message, sizeof app.message, format, args);
    va_end(args);
    app.message_error = error;
    app.message_until = uptime_ms() + MESSAGE_MS;
    app_invalidate(DIRTY_CONTENT);
}

static void set_page(enum page p)
{
    if (p >= PAGE_COUNT || p == app.page)
        return;
    app.page = p;
    app.sensor_hover = app.device_hover = app.service_hover = -1;
    app.dragging = false;
    app.search_focused = p == PAGE_DEVICES;
    app_invalidate(DIRTY_NAV | DIRTY_CONTENT);
}

/* ----------------------------------------------------- report actions -- */

static char report_text[256 * 1024];

static size_t make_report(void)
{
    return report_build(app.snap, app.inv, VERSION, report_text, sizeof report_text);
}

static void save_report(void)
{
    if (app.snap == NULL) {
        app_message(true, "Nothing measured yet; try again in a second.");
        return;
    }
    char path[256];
    int err = report_default_path(path, sizeof path, app.snap->unix_time);
    if (err < 0) {
        app_message(true, "No place to save the report: %s.", error_name(-err));
        return;
    }
    size_t n = make_report();
    err = report_save(path, report_text, n);
    if (err < 0)
        app_message(true, "The report could not be saved to %s: %s.", path, error_name(-err));
    else
        app_message(false, "Saved the report to %s.", path);
}

static void copy_report(void)
{
    size_t n = make_report();
    int err = clipboard_put_text(report_text, n);
    if (err < 0)
        app_message(true, "Could not copy the report: %s.", error_name(-err));
    else
        app_message(false, "Copied the report (%zu bytes) to the clipboard.", n);
}

static void set_rate(unsigned rate)
{
    if (rate >= RATE_COUNT || rate == app.rate)
        return;
    app.rate = rate;
    sampler_set_interval(rate_ms[rate]);
    app_invalidate(DIRTY_TOP | DIRTY_CONTENT);
}

static void reset_stats(void)
{
    sampler_reset_stats();
    app_message(false, "Minimum, maximum, average and the event log start again now.");
}

/* ------------------------------------------------------------ drawing -- */

static void draw_top(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->top, COLOR_BACKGROUND);
    int32_t x = wm_standalone() ? 16 : l->nav.w + 24;
    if (wm_standalone()) {
        gfx_draw_text_in(s, fonts.bold, gfx_rect_make(16, 0, 160, TOP_HEIGHT), "System Monitor",
                         GFX_ALIGN_LEFT, LOOK_TEXT);
        x = 190;
        if (app.hover_button == BUTTON_CLOSE)
            gfx_fill_rect(s, l->close, LOOK_DANGER);
        gfx_draw_line_smooth(s, (float)l->close.x + 17.5f, 14.5f, (float)l->close.x + 28.5f,
                             25.5f, 1.2f, LOOK_TEXT);
        gfx_draw_line_smooth(s, (float)l->close.x + 28.5f, 14.5f, (float)l->close.x + 17.5f,
                             25.5f, 1.2f, LOOK_TEXT);
    }
    if (l->rates[0].w > 0) {
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x, 0, 66, TOP_HEIGHT), "Refresh",
                         GFX_ALIGN_LEFT, LOOK_TEXT_2);
        for (int i = 0; i < RATE_COUNT; i++) {
            struct gfx_rect r = l->rates[i];
            bool on = app.rate == (unsigned)i;
            if (on)
                gfx_fill_round_rect(s, r, LOOK_RADIUS, LOOK_ACCENT);
            else
                look_hover(s, r, LOOK_RADIUS, app.hover_rate == i ? LOOK_HOT : 0);
            gfx_draw_text_in(s, fonts.normal, r, rate_names[i], GFX_ALIGN_CENTER,
                             on ? LOOK_TEXT : LOOK_TEXT_2);
        }
    }
    look_button(s, l->reset, "Reset", LOOK_BUTTON_NORMAL,
                app.hover_button == BUTTON_RESET ? LOOK_HOT : 0);
    look_button(s, l->copy, "Copy", LOOK_BUTTON_NORMAL,
                app.hover_button == BUTTON_COPY ? LOOK_HOT : 0);
    look_button(s, l->save, "Save report", LOOK_BUTTON_PRIMARY,
                app.hover_button == BUTTON_SAVE ? LOOK_HOT : 0);
}

static void draw_nav(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, l->nav, COLOR_BACKGROUND);
    gfx_draw_vline(s, l->nav.x + l->nav.w - 1, l->nav.y, l->nav.h, gfx_rgba(0, 0, 0, 0x60));
    for (int i = 0; i < PAGE_COUNT; i++) {
        struct gfx_rect r = l->nav_items[i];
        look_nav_item(s, r, app.page == (enum page)i ? LOOK_ON
                            : app.hover_nav == i ? LOOK_HOT : 0);
        icon_page(s, (enum page)i, r.x + 12, r.y + 10, 16, LOOK_TEXT);
        if (l->nav_labels)
            gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 42, r.y, r.w - 46, r.h),
                             page_names[i], GFX_ALIGN_LEFT, LOOK_TEXT);
    }
    /* The verdict at the bottom of the rail, always in view. */
    if (app.snap != NULL && l->nav.h > 300) {
        enum verdict v = (enum verdict)app.snap->verdict;
        uint32_t color = v == VERDICT_PROBLEM ? LOOK_DANGER
                       : v == VERDICT_ATTENTION ? LOOK_WARNING : LOOK_GOOD;
        int32_t y = l->nav.y + l->nav.h - 40;
        gfx_fill_circle(s, (float)l->nav.x + 26.5f, (float)y + 14.5f, 6.0f, color);
        if (l->nav_labels)
            gfx_draw_text_in(s, fonts.bold, gfx_rect_make(l->nav.x + 42, y, l->nav.w - 50, 30),
                             verdict_name(v), GFX_ALIGN_LEFT, LOOK_TEXT);
    }
}

static void draw_content(struct gfx_surface *s, const struct layout *l)
{
    gfx_fill_rect(s, gfx_rect_make(l->content.x, l->content.y, 10, 10), COLOR_BACKGROUND);
    fill_top_left_rounded(s, l->content, 8, COLOR_PANEL, gfx_rgba(0, 0, 0, 0x60));
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, gfx_rect_inset(l->content, 1));
    gfx_draw_text_in(s, fonts.title, gfx_rect_make(l->header.x, l->header.y, 220, l->header.h),
                     page_names[app.page], GFX_ALIGN_LEFT, LOOK_TEXT);
    char info[160];
    if (app.snap == NULL)
        snprintf(info, sizeof info, "Measuring...");
    else
        snprintf(info, sizeof info, "Updated every %s \xC2\xB7 a sample takes %u ms%s",
                 rate_names[app.rate], (app.snap->sample_cost_us + 500) / 1000,
                 app.snap->root ? "" : " \xC2\xB7 serial numbers: root only");
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(l->header.x + 230, l->header.y,
                                                    l->header.w - 230, l->header.h),
                     info, GFX_ALIGN_RIGHT, LOOK_TEXT_3);
    if (app.message[0] != '\0') {
        struct gfx_rect r = l->message;
        uint32_t tint = app.message_error ? gfx_rgba(0xE5, 0x4B, 0x4B, 0x30)
                                          : gfx_rgba(0x2D, 0x7D, 0xD2, 0x30);
        gfx_fill_round_rect(s, r, LOOK_CARD_RADIUS, tint);
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 14, r.y, r.w - 24, r.h),
                         app.message, GFX_ALIGN_LEFT, LOOK_TEXT);
    }
    switch (app.page) {
    case PAGE_SUMMARY:     summary_draw(s, l); break;
    case PAGE_SENSORS:     sensors_draw(s, l); break;
    case PAGE_THERMAL:     thermal_draw(s, l); break;
    case PAGE_POWER:       power_draw(s, l); break;
    case PAGE_FIRMWARE:    firmware_draw(s, l); break;
    case PAGE_DEVICES:     devices_draw(s, l); break;
    case PAGE_DIAGNOSTICS: diagnostics_draw(s, l); break;
    case PAGE_EVENTS:      events_draw(s, l); break;
    case PAGE_DRIVERS:     drivers_draw(s, l); break;
    case PAGE_SERVICES:    services_draw(s, l); break;
    case PAGE_COUNT:       break;
    }
    s->clip = saved;
}

static void flush(void)
{
    if (dirty == 0 || !app.visible || app.window == NULL)
        return;
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    uint64_t start = uptime_ms();
    struct layout l;
    layout_compute(s, &l);
    gfx_reset_clip(s);
    struct gfx_rect rects[3];
    size_t count = 0;
    if (dirty & DIRTY_TOP) {
        draw_top(s, &l);
        rects[count++] = l.top;
    }
    if (dirty & DIRTY_NAV) {
        draw_nav(s, &l);
        rects[count++] = l.nav;
    }
    if (dirty & DIRTY_CONTENT) {
        draw_content(s, &l);
        rects[count++] = l.content;
    }
    int err = dirty == DIRTY_ALL ? wm_window_present(app.window, NULL, 0)
                                 : wm_window_present(app.window, rects, count);
    dirty = 0;
    app.draw_cost_us = (uptime_ms() - start) * 1000;
    if (err == -EPIPE)
        app.quit = true;
}

/* -------------------------------------------------------------- input -- */

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    bool ctrl = (e->modifiers & MOD_CTRL) != 0, shift = (e->modifiers & MOD_SHIFT) != 0;
    if (ctrl && e->key == KEY_Q) {
        app.quit = true;
        return;
    }
    if (ctrl && e->key >= KEY_1 && e->key <= KEY_0) {   /* Ctrl+1 ... Ctrl+9, Ctrl+0 */
        set_page((enum page)(e->key - KEY_1));
        return;
    }
    if (ctrl && e->key == KEY_S) {
        save_report();
        return;
    }
    if (ctrl && shift && e->key == KEY_C) {
        copy_report();
        return;
    }
    if (e->key == KEY_F5) {
        sampler_refresh_inventory();
        app_message(false, "Reading the inventory again...");
        return;
    }
    if (e->key == KEY_TAB && !ctrl) {
        set_page((enum page)((app.page + (shift ? PAGE_COUNT - 1 : 1)) % PAGE_COUNT));
        return;
    }
    bool used = false;
    switch (app.page) {
    case PAGE_SENSORS: used = sensors_key(&l, e); break;
    case PAGE_DEVICES: used = devices_key(&l, e); break;
    case PAGE_SERVICES: used = services_key(&l, e); break;
    default: {
        int64_t *scroll = app.page == PAGE_SUMMARY ? &app.summary_scroll
                        : app.page == PAGE_DIAGNOSTICS ? &app.diag_scroll
                        : app.page == PAGE_DRIVERS ? &app.drivers_scroll
                        : app.page == PAGE_THERMAL ? &app.thermal_scroll
                        : app.page == PAGE_POWER ? &app.power_scroll
                        : app.page == PAGE_FIRMWARE ? &app.firmware_scroll : &app.events_scroll;
        int64_t step = e->key == KEY_DOWN ? 40 : e->key == KEY_UP ? -40
                     : e->key == KEY_PAGE_DOWN ? l.body.h - 40 : e->key == KEY_PAGE_UP ? 40 - l.body.h
                     : e->key == KEY_HOME ? -((int64_t)1 << 40) : e->key == KEY_END ? (int64_t)1 << 40 : 0;
        if (step != 0) {
            *scroll += step;            /* the page clamps it when drawing */
            if (*scroll < 0)
                *scroll = 0;
            used = true;
        }
        break;
    }
    }
    if (used)
        app_invalidate(DIRTY_CONTENT);
    else if (e->key == KEY_ESCAPE && wm_standalone())
        app.quit = true;
}

static void on_pointer(const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    if (s == NULL)
        return;
    struct layout l;
    layout_compute(s, &l);
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    int nav = -1;
    for (int i = 0; i < PAGE_COUNT; i++)
        if (gfx_rect_contains(l.nav_items[i], e->x, e->y))
            nav = i;
    if (nav != app.hover_nav) {
        app.hover_nav = nav;
        app_invalidate(DIRTY_NAV);
    }
    int rate = -1;
    for (int i = 0; i < RATE_COUNT; i++)
        if (gfx_rect_contains(l.rates[i], e->x, e->y))
            rate = i;
    int button = gfx_rect_contains(l.reset, e->x, e->y) ? BUTTON_RESET
               : gfx_rect_contains(l.copy, e->x, e->y) ? BUTTON_COPY
               : gfx_rect_contains(l.save, e->x, e->y) ? BUTTON_SAVE
               : gfx_rect_contains(l.close, e->x, e->y) ? BUTTON_CLOSE : BUTTON_NONE;
    if (rate != app.hover_rate || button != app.hover_button) {
        app.hover_rate = rate;
        app.hover_button = button;
        app_invalidate(DIRTY_TOP);
    }
    if (pressed) {
        if (nav >= 0) {
            set_page((enum page)nav);
            return;
        }
        if (rate >= 0) {
            set_rate((unsigned)rate);
            return;
        }
        switch (button) {
        case BUTTON_RESET: reset_stats(); return;
        case BUTTON_COPY:  copy_report(); return;
        case BUTTON_SAVE:  save_report(); return;
        case BUTTON_CLOSE: app.quit = true; return;
        default: break;
        }
    }
    if (!gfx_rect_contains(l.content, e->x, e->y) && !app.dragging &&
        app.sensor_hover < 0 && app.device_hover < 0 && app.service_hover < 0)
        return;
    bool changed = false;
    switch (app.page) {
    case PAGE_SUMMARY:     changed = summary_pointer(&l, e); break;
    case PAGE_SENSORS:     changed = sensors_pointer(&l, e); break;
    case PAGE_THERMAL:     changed = thermal_pointer(&l, e); break;
    case PAGE_POWER:       changed = power_pointer(&l, e); break;
    case PAGE_FIRMWARE:    changed = firmware_pointer(&l, e); break;
    case PAGE_DEVICES:     changed = devices_pointer(&l, e); break;
    case PAGE_DIAGNOSTICS: changed = diagnostics_pointer(&l, e); break;
    case PAGE_EVENTS:      changed = events_pointer(&l, e); break;
    case PAGE_DRIVERS:     changed = drivers_pointer(&l, e); break;
    case PAGE_SERVICES:    changed = services_pointer(&l, e); break;
    case PAGE_COUNT:       break;
    }
    if (changed)
        app_invalidate(DIRTY_CONTENT);
}

/* ------------------------------------------------ reference pictures -- */

/* The window drawn headless from scene.c's made-up machine, one picture
 * per page a person checks most (PLAN.md TK7): Summary, Sensors (a
 * sensor selected), Thermal, Power, Devices and Services (one selected). */
#define SCENE_W 1060
#define SCENE_H 700
struct scene_picture { const char *name; enum page page; uint64_t expected; };
static const struct scene_picture scene_pictures[] = {
    { "summary",  PAGE_SUMMARY,  0xd851e0f6150b131cull },
    { "sensors",  PAGE_SENSORS,  0x02309099b1d32cfeull },
    { "thermal",  PAGE_THERMAL,  0x4d75b028500df061ull },
    { "power",    PAGE_POWER,    0x9ba5b683d56af37eull },
    { "devices",  PAGE_DEVICES,  0x770295d2e672593aull },
    { "services", PAGE_SERVICES, 0xcb4416b5ccd7aca1ull },
};

int sysmon_pictures(void)
{
    ui_init();
    scene_build();
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, SCENE_W, SCENE_H) < 0) {
        printf("sysmon selftest: no memory for the pictures\n");
        return 1;
    }
    int failures = 0;
    for (size_t i = 0; i < sizeof scene_pictures / sizeof scene_pictures[0]; i++) {
        app.hover_nav = app.hover_rate = app.hover_button = -1;
        app.sensor_hover = app.device_hover = app.service_hover = app.hover_margin = -1;
        app.device_selected = -1;
        app.rate = 2;
        app.margin = 10;
        app.message[0] = '\0';
        app.page = scene_pictures[i].page;
        app.search_focused = app.page == PAGE_DEVICES;
        strlcpy(app.sensor_selected, app.page == PAGE_SENSORS ? "cpu.pkg.temp" : "",
                sizeof app.sensor_selected);
        strlcpy(app.service_selected, app.page == PAGE_SERVICES ? "netk" : "",
                sizeof app.service_selected);
        struct layout l;
        layout_compute(&s, &l);
        gfx_reset_clip(&s);
        draw_top(&s, &l);
        draw_nav(&s, &l);
        draw_content(&s, &l);
        if (golden_check("sysmon", scene_pictures[i].name, &s, scene_pictures[i].expected) < 0)
            failures++;
    }
    gfx_surface_free(&s);
    return failures;
}

/* ----------------------------------------------------------- settings -- */

/*
 * The System Monitor's settings (settings.h), as it was left:
 *   view.page        summary | sensors | thermal | power | devices | firmware |
 *                    diagnostics | events | drivers | services
 *   sample.rate      the refresh in ms: 250, 500, 1000, 2000 or 5000
 *   sample.margin    amber within this many per cent of a limit (1-50)
 *   window.width/height
 */
static void load_settings(struct settings *s)
{
    const char *page = settings_get_string(s, "view", "page", "summary");
    app.page = PAGE_SUMMARY;
    for (int i = 0; i < PAGE_COUNT; i++)
        if (strcmp(page, page_keys[i]) == 0)
            app.page = (enum page)i;
    int64_t ms = settings_get_int(s, "sample", "rate", 1000);
    app.rate = 2;
    for (int i = 0; i < RATE_COUNT; i++)
        if (ms == rate_ms[i])
            app.rate = (unsigned)i;
    app.margin = (unsigned)settings_get_int_in(s, "sample", "margin", 10, 1, 50);
}

static void save_settings(struct settings *s)
{
    if (s == NULL)
        return;
    if (strcmp(settings_get_string(s, "view", "page", ""), page_keys[app.page]) != 0)
        settings_set_string(s, "view", "page", page_keys[app.page]);
    if (settings_get_int(s, "sample", "rate", 1000) != rate_ms[app.rate])
        settings_set_int(s, "sample", "rate", rate_ms[app.rate]);
    if (settings_get_int(s, "sample", "margin", 10) != (int64_t)app.margin)
        settings_set_int(s, "sample", "margin", app.margin);
    const struct gfx_surface *surface = wm_window_surface(app.window);
    if (surface != NULL) {
        if (surface->width != settings_get_int(s, "window", "width", WINDOW_W_DEFAULT))
            settings_set_int(s, "window", "width", surface->width);
        if (surface->height != settings_get_int(s, "window", "height", WINDOW_H_DEFAULT))
            settings_set_int(s, "window", "height", surface->height);
    }
    if (settings_dirty(s))
        settings_save(s);
}

/* --------------------------------------------------------------- main -- */

/* `sysmon --report PATH`: no window, no thread. */
static int report_mode(const char *path)
{
    sampler_set_interval(1000);
    sampler_run_once();
    sleep_ms(1000);
    sampler_run_once();                 /* rates need two samples */
    sampler_read_inventory_now();
    app.snap = snapshot_acquire();
    app.inv = inventory_acquire();
    size_t n = make_report();
    int err = report_save(path, report_text, n);
    if (err < 0) {
        printf("sysmon: can't write %s: %s\n", path, error_name(-err));
        return 1;
    }
    printf("sysmon: wrote %s (%zu bytes, %u sensors, verdict %s)\n", path, n,
           app.snap != NULL ? app.snap->sensor_count : 0,
           app.snap != NULL ? verdict_name((enum verdict)app.snap->verdict) : "none");
    return 0;
}

/* `sysmon --print PART[,PART...]`: those parts of the report on the
 * console, no window (the shell's `hw` and `boot`). One sample, or two a
 * second apart when a part shows rates. */
static const struct { const char *name; unsigned parts; const char *devices; } print_parts[] = {
    { "summary",    REPORT_HEADER | REPORT_VERDICT, NULL },
    { "verdict",    REPORT_VERDICT, NULL },
    { "sensors",    REPORT_SENSORS | REPORT_EVENTS, NULL },
    { "watchdog",   REPORT_WATCHDOG, NULL },
    { "interrupts", REPORT_INTERRUPTS, NULL },
    { "drivers",    REPORT_DRIVERS, NULL },
    { "services",   REPORT_SERVICES, NULL },
    { "board",      REPORT_BOARD, NULL },
    { "boot",       REPORT_BOOT, NULL },
    { "devices",    REPORT_DEVICES, NULL },
    { "usb",        REPORT_DEVICES, "USB" },
    { "disks",      REPORT_DISKS, NULL },
    { "thermal",    REPORT_THERMAL, NULL },
    { "power",      REPORT_POWER, NULL },
    { "firmware",   REPORT_FIRMWARE, NULL },
    { "all",        REPORT_ALL, NULL },
};

static int print_mode(const char *list)
{
    unsigned parts = 0;
    const char *p = list;
    while (*p != '\0') {
        size_t n = 0;
        while (p[n] != '\0' && p[n] != ',')
            n++;
        bool known = false;
        for (size_t i = 0; i < sizeof print_parts / sizeof print_parts[0]; i++) {
            if (strlen(print_parts[i].name) == n && strncmp(p, print_parts[i].name, n) == 0) {
                parts |= print_parts[i].parts;
                if (print_parts[i].devices != NULL)
                    report_only_devices(print_parts[i].devices);
                known = true;
            }
        }
        if (!known) {
            printf("sysmon: no part '%.*s'; parts:", (int)n, p);
            for (size_t i = 0; i < sizeof print_parts / sizeof print_parts[0]; i++)
                printf(" %s", print_parts[i].name);
            printf("\n");
            return 2;
        }
        p += n;
        if (*p == ',')
            p++;
    }
    if (parts == 0)
        return 2;
    sampler_set_interval(1000);
    sampler_run_once();
    if (parts & (REPORT_SENSORS | REPORT_INTERRUPTS | REPORT_VERDICT | REPORT_POWER)) {
        sleep_ms(1000);
        sampler_run_once();             /* rates need two samples */
    }
    if (parts & (REPORT_BOARD | REPORT_BOOT | REPORT_DEVICES | REPORT_DISKS | REPORT_HEADER))
        sampler_read_inventory_now();
    app.snap = snapshot_acquire();
    app.inv = inventory_acquire();
    size_t n = report_build_parts(app.snap, app.inv, VERSION, parts, report_text,
                                  sizeof report_text);
    const char *text = report_text;
    while (*text == '\n')                /* no blank line before the first heading */
        text++;
    console_write(text, n - (size_t)(text - report_text));
    return 0;
}

/* Settings > Region's temperature unit. The desktop's choices come first;
 * when the desktop hasn't sent any yet, the saved system file decides. */
static void follow_choices(void)
{
    struct system_choices c;
    if (!wm_system_choices(&c))
        system_choices_load(&c);
    units_set_temperature(c.temperature);
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                printf("usage: sysmon --selftest [--golden-out DIR]\n");
                return 2;
            }
        int failed = selftest_run();
        return failed + sysmon_pictures();
    }
    if (argc == 3 && strcmp(argv[1], "--report") == 0)
        return report_mode(argv[2]);
    if (argc == 3 && strcmp(argv[1], "--print") == 0)
        return print_mode(argv[2]);
    if (argc > 1) {
        printf("usage: sysmon                 open the System Monitor\n"
               "       sysmon --report PATH   write a report (no window)\n"
               "       sysmon --print PARTS   print parts of it (summary, sensors, drivers,\n"
               "                              usb, board, boot, ... all), comma-separated\n"
               "       sysmon --selftest      check its calculations\n");
        return 2;
    }
    ui_init();
    app.visible = true;
    app.hover_nav = app.hover_rate = app.hover_button = -1;
    app.sensor_hover = app.device_hover = app.device_selected = app.service_hover = -1;
    app.hover_margin = -1;
    struct settings *prefs = settings_open("sysmon");
    load_settings(prefs);
    app.search_focused = app.page == PAGE_DEVICES;
    int err = sampler_start(rate_ms[app.rate], app.margin);
    if (err < 0) {
        settings_close(prefs);
        printf("sysmon: can't start the sampler thread: %s\n", error_name(-err));
        return 1;
    }
    int32_t width = (int32_t)settings_get_int_in(prefs, "window", "width", WINDOW_W_DEFAULT,
                                                 560, 4096);
    int32_t height = (int32_t)settings_get_int_in(prefs, "window", "height", WINDOW_H_DEFAULT,
                                                  360, 4096);
    app.window = wm_window_open("System Monitor", width, height, WM_FLAG_RESIZABLE, "sysmon",
                                &err);
    if (app.window == NULL)
        app.window = wm_window_open("System Monitor", WINDOW_W_DEFAULT, WINDOW_H_DEFAULT,
                                    WM_FLAG_RESIZABLE, "sysmon", &err);
    if (app.window == NULL) {
        sampler_stop();
        settings_close(prefs);
        printf("sysmon: can't open a window: %s\n", error_name(err));
        return 1;
    }
    follow_choices();
    uint64_t shown_seq = 0, shown_inv = 0, seen_at = uptime_ms();
    int status = 0;
    while (!app.quit) {
        uint64_t now = uptime_ms();
        uint64_t seq = snapshot_latest_seq();
        if (seq != shown_seq) {
            if (app.snap != NULL)
                snapshot_release(app.snap);
            app.snap = snapshot_acquire();
            shown_seq = app.snap != NULL ? app.snap->seq : 0;
            seen_at = now;
            app_invalidate(DIRTY_CONTENT | DIRTY_NAV);
        }
        uint64_t gen = inventory_latest_generation();
        if (gen != shown_inv) {
            if (app.inv != NULL)
                inventory_release(app.inv);
            app.inv = inventory_acquire();
            shown_inv = app.inv != NULL ? app.inv->generation : 0;
            if (app.page == PAGE_DEVICES || app.page == PAGE_SUMMARY)
                app_invalidate(DIRTY_CONTENT);
        }
        if (app.message[0] != '\0' && now >= app.message_until) {
            app.message[0] = '\0';
            app_invalidate(DIRTY_CONTENT);
        }
        flush();
        /* Wake when the next snapshot should be there (a little after the
         * interval), or at the message's end, or for input. */
        now = uptime_ms();
        uint64_t wake = seen_at + rate_ms[app.rate] + 15;
        if (wake <= now)
            wake = now + 20;            /* late: look again soon */
        if (app.message[0] != '\0' && app.message_until < wake)
            wake = app.message_until;
        struct wm_event e;
        int r = wm_wait_event(&e, wake > now ? wake - now : 1);
        if (r < 0) {
            status = r;
            break;
        }
        if (r == 0)
            continue;
        switch (e.type) {
        case WM_EVENT_KEY:     on_key(&e.input); break;
        case WM_EVENT_POINTER: on_pointer(&e.input); break;
        case WM_EVENT_RESIZE:  app_invalidate(DIRTY_ALL); break;
        case WM_EVENT_VISIBLE:
            app.visible = e.on;
            if (e.on)
                app_invalidate(DIRTY_ALL);
            break;
        case WM_EVENT_CLOSE:   app.quit = true; break;
        case WM_EVENT_CHOSEN:        /* we ask for no files (wm_choose) */
        case WM_EVENT_SAVED:
        case WM_EVENT_SETTINGS:         /* Settings > Region: the temperature unit */
            follow_choices();
            app_invalidate(DIRTY_ALL);
            break;
        case WM_EVENT_GONE:
            status = -EPIPE;
            app.quit = true;
            break;
        default: break;
        }
    }
    sampler_stop();
    if (status != -EPIPE)
        save_settings(prefs);
    settings_close(prefs);
    wm_window_close(app.window);
    return 0;
}
