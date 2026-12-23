/*
 * kuitest_sample.h - the test window of Kovalen UI's core (TK1 "a test
 * app's golden images match"): a tool bar, a card with text in every
 * font, buttons in every style and state, a wrapped paragraph, a grid, a
 * scrolling list and a custom element - each kind of element and layout
 * the core has. Shared by the host test (tests/host/kui_core_test.c) and
 * the Kovalen program kuitest (user/programs/kuitest.c, run by the kernel
 * test src/proc/kuitest_test.c), so the same golden hashes are checked
 * against the host's drawing and Kovalen's own.
 */
#ifndef KUITEST_SAMPLE_H
#define KUITEST_SAMPLE_H

#include "kui/kui.h"
#ifdef KUI_HOST
#include <string.h>
#endif

enum { SAMPLE_ADD = 1, SAMPLE_RESET, SAMPLE_SAVE, SAMPLE_DELETE, SAMPLE_CANVAS, SAMPLE_ROW };

struct sample {
    int  count;
    int  rows;                          /* in the list                        */
    bool long_text;                     /* the paragraph's longer version     */
};

static void sample_canvas(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *theme, uint32_t scale)
{
    const struct sample *state = user;
    (void)scale;
    gfx_fill_rect(s, r, theme->color[KUI_C_EDITOR]);
    for (int i = 0; i < 8; i++) {
        int32_t h = (int32_t)((i * 7 + state->count * 3) % 10 + 1) * r.h / 12;
        gfx_fill_rect(s, gfx_rect_make(r.x + 4 + i * (r.w - 8) / 8, r.y + r.h - h,
                                       (r.w - 8) / 8 - 2, h),
                      theme->color[KUI_C_RESOURCE_CPU + (unsigned)(i % 8)]);
    }
}

static void sample_view(kui_ui *ui, struct sample *s)
{
    struct kui_painter canvas = { .paint = sample_canvas, .user = s,
                                  .version = (uint64_t)s->count };
    kui_column(ui, KUI_KEY("sample"), .width = KUI_GROW, .height = KUI_GROW) {
        /* the tool bar: a 48-point band, flat buttons, a line under it */
        kui_row(ui, KUI_KEY("toolbar"), .width = KUI_GROW, .height = KUI_FIXED(48),
                .pad = KUI_EDGES_XY(12, 9), .gap = 4, .align_y = KUI_CENTER,
                .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
            kui_text(ui, "Sample", .font = KUI_FONT(KUI_F_SUBTITLE), .width = KUI_GROW);
            kui_button(ui, "Add", KUI_KEY("add"), .variant = KUI_BUTTON_FLAT, .msg = SAMPLE_ADD);
            kui_button(ui, "Reset", KUI_KEY("reset"), .variant = KUI_BUTTON_FLAT,
                       .msg = SAMPLE_RESET, .flags = s->count == 0 ? KUI_DISABLED : 0);
        }
        kui_custom(ui, .width = KUI_GROW, .height = KUI_FIXED(1),
                   .background = KUI_TOKEN(KUI_C_TOOLBAR_LINE));
        kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW,
                .pad = KUI_EDGES(12), .gap = 12) {
            kui_column(ui, KUI_KEY("left"), .width = KUI_GROW_BY(3), .height = KUI_GROW,
                       .gap = 12) {
                kui_column(ui, KUI_KEY("card"), .width = KUI_GROW, .pad = KUI_EDGES(12),
                           .gap = 6, .background = KUI_TOKEN(KUI_C_CARD),
                           .border = KUI_TOKEN(KUI_C_CARD_BORDER), .radius = 8) {
                    kui_textf(ui, KUI_P(KUI_KEY("count"), .font = KUI_FONT(KUI_F_TITLE)),
                              "Clicks: %d", s->count);
                    kui_text(ui, "Secondary text", .color = KUI_TOKEN(KUI_C_TEXT_2));
                    kui_text(ui, "A caption", .font = KUI_FONT(KUI_F_CAPTION),
                             .color = KUI_TOKEN(KUI_C_TEXT_3));
                    kui_text(ui, s->long_text
                             ? "A paragraph that wraps at the card's width, and this "
                               "version is longer, so it takes more lines and the card "
                               "grows to hold them."
                             : "A paragraph that wraps at the card's width.",
                             KUI_KEY("para"), .width = KUI_GROW, .flags = KUI_WRAP);
                    kui_row(ui, KUI_KEY("buttons"), .gap = 8) {
                        kui_button(ui, "Save", KUI_KEY("save"), .variant = KUI_BUTTON_PRIMARY,
                                   .msg = SAMPLE_SAVE);
                        kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = SAMPLE_RESET);
                        kui_button(ui, "Delete", KUI_KEY("delete"), .variant = KUI_BUTTON_DANGER,
                                   .msg = SAMPLE_DELETE);
                        kui_button(ui, "Off", KUI_KEY("off"), .variant = KUI_BUTTON_PRIMARY,
                                   .flags = KUI_DISABLED, .msg = SAMPLE_SAVE);
                    }
                }
                kui_grid(ui, KUI_KEY("grid"), .width = KUI_GROW, .columns = 4, .gap = 6) {
                    static const char *names[] = { "cpu", "memory", "disk", "network",
                                                   "gpu", "temperature", "sound", "battery" };
                    for (int i = 0; i < 8; i++)
                        kui_text(ui, names[i], KUI_KEY_N("res", (uint64_t)i),
                                 .color = KUI_TOKEN(KUI_C_RESOURCE_CPU + i),
                                 .font = KUI_FONT(KUI_F_CAPTION));
                }
                kui_custom(ui, KUI_KEY("canvas"), .width = KUI_GROW, .height = KUI_GROW,
                           .min_height = 40, .msg = SAMPLE_CANVAS, .flags = KUI_FOCUSABLE,
                           .name = "Bar chart", .painter = &canvas);
            }
            kui_scroll(ui, KUI_KEY("list"), .width = KUI_GROW_BY(2), .height = KUI_GROW,
                       .background = KUI_TOKEN(KUI_C_EDITOR), .radius = 4,
                       .pad = KUI_EDGES(4), .gap = 2) {
                for (int i = 0; i < s->rows; i++)
                    kui_textf(ui, KUI_P(KUI_KEY_N("row", (uint64_t)i), .width = KUI_GROW,
                                        .height = KUI_FIXED(28), .pad = KUI_EDGES_XY(8, 0)),
                              "Row %d", i + 1);
            }
        }
    }
}

/* ------------------------------------------------------ the goldens -- */

/* The sample in the state the reference pictures show: count 3, 12 rows,
 * Save focused from the keyboard, the pointer over Delete. Taken on 16
 * December 2026 and checked by eye (build/golden/kui-sample-*.png);
 * change only with a reason. */
struct sample_golden {
    const char *name;
    bool        light;
    uint32_t    scale;
    uint64_t    hash;
};
static const struct sample_golden sample_goldens[] = {
    { "kui-sample-dark-100",  false, 100, 0xfd7b47c55b5d89e7ull },
    { "kui-sample-light-100", true,  100, 0xca6a7bf55257942cull },
    { "kui-sample-dark-150",  false, 150, 0xe9fac8359137e1fbull },
    { "kui-sample-light-150", true,  150, 0xbb6aaabb16812debull },
};
#define SAMPLE_GOLDENS (sizeof sample_goldens / sizeof sample_goldens[0])

/* A button of the card's row, by key ("save", "delete" ...). */
static kui_id sample_button_id(const char *key)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    static const char *const path[] = { "sample", "body", "left", "card", "buttons" };
    for (unsigned i = 0; i < sizeof path / sizeof path[0]; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return kui_child_id(id, kui_key(key));
}

/* Describe the golden scene with `theme` at `scale`; *w, *h: its size.
 * 0, or kui_end's error. */
static int sample_golden_scene(kui_ui *ui, struct sample *state, const struct kui_theme *theme,
                               uint32_t scale, int32_t *w, int32_t *h)
{
    kui_set_theme(ui, theme);
    kui_set_scale(ui, scale);
    *w = 640 * (int32_t)scale / 100;
    *h = 400 * (int32_t)scale / 100;
    *state = (struct sample){ .count = 3, .rows = 12 };
    kui_begin(ui, *w, *h);
    sample_view(ui, state);
    int e = kui_end(ui);
    if (e != 0)
        return e;
    e = kui_act(ui, sample_button_id("save"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    if (e != 0)
        return e;
    struct gfx_rect d;
    if (!kui_rect_of(ui, sample_button_id("delete"), &d))
        return -ENOENT;
    struct kui_event move = { .size = sizeof move, .kind = KUI_EV_POINTER_MOVE,
                              .x = d.x + 3, .y = d.y + 3 };
    kui_event(ui, &move);
    return 0;
}

/* ----------------------------------------------- controls and styles -- */

/* TK2a's scene: check boxes, radios and switches in every state, and a
 * program restyling buttons three ways (TOOLKIT.md 6b): a style class
 * ("pill"), its own setters (a colour by state), and a template of its own
 * ("round": a circle with a mark, made of parts like the built-in ones). */
enum { SAMPLE_TOGGLE = 20, SAMPLE_PICK, SAMPLE_WIFI, SAMPLE_PILL, SAMPLE_ROUND };

static const struct kui_setter sample_pill[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 15),
    KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_RESOURCE_NETWORK),
    KUI_SET_ARGB(0, KUI_PR_BORDER, 0),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_GOOD),
    KUI_SET_ARGB(0, KUI_PR_COLOR, 0xFF10301Eu),
};
static const struct kui_setter sample_warm[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_WARNING),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_COLOR, KUI_C_DANGER),
};
static const struct kui_setter sample_round_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 18),
    KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_AGENT),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_SUGGESTION),
};
static const struct kui_setter sample_round_mark[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ON_ACCENT),
};
static const struct kui_part sample_round_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = KUI_PROP_BIT(KUI_PR_BACKGROUND),
      .props = { .size = sizeof(struct kui_props), .width = { KUI_SIZE_FIXED, 36 },
                 .height = { KUI_SIZE_FIXED, 36 } },
      .setters = sample_round_face, .setter_count = 3 },
    { .kind = KUI_MARK, .depth = 1,
      .props = { .size = sizeof(struct kui_props), .width = { KUI_SIZE_GROW, 1 },
                 .height = { KUI_SIZE_GROW, 1 }, .mark = KUI_MARK_CHECK },
      .setters = sample_round_mark, .setter_count = 1 },
};
static const struct kui_template sample_round = {
    .size = sizeof(struct kui_template), .name = "round", .parts = sample_round_parts,
    .part_count = 2,
};

/* Register the scene's class and template (once per kui_ui). */
static int sample_controls_setup(kui_ui *ui, uint32_t *round)
{
    int e = kui_class_add(ui, "pill", sample_pill, sizeof sample_pill / sizeof sample_pill[0]);
    if (e < 0)
        return e;
    return kui_template_add(ui, &sample_round, round);
}

static void sample_controls_view(kui_ui *ui, uint32_t round)
{
    kui_column(ui, KUI_KEY("controls"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(16), .gap = 12) {
        kui_text(ui, "Controls", .font = KUI_FONT(KUI_F_SUBTITLE));
        kui_row(ui, KUI_KEY("checks"), .gap = 20) {
            kui_checkbox(ui, "Off", KUI_KEY("c-off"), .msg = SAMPLE_TOGGLE);
            kui_checkbox(ui, "On", KUI_KEY("c-on"), .checked = true, .msg = SAMPLE_TOGGLE);
            kui_checkbox(ui, "Disabled", KUI_KEY("c-dis"), .flags = KUI_DISABLED,
                         .msg = SAMPLE_TOGGLE);
            kui_checkbox(ui, "On, disabled", KUI_KEY("c-ondis"), .checked = true,
                         .flags = KUI_DISABLED, .msg = SAMPLE_TOGGLE);
        }
        kui_row(ui, KUI_KEY("radios"), .gap = 20) {
            kui_radio(ui, "Small", KUI_KEY("r-small"), .msg = SAMPLE_PICK);
            kui_radio(ui, "Large", KUI_KEY("r-large"), .checked = true, .msg = SAMPLE_PICK);
            kui_radio(ui, "Disabled", KUI_KEY("r-dis"), .flags = KUI_DISABLED, .msg = SAMPLE_PICK);
        }
        kui_column(ui, KUI_KEY("switches"), .width = KUI_FIXED(300), .gap = 8) {
            kui_switch(ui, "Wi-Fi", KUI_KEY("s-wifi"), .width = KUI_GROW, .checked = true,
                       .msg = SAMPLE_WIFI);
            kui_switch(ui, "Bluetooth", KUI_KEY("s-bt"), .width = KUI_GROW, .msg = SAMPLE_WIFI);
            kui_switch(ui, "Airplane mode (disabled)", KUI_KEY("s-dis"), .width = KUI_GROW,
                       .checked = true, .flags = KUI_DISABLED, .msg = SAMPLE_WIFI);
        }
        kui_row(ui, KUI_KEY("styled"), .gap = 12, .align_y = KUI_CENTER) {
            kui_button(ui, "Pill class", KUI_KEY("pill"), .classes = "pill", .msg = SAMPLE_PILL);
            kui_button(ui, "Own colours", KUI_KEY("warm"), .setters = sample_warm,
                       .setter_count = sizeof sample_warm / sizeof sample_warm[0],
                       .msg = SAMPLE_PILL);
            kui_button(ui, "", KUI_KEY("round"), .template_id = round, .name = "Agree",
                       .msg = SAMPLE_ROUND);
        }
    }
}

static const struct sample_golden sample_control_goldens[] = {
    { "kui-controls-dark-100",  false, 100, 0x84d161194d5bb983ull },
    { "kui-controls-light-100", true,  100, 0x503e6b1840c38b75ull },
    { "kui-controls-dark-150",  false, 150, 0xda48eb76dbb48f38ull },
};
#define SAMPLE_CONTROL_GOLDENS (sizeof sample_control_goldens / sizeof sample_control_goldens[0])

/* An element of the controls scene, by its row's key and its own. */
static kui_id sample_control_id(const char *row, const char *key)
{
    kui_id id = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("controls"));
    return kui_child_id(kui_child_id(id, kui_key(row)), kui_key(key));
}

/* The controls scene as the reference pictures show it: the "On" check
 * box focused from the keyboard, the pointer over "Bluetooth". */
static int sample_controls_scene(kui_ui *ui, const struct kui_theme *theme, uint32_t scale,
                                 int32_t *w, int32_t *h)
{
    uint32_t round = 0;
    int e = sample_controls_setup(ui, &round);
    if (e < 0)
        return e;
    kui_set_theme(ui, theme);
    kui_set_scale(ui, scale);
    *w = 520 * (int32_t)scale / 100;
    *h = 300 * (int32_t)scale / 100;
    kui_begin(ui, *w, *h);
    sample_controls_view(ui, round);
    e = kui_end(ui);
    if (e != 0)
        return e;
    e = kui_act(ui, sample_control_id("checks", "c-on"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    if (e != 0)
        return e;
    struct gfx_rect b;
    if (!kui_rect_of(ui, sample_control_id("switches", "s-bt"), &b))
        return -ENOENT;
    struct kui_event move = { .size = sizeof move, .kind = KUI_EV_POINTER_MOVE,
                              .x = b.x + 5, .y = b.y + 5 };
    kui_event(ui, &move);
    return 0;
}

/* ------------------------------------------------- TK2b: simple controls -- */

/* Links, badges, separators, progress bars, sliders, a segmented control,
 * a busy spinner, icon buttons, an image and an info bar. */
enum { SAMPLE_LINK = 40, SAMPLE_SLIDE, SAMPLE_VIEW, SAMPLE_ICON, SAMPLE_CLOSE };

/* A 16 x 16 picture made here (no file): a diagonal blend in two corners'
 * colours with a clear corner, to show scaling and transparency. */
static uint32_t sample_picture_pixels[16 * 16];

static void sample_picture(struct gfx_surface *out)
{
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) {
            uint32_t r = (uint32_t)(x * 15), g = (uint32_t)(0x60 + y * 8), b = 0xD0;
            uint32_t a = x + y < 6 ? 0 : 0xFF;   /* premultiplied: clear is all 0 */
            sample_picture_pixels[y * 16 + x] =
                a == 0 ? 0 : 0xFF000000u | r << 16 | g << 8 | b;
        }
    gfx_surface_init(out, sample_picture_pixels, 16, 16, 16);
}

static void sample_widgets_view(kui_ui *ui, const struct gfx_surface *picture)
{
    kui_column(ui, KUI_KEY("widgets"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(16), .gap = 10) {
        kui_row(ui, KUI_KEY("marks"), .gap = 12, .align_y = KUI_CENTER) {
            kui_link(ui, "Open settings", KUI_KEY("link"), .msg = SAMPLE_LINK);
            kui_badge(ui, "3", KUI_KEY("b3"));
            kui_badge(ui, "128", KUI_KEY("b128"));
            kui_badge(ui, "", KUI_KEY("bi"), .variant = KUI_BADGE_INFO, .name = "Information");
            kui_badge(ui, "", KUI_KEY("bw"), .variant = KUI_BADGE_WARNING, .name = "Warning");
            kui_badge(ui, "", KUI_KEY("be"), .variant = KUI_BADGE_ERROR, .name = "Error");
            kui_badge(ui, "", KUI_KEY("bq"), .variant = KUI_BADGE_QUESTION, .name = "Question");
        }
        kui_separator(ui);
        kui_column(ui, KUI_KEY("bars"), .width = KUI_FIXED(300), .gap = 8) {
            kui_progress(ui, KUI_KEY("p40"), .width = KUI_GROW, .value = 40, .max = 100, .warn_at = 75,
                         .danger_at = 90);
            kui_progress(ui, KUI_KEY("p80"), .width = KUI_GROW, .value = 80, .max = 100, .warn_at = 75,
                         .danger_at = 90);
            kui_progress(ui, KUI_KEY("p95"), .width = KUI_GROW, .value = 95, .max = 100, .warn_at = 75,
                         .danger_at = 90);
            kui_slider(ui, KUI_KEY("slider"), .width = KUI_GROW, .value = 30, .max = 100, .step = 5,
                       .msg = SAMPLE_SLIDE, .name = "Volume");
            kui_slider(ui, KUI_KEY("slider-off"), .width = KUI_GROW, .value = 60, .max = 100,
                       .flags = KUI_DISABLED, .msg = SAMPLE_SLIDE, .name = "Locked");
        }
        kui_segmented(ui, KUI_KEY("views")) {
            kui_segment(ui, "Day", KUI_KEY("day"), .msg = SAMPLE_VIEW);
            kui_segment(ui, "Week", KUI_KEY("week"), .checked = true, .msg = SAMPLE_VIEW);
            kui_segment(ui, "Month", KUI_KEY("month"), .msg = SAMPLE_VIEW);
        }
        kui_row(ui, KUI_KEY("tools"), .gap = 8, .align_y = KUI_CENTER) {
            kui_spinner(ui, KUI_KEY("busy"), .value = 125);
            kui_text(ui, "Working...", .color = KUI_TOKEN(KUI_C_TEXT_2));
            kui_separator_v(ui);
            kui_button(ui, "", KUI_KEY("i-close"), .variant = KUI_BUTTON_ICON,
                       .mark = KUI_MARK_CROSS, .name = "Close", .msg = SAMPLE_ICON);
            kui_button(ui, "", KUI_KEY("i-more"), .variant = KUI_BUTTON_ICON,
                       .mark = KUI_MARK_CHEVRON_DOWN, .name = "More", .msg = SAMPLE_ICON);
            kui_button(ui, "", KUI_KEY("i-pic"), .variant = KUI_BUTTON_ICON, .image = picture,
                       .name = "Picture", .msg = SAMPLE_ICON);
            kui_image(ui, KUI_KEY("picture"), .image = picture, .width = KUI_FIXED(32),
                      .height = KUI_FIXED(32), .name = "A blend");
        }
        kui_infobar(ui, kui_key("note"), KUI_C_WARNING, "The disk is almost full.",
                    SAMPLE_CLOSE);
    }
}

static const struct sample_golden sample_widget_goldens[] = {
    { "kui-widgets-dark-100",  false, 100, 0x4cb66bd788fb6556ull },
    { "kui-widgets-light-100", true,  100, 0x84e0d083eb922751ull },
    { "kui-widgets-dark-150",  false, 150, 0x16a7a15eb81735e9ull },
};
#define SAMPLE_WIDGET_GOLDENS (sizeof sample_widget_goldens / sizeof sample_widget_goldens[0])

static kui_id sample_widget_id(const char *row, const char *key)
{
    kui_id id = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("widgets"));
    return kui_child_id(kui_child_id(id, kui_key(row)), kui_key(key));
}

/* The scene as its reference pictures show it: the "Volume" slider
 * focused from the keyboard, the pointer over the link. */
static int sample_widgets_scene(kui_ui *ui, const struct kui_theme *theme, uint32_t scale,
                                const struct gfx_surface *picture, int32_t *w, int32_t *h)
{
    kui_set_theme(ui, theme);
    kui_set_scale(ui, scale);
    *w = 520 * (int32_t)scale / 100;
    *h = 400 * (int32_t)scale / 100;
    kui_begin(ui, *w, *h);
    sample_widgets_view(ui, picture);
    int e = kui_end(ui);
    if (e != 0)
        return e;
    e = kui_act(ui, sample_widget_id("bars", "slider"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    if (e != 0)
        return e;
    struct gfx_rect l;
    if (!kui_rect_of(ui, sample_widget_id("marks", "link"), &l))
        return -ENOENT;
    struct kui_event move = { .size = sizeof move, .kind = KUI_EV_POINTER_MOVE,
                              .x = l.x + 4, .y = l.y + 4 };
    kui_event(ui, &move);
    return 0;
}

/* --------------------------------------------------------- TK2c: text -- */

enum { SAMPLE_NAME = 60, SAMPLE_FIND, SAMPLE_SECRET, SAMPLE_COPIES, SAMPLE_NOTES, SAMPLE_RO };

struct sample_text {
    const char *name, *find, *secret, *notes;
    int32_t copies;
};

static void sample_text_view(kui_ui *ui, const struct sample_text *t)
{
    kui_column(ui, KUI_KEY("text"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(16), .gap = 10) {
        kui_field(ui, t->name, KUI_KEY("name"), .name = "Name", .placeholder = "Your name",
                  .msg = SAMPLE_NAME, .max_length = 40);
        kui_field(ui, t->find, KUI_KEY("find"), .variant = KUI_FIELD_SEARCH, .name = "Search",
                  .placeholder = "Search files", .msg = SAMPLE_FIND);
        kui_password(ui, t->secret, KUI_KEY("secret"), .name = "Password", .msg = SAMPLE_SECRET);
        kui_row(ui, KUI_KEY("row"), .gap = 10, .align_y = KUI_CENTER) {
            kui_spinbox(ui, KUI_KEY("copies"), .value = t->copies, .min = 1, .max = 99,
                        .name = "Copies", .msg = SAMPLE_COPIES, .width = KUI_FIXED(120));
            kui_field(ui, "Read only", KUI_KEY("ro"), .flags = KUI_DISABLED, .msg = SAMPLE_RO,
                      .width = KUI_FIXED(160));
        }
        kui_textarea(ui, t->notes, KUI_KEY("notes"), .name = "Notes", .msg = SAMPLE_NOTES,
                     .height = KUI_FIXED(90));
    }
}

static const struct sample_text sample_text_start = {
    .name = "Ada Lovelace", .find = "", .secret = "hunter2",
    .notes = "First line\nSecond line, a little longer than the first\nThird", .copies = 2,
};

static const struct sample_golden sample_text_goldens[] = {
    { "kui-text-dark-100",  false, 100, 0x6215e681f94e6d33ull },
    { "kui-text-light-100", true,  100, 0x43e51dff91e01b53ull },
    { "kui-text-dark-150",  false, 150, 0x7bf27e92b17e3d74ull },
};
#define SAMPLE_TEXT_GOLDENS (sizeof sample_text_goldens / sizeof sample_text_goldens[0])

static kui_id sample_text_id(const char *key)
{
    kui_id id = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("text"));
    if (strcmp(key, "copies") == 0 || strcmp(key, "ro") == 0)
        id = kui_child_id(id, kui_key("row"));
    return kui_child_id(id, kui_key(key));
}

/* The scene as its reference pictures show it: the name box focused with
 * "ace" selected, the pointer over the spin box's upper half. */
static int sample_text_scene(kui_ui *ui, const struct kui_theme *theme, uint32_t scale,
                             int32_t *w, int32_t *h)
{
    kui_set_theme(ui, theme);
    kui_set_scale(ui, scale);
    *w = 440 * (int32_t)scale / 100;
    *h = 340 * (int32_t)scale / 100;
    kui_begin(ui, *w, *h);
    sample_text_view(ui, &sample_text_start);
    int e = kui_end(ui);
    if (e != 0)
        return e;
    e = kui_act(ui, sample_text_id("name"), KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    if (e != 0)
        return e;
    struct kui_event key = { .size = sizeof key, .kind = KUI_EV_KEY_DOWN, .key = KUI_KEY_END };
    kui_event(ui, &key);
    key.key = KUI_KEY_LEFT;
    key.modifiers = KUI_MOD_SHIFT;
    for (int i = 0; i < 3; i++)
        kui_event(ui, &key);
    struct gfx_rect sp;
    if (!kui_rect_of(ui, sample_text_id("copies"), &sp))
        return -ENOENT;
    struct kui_event move = { .size = sizeof move, .kind = KUI_EV_POINTER_MOVE,
                              .x = sp.x + sp.w - 8, .y = sp.y + 8 };
    kui_event(ui, &move);
    return 0;
}

/* -------------------------------------------------------- TK2d: lists -- */

enum { SAMPLE_PICK_ROW = 80, SAMPLE_SORT, SAMPLE_PICK_NODE, SAMPLE_FOLD, SAMPLE_PICK_CELL,
       SAMPLE_PICK_TILE };

struct sample_lists {
    uint32_t rows;                      /* the table's (a thousand, or millions) */
    int32_t  row, node, tile;           /* chosen; -1 none                    */
    int32_t  cell_row, cell_col;        /* the data grid's current cell       */
    bool     open1;                     /* the tree's second folder is open   */
};

static void sample_lists_view(kui_ui *ui, const struct sample_lists *st,
                              const struct gfx_surface *picture)
{
    static const char *const sizes[] = { "4 KB", "18 KB", "2.1 MB", "640 B", "77 KB" };
    struct kui_range in;
    kui_column(ui, KUI_KEY("lists"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = KUI_EDGES(12), .gap = 12) {
        kui_row(ui, KUI_KEY("top"), .width = KUI_GROW, .height = KUI_GROW, .gap = 12) {
            /* a table: headers, a line, a thousand rows */
            kui_column(ui, KUI_KEY("table"), .width = KUI_FIXED(300), .height = KUI_GROW) {
                kui_row(ui, KUI_KEY("heads")) {
                    kui_header(ui, "Name", KUI_KEY("h-name"), .width = KUI_FIXED(150),
                               .checked = true, .msg = SAMPLE_SORT);
                    kui_header(ui, "Size", KUI_KEY("h-size"), .width = KUI_FIXED(70),
                               .msg = SAMPLE_SORT);
                    kui_header(ui, "Kind", KUI_KEY("h-kind"), .width = KUI_FIXED(80),
                               .msg = SAMPLE_SORT);
                }
                kui_separator(ui);
                kui_list(ui, in, KUI_KEY("rows"), .width = KUI_GROW, .height = KUI_GROW,
                         .count = st->rows, .value = st->row, .msg = SAMPLE_PICK_ROW) {
                    for (uint32_t i = in.first; i < in.first + in.count; i++)
                        kui_item(ui, KUI_KEY_N("item", i), .value = (int32_t)i,
                                 .checked = (int32_t)i == st->row, .align_y = KUI_CENTER) {
                            kui_textf(ui, KUI_P(.width = KUI_FIXED(150), .pad = { .left = 10 }),
                                      "file-%u.txt", (unsigned)i + 1);
                            kui_text(ui, sizes[i % 5], .width = KUI_FIXED(70),
                                     .pad = { .left = 10 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
                            kui_text(ui, i % 3 ? "Text" : "Folder", .width = KUI_FIXED(80),
                                     .pad = { .left = 10 }, .color = KUI_TOKEN(KUI_C_TEXT_2));
                        }
                }
            }
            /* a tree */
            static const char *const nodes[] = { "Kovalen", "src", "mm", "sched", "user",
                                                 "kui", "docs" };
            static const uint8_t levels[] = { 0, 1, 2, 2, 1, 2, 1 };
            static const bool folders[] = { true, true, false, false, true, false, false };
            kui_list(ui, in, KUI_KEY("tree"), .width = KUI_FIXED(170), .height = KUI_GROW,
                     .count = st->open1 ? 7 : 5, .value = st->node, .msg = SAMPLE_PICK_NODE) {
                for (uint32_t i = in.first; i < in.first + in.count; i++) {
                    uint32_t k = !st->open1 && i >= 2 ? i + 2 : i;      /* folded: skip 2 */
                    kui_item(ui, KUI_KEY_N("item", i), .value = (int32_t)i, .level = levels[k],
                             .checked = (int32_t)i == st->node, .align_y = KUI_CENTER,
                             .gap = 2, .pad = { .left = 4 }) {
                        if (folders[k])
                            kui_disclosure(ui, KUI_KEY("fold"), .checked = k != 1 || st->open1,
                                           .msg = SAMPLE_FOLD, .value = (int32_t)k);
                        else
                            kui_box(ui, .width = KUI_FIXED(18), .height = KUI_FIXED(18));
                        kui_text(ui, nodes[k]);
                    }
                }
            }
            /* a data grid: lines between cells, the current cell outlined */
            kui_list(ui, in, KUI_KEY("grid"), .variant = KUI_LIST_GRID, .width = KUI_GROW,
                     .height = KUI_GROW, .count = 6, .value = st->cell_row) {
                for (uint32_t i = in.first; i < in.first + in.count; i++)
                    kui_item(ui, KUI_KEY_N("item", i), .value = (int32_t)i,
                             .checked = (int32_t)i == st->cell_row) {
                        for (int c = 0; c < 3; c++)
                            kui_cell(ui, KUI_KEY_N("cell", (uint64_t)c), .width = KUI_GROW,
                                     .height = KUI_GROW, .align_y = KUI_CENTER,
                                     .pad = { .left = 8 }, .msg = SAMPLE_PICK_CELL,
                                     .value = (int32_t)(i * 3 + (uint32_t)c),
                                     .checked = (int32_t)i == st->cell_row && c == st->cell_col)
                                kui_textf(ui, KUI_P(), "%c%u", 'A' + c, (unsigned)i + 1);
                    }
            }
        }
        /* an icon grid: tiles that wrap */
        kui_list(ui, in, KUI_KEY("tiles"), .variant = KUI_LIST_TILES, .width = KUI_GROW,
                 .height = KUI_FIXED(110), .count = 30, .value = st->tile,
                 .msg = SAMPLE_PICK_TILE) {
            for (uint32_t i = in.first; i < in.first + in.count; i++)
                kui_item(ui, KUI_KEY_N("item", i), .value = (int32_t)i,
                         .checked = (int32_t)i == st->tile) {
                    kui_column(ui, .width = KUI_GROW, .height = KUI_GROW, .align_x = KUI_CENTER,
                               .pad = KUI_EDGES(8), .gap = 6) {
                        kui_image(ui, .image = picture, .width = KUI_FIXED(48),
                                  .height = KUI_FIXED(48));
                        kui_textf(ui, KUI_P(.font = KUI_FONT(KUI_F_CAPTION)), "Photo %u",
                                  (unsigned)i + 1);
                    }
                }
        }
    }
}

static const struct sample_lists sample_lists_start = {
    .rows = 1000, .row = 2, .node = 1, .tile = 1, .cell_row = 1, .cell_col = 1, .open1 = true,
};

static const struct sample_golden sample_list_goldens[] = {
    { "kui-lists-dark-100",  false, 100, 0x1a2df958e11cff94ull },
    { "kui-lists-light-100", true,  100, 0x0086d8c152d83afdull },
    { "kui-lists-dark-150",  false, 150, 0x0c6c717ec8a294dbull },
};
#define SAMPLE_LIST_GOLDENS (sizeof sample_list_goldens / sizeof sample_list_goldens[0])

/* An element of the lists scene: the list "rows" (in "table"), "tree" or
 * "grid" (in "top"), or "tiles". */
static kui_id sample_list_id(const char *list)
{
    kui_id id = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("lists"));
    if (strcmp(list, "tiles") != 0)
        id = kui_child_id(id, kui_key("top"));
    if (strcmp(list, "rows") == 0)
        id = kui_child_id(id, kui_key("table"));
    return kui_child_id(id, kui_key(list));
}

/* The scene as its reference pictures show it: the table focused, the
 * pointer over its fifth row. */
static int sample_lists_scene(kui_ui *ui, const struct kui_theme *theme, uint32_t scale,
                              const struct gfx_surface *picture, int32_t *w, int32_t *h)
{
    kui_set_theme(ui, theme);
    kui_set_scale(ui, scale);
    *w = 760 * (int32_t)scale / 100;
    *h = 420 * (int32_t)scale / 100;
    /* twice: the first frame learns each list's size (kui_list_open) */
    for (int pass = 0; pass < 2; pass++) {
        kui_begin(ui, *w, *h);
        sample_lists_view(ui, &sample_lists_start, picture);
        int e = kui_end(ui);
        if (e != 0)
            return e;
    }
    kui_id rows = sample_list_id("rows");
    int e = kui_act(ui, rows, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
    if (e != 0)
        return e;
    struct gfx_rect r;
    if (!kui_rect_of(ui, kui_child_id(rows, kui_key_n("item", 4)), &r))
        return -ENOENT;
    struct kui_event move = { .size = sizeof move, .kind = KUI_EV_POINTER_MOVE,
                              .x = r.x + 20, .y = r.y + 4 };
    kui_event(ui, &move);
    return 0;
}

/* ------------------------------------------------ TK2e: pop-ups and bars -- */

enum { SAMPLE_MENU = 100, SAMPLE_COMMAND, SAMPLE_RECENT, SAMPLE_NAV, SAMPLE_TAB, SAMPLE_PAGE,
       SAMPLE_SIZE, SAMPLE_SIZE_PICK, SAMPLE_SAVE_NOW, SAMPLE_DISCARD, SAMPLE_CANCEL_DIALOG,
       SAMPLE_TOOL };

struct sample_shell {
    int  menu;                          /* 0 closed, 1 File                   */
    bool recent;                        /* File > Recent open                 */
    bool hidden;                        /* View hidden files (a checked item) */
    bool sizes;                         /* the drop-down's list is open       */
    int  size;                          /* 0 small, 1 medium, 2 large         */
    int  nav, tab, page;
    bool dialog;
    bool tooltip;
};

static const char *const sample_sizes[] = { "Small", "Medium", "Large" };

static void sample_shell_view(kui_ui *ui, const struct sample_shell *st)
{
    kui_column(ui, KUI_KEY("shell"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_menubar(ui, KUI_KEY("menubar")) {
            kui_menu_title(ui, "File", KUI_KEY("file"), .checked = st->menu == 1,
                           .msg = SAMPLE_MENU, .value = 1);
            kui_menu_title(ui, "Edit", KUI_KEY("edit"), .msg = SAMPLE_MENU, .value = 2);
            kui_menu_title(ui, "View", KUI_KEY("view"), .msg = SAMPLE_MENU, .value = 3);
        }
        kui_toolbar(ui, KUI_KEY("toolbar")) {
            kui_button(ui, "New", KUI_KEY("t-new"), .variant = KUI_BUTTON_FLAT,
                       .msg = SAMPLE_TOOL);
            kui_button(ui, "Open", KUI_KEY("t-open"), .variant = KUI_BUTTON_FLAT,
                       .msg = SAMPLE_TOOL);
            kui_box(ui, .width = KUI_GROW);
            kui_dropdown(ui, sample_sizes[st->size], KUI_KEY("size"), .checked = st->sizes,
                         .msg = SAMPLE_SIZE, .name = "Size");
        }
        kui_toolbar_line(ui);
        kui_row(ui, KUI_KEY("main"), .width = KUI_GROW, .height = KUI_GROW) {
            kui_column(ui, KUI_KEY("sidebar"), .width = KUI_SIZED(KUI_S_SIDEBAR_WIDTH),
                       .height = KUI_GROW, .pad = KUI_EDGES(8), .gap = 4,
                       .background = KUI_TOKEN(KUI_C_SIDEBAR)) {
                static const char *const places[] = { "Home", "Documents", "Pictures" };
                for (int i = 0; i < 3; i++)
                    kui_nav(ui, places[i], KUI_KEY_N("nav", (uint64_t)i), .checked = st->nav == i,
                            .msg = SAMPLE_NAV, .value = i);
            }
            kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW,
                       .pad = KUI_EDGES(12), .gap = 10) {
                kui_row(ui, KUI_KEY("tabs"), .gap = 4) {
                    kui_tab(ui, "Overview", KUI_KEY("tab-0"), .checked = st->tab == 0,
                            .msg = SAMPLE_TAB, .value = 0);
                    kui_tab(ui, "Details", KUI_KEY("tab-1"), .checked = st->tab == 1,
                            .msg = SAMPLE_TAB, .value = 1);
                }
                kui_column(ui, KUI_KEY("tabview"), .width = KUI_GROW, .height = KUI_GROW) {
                    kui_row(ui, KUI_KEY("pages"), .gap = 2, .pad = { .left = 6 }) {
                        kui_tab(ui, "notes.txt", KUI_KEY("page-0"), .variant = KUI_TAB_PAGE,
                                .checked = st->page == 0, .msg = SAMPLE_PAGE, .value = 0);
                        kui_tab(ui, "todo.txt", KUI_KEY("page-1"), .variant = KUI_TAB_PAGE,
                                .checked = st->page == 1, .msg = SAMPLE_PAGE, .value = 1);
                    }
                    kui_tab_page(ui, KUI_KEY("page"))
                        kui_text(ui, st->page == 0 ? "The notes page." : "The to-do page.");
                }
            }
        }
        kui_statusbar(ui, KUI_KEY("status")) {
            kui_text(ui, "Ready", .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
    }
    kui_id root = kui_child_id(0, kui_key("kui-root"));
    kui_id shell = kui_child_id(root, kui_key("shell"));
    if (st->menu == 1) {
        kui_menu(ui, KUI_KEY("file-menu"), .anchor = kui_child_id(kui_child_id(shell,
                 kui_key("menubar")), kui_key("file")), .msg = SAMPLE_MENU) {
            kui_menu_item(ui, "New", KUI_KEY("m-new"), .detail = "Ctrl+N",
                          .msg = SAMPLE_COMMAND, .value = 1);
            kui_menu_item(ui, "Open...", KUI_KEY("m-open"), .detail = "Ctrl+O",
                          .msg = SAMPLE_COMMAND, .value = 2);
            kui_menu_separator(ui);
            kui_menu_item(ui, "Show hidden files", KUI_KEY("m-hidden"), .checked = st->hidden,
                          .msg = SAMPLE_COMMAND, .value = 3);
            kui_menu_item(ui, "Recent", KUI_KEY("m-recent"), .variant = KUI_MENU_ITEM_SUBMENU,
                          .msg = SAMPLE_RECENT);
            kui_menu_item(ui, "Print", KUI_KEY("m-print"), .detail = "Ctrl+P",
                          .flags = KUI_DISABLED, .msg = SAMPLE_COMMAND, .value = 4);
        }
        if (st->recent) {
            kui_id menu = kui_child_id(root, kui_key("file-menu"));
            kui_menu(ui, KUI_KEY("recent-menu"), .placement = KUI_PLACE_RIGHT,
                     .anchor = kui_child_id(menu, kui_key("m-recent")), .msg = SAMPLE_RECENT) {
                kui_menu_item(ui, "notes.txt", KUI_KEY("r-1"), .msg = SAMPLE_COMMAND, .value = 10);
                kui_menu_item(ui, "todo.txt", KUI_KEY("r-2"), .msg = SAMPLE_COMMAND, .value = 11);
            }
        }
    }
    if (st->sizes) {
        kui_layer(ui, KUI_KEY("size-list"), .variant = KUI_LAYER_LIST,
                  .placement = KUI_PLACE_OVER, .msg = SAMPLE_SIZE, .min_width = 120,
                  .anchor = kui_child_id(kui_child_id(shell, kui_key("toolbar")),
                                         kui_key("size"))) {
            for (int i = 0; i < 3; i++)
                kui_menu_item(ui, sample_sizes[i], KUI_KEY_N("choice", (uint64_t)i),
                              .variant = KUI_MENU_ITEM_CHOICE, .checked = st->size == i,
                              .msg = SAMPLE_SIZE_PICK, .value = i);
        }
    }
    if (st->tooltip) {
        kui_layer(ui, KUI_KEY("tip"), .variant = KUI_LAYER_TOOLTIP,
                  .anchor = kui_child_id(kui_child_id(shell, kui_key("toolbar")),
                                         kui_key("t-open"))) {
            kui_text(ui, "Open a file", .font = KUI_FONT(KUI_F_STRONG));
            kui_text(ui, "Ctrl+O", .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
    }
    if (st->dialog) {
        kui_dialog_open(ui, KUI_P(KUI_KEY("save"), .width = KUI_FIXED(340),
                                  .msg = SAMPLE_CANCEL_DIALOG), "Save changes?");
        kui_text(ui, "notes.txt has changes that are not saved yet.", .width = KUI_GROW,
                 .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .gap = 8, .align_x = KUI_END) {
            kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = SAMPLE_CANCEL_DIALOG);
            kui_button(ui, "Don't save", KUI_KEY("discard"), .msg = SAMPLE_DISCARD);
            kui_button(ui, "Save", KUI_KEY("save-now"), .variant = KUI_BUTTON_PRIMARY,
                       .msg = SAMPLE_SAVE_NOW);
        }
        kui_close(ui);
    }
}

static const struct sample_shell sample_shell_start = {
    .menu = 1, .recent = true, .hidden = true, .size = 1, .nav = 0, .tab = 0, .page = 0,
    .tooltip = false,
};

struct sample_shell_golden {
    const char *name;
    bool        light;
    uint32_t    scale;
    int         state;                  /* 0 menus, 1 dialog, 2 drop-down and tooltip */
    uint64_t    hash;
};
static const struct sample_shell_golden sample_shell_goldens[] = {
    { "kui-shell-menu-dark-100",  false, 100, 0, 0xe89f4ca8312f43f8ULL },
    { "kui-shell-menu-light-100", true,  100, 0, 0xddbd6edd414fef14ULL },
    { "kui-shell-menu-dark-150",  false, 150, 0, 0x0dfe219f6285c3fdULL },
    { "kui-shell-dialog-dark-100", false, 100, 1, 0xe4ba8dc8056cbdf3ULL },
    { "kui-shell-dialog-light-100", true, 100, 1, 0x05bcb045f26689c5ULL },
    { "kui-shell-list-dark-100",  false, 100, 2, 0xe6893659b8c99935ULL },
};
#define SAMPLE_SHELL_GOLDENS (sizeof sample_shell_goldens / sizeof sample_shell_goldens[0])

static struct sample_shell sample_shell_state(int which)
{
    struct sample_shell st = sample_shell_start;
    if (which != 0) {
        st.menu = 0;
        st.recent = false;
    }
    st.dialog = which == 1;
    st.sizes = which == 2;
    st.tooltip = which == 2;
    return st;
}

/* The scene as its reference pictures show it (the first frame takes the
 * keyboard into the pop-up; the pointer is over an item of the menu). */
static int sample_shell_scene(kui_ui *ui, const struct kui_theme *theme, uint32_t scale,
                              int which, int32_t *w, int32_t *h)
{
    kui_set_theme(ui, theme);
    kui_set_scale(ui, scale);
    *w = 640 * (int32_t)scale / 100;
    *h = 400 * (int32_t)scale / 100;
    struct sample_shell st = sample_shell_state(which);
    kui_begin(ui, *w, *h);
    sample_shell_view(ui, &st);
    int e = kui_end(ui);
    if (e != 0)
        return e;
    if (which == 0) {
        kui_id menu = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("file-menu"));
        struct gfx_rect r;
        if (!kui_rect_of(ui, kui_child_id(menu, kui_key("m-open")), &r))
            return -ENOENT;
        struct kui_event move = { .size = sizeof move, .kind = KUI_EV_POINTER_MOVE,
                                  .x = r.x + 30, .y = r.y + 10 };
        kui_event(ui, &move);
    }
    return 0;
}

/* ------------------------------------ TK2f: layout and feedback -- */

enum { SAMPLE_SPLIT = 140, SAMPLE_CRUMB, SAMPLE_CRUMB_EDIT, SAMPLE_STORAGE, SAMPLE_NETWORK,
       SAMPLE_RANGE, SAMPLE_TOAST, SAMPLE_NIGHT };

struct sample_layout {
    int32_t pane;                       /* the left pane's width (points)     */
    bool    storage, network;           /* the expanders                      */
    int     range;                      /* 0 day, 1 week, 2 month             */
    bool    toast;
    bool    empty;                      /* the content: an empty page         */
};

static const struct sample_layout sample_layout_start = {
    .pane = 180, .storage = true, .network = false, .range = 0, .toast = true, .empty = false,
};

static const char *const sample_crumbs[] = { "Home", "Documents", "Reports" };

static void sample_layout_view(kui_ui *ui, const struct sample_layout *st,
                               const struct gfx_surface *picture)
{
    kui_row(ui, KUI_KEY("layout"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_column(ui, KUI_KEY("pane"), .width = KUI_FIXED(st->pane), .height = KUI_GROW,
                   .pad = KUI_EDGES(8), .gap = 4, .background = KUI_TOKEN(KUI_C_SIDEBAR)) {
            kui_expander(ui, "Storage", st->storage, KUI_KEY("storage"), .width = KUI_GROW,
                         .msg = SAMPLE_STORAGE) {
                kui_text(ui, "NVMe, 512 GB", .color = KUI_TOKEN(KUI_C_TEXT_2));
                kui_text(ui, "USB stick, 32 GB", .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
            kui_expander(ui, "Network", st->network, KUI_KEY("network"), .width = KUI_GROW,
                         .msg = SAMPLE_NETWORK) {
                kui_text(ui, "Wi-Fi", .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
        kui_splitter(ui, KUI_KEY("split"), .value = st->pane, .min = 120, .max = 300,
                     .msg = SAMPLE_SPLIT, .name = "Pane width");
        kui_column(ui, KUI_KEY("content"), .width = KUI_GROW, .height = KUI_GROW,
                   .pad = KUI_EDGES(12), .gap = 12) {
            kui_breadcrumb(ui, kui_key("path"), sample_crumbs, 3, SAMPLE_CRUMB, SAMPLE_CRUMB_EDIT);
            if (st->empty) {
                kui_empty(ui, "Nothing here matches \"tax\"",
                          "Esc in the search field shows everything again.", KUI_KEY("empty"),
                          .mark = KUI_MARK_SEARCH);
            } else {
                kui_row(ui, KUI_KEY("cards"), .width = KUI_GROW, .gap = 12) {
                    kui_card(ui, KUI_KEY("card"), .width = KUI_GROW, .gap = 6) {
                        kui_text(ui, "Backups", .font = KUI_FONT(KUI_F_STRONG));
                        kui_text(ui, "The last one ran at 14:00 and saved 2.1 GB.",
                                 .color = KUI_TOKEN(KUI_C_TEXT_2), .width = KUI_GROW,
                                 .flags = KUI_WRAP);
                    }
                    kui_group(ui, "Display", KUI_KEY("display"), .width = KUI_GROW, .gap = 8) {
                        kui_row(ui, KUI_KEY("night"), .width = KUI_GROW, .align_y = KUI_CENTER) {
                            kui_text(ui, "Night light", .width = KUI_GROW);
                            kui_switch(ui, "", KUI_KEY("night-switch"), .checked = true,
                                       .msg = SAMPLE_NIGHT, .name = "Night light");
                        }
                    }
                }
                kui_segmented(ui, KUI_KEY("range")) {
                    static const char *const ranges[] = { "Day", "Week", "Month" };
                    for (int r = 0; r < 3; r++)
                        kui_segment(ui, ranges[r], KUI_KEY_N("r", (uint64_t)r),
                                    .checked = st->range == r, .msg = SAMPLE_RANGE, .value = r);
                }
                kui_row(ui, KUI_KEY("pictures"), .gap = 12, .align_y = KUI_CENTER) {
                    kui_image(ui, KUI_KEY("rounded"), .image = picture, .width = KUI_FIXED(64),
                              .height = KUI_FIXED(64), .radius = 12, .name = "Rounded picture");
                    kui_image(ui, KUI_KEY("round"), .image = picture, .width = KUI_FIXED(48),
                              .height = KUI_FIXED(48), .radius = 24, .name = "Round picture");
                    kui_image(ui, KUI_KEY("square"), .image = picture, .width = KUI_FIXED(48),
                              .height = KUI_FIXED(48), .name = "Square picture");
                }
            }
        }
    }
    if (st->toast)
        kui_toast(ui, "Download finished", "report.pdf is in your Downloads folder.", "14:30",
                  KUI_KEY("toast"), .mark = KUI_MARK_CHECK, .msg = SAMPLE_TOAST);
}

struct sample_layout_golden {
    const char *name;
    bool        light;
    uint32_t    scale;
    int         state;                  /* 0 the layout, 1 an empty page      */
    uint64_t    hash;
};
static const struct sample_layout_golden sample_layout_goldens[] = {
    { "kui-layout-dark-100",  false, 100, 0, 0xe7db05eb7fea057bULL },
    { "kui-layout-light-100", true,  100, 0, 0x22bebd46f736a816ULL },
    { "kui-layout-dark-150",  false, 150, 0, 0xda40561df90df305ULL },
    { "kui-layout-empty-dark-100",  false, 100, 1, 0x9c2daae0f1857ee9ULL },
    { "kui-layout-empty-light-100", true,  100, 1, 0xd7107b15803e2e8fULL },
};
#define SAMPLE_LAYOUT_GOLDENS (sizeof sample_layout_goldens / sizeof sample_layout_goldens[0])

static struct sample_layout sample_layout_state(int which)
{
    struct sample_layout st = sample_layout_start;
    st.empty = which == 1;
    st.toast = which == 0;
    return st;
}

/* The scene as its reference pictures show it (the pointer over the
 * splitter, so its grip shows, in the layout). */
static int sample_layout_scene(kui_ui *ui, const struct kui_theme *theme, uint32_t scale,
                               int which, struct gfx_surface *picture, int32_t *w, int32_t *h)
{
    kui_set_theme(ui, theme);
    kui_set_scale(ui, scale);
    *w = 640 * (int32_t)scale / 100;
    *h = 400 * (int32_t)scale / 100;
    sample_picture(picture);
    struct sample_layout st = sample_layout_state(which);
    kui_begin(ui, *w, *h);
    sample_layout_view(ui, &st, picture);
    int e = kui_end(ui);
    if (e != 0)
        return e;
    if (which == 0) {
        struct gfx_rect r;
        kui_id split = kui_child_id(kui_child_id(kui_child_id(0, kui_key("kui-root")),
                                                 kui_key("layout")), kui_key("split"));
        if (!kui_rect_of(ui, split, &r))
            return -ENOENT;
        struct kui_event move = { .size = sizeof move, .kind = KUI_EV_POINTER_MOVE,
                                  .x = r.x + r.w / 2, .y = r.y + r.h / 2 };
        kui_event(ui, &move);
    }
    return 0;
}

/* ----------------------------------------- TK2g: choosing values -- */

enum { SAMPLE_DAY = 160, SAMPLE_MONTH, SAMPLE_DATE_TEXT, SAMPLE_DATE_OPEN, SAMPLE_DATE_CLOSE,
       SAMPLE_DATE_PICK, SAMPLE_TIME, SAMPLE_COLOUR, SAMPLE_MORE, SAMPLE_COLUMN, SAMPLE_COLUMN_SORT,
       SAMPLE_WORDS };

struct sample_choose {
    int32_t year, month, chosen, today;
    uint32_t marked;
    char    date[16];                   /* the date picker's text             */
    bool    picking;                    /* its calendar is open               */
    int32_t time;                       /* minutes after midnight             */
    int32_t colour;
    int32_t column;                     /* the Name column's width (points)   */
    char    words[64];                  /* a text box for word moves          */
};

static const uint32_t sample_colours[] = {
    0xFF2D7DD2u, 0xFF2EA043u, 0xFFE6A23Cu, 0xFFE5484Du, 0xFFA86BE0u, 0xFF14B8A6u,
    0xFF9A9A9Au, 0xFFFFFFFFu,
};

static const struct sample_choose sample_choose_start = {
    .year = 2026, .month = 12, .chosen = 20261218, .today = 20261216,
    .marked = 1u << 3 | 1u << 15 | 1u << 23, .date = "2026-12-18", .picking = false,
    .time = 14 * 60 + 30, .colour = 2, .column = 160, .words = "the quick brown fox",
};

static void sample_choose_view(kui_ui *ui, const struct sample_choose *st)
{
    struct kui_month month = { .size = sizeof month, .year = st->year, .month = st->month,
                               .chosen = st->chosen, .today = st->today, .marked = st->marked };
    kui_id picker = 0;
    kui_row(ui, KUI_KEY("choose"), .width = KUI_GROW, .height = KUI_GROW, .pad = KUI_EDGES(16),
            .gap = 24) {
        kui_calendar(ui, kui_key("calendar"), &month, SAMPLE_DAY, SAMPLE_MONTH);
        kui_column(ui, KUI_KEY("values"), .width = KUI_GROW, .gap = 14) {
            kui_row(ui, KUI_KEY("when"), .gap = 12, .align_y = KUI_CENTER) {
                picker = kui_date_picker(ui, st->date, SAMPLE_DATE_OPEN, KUI_KEY("date"),
                                         .msg = SAMPLE_DATE_TEXT, .checked = st->picking);
                kui_time_picker(ui, KUI_KEY("time"), .value = st->time, .step = 15,
                                .msg = SAMPLE_TIME, .name = "Time", .width = KUI_FIXED(90));
            }
            kui_colours(ui, kui_key("colours"), sample_colours, 6, st->colour, SAMPLE_COLOUR,
                        SAMPLE_MORE);
            kui_field(ui, st->words, KUI_KEY("words"), .msg = SAMPLE_WORDS, .name = "Words",
                      .width = KUI_GROW);
            kui_row(ui, KUI_KEY("table"), .width = KUI_GROW) {
                kui_header(ui, "Name", KUI_KEY("h-name"), .width = KUI_FIXED(st->column),
                           .checked = true, .msg = SAMPLE_COLUMN_SORT, .value = 0);
                kui_splitter(ui, KUI_KEY("h-split"), .value = st->column, .min = 60,
                             .max = 240, .msg = SAMPLE_COLUMN, .name = "Name column width");
                kui_header(ui, "Size", KUI_KEY("h-size"), .width = KUI_GROW,
                           .msg = SAMPLE_COLUMN_SORT, .value = 1);
            }
        }
    }
    if (st->picking) {
        kui_layer(ui, KUI_KEY("date-flyout"), .variant = KUI_LAYER_FLYOUT,
                  .placement = KUI_PLACE_ABOVE, .anchor = picker, .msg = SAMPLE_DATE_CLOSE) {
            kui_calendar(ui, kui_key("pick"), &month, SAMPLE_DATE_PICK, SAMPLE_MONTH);
        }
    }
}

struct sample_choose_golden {
    const char *name;
    bool        light;
    uint32_t    scale;
    int         state;                  /* 0 the values, 1 the date pop-up    */
    uint64_t    hash;
};
static const struct sample_choose_golden sample_choose_goldens[] = {
    { "kui-choose-dark-100",  false, 100, 0, 0x61fab3a74a422a4aULL },
    { "kui-choose-light-100", true,  100, 0, 0x6422aa13704c2b9aULL },
    { "kui-choose-dark-150",  false, 150, 0, 0xb377e3935ad0e100ULL },
    { "kui-choose-flyout-dark-100",  false, 100, 1, 0x870e748877bd3e73ULL },
    { "kui-choose-flyout-light-100", true,  100, 1, 0xf914c53931816270ULL },
};
#define SAMPLE_CHOOSE_GOLDENS (sizeof sample_choose_goldens / sizeof sample_choose_goldens[0])

static struct sample_choose sample_choose_state(int which)
{
    struct sample_choose st = sample_choose_start;
    st.picking = which == 1;
    return st;
}

/* The scene as its reference pictures show it: the calendar has the keys
 * (its chosen day ringed) and the pointer is over a swatch; with the
 * date's pop-up open, its calendar has them. */
static int sample_choose_scene(kui_ui *ui, const struct kui_theme *theme, uint32_t scale,
                               int which, int32_t *w, int32_t *h)
{
    kui_set_theme(ui, theme);
    kui_set_scale(ui, scale);
    *w = 640 * (int32_t)scale / 100;
    *h = 400 * (int32_t)scale / 100;
    struct sample_choose st = sample_choose_state(which);
    kui_begin(ui, *w, *h);
    sample_choose_view(ui, &st);
    int e = kui_end(ui);
    if (e != 0)
        return e;
    if (which == 0) {
        kui_id choose = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("choose"));
        kui_id days = kui_child_id(kui_child_id(choose, kui_key("calendar")), kui_key("kui-days"));
        e = kui_act(ui, days, KUI_ACT_FOCUS, KUI_SOURCE_PERSON, 0);
        if (e != 0)
            return e;
        struct gfx_rect r;
        kui_id swatch = kui_child_id(kui_child_id(kui_child_id(choose, kui_key("values")),
                                                  kui_key("colours")), kui_key_n("kui-swatch", 4));
        if (!kui_rect_of(ui, swatch, &r))
            return -ENOENT;
        struct kui_event move = { .size = sizeof move, .kind = KUI_EV_POINTER_MOVE,
                                  .x = r.x + r.w / 2, .y = r.y + r.h / 2 };
        kui_event(ui, &move);
    }
    return 0;
}

/* ---------------------------------------------- high contrast (TK9) -- */

/* The scenes above in "High contrast black" (kui_theme_builtin_high_contrast,
 * kui 1.5): forced colours, the always-shown focus ring, text that keeps
 * 7:1 on what it sits on, disabled controls drawn as disabled. The app's
 * own colours in the controls scene (a class and per-element colours)
 * give way; the swatch row and the picture keep theirs. */
enum { SAMPLE_SCENE_SAMPLE, SAMPLE_SCENE_CONTROLS, SAMPLE_SCENE_WIDGETS, SAMPLE_SCENE_TEXT,
       SAMPLE_SCENE_LISTS, SAMPLE_SCENE_SHELL, SAMPLE_SCENE_CHOOSE };
struct sample_contrast_golden {
    const char *name;
    int         scene;                  /* SAMPLE_SCENE_...                   */
    int         state;                  /* the scene's own (shell, choose)    */
    uint32_t    scale;
    uint64_t    hash;
};
static const struct sample_contrast_golden sample_contrast_goldens[] = {
    { "kui-sample-contrast-100",      SAMPLE_SCENE_SAMPLE,   0, 100, 0x4b789c3d4d71af3aULL },
    { "kui-sample-contrast-150",      SAMPLE_SCENE_SAMPLE,   0, 150, 0xf8b13602ffe7efb2ULL },
    { "kui-controls-contrast-100",    SAMPLE_SCENE_CONTROLS, 0, 100, 0xbe1026e2d79ea762ULL },
    { "kui-widgets-contrast-100",     SAMPLE_SCENE_WIDGETS,  0, 100, 0x75ee5cfe7971b421ULL },
    { "kui-text-contrast-100",        SAMPLE_SCENE_TEXT,     0, 100, 0xd9717c794efecb24ULL },
    { "kui-lists-contrast-100",       SAMPLE_SCENE_LISTS,    0, 100, 0x1ac68e6a3115504dULL },
    { "kui-shell-menu-contrast-100",  SAMPLE_SCENE_SHELL,    0, 100, 0xc312328818c3e670ULL },
    { "kui-shell-dialog-contrast-100", SAMPLE_SCENE_SHELL,   1, 100, 0xf049063802d14053ULL },
    { "kui-shell-drop-contrast-100",  SAMPLE_SCENE_SHELL,    2, 100, 0xe7c6c44255912481ULL },
    { "kui-choose-contrast-100",      SAMPLE_SCENE_CHOOSE,   0, 100, 0x34357dd280ed5420ULL },
    { "kui-choose-flyout-contrast-100", SAMPLE_SCENE_CHOOSE, 1, 100, 0x0f11b131fa0d6077ULL },
};
#define SAMPLE_CONTRAST_GOLDENS (sizeof sample_contrast_goldens / sizeof sample_contrast_goldens[0])

/* Describe high-contrast scene g; *w, *h its size. 0, or the scene's error. */
static int sample_contrast_scene(kui_ui *ui, struct sample *state,
                                 const struct sample_contrast_golden *g,
                                 const struct gfx_surface *picture, int32_t *w, int32_t *h)
{
    const struct kui_theme *t = kui_theme_builtin_high_contrast();
    switch (g->scene) {
    case SAMPLE_SCENE_SAMPLE:   return sample_golden_scene(ui, state, t, g->scale, w, h);
    case SAMPLE_SCENE_CONTROLS: return sample_controls_scene(ui, t, g->scale, w, h);
    case SAMPLE_SCENE_WIDGETS:  return sample_widgets_scene(ui, t, g->scale, picture, w, h);
    case SAMPLE_SCENE_TEXT:     return sample_text_scene(ui, t, g->scale, w, h);
    case SAMPLE_SCENE_LISTS:    return sample_lists_scene(ui, t, g->scale, picture, w, h);
    case SAMPLE_SCENE_SHELL:    return sample_shell_scene(ui, t, g->scale, g->state, w, h);
    case SAMPLE_SCENE_CHOOSE:   return sample_choose_scene(ui, t, g->scale, g->state, w, h);
    default:                    return -EINVAL;
    }
}

#endif
