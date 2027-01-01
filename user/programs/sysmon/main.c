/*
 * sysmon - the System Monitor: every sensor the machine has, its
 * inventory, diagnostics and a report.
 *
 *   sysmon                 open it
 *   sysmon --report PATH   take two samples a second apart, read the
 *                          inventory and write the report to PATH; no
 *                          window (exit code 0, or 1 with the reason)
 *   sysmon --print PARTS   parts of the report on the console
 *   sysmon --json          what it sees, as JSON, for programs and agents
 *   sysmon --selftest      check its arithmetic, its window and its
 *                          pictures without a window; exit code = number
 *                          of failed checks
 *
 * PAGES (the rail on the left, which scrolls in a short window; Ctrl+1 ...
 * Ctrl+9 and Ctrl+0, Ctrl+Tab / Ctrl+Shift+Tab)
 *   Summary      what the machine is, and the verdict with its reasons
 *   Sensors      every sensor by device: current, min, max, average,
 *                expected range and status, with a sparkline; a filter;
 *                select one for its 10-minute graph and where its range
 *                comes from
 *   Thermal      every temperature as a card coloured by level, with its
 *                graph: the processor's, the firmware's own sensors (ACPI
 *                thermal zones, INT3403) with their since-boot range; fans
 *   Power        the battery in detail, the power drawn over ten minutes
 *                and the time left at that average, charger, lid,
 *                low-battery levels, the backlight as the firmware sees it
 *   Devices      the inventory, searchable (type to search)
 *   Firmware     ACPI, read only: the interpreter, its devices, the
 *                firmware's recent events
 *   Diagnostics  every check, its result, and what cannot be checked yet
 *   Events       sensors that left (or came back into) their range, and
 *                the kernel watchdog's reports
 *   Drivers      every driver built into the kernel and its devices
 *   Services     the system services initk (process 1) runs: state,
 *                restarts, notes; select one for its details
 * The top bar: the refresh rate (250 ms to 5 s), Reset (min/max/average
 * and the events), Copy (the report to the clipboard) and Save report
 * (~/Documents/sysmon-YYYYMMDD-HHMMSS.txt). Ctrl+S saves, Ctrl+Shift+C
 * copies the report, Ctrl+C what is selected (a sensor, a device, a
 * service, the diagnostics), Ctrl+F searches, F5 reads the inventory
 * again, Ctrl+Q quits.
 *
 * TWO THREADS
 * The sampler thread (sample.c) does every system call and publishes
 * finished snapshots; this, the UI thread, is a kui app (view.c and the
 * view_*.c pages) that only shows the newest one. A timer (MSG_TICK) at
 * the refresh rate looks for a newer snapshot; the view is described
 * again only for a message, and kui redraws what changed. The UI thread
 * never blocks on the kernel.
 */
#include "sysmon.h"
#include "golden.h"
#include "gfx/system.h"

#define VERSION "2.0"

struct app app;

#define MESSAGE_MS       6000
#define WINDOW_W_DEFAULT 1060
#define WINDOW_H_DEFAULT 700

static struct settings *prefs;
static int32_t window_w = WINDOW_W_DEFAULT, window_h = WINDOW_H_DEFAULT;

/* -------------------------------------------------------------- timers -- */

static void timer_stop(int *id)
{
    if (*id > 0 && app.kui != NULL)
        kui_timer_stop(app.kui, *id);
    *id = 0;
}

static int timer_start(uint32_t msg, uint32_t ms, bool repeat)
{
    if (app.kui == NULL || app.scene)
        return 0;
    int id = kui_timer_start(app.kui, msg, ms, repeat);
    return id > 0 ? id : 0;             /* none left: the view stays as it is */
}

/* Look for a new snapshot a little after each is due. */
static void ticking(void)
{
    timer_stop(&app.tick_timer);
    app.tick_timer = timer_start(MSG_TICK, rate_ms[app.rate] + 15, true);
}

void app_message(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(app.message, sizeof app.message, format, args);
    va_end(args);
    app.message_error = error;
    timer_stop(&app.message_timer);
    app.message_timer = timer_start(MSG_MESSAGE_END, MESSAGE_MS, false);
}

/* Give the keyboard to `id`: now if it is laid out, else after the frame
 * that adds it (the search field of a page just opened). */
static kui_id focus_wanted;
static int focus_tries;

static void focus_later(kui_id id)
{
    if (app.kui == NULL || id == 0)
        return;
    int r = kui_act(kui_app_ui(app.kui), id, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    if (r != -ENOENT) {
        focus_wanted = 0;
        return;
    }
    focus_wanted = id;
    focus_tries = 4;
    if (kui_timer_start(app.kui, MSG_FOCUS_LATER, 1, false) < 0)
        focus_wanted = 0;
}

static void focus_now(void)
{
    if (focus_wanted == 0 || app.kui == NULL)
        return;
    int r = kui_act(kui_app_ui(app.kui), focus_wanted, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    if (r == -ENOENT && --focus_tries > 0 &&
        kui_timer_start(app.kui, MSG_FOCUS_LATER, 1, false) > 0)
        return;                         /* not laid out yet: next frame */
    focus_wanted = 0;
}

/* ------------------------------------------------------------- actions -- */

void app_set_page(enum page p)
{
    if (p >= PAGE_COUNT || p == app.page)
        return;
    app.page = p;
    if (p == PAGE_DEVICES)
        focus_later(devices_search_id());   /* type to search, as before */
}

static char report_text[256 * 1024];

size_t app_report(char *out, size_t size)
{
    return report_build(app.snap, app.inv, VERSION, out, size);
}

static void save_report(void)
{
    if (app.snap == NULL) {
        app_message(true, "Nothing measured yet; try again in a second.");
        return;
    }
    char path[256];
    int err = report_default_path(path, sizeof path, app.snap->unix_time);
    if (err == 0)
        err = report_unique_path(path, sizeof path);
    if (err < 0) {
        app_message(true, "No place to save the report: %s.", error_name(err));
        return;
    }
    size_t n = app_report(report_text, sizeof report_text);
    err = report_save(path, report_text, n);
    if (err < 0)
        app_message(true, "The report could not be saved to %s: %s.", path, error_name(err));
    else
        app_message(false, "Saved the report to %s.", path);
}

void app_copy_text(const char *what, const char *text, size_t length)
{
    if (app.scene) {
        app_message(false, "Copied %s (%zu bytes) to the clipboard.", what, length);
        return;
    }
    int err = clipboard_put_text(text, length);
    if (err < 0)
        app_message(true, "Could not copy %s: %s.", what, error_name(err));
    else
        app_message(false, "Copied %s (%zu bytes) to the clipboard.", what, length);
}

static void copy_report(void)
{
    size_t n = app_report(report_text, sizeof report_text);
    app_copy_text("the report", report_text, n);
}

/* Ctrl+C: what is selected on this page. */
static void copy_selected(void)
{
    switch (app.page) {
    case PAGE_SENSORS:     sensors_copy(); break;
    case PAGE_DEVICES:     devices_copy(); break;
    case PAGE_SERVICES:    services_copy(); break;
    case PAGE_DIAGNOSTICS: diagnostics_copy(); break;
    default:               copy_report(); break;
    }
}

static void set_rate(unsigned rate)
{
    if (rate >= RATE_COUNT || rate == app.rate)
        return;
    app.rate = rate;
    if (!app.scene)
        sampler_set_interval(rate_ms[rate]);
    ticking();
}

static void reset_stats(void)
{
    if (!app.scene)
        sampler_reset_stats();
    app_message(false, "Minimum, maximum, average and the event log start again now.");
}

static void find(void)
{
    if (app.page == PAGE_SENSORS)
        focus_later(sensors_filter_id());
    else if (app.page == PAGE_DEVICES)
        focus_later(devices_search_id());
    else
        app_message(false, "This page has no search; Sensors and Devices have one.");
}

/* ---------------------------------------------------------- the log -- */

/*
 * The sensor log (sensorlog.c, K567): rows are added here as the window
 * takes each new snapshot; the file is saved by a kui task every
 * LOG_SAVE_MS, when logging stops and - once kui's tasks have ended -
 * when the window closes (main). One save at a time: a save still
 * running when the timer comes is simply followed by the next one.
 */
bool app_log_chosen(const char *key)
{
    for (uint32_t i = 0; i < app.log_count; i++)
        if (strcmp(app.log_keys[i], key) == 0)
            return true;
    return false;
}

void app_log_choose(const char *key, bool on)
{
    if (app.log.active) {
        app_message(false, "The log that is running keeps its sensors; stop it to choose "
                           "others.");
        return;
    }
    if (!sensorlog_key_ok(key))
        return;
    for (uint32_t i = 0; i < app.log_count; i++) {
        if (strcmp(app.log_keys[i], key) != 0)
            continue;
        if (!on) {
            memmove(&app.log_keys[i], &app.log_keys[i + 1],
                    (app.log_count - i - 1) * sizeof app.log_keys[0]);
            app.log_count--;
        }
        return;
    }
    if (!on)
        return;
    if (app.log_count == LOG_SENSORS_MAX) {
        app_message(true, "A log holds at most %d sensors; untick one first.",
                    LOG_SENSORS_MAX);
        return;
    }
    strlcpy(app.log_keys[app.log_count++], key, LOG_KEY_MAX);
}

static int64_t log_save_work(void *data, const kui_task *task)
{
    (void)task;
    const char *bytes = data;           /* the path, '\0', then the text */
    size_t path_length = strlen(bytes);
    size_t length;
    memcpy(&length, bytes + path_length + 1, sizeof length);
    return sensorlog_save(bytes, bytes + path_length + 1 + sizeof length, length);
}

/* Save the log as it is now, as a task (headless: not at all). */
static void log_save_soon(void)
{
    if (app.scene || app.kui == NULL || app.log.text == NULL || app.log_task > 0)
        return;
    size_t path_length = strlen(app.log.path), length = app.log.length;
    char *bytes = malloc(path_length + 1 + sizeof length + length);
    if (bytes == NULL) {
        app_message(true, "No memory to save the sensor log now; it is tried again later.");
        return;
    }
    memcpy(bytes, app.log.path, path_length + 1);
    memcpy(bytes + path_length + 1, &length, sizeof length);
    memcpy(bytes + path_length + 1 + sizeof length, app.log.text, length);
    int id = kui_task_start(app.kui, MSG_LOG_SAVED, log_save_work, bytes);
    if (id < 0) {
        free(bytes);
        return;                         /* the timer tries again */
    }
    app.log_task = id;
    app.log_saving = bytes;
}

/* The log ended (stopped, full, or a save failed): the last save, and
 * the log freed once nothing reads it. */
static void log_end(void)
{
    timer_stop(&app.log_timer);
    app.log.active = false;
    log_save_soon();
}

static void log_saved(const struct kui_msg *m)
{
    if ((int)m->last != app.log_task)
        return;
    free(app.log_saving);
    app.log_saving = NULL;
    app.log_task = 0;
    if (m->value < 0) {
        app_message(true, "The sensor log could not be saved to %s: %s. Logging stopped.",
                    app.log.path, error_name((int)m->value));
        timer_stop(&app.log_timer);
        sensorlog_free(&app.log);
        return;
    }
    if (!app.log.active && app.log.text != NULL) {
        if (app.log.full)
            app_message(true, "The sensor log reached its limit of %u MB and stopped: %s "
                              "(%llu rows).", LOG_MAX_BYTES / (1024 * 1024), app.log.path,
                        (unsigned long long)app.log.rows);
        else
            app_message(false, "Saved the log of %u sensors (%llu rows) to %s.",
                        app.log.count, (unsigned long long)app.log.rows, app.log.path);
        sensorlog_free(&app.log);
    }
}

void app_log_toggle(void)
{
    if (app.log.active) {
        log_end();
        if (app.scene) {
            app_message(false, "Stopped the log of %u sensors (%llu rows).", app.log.count,
                        (unsigned long long)app.log.rows);
            sensorlog_free(&app.log);
        }
        return;
    }
    if (app.log.text != NULL || app.log_task > 0) {
        app_message(false, "The last log is still being saved; try again in a moment.");
        return;
    }
    if (app.log_count == 0) {
        app_message(false, "Choose the sensors to log first: select one on the Sensors page "
                           "and tick \"Log this sensor\".");
        return;
    }
    if (app.snap == NULL) {
        app_message(true, "Nothing measured yet; try again in a second.");
        return;
    }
    char path[256];
    int err = app.scene ? (strlcpy(path, "/tmp/sysmon-log-scene.csv", sizeof path), 0)
                        : sensorlog_default_path(path, sizeof path, app.snap->unix_time);
    if (err == 0)
        err = sensorlog_start(&app.log, app.log_keys, app.log_count, app.snap, path);
    if (err == 0)
        err = sensorlog_add(&app.log, app.snap) < 0 ? -ENOSPC : 0;
    if (err < 0) {
        sensorlog_free(&app.log);
        app_message(true, "The sensor log could not start: %s.", error_name(err));
        return;
    }
    app.log_timer = timer_start(MSG_LOG_SAVE, LOG_SAVE_MS, true);
    log_save_soon();                    /* the file is there from the start */
    app_message(false, "Logging %u sensor%s every %s to %s (at most %u MB).", app.log_count,
                app.log_count == 1 ? "" : "s", rate_names[app.rate], path,
                LOG_MAX_BYTES / (1024 * 1024));
}

/* A new snapshot: its row. */
static void log_row(void)
{
    if (!app.log.active || app.snap == NULL)
        return;
    if (sensorlog_add(&app.log, app.snap) == -ENOSPC)
        log_end();                      /* full: said once saved (log_saved) */
}

/* A newer snapshot or inventory from the sampler: hold it instead. */
static void take_new(void)
{
    if (app.scene)
        return;
    uint64_t seq = snapshot_latest_seq();
    if (seq != app.shown_seq) {
        const struct snapshot *s = snapshot_acquire();
        if (s != NULL) {
            /* the newer is marked as read now: giving back the older
             * leaves that mark alone (audit 17, S1) */
            if (app.snap != NULL && app.snap != s)
                snapshot_release(app.snap);
            app.snap = s;
            app.shown_seq = s->seq;
            log_row();
        }
    }
    uint64_t gen = inventory_latest_generation();
    if (gen != app.shown_inv) {
        const struct inventory *inv = inventory_acquire();
        if (inv != NULL) {
            if (app.inv != NULL && app.inv != inv)
                inventory_release(app.inv);
            app.inv = inv;
            app.shown_inv = inv->generation;
        }
    }
}

/* ----------------------------------------------------------- settings -- */

/*
 * The System Monitor's settings (settings.h), as it was left:
 *   view.page        summary | sensors | thermal | power | devices | firmware |
 *                    diagnostics | events | drivers | services
 *   sample.rate      the refresh in ms: 250, 500, 1000, 2000 or 5000
 *   view.navigation  the rail shows the pages' names (true) or icons only
 *   sample.margin    amber within this many per cent of a limit (1-50)
 *   log.sensors      the sensors chosen for the log (K567), their keys
 *                    with spaces between
 *   window.width/height  in points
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
    app.nav_expanded = settings_get_bool(s, "view", "navigation", true);
    /* The log's sensors: each word a key (checked; the rest ignored). */
    const char *keys = settings_get_string(s, "log", "sensors", "");
    app.log_count = 0;
    while (*keys != '\0' && app.log_count < LOG_SENSORS_MAX) {
        while (*keys == ' ')
            keys++;
        size_t n = 0;
        while (keys[n] != '\0' && keys[n] != ' ')
            n++;
        if (n > 0 && n < LOG_KEY_MAX) {
            char key[LOG_KEY_MAX];
            memcpy(key, keys, n);
            key[n] = '\0';
            if (sensorlog_key_ok(key) && !app_log_chosen(key))
                strlcpy(app.log_keys[app.log_count++], key, LOG_KEY_MAX);
        }
        keys += n;
    }
    window_w = (int32_t)settings_get_int_in(s, "window", "width", WINDOW_W_DEFAULT, 560, 4096);
    window_h = (int32_t)settings_get_int_in(s, "window", "height", WINDOW_H_DEFAULT, 360, 4096);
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
    if (settings_get_bool(s, "view", "navigation", true) != app.nav_expanded)
        settings_set_bool(s, "view", "navigation", app.nav_expanded);
    char keys[LOG_SENSORS_MAX * LOG_KEY_MAX] = "";
    size_t used = 0;
    for (uint32_t i = 0; i < app.log_count && used < sizeof keys; i++)
        used += (size_t)snprintf(keys + used, sizeof keys - used, "%s%s", i > 0 ? " " : "",
                                 app.log_keys[i]);
    if (strcmp(settings_get_string(s, "log", "sensors", ""), keys) != 0)
        settings_set_string(s, "log", "sensors", keys);
    if (window_w != settings_get_int(s, "window", "width", WINDOW_W_DEFAULT))
        settings_set_int(s, "window", "width", window_w);
    if (window_h != settings_get_int(s, "window", "height", WINDOW_H_DEFAULT))
        settings_set_int(s, "window", "height", window_h);
    if (settings_dirty(s)) {
        int err = settings_save(s);
        if (err < 0)
            printf("sysmon: the settings could not be saved: %s\n", error_name(err));
    }
}


static void app_quit(void)
{
    if (app.kui == NULL)
        return;
    if (!app.scene) {
        if (app.width > 0 && app.height > 0) {
            window_w = app.width;
            window_h = app.height;
        }
        save_settings(prefs);
    }
    kui_quit(app.kui, 0);
}

/* Keys no element took: type to search, Ctrl+C, Esc. */
static void keys(const struct kui_msg *m)
{
    if (m->what == KUI_WHAT_TEXT) {
        if ((app.page != PAGE_DEVICES && app.page != PAGE_SENSORS) || m->text == NULL ||
            m->text_len == 0)
            return;
        /* Type to search: the text goes on the end of the page's search,
         * and the field gets the keyboard for the rest. */
        char *field = app.page == PAGE_DEVICES ? app.search : app.sensor_filter;
        size_t max = app.page == PAGE_DEVICES ? sizeof app.search : sizeof app.sensor_filter;
        size_t n = strlen(field);
        for (uint32_t i = 0; i < m->text_len && n + 1 < max; i++)
            if ((unsigned char)m->text[i] >= 0x20 && (unsigned char)m->text[i] < 0x7F)
                field[n++] = m->text[i];
        field[n] = '\0';
        focus_later(app.page == PAGE_DEVICES ? devices_search_id() : sensors_filter_id());
        return;
    }
    if (m->what != KUI_WHAT_KEY)
        return;
    int32_t key = (int32_t)m->value;
    uint32_t mods = (uint32_t)m->last;
    bool ctrl = (mods & KUI_MOD_CTRL) != 0;
    if (ctrl && !(mods & (KUI_MOD_SHIFT | KUI_MOD_ALT)) && (key == 'c' || key == 'C')) {
        copy_selected();
        return;
    }
    if ((mods & KUI_MOD_ALT) && key == KUI_KEY_F4) {
        app_quit();
        return;
    }
    if (app.page == PAGE_SENSORS && sensors_key(key, mods))
        return;
    if (key == KUI_KEY_ESCAPE && mods == 0 && wm_standalone())
        app_quit();
}

static void update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)a;
    (void)state;
    (void)user;
    switch (m->msg) {
    case MSG_CLOSE:
    case MSG_QUIT:
        app_quit();
        return;
    case MSG_KEYS:
        keys(m);
        return;
    case MSG_TICK:
        take_new();
        return;
    case MSG_FOCUS_LATER:
        focus_now();
        return;
    case MSG_MESSAGE_END:
        if (m->value != app.message_timer)  /* a stopped timer's last one */
            return;
        app.message_timer = 0;
        app.message[0] = '\0';
        return;
    case MSG_MESSAGE_CLOSE:
        timer_stop(&app.message_timer);
        app.message[0] = '\0';
        return;
    case MSG_NAV_MENU:
        app.nav_expanded = !app.nav_expanded;
        return;
    case MSG_LOG:       app_log_toggle(); return;
    case MSG_LOG_SAVE:  log_save_soon(); return;
    case MSG_LOG_SAVED: log_saved(m); return;
    case MSG_RESET:     reset_stats(); return;
    case MSG_COPY:      copy_report(); return;
    case MSG_SAVE:      save_report(); return;
    case MSG_FIND:      find(); return;
    case MSG_COPY_SELECTED: copy_selected(); return;
    case MSG_INVENTORY:
        if (!app.scene)
            sampler_refresh_inventory();
        app_message(false, "Reading the inventory again...");
        return;
    case MSG_PAGE_NEXT:
        app_set_page((enum page)((app.page + 1) % PAGE_COUNT));
        return;
    case MSG_PAGE_PREVIOUS:
        app_set_page((enum page)((app.page + PAGE_COUNT - 1) % PAGE_COUNT));
        return;
    default:
        break;
    }
    if (m->msg >= MSG_PAGE_0 && m->msg < MSG_PAGE_0 + PAGE_COUNT) {
        app_set_page((enum page)(m->msg - MSG_PAGE_0));
        return;
    }
    if (m->msg >= MSG_RATE_0 && m->msg < MSG_RATE_0 + RATE_COUNT) {
        set_rate(m->msg - MSG_RATE_0);
        return;
    }
    if (sensors_update(m) || devices_update(m) || services_update(m))
        return;
}

static int setup(kui_app *a, void *user)
{
    (void)user;
    app.kui = a;
    int r = view_setup(kui_app_ui(a));
    if (r < 0)
        return r;
    ticking();
    if (app.page == PAGE_DEVICES)
        focus_later(devices_search_id());
    return 0;
}

struct kui_app_def sysmon_app_def(int32_t width, int32_t height)
{
    return (struct kui_app_def){
        .size = sizeof(struct kui_app_def), .title = "System Monitor", .icon = "sysmon",
        .width = width, .height = height, .resizable = true,
        .view = sysmon_view, .update = update, .close_msg = MSG_CLOSE, .keys_msg = MSG_KEYS,
        .setup = setup, .max_elements = 8192,
    };
}

/* ------------------------------------------------ reference pictures -- */

/* The window drawn headless from scene.c's made-up machine, one picture
 * per page: Summary, Sensors (a sensor selected), Thermal, Power, Devices
 * and Services (one selected), from the old code's pictures (PLAN.md
 * TK7), and Firmware, Diagnostics, Events and Drivers. */
#define SCENE_W 1060
#define SCENE_H 700
struct scene_picture { const char *name; enum page page; uint64_t expected; };
static const struct scene_picture scene_pictures[] = {
    { "summary",  PAGE_SUMMARY,  0x9920a666d0e47bb0ull },
    { "sensors",  PAGE_SENSORS,  0x713c632f1b75a515ull },
    { "thermal",  PAGE_THERMAL,  0xd0fecf3243e63014ull },
    { "power",    PAGE_POWER,    0x8543afb86eb9b736ull },
    { "devices",  PAGE_DEVICES,  0xa663d5b087f2d34full },
    { "services", PAGE_SERVICES, 0x45884fb07c49ff26ull },
    /* New with kui (no picture of the old code): */
    { "firmware", PAGE_FIRMWARE, 0x3b244f51c64c02e5ull },
    { "diagnostics", PAGE_DIAGNOSTICS, 0x21b4fef047ed1d7dull },
    { "events",   PAGE_EVENTS,   0xa5409cae3a4a0ea3ull },
    { "drivers",  PAGE_DRIVERS,  0x6af5b4a662a7c17full },
};

static void scene_step(kui_app *a, uint64_t now_ms)
{
    struct kui_event none = { .size = sizeof none };
    kui_app_tick(a, now_ms);
    kui_app_event(a, &none);
    kui_app_frame(a, SCENE_W, SCENE_H);
}

/* The app as a person would leave the page, headless (scene.c's
 * machine). The caller destroys it with scene_close. */
int scene_open(enum page page, kui_app **out)
{
    *out = NULL;
    memset(&app, 0, sizeof app);
    app.scene = true;
    scene_build();
    if (page == PAGE_EVENTS)
        scene_events();
    app.rate = 2;
    app.margin = 10;
    app.nav_expanded = true;
    app.group_selected = -1;
    app.device_selected = page == PAGE_DEVICES ? 0 : -1;   /* its details shown */
    app.page = page;
    devices_forget();
    if (page == PAGE_SENSORS)
        strlcpy(app.sensor_selected, "cpu.pkg.temp", sizeof app.sensor_selected);
    if (page == PAGE_SERVICES)
        strlcpy(app.service_selected, "netk", sizeof app.service_selected);
    struct kui_app_def def = sysmon_app_def(SCENE_W, SCENE_H);
    int r = kui_app_create(&def, out);
    if (r < 0) {
        *out = NULL;
        return r;
    }
    scene_step(*out, 1000);
    scene_step(*out, 1100);             /* what a page measured, laid out, */
    scene_step(*out, 1200);             /* and the keyboard where it goes  */
    return 0;
}

void scene_close(kui_app *a)
{
    if (a != NULL)
        kui_app_destroy(a);
    sensorlog_free(&app.log);
    free(app.log_saving);
    memset(&app, 0, sizeof app);
}

int sysmon_pictures(void)
{
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, SCENE_W, SCENE_H) < 0) {
        printf("sysmon selftest: no memory for the pictures\n");
        return 1;
    }
    int failures = 0;
    for (size_t i = 0; i < sizeof scene_pictures / sizeof scene_pictures[0]; i++) {
        kui_app *a = NULL;
        int r = scene_open(scene_pictures[i].page, &a);
        if (r < 0) {
            printf("sysmon selftest: the %s picture's window: %s\n", scene_pictures[i].name,
                   error_name(r));
            failures++;
            continue;
        }
        kui_paint(kui_app_ui(a), &s, true);
        if (golden_check("sysmon", scene_pictures[i].name, &s, scene_pictures[i].expected) < 0)
            failures++;
        scene_close(a);
    }
    gfx_surface_free(&s);
    return failures;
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
    size_t n = app_report(report_text, sizeof report_text);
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
    if (argc >= 2 && strcmp(argv[1], "--json") == 0)
        return sysmon_json_cli(argc, argv);
    if (argc > 1) {
        printf("usage: sysmon                 open the System Monitor\n"
               "       sysmon --report PATH   write a report (no window)\n"
               "       sysmon --print PARTS   print parts of it (summary, sensors, drivers,\n"
               "                              usb, board, boot, ... all), comma-separated\n"
               "       sysmon --json          what it sees, for programs and agents\n"
               "       sysmon --selftest [--golden-out DIR]\n"
               "                              check its calculations, window and pictures\n");
        return 2;
    }
    memset(&app, 0, sizeof app);
    app.group_selected = -1;
    app.device_selected = -1;
    prefs = settings_open("sysmon");    /* NULL: the defaults */
    load_settings(prefs);
    int err = sampler_start(rate_ms[app.rate], app.margin);
    if (err < 0) {
        settings_close(prefs);
        printf("sysmon: can't start the sampler thread: %s\n", error_name(err));
        return 1;
    }
    struct kui_app_def def = sysmon_app_def(window_w, window_h);
    int code = kui_run_app(&def);
    if (code < 0 && (window_w != WINDOW_W_DEFAULT || window_h != WINDOW_H_DEFAULT)) {
        def = sysmon_app_def(WINDOW_W_DEFAULT, WINDOW_H_DEFAULT);
        code = kui_run_app(&def);       /* a remembered size the screen refuses */
    }
    app.kui = NULL;                     /* freed by kui_run_app */
    /* A log still open: its last save, now that no task writes the file
     * any more (kui_run_app waited for them). */
    free(app.log_saving);
    app.log_saving = NULL;
    if (app.log.text != NULL) {
        int saved = sensorlog_save(app.log.path, app.log.text, app.log.length);
        if (saved < 0)
            printf("sysmon: the sensor log could not be saved to %s: %s\n", app.log.path,
                   error_name(saved));
        sensorlog_free(&app.log);
    }
    sampler_stop();
    if (app.snap != NULL)
        snapshot_release(app.snap);
    if (app.inv != NULL)
        inventory_release(app.inv);
    settings_close(prefs);
    if (code < 0) {
        printf("sysmon: can't open a window: %s\n", error_name(code));
        return 1;
    }
    return 0;
}
