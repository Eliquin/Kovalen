/*
 * prefs.c - Search's settings (search_prefs.h has the keys; the
 * defaults are res/defaults/search.conf): reading them, writing them,
 * and what they mean for the walk.
 */
#include "app.h"
#include "startup.h"
#include "abi/volume.h"

static const char *const column_keys[COL_COUNT] = { "name", "path", "size", "date" };

void prefs_defaults(struct search_prefs *p)
{
    memset(p, 0, sizeof *p);
    p->refresh_hours = SEARCH_REFRESH_DEFAULT_HOURS;
    strlcpy(p->folders[0], "/", sizeof p->folders[0]);
    p->folder_count = 1;
    p->removable = true;
    p->tray = true;
    p->ctrl_space = true;
    p->widths[COL_SIZE] = 90;
    p->widths[COL_DATE] = 140;
    p->sort = COL_NAME;
    p->width = 960;
    p->height = 600;
}

static bool full_path(const char *path)
{
    return path[0] == '/' && strlen(path) < SEARCH_PLACE_MAX && strstr(path, "//") == NULL &&
           strstr(path, "/../") == NULL;
}

bool prefs_list_add(char list[][SEARCH_PLACE_MAX], size_t *count, size_t max, const char *path)
{
    char clean[SEARCH_PLACE_MAX];
    if (!full_path(path))
        return false;
    strlcpy(clean, path, sizeof clean);
    size_t n = strlen(clean);
    while (n > 1 && clean[n - 1] == '/')
        clean[--n] = '\0';
    for (size_t i = 0; i < *count; i++)
        if (search_name_compare(list[i], clean) == 0)
            return false;
    if (*count >= max)
        return false;
    strlcpy(list[(*count)++], clean, SEARCH_PLACE_MAX);
    return true;
}

void prefs_list_remove(char list[][SEARCH_PLACE_MAX], size_t *count, size_t index)
{
    if (index >= *count)
        return;
    for (size_t i = index; i + 1 < *count; i++)
        memcpy(list[i], list[i + 1], SEARCH_PLACE_MAX);
    (*count)--;
}

void prefs_load(struct settings *s, struct search_prefs *p)
{
    prefs_defaults(p);
    p->refresh_hours = search_prefs_refresh_hours(
        settings_get_int(s, "index", "refresh_hours", SEARCH_REFRESH_DEFAULT_HOURS));
    const char *items[SETTINGS_LIST_MAX];
    if (settings_type_of(s, "index", "folders", NULL) == SETTINGS_LIST) {
        size_t n = settings_get_list(s, "index", "folders", items, SETTINGS_LIST_MAX);
        p->folder_count = 0;
        for (size_t i = 0; i < n; i++)
            prefs_list_add(p->folders, &p->folder_count, SEARCH_PLACES_MAX, items[i]);
        if (p->folder_count == 0)               /* nothing valid: the default */
            prefs_list_add(p->folders, &p->folder_count, SEARCH_PLACES_MAX, "/");
    }
    size_t n = settings_get_list(s, "index", "skip", items, SETTINGS_LIST_MAX);
    for (size_t i = 0; i < n; i++)
        prefs_list_add(p->skip, &p->skip_count, PREFS_SKIP_MAX, items[i]);
    p->hidden = settings_get_bool(s, "index", "hidden", false);
    p->removable = settings_get_bool(s, "index", "removable", true);
    p->tray = settings_get_bool(s, "window", "tray", true);
    p->ctrl_space = settings_get_bool(s, "shortcut", "ctrl_space", true);
    p->width = (int32_t)settings_get_int_in(s, "window", "width", 960, 400, 4096);
    p->height = (int32_t)settings_get_int_in(s, "window", "height", 600, 260, 4096);
    p->widths[COL_NAME] = (int32_t)settings_get_int_in(s, "columns", "name", 0, 0, 4096);
    p->widths[COL_SIZE] = (int32_t)settings_get_int_in(s, "columns", "size", 90, 40, 1000);
    p->widths[COL_DATE] = (int32_t)settings_get_int_in(s, "columns", "date", 140, 40, 1000);
    const char *sort = settings_get_string(s, "columns", "sort", "name");
    for (int c = 0; c < COL_COUNT; c++)
        if (strcmp(sort, column_keys[c]) == 0)
            p->sort = (enum column)c;
    p->descending = settings_get_bool(s, "columns", "descending", false);
}

/* Set a value, or remove it when it is the default (the file keeps only
 * what the person changed). */
static void put_int(struct settings *s, const char *section, const char *key, int64_t v,
                    int64_t fallback)
{
    if (v == fallback)
        settings_remove(s, section, key);
    else
        settings_set_int(s, section, key, v);
}

static void put_bool(struct settings *s, const char *section, const char *key, bool v,
                     bool fallback)
{
    if (v == fallback)
        settings_remove(s, section, key);
    else
        settings_set_bool(s, section, key, v);
}

int prefs_save(struct settings *s, const struct search_prefs *p)
{
    put_int(s, "index", "refresh_hours", p->refresh_hours, SEARCH_REFRESH_DEFAULT_HOURS);
    const char *items[SEARCH_PLACES_MAX + PREFS_SKIP_MAX];
    bool just_root = p->folder_count == 1 && strcmp(p->folders[0], "/") == 0;
    if (just_root) {
        settings_remove(s, "index", "folders");
    } else {
        for (size_t i = 0; i < p->folder_count; i++)
            items[i] = p->folders[i];
        settings_set_list(s, "index", "folders", items, p->folder_count);
    }
    if (p->skip_count == 0) {
        settings_remove(s, "index", "skip");
    } else {
        for (size_t i = 0; i < p->skip_count; i++)
            items[i] = p->skip[i];
        settings_set_list(s, "index", "skip", items, p->skip_count);
    }
    put_bool(s, "index", "hidden", p->hidden, false);
    put_bool(s, "index", "removable", p->removable, true);
    put_bool(s, "window", "tray", p->tray, true);
    put_bool(s, "shortcut", "ctrl_space", p->ctrl_space, true);
    put_int(s, "window", "width", p->width, 960);
    put_int(s, "window", "height", p->height, 600);
    put_int(s, "columns", "name", p->widths[COL_NAME], 0);
    put_int(s, "columns", "size", p->widths[COL_SIZE], 90);
    put_int(s, "columns", "date", p->widths[COL_DATE], 140);
    if (p->sort == COL_NAME)
        settings_remove(s, "columns", "sort");
    else
        settings_set_string(s, "columns", "sort", column_keys[p->sort]);
    put_bool(s, "columns", "descending", p->descending, false);
    return settings_save(s);
}

void prefs_index_options(const struct search_prefs *p, struct index_options *o)
{
    index_options_default(o);
    for (size_t i = 0; i < p->folder_count; i++)
        index_options_add_root(o, p->folders[i]);
    for (size_t i = 0; i < p->skip_count; i++)
        index_options_add_skip(o, p->skip[i]);
    o->hidden = p->hidden;
    if (!p->removable) {
        struct volume_device v[16];
        long n = volume_list(v, 16);
        for (long i = 0; i < n; i++) {
            v[i].path[sizeof v[i].path - 1] = '\0';
            if ((v[i].flags & VOLUME_REMOVABLE) && (v[i].flags & VOLUME_MOUNTED) &&
                v[i].path[0] == '/')
                index_options_add_skip(o, v[i].path);
        }
    }
}

/* ------------------------------------------------ start in the tray -- */

static bool is_ours(const struct startup_entry *e)
{
    if (strcmp(e->program, "search") != 0 && strcmp(e->program, "/bin/search") != 0)
        return false;
    for (uint32_t i = 0; i < e->argument_count; i++)
        if (strcmp(e->arguments[i], "--tray") == 0)
            return true;
    return false;
}

bool prefs_start_in_tray_in(struct settings *s)
{
    static struct startup_entry entries[STARTUP_MAX];
    size_t n = startup_load(s, entries, STARTUP_MAX);
    bool on = false;
    for (size_t i = 0; i < n; i++)
        if (is_ours(&entries[i]) && entries[i].enabled)
            on = true;
    return on;
}

int prefs_set_start_in_tray_in(struct settings *s, bool on)
{
    if (s == NULL)
        return -ENOMEM;
    static struct startup_entry entries[STARTUP_MAX];
    size_t n = startup_load(s, entries, STARTUP_MAX);
    bool have = false;
    for (size_t i = 0; i < n; i++) {
        if (!is_ours(&entries[i]))
            continue;
        if (on && !have) {
            /* Keep the first one, switched on. */
            entries[i].enabled = true;
            startup_store(s, &entries[i]);
            have = true;
        } else {
            startup_remove(s, entries[i].id);
        }
    }
    if (on && !have) {
        static struct startup_entry e;
        memset(&e, 0, sizeof e);
        startup_new_id(entries, n, "search", e.id, sizeof e.id);
        strlcpy(e.name, "Search", sizeof e.name);
        strlcpy(e.program, "search", sizeof e.program);
        strlcpy(e.arguments[0], "--tray", sizeof e.arguments[0]);
        e.argument_count = 1;
        e.enabled = true;
        startup_store(s, &e);
    }
    return settings_save(s);
}

bool prefs_start_in_tray(void)
{
    struct settings *s = settings_open(STARTUP_DOMAIN);
    bool on = prefs_start_in_tray_in(s);
    settings_close(s);
    return on;
}

int prefs_set_start_in_tray(bool on)
{
    struct settings *s = settings_open(STARTUP_DOMAIN);
    int err = prefs_set_start_in_tray_in(s, on);
    settings_close(s);
    return err;
}
