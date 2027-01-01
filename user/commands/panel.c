/*
 * panel - how the person's Pantheon panel is set up: where it is, how big,
 * locked or not, hidden or not, the gap to its drop-downs, and each item's
 * place (shell stage 4, the owner's request of 23 December 2026: "agents
 * read the state; only the person changes it").
 *
 *   panel            in words
 *   panel --json     for programs and agents (docs/AI.md 3.1):
 *     {"command":"panel","version":1,"layout":"pantheon",
 *      "position":"top","height":28,"width":56,"size":28,"locked":true,
 *      "autohide":false,"gap":4,"kovalen_look":false,"kovalen_look_in_use":false,
 *      "items":[{"name":"apps","title":"Applications","about":"...",
 *                "zone":"start","place":0,"shown":true,"can_hide":false,
 *                "needs_device":false}, ...],
 *      "changed_by":"person","change_in":"settings personalisation/panel",
 *      "ok":true}
 *     "size" is the one in use ("height" along the top or bottom, "width"
 *     at a side); a hidden item has "zone":"hidden" and "place":-1;
 *     "needs_device" items (battery, network, sound) are drawn only when
 *     the computer has one. "kovalen_look" is the setting (K570);
 *     "kovalen_look_in_use" says it takes effect (it needs the panel at
 *     the top). Keys may be added within version 1.
 *     (K1034) "launcher": the Applications launcher's settings -
 *       {"show_pinned":true,"view":"grid","columns":5,"column_spacing":110,
 *        "row_spacing":104,"margin":25,"max_height":0,
 *        "buttons":[{"name":"home","title":"Home folder","shown":true,
 *                    "hidden_by_person":false,"kept":false}, ...]}
 *     "max_height" is the most pixels it may be tall, 0 for no limit
 *     (K1043). "shown" is what the launcher draws; "kept" says the person hid it
 *     but it stays (Lock and Power, while the panel's power menu is
 *     hidden: launcher_prefs.h "THE SAFE MINIMUM").
 *
 * Read only, on purpose: the panel is the person's. It is changed in
 * Settings > Personalisation > Panel (every control there person-only,
 * agents refused) or from the panel itself. The values come from
 * [panel] in the person's desktop.conf, through panel_items.c - the code
 * the desktop and Settings read it with - so what this says is what the
 * panel shows (the desktop re-reads the file every two seconds). An
 * agent reads it only where its grants let it read the person's settings
 * folder; a refusal says so, with the kernel's reason.
 */
#include "command.h"
#include "settings.h"
#include "panel_items.h"
#include "launcher_prefs.h"

static struct command c = {
    .name = "panel",
    .group = HELP_GROUP_APPS,
    .usage = "panel",
    .about = "Shows how your panel is set up: its position, size, lock, auto-hide,\n"
             "the gap to its menus, and where each item is. Read only: change it in\n"
             "Settings > Personalisation > Panel, or by right-clicking the panel.",
    .options = COMMAND_JSON,
};

struct state {
    bool                classic;
    struct panel_shape  shape;
    struct panel_items  items;
    struct launcher_prefs launcher;     /* K1034 */
    bool                pinned, list;
};

static void read_state(struct settings *s, struct state *st)
{
    st->classic = strcmp(settings_get_string(s, "layout", "style", "pantheon"), "classic") == 0;
    panel_shape_read(&st->shape, settings_get_string(s, "panel", "position", "top"),
                     settings_get_int(s, "panel", "height", PANEL_HEIGHT_DEFAULT),
                     settings_get_int(s, "panel", "width", PANEL_WIDTH_DEFAULT),
                     settings_get_bool(s, "panel", "locked", true),
                     settings_get_bool(s, "panel", "autohide", false),
                     settings_get_int(s, "panel", "gap", PANEL_GAP_DEFAULT));
    st->shape.kovalen_look = settings_get_bool(s, "panel", "kovalen_look", false);
    panel_items_read(&st->items, settings_get_string(s, "panel", "start", NULL),
                     settings_get_string(s, "panel", "centre", NULL),
                     settings_get_string(s, "panel", "end", NULL),
                     settings_get_string(s, "panel", "hidden", ""));
    launcher_prefs_read(&st->launcher, settings_get_string(s, "launcher", "hidden_shortcuts", ""),
                        settings_get_int(s, "launcher", "columns", LAUNCHER_COLUMNS_DEFAULT),
                        settings_get_int(s, "launcher", "column_spacing",
                                         LAUNCHER_COLUMN_DEFAULT),
                        settings_get_int(s, "launcher", "row_spacing", LAUNCHER_ROW_DEFAULT),
                        settings_get_int(s, "launcher", "margin", LAUNCHER_MARGIN_DEFAULT),
                        settings_get_int(s, "launcher", "max_height", 0));
    st->pinned = settings_get_bool(s, "launcher", "show_pinned", true);
    st->list = strcmp(settings_get_string(s, "launcher", "view", "grid"), "list") == 0;
}

static bool needs_device(int item)
{
    return item == PANEL_ITEM_BATTERY || item == PANEL_ITEM_NETWORK ||
           item == PANEL_ITEM_VOLUME;
}

static void print_json(const struct state *st)
{
    const struct panel_shape *sh = &st->shape;
    json_string(&c, "layout", st->classic ? "classic" : "pantheon");
    json_string(&c, "position", panel_edge_name(sh->edge));
    json_int(&c, "height", sh->height);
    json_int(&c, "width", sh->width);
    json_int(&c, "size", panel_shape_thickness(sh));
    json_bool(&c, "locked", sh->locked);
    json_bool(&c, "autohide", sh->autohide);
    json_int(&c, "gap", sh->gap);
    json_bool(&c, "kovalen_look", sh->kovalen_look);
    json_bool(&c, "kovalen_look_in_use", panel_shape_look(sh) && !st->classic);
    json_array(&c, "items");
    for (int item = 0; item < PANEL_ITEM_COUNT; item++) {
        const struct panel_item_info *in = panel_item_info(item);
        enum panel_zone zone;
        int at;
        panel_items_where(&st->items, item, &zone, &at);
        bool shown = panel_items_shown(&st->items, item);
        json_object(&c, NULL);
        json_string(&c, "name", in->name);
        json_string(&c, "title", in->title);
        json_string(&c, "about", in->about);
        json_string(&c, "zone", shown ? panel_zone_name(zone) : "hidden");
        json_int(&c, "place", shown ? at : -1);
        json_bool(&c, "shown", shown);
        json_bool(&c, "can_hide", in->can_hide);
        json_bool(&c, "needs_device", needs_device(item));
        json_end_object(&c);
    }
    json_end_array(&c);
    const struct launcher_prefs *lp = &st->launcher;
    bool power = panel_items_shown(&st->items, PANEL_ITEM_POWER);
    json_object(&c, "launcher");
    json_bool(&c, "show_pinned", st->pinned);
    json_string(&c, "view", st->list ? "list" : "grid");
    json_int(&c, "columns", lp->columns);
    json_int(&c, "column_spacing", lp->column);
    json_int(&c, "row_spacing", lp->row);
    json_int(&c, "margin", lp->margin);
    json_int(&c, "max_height", lp->max_height);
    json_array(&c, "buttons");
    for (int t = 0; t < LAUNCHER_TOOL_COUNT; t++) {
        json_object(&c, NULL);
        json_string(&c, "name", launcher_tool_info(t)->name);
        json_string(&c, "title", launcher_tool_info(t)->title);
        json_bool(&c, "shown", launcher_tool_shown(lp, t, power));
        json_bool(&c, "hidden_by_person", lp->hidden[t]);
        json_bool(&c, "kept", launcher_tool_kept(lp, t, power));
        json_end_object(&c);
    }
    json_end_array(&c);
    json_end_object(&c);
    json_string(&c, "changed_by", "person");
    json_string(&c, "change_in", "settings personalisation/panel");
}

static void print_zone(const struct state *st, enum panel_zone z, const char *label)
{
    command_print(&c, "  %-8s", label);
    if (st->items.count[z] == 0)
        command_print(&c, "(nothing)");
    for (int i = 0; i < st->items.count[z]; i++)
        command_print(&c, "%s%s", i > 0 ? ", " : "",
                      panel_item_info(st->items.order[z][i])->title);
    command_print(&c, "\n");
}

static void print_words(const struct state *st)
{
    const struct panel_shape *sh = &st->shape;
    bool side = panel_edge_vertical(sh->edge);
    command_print(&c, "Panel at the %s, %d px %s; %s, %s; %d px to its menus%s\n",
                  panel_edge_name(sh->edge), (int)panel_shape_thickness(sh),
                  side ? "wide" : "tall", sh->locked ? "locked" : "unlocked",
                  sh->autohide ? "hides automatically" : "always shown", (int)sh->gap,
                  st->classic ? " (not in use: the Classic layout is chosen)" : "");
    if (sh->kovalen_look)
        command_print(&c, "Kovalen Look: on%s\n", panel_shape_look(sh)
                      ? " (a maximized app's menus are in the panel)"
                      : " (not in use: it needs the panel at the top)");
    static const char *const across[PANEL_ZONES] = { "Left:", "Centre:", "Right:" };
    static const char *const down[PANEL_ZONES] = { "Top:", "Middle:", "Bottom:" };
    for (int z = 0; z < PANEL_ZONES; z++)
        print_zone(st, (enum panel_zone)z, side ? down[z] : across[z]);
    command_print(&c, "  %-8s", "Hidden:");
    int hidden = 0;
    for (int item = 0; item < PANEL_ITEM_COUNT; item++)
        if (!panel_items_shown(&st->items, item))
            command_print(&c, "%s%s", hidden++ > 0 ? ", " : "", panel_item_info(item)->title);
    command_print(&c, "%s\n", hidden == 0 ? "(nothing)" : "");
    /* (K1034) the Applications launcher */
    const struct launcher_prefs *lp = &st->launcher;
    bool power = panel_items_shown(&st->items, PANEL_ITEM_POWER);
    command_print(&c, "Launcher buttons: ");
    int shown = 0;
    for (int t = 0; t < LAUNCHER_TOOL_COUNT; t++)
        if (launcher_tool_shown(lp, t, power))
            command_print(&c, "%s%s%s", shown++ > 0 ? ", " : "", launcher_tool_info(t)->title,
                          launcher_tool_kept(lp, t, power) ? " (kept: no power menu on the panel)"
                                                           : "");
    command_print(&c, "%s\n", shown == 0 ? "(none)" : "");
    char height[48];
    if (lp->max_height > 0)
        snprintf(height, sizeof height, "at most %d px tall", (int)lp->max_height);
    else
        snprintf(height, sizeof height, "no height limit");
    command_print(&c, "Launcher grid: up to %d columns, %d px across, %d px down, %d px "
                      "margin, %s%s\n", (int)lp->columns, (int)lp->column, (int)lp->row,
                  (int)lp->margin, height,
                  launcher_prefs_spacing_default(lp) ? " (the defaults)" : "");
    command_print(&c, "Change it in Settings > Personalisation > Panel, or right-click the "
                      "panel.\n");
}

/* --selftest: both forms, run as programs, on whatever this computer's
 * settings say - every item named exactly once in the JSON. */
static int selftest(void)
{
    int failures = 0;
    static char out[8192];
    const char *json[] = { "panel", "--json" };
    COMMAND_CHECK(failures, command_run_capture(json, 2, out, sizeof out) == 0, "--json runs");
    COMMAND_CHECK(failures, command_contains(out, "\"command\":\"panel\"") &&
                            command_contains(out, "\"version\":1") &&
                            command_contains(out, "\"position\":") &&
                            command_contains(out, "\"kovalen_look\":") &&
                            command_contains(out, "\"kovalen_look_in_use\":") &&
                            command_contains(out, "\"changed_by\":\"person\"") &&
                            command_contains(out, "\"launcher\":{") &&
                            command_contains(out, "\"column_spacing\":") &&
                            command_contains(out, "\"max_height\":") &&
                            command_contains(out, "\"hidden_by_person\":") &&
                            command_contains(out, "\"ok\":true"), "--json keys");
    /* The panel's items come before "launcher", whose buttons reuse
     * two names (search, power): look for each item only before it. */
    static char items[8192];
    snprintf(items, sizeof items, "%s", out);
    char *launcher = strstr(items, "\"launcher\":{");
    if (launcher != NULL)
        *launcher = '\0';
    for (int item = 0; item < PANEL_ITEM_COUNT; item++) {
        char key[48];
        snprintf(key, sizeof key, "\"name\":\"%s\"", panel_item_info(item)->name);
        const char *first = strstr(items, key);
        COMMAND_CHECK(failures, first != NULL && strstr(first + 1, key) == NULL,
                      "each item once in --json");
    }
    for (int t = 0; t < LAUNCHER_TOOL_COUNT; t++) {
        char key[96];
        snprintf(key, sizeof key, "\"name\":\"%s\",\"title\":\"%s\",\"shown\":",
                 launcher_tool_info(t)->name, launcher_tool_info(t)->title);
        const char *first = strstr(out, key);
        COMMAND_CHECK(failures, first != NULL && strstr(first + 1, key) == NULL,
                      "each launcher button once in --json");
    }
    const char *plain[] = { "panel" };
    COMMAND_CHECK(failures, command_run_capture(plain, 1, out, sizeof out) == 0 &&
                            strncmp(out, "Panel at the ", 13) == 0 &&
                            command_contains(out, "Settings > Personalisation > Panel") &&
                            command_contains(out, "Launcher grid: "),
                  "in words");
    const char *extra[] = { "panel", "top" };
    COMMAND_CHECK(failures, command_run_capture(extra, 2, out, sizeof out) == COMMAND_USAGE_EXIT,
                  "read only: no arguments taken");
    printf("panel selftest: %s\n", failures == 0 ? "passed" : "FAILED");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    int r = command_begin(&c, &argc, argv);
    if (r != COMMAND_RUN)
        return r;
    if (c.selftest)
        return selftest();
    if (argc > 1)
        return command_usage(&c, "panel only shows; change it in Settings > Personalisation > "
                                 "Panel");
    struct settings *s = settings_open("desktop");
    if (s == NULL) {
        command_error(&c, -ENOMEM, "the desktop's settings couldn't be read");
        return command_end(&c);
    }
    /* A file that is there but can't be read (an agent without a grant
     * on the settings folder) must not pass for the defaults: say so. */
    int h = file_open(settings_path(s), FILE_READ);
    if (h < 0 && h != -ENOENT) {
        command_fail(&c, "read", settings_path(s), h);
        settings_close(s);
        return command_end(&c);
    }
    if (h >= 0)
        handle_close(h);
    struct state st;
    read_state(s, &st);
    settings_close(s);
    if (c.json)
        print_json(&st);
    else
        print_words(&st);
    return command_end(&c);
}
