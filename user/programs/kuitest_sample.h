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
    struct kui_painter canvas = { sample_canvas, s, (uint64_t)s->count };
    kui_column(ui, KUI_KEY("sample"), .width = KUI_GROW, .height = KUI_GROW) {
        /* the tool bar: a 48-point band, flat buttons, a line under it */
        kui_row(ui, KUI_KEY("toolbar"), .width = KUI_GROW, .height = KUI_FIXED(48),
                .pad = KUI_EDGES_XY(12, 9), .gap = 4, .align_y = KUI_CENTER,
                .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
            kui_text(ui, "Sample", .font = KUI_FONT(KUI_F_SUBTITLE), .width = KUI_GROW);
            kui_button(ui, "Add", KUI_KEY("add"), .style = KUI_BUTTON_FLAT, .msg = SAMPLE_ADD);
            kui_button(ui, "Reset", KUI_KEY("reset"), .style = KUI_BUTTON_FLAT,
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
                        kui_button(ui, "Save", KUI_KEY("save"), .style = KUI_BUTTON_PRIMARY,
                                   .msg = SAMPLE_SAVE);
                        kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = SAMPLE_RESET);
                        kui_button(ui, "Delete", KUI_KEY("delete"), .style = KUI_BUTTON_DANGER,
                                   .msg = SAMPLE_DELETE);
                        kui_button(ui, "Off", KUI_KEY("off"), .style = KUI_BUTTON_PRIMARY,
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
    { "kui-sample-dark-150",  false, 150, 0xb95037234fb98465ull },
    { "kui-sample-light-150", true,  150, 0xfa5f017bbf98990eull },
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

#endif
