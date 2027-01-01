/*
 * view.c - the Task Manager's window, described for kui: the frame the
 * pages sit in, and the menus.
 *
 *   +--------------------------------------------------------------+
 *   |  [Task Manager]       [ Type a name, PID or file... ]    [X] |  top bar
 *   +--------+-----------------------------------------------------+
 *   |  =     |  Processes     [Run new task] [End task]            |  header
 *   | [] Pro |  (i) spin (PID 9) was ended.                    [x] |  message
 *   | ~  Per |  +------------------------------------------------+ |
 *   | ** Ser |  |  the page (processes.c, performance.c, ...)    | |
 *   | () Sta |  |                                                | |
 *   |        |  +------------------------------------------------+ |
 *   | ** Set |                                                     |
 *   +--------+-----------------------------------------------------+
 *
 * The header's buttons: Run new task (when there is room; Ctrl+N always)
 * and End task, on the Processes page; the update speed when it is not
 * the usual one and there is room.
 *
 * The title and the close button are drawn only when the Task Manager
 * has the whole screen (no desktop, so no title bar: wm_standalone).
 * The rail shows the pages' names when the person wants them (the
 * hamburger) and the window is wide enough, icons only otherwise, as
 * Windows collapses it. Its items are kui's sidebar items (KUI_NAV:
 * Up/Down move along them and switch page) with a template that adds
 * each page's icon before its name.
 *
 * THE MENUS are kui menus (layers): one at a time, at the pointer (or
 * under the selected row, from the keyboard), with one submenu level
 * (Set priority, Copy, Update speed). An action that can't apply is
 * shown greyed out with the reason as its tooltip - the same words the
 * message line gives when it is tried anyway (model.c's action_allowed
 * is the one rule for the menu, the buttons and the keys).
 *
 * Everything here is a function of `app`: nothing is kept between frames
 * except what kui keeps (scroll positions, the keyboard's place).
 */
#include "taskmgr.h"
#include "kui_textgrow.h"

#define TOP_H          48
#define NAV_WIDE       200
#define NAV_NARROW     52
#define NAV_ITEM_H     36
#define END_BUTTON_W   118
#define RUN_BUTTON_W   150
#define SPEED_LABEL_W  220

const char *const page_names[PAGE_COUNT] = {
    "Processes", "Performance", "Services", "Startup apps", "Settings",
};

static const enum icon page_icons[PAGE_COUNT] = {
    ICON_PROCESSES, ICON_PERFORMANCE, ICON_SERVICES, ICON_STARTUP, ICON_SETTINGS,
};

kui_id app_root_id(void)
{
    return kui_child_id(0, kui_key("kui-root"));
}

kui_id view_id(const char *const *path, size_t count)
{
    kui_id id = app_root_id();
    for (size_t i = 0; i < count; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return id;
}

kui_id view_search_id(void)
{
    static const char *const path[] = { "tm", "top", "middle", "search" };
    return view_id(path, 4);
}

/* ----------------------------------------------------------- template -- */

/* The rail's item: kui's sidebar item (DEFAULT_LOOK batch 3: a pill on
 * hover, the accent "you are here", white text on it) with the page's
 * icon 12 points in and its name 16 points after it - today's rail. The
 * icon is a white shape, tinted like the text. */
static uint32_t nav_template;

#define B(p) KUI_PROP_BIT(p)
static const struct kui_setter nav_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ACCENT),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_ACCENT_PRESSED),
};
static const struct kui_setter nav_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_COLOR, KUI_C_ON_ACCENT),
};
static const struct kui_part nav_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = { .size = sizeof(struct kui_props), .width = KUI_GROW,
                 .height = KUI_FIXED(NAV_ITEM_H), .pad = { .left = 12, .right = 8 } },
      .setters = nav_face, .setter_count = sizeof nav_face / sizeof nav_face[0] },
    { .kind = KUI_ROW, .depth = 1,
      .props = { .size = sizeof(struct kui_props), .width = KUI_GROW, .height = KUI_GROW,
                 .gap = 16, .align_y = KUI_CENTER } },
    { .kind = KUI_IMAGE, .depth = 2, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = { .size = sizeof(struct kui_props), .width = KUI_FIXED(16),
                 .height = KUI_FIXED(16) },
      .setters = nav_ink, .setter_count = sizeof nav_ink / sizeof nav_ink[0] },
    { .kind = KUI_TEXT, .depth = 2, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = { .size = sizeof(struct kui_props), .width = KUI_GROW, .height = KUI_GROW },
      .setters = nav_ink, .setter_count = sizeof nav_ink / sizeof nav_ink[0] },
};
/* End task: kui's normal button (a face, a line round it) with the
 * icon before the label, both in the text's colour (greyed out when
 * disabled) - today's End task button. */
static uint32_t end_template;

static const struct kui_setter end_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(0, KUI_PR_BORDER, KUI_C_SEPARATOR),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_BUTTON_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_BUTTON_PRESSED),
};
static const struct kui_setter end_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
static const struct kui_part end_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),
      .props = { .size = sizeof(struct kui_props), .width = KUI_GROW,
                 .height = KUI_SIZED(KUI_S_BUTTON_HEIGHT), .pad = { .left = 14, .right = 14 },
                 .background = KUI_TOKEN(KUI_C_BUTTON) },
      .setters = end_face, .setter_count = sizeof end_face / sizeof end_face[0] },
    { .kind = KUI_ROW, .depth = 1,
      .props = { .size = sizeof(struct kui_props), .width = KUI_GROW, .height = KUI_GROW,
                 .gap = 8, .align_x = KUI_CENTER, .align_y = KUI_CENTER } },
    { .kind = KUI_IMAGE, .depth = 2, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = { .size = sizeof(struct kui_props), .width = KUI_FIXED(16),
                 .height = KUI_FIXED(16) },
      .setters = end_ink, .setter_count = sizeof end_ink / sizeof end_ink[0] },
    { .kind = KUI_TEXT, .depth = 2, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = { .size = sizeof(struct kui_props) },
      .setters = end_ink, .setter_count = sizeof end_ink / sizeof end_ink[0] },
};

/* The hamburger: kui's icon button with the picture as a shape in the
 * text's colour (white on dark, black on light). */
static uint32_t icon_template;

static const struct kui_setter icon_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_part icon_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = { .size = sizeof(struct kui_props), .width = KUI_GROW, .height = KUI_GROW,
                 .align_x = KUI_CENTER, .align_y = KUI_CENTER },
      .setters = icon_face, .setter_count = sizeof icon_face / sizeof icon_face[0] },
    { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = { .size = sizeof(struct kui_props), .width = KUI_FIXED(16),
                 .height = KUI_FIXED(16) },
      .setters = end_ink, .setter_count = sizeof end_ink / sizeof end_ink[0] },
};
#undef B

int view_templates(kui_ui *ui)
{
    static const struct {
        const char *name;
        const struct kui_part *parts;
        uint32_t count;
        uint32_t *id;
    } list[] = {
        { "taskmgr-nav", nav_parts, sizeof nav_parts / sizeof nav_parts[0], &nav_template },
        { "taskmgr-end", end_parts, sizeof end_parts / sizeof end_parts[0], &end_template },
        { "taskmgr-icon", icon_parts, sizeof icon_parts / sizeof icon_parts[0],
          &icon_template },
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
        struct kui_template t = { sizeof t, list[i].name, list[i].parts, list[i].count };
        int r = kui_template_add(ui, &t, list[i].id);
        if (r < 0)
            return r;
    }
    return 0;
}

/* -------------------------------------------------------- the top bar -- */

static void top_bar(kui_ui *ui, int32_t w, int32_t nav_w)
{
    /* The search box, centred in the bar but clear of the title (when
     * standalone) and the close button. */
    int32_t search_w = w * 2 / 5;
    if (search_w > 420) search_w = 420;
    if (search_w < 160) search_w = 160;
    int32_t left = app.standalone ? 180 : nav_w + 8;
    int32_t right = (app.standalone ? w - 46 : w) - 12;
    int32_t x = (w - search_w) / 2;
    if (x < left)
        x = left;
    if (x + search_w > right)
        search_w = right - x;
    kui_stack(ui, KUI_KEY("top"), .width = KUI_GROW, .height = KUI_FIXED(TOP_H),
              .background = KUI_TOKEN(KUI_C_SIDEBAR)) {
        if (app.standalone) {
            /* Without the desktop there is no title bar: our own title
             * and close button. */
            kui_row(ui, KUI_KEY("ends"), .width = KUI_GROW, .height = KUI_GROW,
                    .align_y = KUI_CENTER, .pad = { .left = 16 }, .gap = 10) {
                kui_image(ui, KUI_KEY("logo"), .image = icon(ICON_APP_SYSTEM),
                          .width = KUI_FIXED(18), .height = KUI_FIXED(18));
                kui_text(ui, "Task Manager", KUI_KEY("title"),
                         .width = KUI_FIXED(kui_text_grown(ui, KUI_F_BODY, "Task Manager", 130)));
                kui_box(ui, .width = KUI_GROW);
                kui_button(ui, "", KUI_KEY("close"), .variant = KUI_BUTTON_ICON,
                           .mark = KUI_MARK_CROSS, .width = KUI_FIXED(46),
                           .height = KUI_FIXED(40), .msg = MSG_QUIT, .name = "Close",
                           .tooltip = "Close the Task Manager (Ctrl+Q)");
            }
        }
        kui_row(ui, KUI_KEY("middle"), .width = KUI_GROW, .height = KUI_GROW,
                .align_y = KUI_CENTER, .pad = { .left = (uint16_t)(x > 0 ? x : 0) }) {
            if (search_w >= 80)
                kui_field(ui, app.filter, KUI_KEY("search"), .variant = KUI_FIELD_SEARCH,
                          .width = KUI_FIXED(search_w), .height = KUI_FIXED(32),
                          .msg = MSG_SEARCH, .max_length = FILTER_MAX - 1,
                          .name = "Search the programs",
                          .placeholder = "Type a name, PID or file to search");
        }
    }
}

/* ----------------------------------------------------------- the rail -- */

static void rail(kui_ui *ui, int32_t nav_w, bool labels)
{
    kui_row(ui, KUI_KEY("rail"), .width = KUI_FIXED(nav_w), .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_SIDEBAR)) {
        kui_column(ui, KUI_KEY("items"), .width = KUI_GROW, .height = KUI_GROW,
                   .pad = { .left = 6, .right = 6, .top = 2, .bottom = 10 }, .gap = 4) {
            kui_button(ui, "", KUI_KEY("hamburger"), .template_id = icon_template,
                       .image = icon(ICON_MENU), .width = KUI_FIXED(labels ? 40 : nav_w - 12),
                       .height = KUI_FIXED(NAV_ITEM_H), .msg = MSG_NAV_MENU,
                       .name = app.nav_expanded ? "Hide the page names" : "Show the page names",
                       .tooltip = app.nav_expanded ? "Hide the page names"
                                                   : "Show the page names");
            kui_box(ui, .height = KUI_FIXED(0));   /* 8 points to the pages */
            for (int i = 0; i < PAGE_COUNT; i++) {
                if (i == PAGE_SETTINGS)         /* at the bottom, as in Windows */
                    kui_box(ui, .width = KUI_GROW, .height = KUI_GROW);
                kui_nav(ui, labels ? page_names[i] : "", KUI_KEY_N("page", (uint64_t)i),
                        .width = KUI_GROW, .template_id = nav_template, .image = icon(page_icons[i]),
                        .checked = app.page == (enum page)i, .msg = MSG_PAGE_0 + (uint32_t)i,
                        .name = page_names[i], .tooltip = labels ? NULL : page_names[i],
                        .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, '1' + i));
            }
        }
        /* A darker edge between the rail and the page, as in Settings. */
        kui_box(ui, .width = KUI_FIXED(1), .height = KUI_GROW,
                .background = KUI_ARGB(0x60000000u));
    }
}

/* ---------------------------------------------------------- the header -- */

static const char *speed_text(void)
{
    switch (app.speed) {
    case SPEED_PAUSED: return "Updates paused \xC2\xB7 F5 updates";
    case SPEED_FAST:   return "Updating twice a second";
    case SPEED_SLOW:   return "Updating every 4 seconds";
    default:           return "";
    }
}

static void header(kui_ui *ui, int32_t content_w)
{
    int32_t header_w = content_w - 40;
    bool end = app.page == PAGE_PROCESSES;
    /* The widths grow with the person's text size (K583); at 100% they
     * are the reference pictures' own. */
    int32_t end_w = kui_text_grown(ui, KUI_F_BODY, "End task", END_BUTTON_W);
    int32_t run_w = kui_text_grown(ui, KUI_F_BODY, "Run new task", RUN_BUTTON_W);
    int32_t speed_w = kui_text_grown(ui, KUI_F_BODY, speed_text(), SPEED_LABEL_W);
    /* Run new task shows when there is room for it beside End task. */
    bool run = end && header_w - end_w - run_w - 24 >= 260;
    int32_t label_right = end ? header_w - end_w - 12 - (run ? run_w + 12 : 0) : header_w;
    bool speed = (app.page == PAGE_PROCESSES || app.page == PAGE_PERFORMANCE) &&
                 label_right - speed_w >= 200 && speed_text()[0] != '\0';
    kui_row(ui, KUI_KEY("header"), .width = KUI_GROW, .height = KUI_FIXED(40),
            .align_y = KUI_CENTER, .pad = { .left = 24, .right = 16 }, .gap = 12) {
        kui_text(ui, page_names[app.page], KUI_KEY("title"), .width = KUI_GROW,
                 .font = KUI_FONT(KUI_F_TITLE));
        if (speed)
            kui_text(ui, speed_text(), KUI_KEY("speed"), .width = KUI_FIXED(speed_w),
                     .text_align = KUI_END,
                     .color = KUI_TOKEN(app.speed == SPEED_PAUSED ? KUI_C_WARNING
                                                                  : KUI_C_TEXT_3));
        if (run)
            kui_button(ui, "Run new task", KUI_KEY("run"), .template_id = end_template,
                       .image = icon(ICON_RUN), .width = KUI_FIXED(run_w),
                       .msg = MSG_RUN_TASK, .flags = app.root_task ? KUI_DISABLED : 0,
                       .tooltip = app.root_task ? "Run new task is " ROOT_TASK_NOT_HERE
                                                : "Start a program (Ctrl+N)");
        if (end) {
            /* Enabled for a selected program that still runs; greyed out
             * with the reason otherwise. */
            struct action_context c;
            app_action_context(&c);
            static char why[96];
            bool enabled = action_allowed(ACT_END_TASK, &c, why, sizeof why);
            kui_button(ui, "End task", KUI_KEY("end"), .template_id = end_template,
                       .image = icon(ICON_END_TASK), .width = KUI_FIXED(end_w),
                       .msg = MSG_END_TASK, .flags = enabled ? 0 : KUI_DISABLED,
                       .tooltip = enabled ? "End the selected program (Del)" : why);
        }
    }
}

/* ------------------------------------------------------------ the menus -- */

/* An item for a process action: enabled, or greyed out with the reason. */
static void action_item(kui_ui *ui, enum proc_action a, const char *label, const char *detail,
                        const struct action_context *c, bool checked)
{
    char why[96];
    bool ok = action_allowed(a, c, why, sizeof why);
    kui_menu_item(ui, label, KUI_KEY_N("act", (uint64_t)a), .msg = MSG_PROC_ACTION,
                  .value = (int32_t)a, .detail = detail, .checked = checked,
                  .flags = (ok ? 0 : KUI_DISABLED) | (action_person_only(a) ? KUI_PERSON_ONLY : 0),
                  .tooltip = ok ? NULL : why);
}

/* A submenu's item in the main menu: open while its submenu is. */
static void submenu_item(kui_ui *ui, const char *label, enum submenu which, bool enabled,
                         const char *why)
{
    kui_menu_item(ui, label, KUI_KEY_N("sub", (uint64_t)which),
                  .variant = KUI_MENU_ITEM_SUBMENU, .msg = MSG_SUBMENU,
                  .value = (int32_t)which, .checked = app.submenu == which,
                  .flags = enabled ? 0 : KUI_DISABLED, .tooltip = enabled ? NULL : why);
}

static void process_menu(kui_ui *ui, const struct action_context *c)
{
    action_item(ui, ACT_SWITCH_TO, "Switch to", NULL, c, false);
    action_item(ui, ACT_CLOSE_WINDOW, "Close window", NULL, c, false);
    kui_menu_separator(ui);
    action_item(ui, ACT_END_TASK, c->is_self ? "Close Task Manager" : "End process", "Del", c,
                false);
    action_item(ui, ACT_END_TREE, "End process tree", "Shift+Del", c, false);
    if (c->is_service)
        action_item(ui, ACT_GO_TO_SERVICE, "Go to service", NULL, c, false);
    kui_menu_separator(ui);
    if (c->suspended)
        action_item(ui, ACT_RESUME, "Resume", NULL, c, false);
    else
        action_item(ui, ACT_SUSPEND, "Suspend", NULL, c, false);
    submenu_item(ui, "Set priority", SUBMENU_PRIORITY, !c->finished, "It has already ended");
    kui_menu_separator(ui);
    action_item(ui, ACT_OPEN_LOCATION, "Open file location", NULL, c, false);
    action_item(ui, ACT_PROPERTIES, "Properties", "Alt+Enter", c, false);
    kui_menu_separator(ui);
    submenu_item(ui, "Copy", SUBMENU_COPY, true, NULL);
}

static void column_menu(kui_ui *ui)
{
    for (int c = 0; c < COLUMN_COUNT; c++) {
        bool name = c == COLUMN_NAME;
        kui_menu_item(ui, column_info[c].label, KUI_KEY_N("col", (uint64_t)c),
                      .msg = MSG_COLUMN, .value = c,
                      .checked = name || (app.columns & COLUMN_BIT(c)) != 0,
                      .flags = name ? KUI_DISABLED : 0,
                      .tooltip = name ? "The name is always shown" : NULL);
    }
    kui_menu_separator(ui);
    kui_menu_item(ui, "Group by type", KUI_KEY("grouped"), .msg = MSG_GROUPED,
                  .checked = app.grouped);
    bool usual = app.columns == columns_default();
    kui_menu_item(ui, "Reset columns", KUI_KEY("reset"), .msg = MSG_RESET_COLUMNS,
                  .flags = usual ? KUI_DISABLED : 0,
                  .tooltip = usual ? "These are the usual columns" : NULL);
}

static void graph_menu(kui_ui *ui)
{
    bool cpu = app.perf_selected < app.perf_count &&
               app.perf_items[app.perf_selected].kind == PERF_CPU;
    if (cpu) {
        bool many = app.monitor.cpu_count > 1;
        kui_menu_item(ui, "Overall utilization", KUI_KEY("overall"), .msg = MSG_CPU_OVERALL,
                      .checked = !app.cpu_per_core);
        kui_menu_item(ui, "Logical processors", KUI_KEY("cores"), .msg = MSG_CPU_CORES,
                      .checked = app.cpu_per_core, .flags = many ? 0 : KUI_DISABLED,
                      .tooltip = many ? NULL : "This machine has one processor");
        kui_menu_separator(ui);
    }
    submenu_item(ui, "Update speed", SUBMENU_SPEED, true, NULL);
    kui_menu_item(ui, "Update now", KUI_KEY("refresh"), .msg = MSG_REFRESH, .detail = "F5");
}

static void service_menu(kui_ui *ui)
{
    static const char *const labels[SERVICE_ACTION_COUNT] = {
        [SERVICE_START] = "Start", [SERVICE_STOP] = "Stop", [SERVICE_RESTART] = "Restart",
        [SERVICE_ENABLE] = "Enable at boot", [SERVICE_DISABLE] = "Disable at boot",
    };
    static const enum service_action order[] = { SERVICE_START, SERVICE_STOP, SERVICE_RESTART,
                                                 SERVICE_ACTION_COUNT, SERVICE_ENABLE,
                                                 SERVICE_DISABLE };
    struct service_context c;
    services_context(&c);
    for (size_t k = 0; k < sizeof order / sizeof order[0]; k++) {
        if (order[k] == SERVICE_ACTION_COUNT) {
            kui_menu_separator(ui);
            continue;
        }
        char why[96];
        bool ok = !services_sending() && service_action_allowed(order[k], &c, why, sizeof why);
        if (services_sending())
            strlcpy(why, "Wait for the last action", sizeof why);
        kui_menu_item(ui, labels[order[k]], KUI_KEY_N("svc", (uint64_t)order[k]),
                      .msg = MSG_SVC_ACTION, .value = (int32_t)order[k],
                      .flags = ok ? 0 : KUI_DISABLED, .tooltip = ok ? NULL : why);
    }
}

static void startup_add_menu(kui_ui *ui)
{
    const char *const *names;
    bool there[STARTUP_MAX];
    size_t n = startup_known(&names, there, STARTUP_MAX);
    for (size_t i = 0; i < n; i++)
        kui_menu_item(ui, names[i], KUI_KEY_N("known", (uint64_t)i), .msg = MSG_ST_KNOWN,
                      .value = (int32_t)i,
                      .flags = KUI_PERSON_ONLY | (there[i] ? KUI_DISABLED : 0),
                      .tooltip = there[i] ? "It is in the list already" : NULL);
    kui_menu_separator(ui);
    kui_menu_item(ui, "Other program...", KUI_KEY("other"), .msg = MSG_ST_OTHER,
                  .detail = "Insert");
}

static void submenu(kui_ui *ui, kui_id menu_id, const struct action_context *c)
{
    if (app.submenu == SUBMENU_NONE)
        return;
    kui_id anchor = kui_child_id(menu_id, kui_key_n("sub", (uint64_t)app.submenu));
    kui_menu(ui, KUI_KEY("submenu"), .placement = KUI_PLACE_RIGHT, .anchor = anchor,
             .msg = MSG_SUBMENU_CLOSE, .name = "Submenu") {
        switch (app.submenu) {
        case SUBMENU_PRIORITY: {
            static const char *const labels[4] = { "Idle", "Low", "Normal", "High" };
            for (int p = 0; p < 4; p++)
                action_item(ui, (enum proc_action)(ACT_PRIORITY_IDLE + p), labels[p], NULL, c,
                            !c->finished && c->priority == p);
            break;
        }
        case SUBMENU_COPY:
            action_item(ui, ACT_COPY_PID, "PID", NULL, c, false);
            action_item(ui, ACT_COPY_NAME, "Name", NULL, c, false);
            action_item(ui, ACT_COPY_PATH, "File path", NULL, c, false);
            action_item(ui, ACT_COPY_COMMAND, "Command line", NULL, c, false);
            action_item(ui, ACT_COPY_DETAILS, "All details", "Ctrl+C", c, false);
            break;
        case SUBMENU_SPEED: {
            static const char *const names[SPEED_COUNT] = {
                "Fast (0.5 s)", "Normal (1 s)", "Slow (4 s)", "Paused",
            };
            for (int s = 0; s < SPEED_COUNT; s++)
                kui_menu_item(ui, names[s], KUI_KEY_N("speed", (uint64_t)s), .msg = MSG_SPEED,
                              .value = s, .checked = app.speed == (enum speed)s);
            break;
        }
        case SUBMENU_NONE:
            break;
        }
    }
}

static void menus(kui_ui *ui)
{
    if (app.menu == MENU_NONE)
        return;
    struct action_context c;
    app_action_context(&c);
    if (app.menu == MENU_PROCESS && !c.has_row) {
        app.menu = MENU_NONE;           /* the program went away */
        return;
    }
    static const char *const names[] = {
        [MENU_PROCESS] = "Program", [MENU_COLUMNS] = "Columns", [MENU_GRAPH] = "Graph",
        [MENU_SERVICE] = "Service", [MENU_STARTUP_ADD] = "Add a startup app",
    };
    /* A new menu is a new layer (its own key): kui starts it afresh,
     * with the keyboard on its first item. */
    uint64_t key = kui_key_n("menu", app.menu_generation);
    kui_menu(ui, .key = key, .placement = KUI_PLACE_AT, .at_x = app.menu_x,
             .at_y = app.menu_y, .msg = MSG_MENU, .min_width = 220, .name = names[app.menu]) {
        switch (app.menu) {
        case MENU_PROCESS:     process_menu(ui, &c); break;
        case MENU_COLUMNS:     column_menu(ui); break;
        case MENU_GRAPH:       graph_menu(ui); break;
        case MENU_SERVICE:     service_menu(ui); break;
        case MENU_STARTUP_ADD: startup_add_menu(ui); break;
        case MENU_NONE:        break;
        }
    }
    submenu(ui, kui_child_id(app_root_id(), key), &c);
}

bool menus_update(const struct kui_msg *m)
{
    switch (m->msg) {
    case MSG_MENU:
        if (m->what == KUI_WHAT_CLOSE)
            app_close_menu();
        return true;
    case MSG_SUBMENU:
        if (m->value > SUBMENU_NONE && m->value <= SUBMENU_SPEED)
            app.submenu = (enum submenu)m->value;
        return true;
    case MSG_SUBMENU_CLOSE:
        if (m->what == KUI_WHAT_CLOSE)
            app.submenu = SUBMENU_NONE;
        return true;
    case MSG_PROC_ACTION:
        app_close_menu();
        if (m->value < 0 || m->value >= ACT_COUNT)
            return true;
        if (action_person_only((enum proc_action)m->value) && m->source != KUI_SOURCE_PERSON) {
            /* (The item is KUI_PERSON_ONLY: kui refuses an agent first.) */
            app_message(true, "Only the person can suspend, resume, change the priority of or "
                              "close another program from here: an agent's press was refused.");
            return true;
        }
        app_do_action((enum proc_action)m->value);
        return true;
    case MSG_COLUMN:
        app_close_menu();
        if (m->value >= 0 && m->value < COLUMN_COUNT)
            app_toggle_column((enum column)m->value);
        return true;
    case MSG_GROUPED:
        app_close_menu();
        app_set_grouped(!app.grouped);
        return true;
    case MSG_RESET_COLUMNS:
        app_close_menu();
        app_reset_columns();
        return true;
    case MSG_CPU_OVERALL:
    case MSG_CPU_CORES:
        app_close_menu();
        app.cpu_per_core = m->msg == MSG_CPU_CORES && app.monitor.cpu_count > 1;
        app.graph.id = GRAPH_NONE;
        return true;
    case MSG_SPEED:
        app_close_menu();
        if (m->value >= 0 && m->value < SPEED_COUNT)
            app_set_speed((enum speed)m->value);
        return true;
    case MSG_REFRESH:
        app_close_menu();
        app_sample_now();
        return true;
    case MSG_SVC_ACTION:
        app_close_menu();
        if (m->value >= 0 && m->value < SERVICE_ACTION_COUNT)
            services_do((enum service_action)m->value);
        return true;
    case MSG_ST_KNOWN:
        app_close_menu();
        if (!startup_refuse_agent(m) && m->value >= 0)
            startup_add_known((size_t)m->value);
        return true;
    case MSG_ST_OTHER:
        app_close_menu();
        dialog_add_startup();
        return true;
    default:
        return false;
    }
}

/* ------------------------------------------------------------ the window -- */

void taskmgr_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    uint64_t start = monitor_micros();
    icons_init(kui_scale(ui));          /* nothing to do unless the scale changed */
    int32_t w = 0, h = 0;
    kui_frame_points(ui, &w, &h);
    bool labels = app.nav_expanded && w >= 760;
    int32_t nav_w = labels ? NAV_WIDE : NAV_NARROW;
    kui_column(ui, KUI_KEY("tm"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_SIDEBAR), .name = "Task Manager") {
        top_bar(ui, w, nav_w);
        kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
            rail(ui, nav_w, labels);
            kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW,
                       .background = KUI_TOKEN(KUI_C_WINDOW), .pad = { .top = 10 },
                       .gap = 4) {
                header(ui, w - nav_w);
                if (app.message[0] != '\0')
                    kui_row(ui, KUI_KEY("note"), .width = KUI_GROW,
                            .pad = { .left = 16, .right = 16, .bottom = 2 }) {
                        kui_infobar(ui, kui_key("message"),
                                    app.message_error ? KUI_C_DANGER : KUI_C_ACCENT,
                                    app.message, MSG_MESSAGE_CLOSE);
                    }
                kui_stack(ui, KUI_KEY("page"), .width = KUI_GROW, .height = KUI_GROW,
                          .pad = { .left = 8, .right = 8, .bottom = 4 }) {
                    /* The page's size, for the pages that lay out by it. */
                    static const struct kui_painter none = { 0 };
                    kui_custom(ui, KUI_KEY("measure"), .width = KUI_GROW, .height = KUI_GROW,
                               .painter = &none, .msg = MSG_BODY_SIZE, .flags = KUI_TELL_SIZE);
                    switch (app.page) {
                    case PAGE_PROCESSES:   processes_view(ui); break;
                    case PAGE_PERFORMANCE: performance_view(ui); break;
                    case PAGE_SERVICES:    services_view(ui); break;
                    case PAGE_STARTUP:     startup_view(ui); break;
                    case PAGE_SETTINGS:    settings_view(ui); break;
                    case PAGE_COUNT:       break;
                    }
                }
            }
        }
    }
    commands_view(ui);
    menus(ui);
    if (app.page == PAGE_PERFORMANCE)
        performance_tooltip(ui);
    dialog_view(ui);
    uint64_t end = monitor_micros();
    app.view_cost_us = start > 0 && end >= start ? end - start : 0;
}
