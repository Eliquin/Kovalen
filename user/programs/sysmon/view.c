/*
 * view.c - the System Monitor's window, described for kui: the frame the
 * pages sit in, and the pieces the pages share.
 *
 *   +--------------------------------------------------------------------+
 *   | [=]  Refresh [250 ms|500 ms|1 s|2 s|5 s]     [Reset] [Copy] [Save] |  top bar
 *   +--------+-----------------------------------------------------------+
 *   | @ Sum  |  Sensors                Updated every 1 s - a sample ...  |  header
 *   | ~ Sen  |  (i) Saved the report to ~/Documents/sysmon-....txt   [x] |  message
 *   |  ...   |  the page (view_*.c)                                      |
 *   | (scro- |                                                           |
 *   |  lls)  |                                                           |
 *   | * Att. |                                                           |  the verdict
 *   +--------+-----------------------------------------------------------+
 *
 * THE RAIL holds the ten pages as kui sidebar items with each page's icon
 * (a template, as the Task Manager's), in a column that scrolls when the
 * window is too low for all of them (the owner resizes windows often),
 * with the verdict pinned under it. The hamburger shows or hides the
 * pages' names; a narrow window shows icons only, with the names as
 * tooltips, as Windows does.
 *
 * Everything here is a function of `app` and the held snapshot: kui
 * keeps the scroll positions, the keyboard's place and the focus. Every
 * control has a name for the meaning tree, so an agent finds the same
 * buttons a person sees; none of them changes the machine (the System
 * Monitor only reads), so none is kept from agents.
 */
#include "sysmon.h"

#define TOP_H          48
#define NAV_WIDE       190
#define NAV_NARROW     52
#define NAV_ITEM_H     36
#define LABELS_FROM_W  820              /* the rail's names from this width   */

const char *const page_names[PAGE_COUNT] = {
    "Summary", "Sensors", "Thermal", "Power", "Devices", "Firmware", "Diagnostics", "Events",
    "Drivers", "Services",
};
const char *const page_keys[PAGE_COUNT] = {
    "summary", "sensors", "thermal", "power", "devices", "firmware", "diagnostics", "events",
    "drivers", "services",
};

kui_id view_root_id(void)
{
    return kui_child_id(0, kui_key("kui-root"));
}

kui_id view_id(const char *const *path, size_t count)
{
    kui_id id = view_root_id();
    for (size_t i = 0; i < count; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return id;
}

int32_t view_text_width(kui_ui *ui, enum kui_font_token f, const char *text)
{
    /* The theme's font at 100 %: points. A theme file is outside data, so
     * without the font a fair guess rather than a crash. */
    const struct gfx_font *font = kui_theme_font(kui_get_theme(ui), f, 100);
    return font != NULL ? gfx_text_width(font, text) : (int32_t)strlen(text) * 7;
}

/* ---------------------------------------------------------- templates -- */

/* The rail's item: kui's sidebar item (DEFAULT_LOOK batch 3: a pill on
 * hover, the accent "you are here", white text on it) with the page's
 * icon 12 points in and its name after it - today's rail. */
static uint32_t nav_template, icon_template;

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
                 .gap = 14, .align_y = KUI_CENTER } },
    { .kind = KUI_IMAGE, .depth = 2, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = { .size = sizeof(struct kui_props), .width = KUI_FIXED(16),
                 .height = KUI_FIXED(16) },
      .setters = nav_ink, .setter_count = sizeof nav_ink / sizeof nav_ink[0] },
    { .kind = KUI_TEXT, .depth = 2, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = { .size = sizeof(struct kui_props), .width = KUI_GROW, .height = KUI_GROW },
      .setters = nav_ink, .setter_count = sizeof nav_ink / sizeof nav_ink[0] },
};
/* The hamburger: kui's icon button with the picture as a shape in the
 * text's colour. */
static const struct kui_setter icon_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_setter icon_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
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
      .setters = icon_ink, .setter_count = sizeof icon_ink / sizeof icon_ink[0] },
};
#undef B

int view_setup(kui_ui *ui)
{
    struct kui_template t = { sizeof t, "sysmon-nav", nav_parts,
                              sizeof nav_parts / sizeof nav_parts[0] };
    int r = kui_template_add(ui, &t, &nav_template);
    if (r < 0)
        return r;
    t = (struct kui_template){ sizeof t, "sysmon-icon", icon_parts,
                               sizeof icon_parts / sizeof icon_parts[0] };
    return kui_template_add(ui, &t, &icon_template);
}

/* ------------------------------------------------------ shared pieces -- */

void view_dot(kui_ui *ui, uint64_t key, enum kui_color_token color)
{
    kui_box(ui, .key = key, .width = KUI_FIXED(9), .height = KUI_FIXED(9), .radius = 5,
            .background = KUI_TOKEN(color));
}

uint32_t view_tint(kui_ui *ui, enum kui_color_token token, uint32_t alpha)
{
    return gfx_with_alpha(kui_theme_color(kui_get_theme(ui), token), alpha);
}

void view_pill(kui_ui *ui, uint64_t key, const char *text, uint32_t argb, int32_t width)
{
    if (width <= 0)
        width = view_text_width(ui, KUI_F_CAPTION, text) + 18;
    kui_text(ui, text, .key = key, .width = KUI_FIXED(width), .height = KUI_FIXED(20),
             .radius = 10, .background = KUI_ARGB(argb), .text_align = KUI_CENTER,
             .font = KUI_FONT(KUI_F_CAPTION));
}

void view_note(kui_ui *ui, const char *text)
{
    kui_column(ui, KUI_KEY("note"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(40), .align_y = KUI_CENTER) {
        kui_text(ui, text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .text_align = KUI_CENTER, .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
}

void view_heading(kui_ui *ui, uint64_t key, const char *text)
{
    kui_text(ui, text, .key = key, .width = KUI_GROW, .height = KUI_FIXED(34),
             .pad = { .left = 2, .top = 6 }, .font = KUI_FONT(KUI_F_SUBTITLE));
}

void view_kv(kui_ui *ui, uint64_t key, int32_t label_w, const char *label, const char *value,
             enum kui_color_token color)
{
    kui_row(ui, .key = key, .width = KUI_GROW, .gap = 0) {
        kui_text(ui, label, KUI_KEY("label"), .width = KUI_FIXED(label_w),
                 .height = KUI_FIXED(24), .color = KUI_TOKEN(KUI_C_TEXT_3));
        kui_text(ui, value, KUI_KEY("value"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .pad = { .top = 3, .bottom = 3 }, .color = KUI_TOKEN(color));
    }
}

void view_kv_card(kui_ui *ui, uint64_t key, const char *title, const char *subtitle,
                  const struct info_row *rows, size_t n, int32_t width)
{
    int32_t label_w = width > 520 ? 140 : 118;
    view_card(ui, .key = key, .width = KUI_GROW, .gap = 0, .name = title,
             .pad = { .left = 16, .right = 16, .top = 12, .bottom = 12 }) {
        kui_text(ui, title, KUI_KEY("title"), .width = KUI_GROW, .height = KUI_FIXED(30),
                 .font = KUI_FONT(KUI_F_SUBTITLE));
        if (subtitle != NULL)
            kui_text(ui, subtitle, KUI_KEY("subtitle"), .width = KUI_GROW, .flags = KUI_WRAP,
                     .pad = { .bottom = 6 }, .color = KUI_TOKEN(KUI_C_TEXT_3));
        for (size_t i = 0; i < n; i++)
            view_kv(ui, kui_key_n("row", i), label_w, rows[i].label, rows[i].value,
                    rows[i].color);
    }
}

/* -------------------------------------------------------- the top bar -- */

static void top_bar(kui_ui *ui, int32_t w, int32_t nav_w)
{
    bool standalone = wm_standalone();
    /* Right to left: Save report, Copy, Reset; the rates after "Refresh"
     * when there is room for them (they are in the rail's menu of keys,
     * and the Summary says the rate, when there isn't). */
    int32_t buttons_w = 116 + 8 + 72 + 8 + 76 + 12 + (standalone ? 46 : 0);
    int32_t rates_w = 66 + 5 * 64;
    int32_t left = standalone ? 190 : nav_w + 24;
    bool rates = left + rates_w + 16 <= w - buttons_w;
    kui_row(ui, KUI_KEY("top"), .width = KUI_GROW, .height = KUI_FIXED(TOP_H),
            .align_y = KUI_CENTER, .background = KUI_TOKEN(KUI_C_SIDEBAR), .gap = 8,
            .pad = { .left = (uint16_t)(standalone ? 16 : left), .right = 10 }) {
        if (standalone) {
            /* Without the desktop there is no title bar: our own title. */
            kui_text(ui, "System Monitor", KUI_KEY("title"), .width = KUI_FIXED(174 - 16),
                     .font = KUI_FONT(KUI_F_STRONG));
        }
        if (rates) {
            kui_text(ui, "Refresh", KUI_KEY("refresh"), .width = KUI_FIXED(58),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_segmented(ui, KUI_KEY("rates"), .name = "Refresh rate") {
                for (int i = 0; i < RATE_COUNT; i++) {
                    char tip[64];
                    snprintf(tip, sizeof tip, "Take a sample every %s", rate_names[i]);
                    kui_segment(ui, rate_names[i], KUI_KEY_N("rate", (uint64_t)i),
                                .checked = app.rate == (unsigned)i, .msg = MSG_RATE_0 + (uint32_t)i,
                                .tooltip = tip);
                }
            }
        }
        kui_box(ui, .width = KUI_GROW);
        kui_button(ui, "Reset", KUI_KEY("reset"), .msg = MSG_RESET,
                   .tooltip = "Start minimum, maximum, average and the event log again");
        kui_button(ui, "Copy", KUI_KEY("copy"), .msg = MSG_COPY,
                   .tooltip = "Copy the whole report to the clipboard (Ctrl+Shift+C)");
        kui_button(ui, "Save report", KUI_KEY("save"), .variant = KUI_BUTTON_PRIMARY,
                   .msg = MSG_SAVE,
                   .tooltip = "Save the report in Documents (Ctrl+S)");
        if (standalone)
            kui_button(ui, "", KUI_KEY("close"), .variant = KUI_BUTTON_ICON,
                       .mark = KUI_MARK_CROSS, .width = KUI_FIXED(46), .height = KUI_FIXED(40),
                       .msg = MSG_QUIT, .name = "Close",
                       .tooltip = "Close the System Monitor (Ctrl+Q)");
    }
}

/* ----------------------------------------------------------- the rail -- */

static void rail(kui_ui *ui, int32_t nav_w, bool labels, bool narrow)
{
    kui_row(ui, KUI_KEY("rail"), .width = KUI_FIXED(nav_w), .height = KUI_GROW,
            .background = KUI_TOKEN(KUI_C_SIDEBAR)) {
        kui_column(ui, KUI_KEY("side"), .width = KUI_GROW, .height = KUI_GROW) {
            /* The hamburger: names on or off (only where they fit). */
            if (!narrow)
                kui_row(ui, KUI_KEY("menu-row"), .width = KUI_GROW, .height = KUI_FIXED(40),
                        .pad = { .left = 6, .right = 6, .top = 2 }) {
                    const char *what = app.nav_expanded ? "Hide the page names"
                                                        : "Show the page names";
                    kui_button(ui, "", KUI_KEY("hamburger"), .template_id = icon_template,
                               .image = menu_icon(), .width = KUI_FIXED(40),
                               .height = KUI_FIXED(NAV_ITEM_H), .msg = MSG_NAV_MENU,
                               .name = what, .tooltip = what);
                }
            /* The pages scroll when the window is too low for all ten. */
            kui_scroll(ui, KUI_KEY("pages"), .width = KUI_GROW, .height = KUI_GROW,
                       .name = "Pages") {
                kui_column(ui, KUI_KEY("items"), .width = KUI_GROW,
                           .pad = { .left = 6, .right = 6, .top = 4, .bottom = 6 }, .gap = 4) {
                    for (int i = 0; i < PAGE_COUNT; i++) {
                        char tip[48];
                        snprintf(tip, sizeof tip, "%s (Ctrl+%d)", page_names[i], (i + 1) % 10);
                        kui_nav(ui, labels ? page_names[i] : "", KUI_KEY_N("page", (uint64_t)i),
                                .width = KUI_GROW, .template_id = nav_template,
                                .image = page_icon((enum page)i),
                                .checked = app.page == (enum page)i,
                                .msg = MSG_PAGE_0 + (uint32_t)i, .name = page_names[i],
                                .tooltip = tip,
                                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, '0' + (i + 1) % 10));
                    }
                }
            }
            /* The verdict, always in view: its colour, and its word when
             * the names are shown (the Summary and Diagnostics say why). */
            if (app.snap != NULL) {
                enum verdict v = (enum verdict)app.snap->verdict;
                char name[64];
                snprintf(name, sizeof name, "Verdict: %s", verdict_name(v));
                kui_row(ui, KUI_KEY("verdict"), .width = KUI_GROW, .height = KUI_FIXED(44),
                        .align_y = KUI_CENTER, .pad = { .left = 20, .bottom = 6 }, .gap = 12,
                        .name = name, .tooltip = labels ? NULL : name) {
                    kui_box(ui, KUI_KEY("dot"), .width = KUI_FIXED(12), .height = KUI_FIXED(12),
                            .radius = 6, .background = KUI_TOKEN(verdict_token(v)));
                    if (labels)
                        kui_text(ui, verdict_name(v), KUI_KEY("word"), .width = KUI_GROW,
                                 .font = KUI_FONT(KUI_F_STRONG));
                }
            }
        }
        /* A darker edge between the rail and the page. */
        kui_box(ui, .width = KUI_FIXED(1), .height = KUI_GROW,
                .background = KUI_TOKEN(KUI_C_TOOLBAR_LINE));
    }
}

/* --------------------------------------------------------- the header -- */

static void header(kui_ui *ui, int32_t content_w)
{
    char info[200];
    if (app.snap == NULL)
        strlcpy(info, "Measuring...", sizeof info);
    else
        snprintf(info, sizeof info, "Updated every %s \xC2\xB7 a sample takes %u ms%s",
                 rate_names[app.rate], (app.snap->sample_cost_us + 500) / 1000,
                 app.snap->root ? "" : " \xC2\xB7 serial numbers: root only");
    kui_row(ui, KUI_KEY("header"), .width = KUI_GROW, .height = KUI_FIXED(40),
            .align_y = KUI_CENTER, .pad = { .left = 24, .right = 16 }, .gap = 12) {
        kui_text(ui, page_names[app.page], KUI_KEY("title"), .width = KUI_FIXED(200),
                 .font = KUI_FONT(KUI_F_TITLE));
        if (content_w >= 520)
            kui_text(ui, info, KUI_KEY("info"), .width = KUI_GROW, .text_align = KUI_END,
                     .color = KUI_TOKEN(KUI_C_TEXT_3), .name = "Sampling");
    }
}

/* --------------------------------------------------------- the window -- */

static int32_t nav_width(int32_t w)
{
    return app.nav_expanded && w >= LABELS_FROM_W ? NAV_WIDE : NAV_NARROW;
}

int32_t view_page_width(void)
{
    /* The page's box: the window less the rail, the page's padding and a
     * scroll bar's room (pages lay out their columns by it). */
    int32_t w = app.width - nav_width(app.width) - 24 - 12;
    return w > 120 ? w : 120;
}

int32_t view_page_height(void)
{
    int32_t h = app.height - TOP_H - 10 - 44 - 6 - (app.message[0] != '\0' ? 44 : 0);
    return h > 60 ? h : 60;
}

static void commands(kui_ui *ui)
{
    kui_command(ui, KUI_KEY("save"), .name = "Save the report", .msg = MSG_SAVE,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 's'));
    kui_command(ui, KUI_KEY("copy-all"), .name = "Copy the report", .msg = MSG_COPY,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL | KUI_MOD_SHIFT, 'c'));
    kui_command(ui, KUI_KEY("inventory"), .name = "Read the inventory again",
                .msg = MSG_INVENTORY, .shortcut = KUI_SHORTCUT(0, KUI_KEY_F5));
    kui_command(ui, KUI_KEY("find"), .name = "Search this page", .msg = MSG_FIND,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'f'));
    kui_command(ui, KUI_KEY("next"), .name = "Next page", .msg = MSG_PAGE_NEXT,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, KUI_KEY_TAB));
    kui_command(ui, KUI_KEY("previous"), .name = "Previous page", .msg = MSG_PAGE_PREVIOUS,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL | KUI_MOD_SHIFT, KUI_KEY_TAB));
    kui_command(ui, KUI_KEY("log"), .name = app.log.active ? "Stop the sensor log"
                                                           : "Start the sensor log",
                .msg = MSG_LOG);
    kui_command(ui, KUI_KEY("quit"), .name = "Close the System Monitor", .msg = MSG_QUIT,
                .shortcut = KUI_SHORTCUT(KUI_MOD_CTRL, 'q'));
}

void sysmon_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    icons_draw(kui_scale(ui));           /* nothing to do unless the scale changed */
    units_set_temperature(kui_get_choices(ui)->temperature);
    int32_t w = 0, h = 0;
    kui_frame_points(ui, &w, &h);
    app.width = w;
    app.height = h;
    bool narrow = w < LABELS_FROM_W;
    int32_t nav_w = nav_width(w);
    bool labels = nav_w == NAV_WIDE;
    kui_column(ui, KUI_KEY("sm"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_SIDEBAR), .name = "System Monitor") {
        top_bar(ui, w, nav_w);
        kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
            rail(ui, nav_w, labels, narrow);
            kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW,
                       .background = KUI_TOKEN(KUI_C_WINDOW), .pad = { .top = 10 },
                       .gap = 4) {
                header(ui, w - nav_w);
                if (app.message[0] != '\0')
                    kui_row(ui, KUI_KEY("message"), .width = KUI_GROW,
                            .pad = { .left = 16, .right = 16, .bottom = 2 }) {
                        kui_infobar(ui, kui_key("bar"),
                                    app.message_error ? KUI_C_DANGER : KUI_C_ACCENT,
                                    app.message, MSG_MESSAGE_CLOSE);
                    }
                kui_column(ui, KUI_KEY("page"), .width = KUI_GROW, .height = KUI_GROW,
                           .pad = { .left = 12, .right = 12, .bottom = 6 },
                           .name = page_names[app.page]) {
                    switch (app.page) {
                    case PAGE_SUMMARY:     summary_view(ui); break;
                    case PAGE_SENSORS:     sensors_view(ui); break;
                    case PAGE_THERMAL:     thermal_view(ui); break;
                    case PAGE_POWER:       power_view(ui); break;
                    case PAGE_DEVICES:     devices_view(ui); break;
                    case PAGE_FIRMWARE:    firmware_view(ui); break;
                    case PAGE_DIAGNOSTICS: diagnostics_view(ui); break;
                    case PAGE_EVENTS:      events_view(ui); break;
                    case PAGE_DRIVERS:     drivers_view(ui); break;
                    case PAGE_SERVICES:    services_view(ui); break;
                    case PAGE_COUNT:       break;
                    }
                }
            }
        }
    }
    commands(ui);
}
