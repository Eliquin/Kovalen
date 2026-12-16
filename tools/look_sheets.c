/*
 * look_sheets.c - pictures of the default controls in their candidate
 * looks, for the owner to choose from (docs/TOOLKIT.md section 6a; the
 * default template, docs/DEFAULT_LOOK.md once decided).
 *
 * A host program: it draws with Kovalen's own gfx and look code (the same
 * files the system builds) into surfaces, one sheet per control, and
 * writes each as a BMP that tools/golden_png.py turns into a PNG. Every
 * sheet has one row per option and look, and one column per state
 * (normal, hover, pressed, focused, disabled...), so the options can be
 * compared side by side.
 *
 *   Option A  today's Kovalen look: user/look (look.h), and where look
 *             has no control yet, what today's apps draw (Task Manager's
 *             check box and radio button, taskmgr/settings_page.c).
 *   Option B  the Argus look (Windows 11 "Fluent" dark), remade here in
 *             our own drawing code from its published design values: no
 *             code, icon or picture of Argus is used (it is AGPL-3.0;
 *             TOOLKIT.md section 12 point 7).
 *
 *   build/host/look_sheets FONTS.kfp OUT_FOLDER BATCH
 *
 * Not part of Kovalen: nothing here ships or is tested; the decided look
 * goes into the toolkit's theme and templates.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/fontpack.h"
#include "gfx/bmp.h"
#include "look/look.h"

/* ------------------------------------------- fonts, without the system -- */

static struct gfx_font_pack_font pack[GFX_FONT_PACK_MAX];
static size_t pack_count;

/* The font of that style nearest in size (fonts.c's rule, from the file). */
const struct gfx_font *gfx_font_get(enum gfx_font_style style, int32_t size)
{
    const struct gfx_font *best = NULL;
    int32_t best_gap = 1 << 30;
    for (size_t i = 0; i < pack_count; i++) {
        if (pack[i].style != style)
            continue;
        int32_t gap = abs(pack[i].font.size - size);
        if (gap < best_gap) {
            best_gap = gap;
            best = &pack[i].font;
        }
    }
    if (best == NULL) {
        fprintf(stderr, "look_sheets: no font of style %d\n", (int)style);
        exit(1);
    }
    return best;
}

const struct gfx_font *gfx_font_exact(enum gfx_font_style style, int32_t size)
{
    return gfx_font_get(style, size);
}

static void load_fonts(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        perror(path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *data = malloc((size_t)size);
    if (data == NULL || fread(data, 1, (size_t)size, f) != (size_t)size) {
        fprintf(stderr, "look_sheets: can't read %s\n", path);
        exit(1);
    }
    fclose(f);
    struct gfx_font_pack_problem p = { 0 };
    if (!gfx_font_pack_parse(data, (size_t)size, pack, GFX_FONT_PACK_MAX, &pack_count, &p)) {
        fprintf(stderr, "look_sheets: %s refused: %s\n", path, p.what);
        exit(1);
    }
}

/* ------------------------------------------------------------- sheets -- */

#define COL_W     150
#define ROW_H     64
#define LABEL_W   190
#define HEAD_H    70

static const struct gfx_font *f13, *f13b, *f11, *f16b;

struct sheet {
    struct gfx_surface s;
    const char *name;
    int rows, cols;
};

static void sheet_begin(struct sheet *sh, const char *name, const char *title,
                        const char *const *states, int cols, int rows)
{
    int32_t w = LABEL_W + cols * COL_W + 20, h = HEAD_H + rows * ROW_H + 20;
    uint32_t *pixels = calloc((size_t)w * (size_t)h, 4);
    if (pixels == NULL || !gfx_surface_init(&sh->s, pixels, w, h, w)) {
        fprintf(stderr, "look_sheets: no memory\n");
        exit(1);
    }
    sh->name = name;
    sh->rows = rows;
    sh->cols = cols;
    gfx_clear(&sh->s, gfx_rgb(0x18, 0x18, 0x18));
    gfx_draw_text(&sh->s, f16b, 16, 14, title, gfx_rgb(0xFF, 0xFF, 0xFF));
    for (int c = 0; c < cols; c++)
        gfx_draw_text_in(&sh->s, f11, gfx_rect_make(LABEL_W + c * COL_W, 44, COL_W, 20),
                         states[c], GFX_ALIGN_CENTER, gfx_rgb(0xA0, 0xA0, 0xA0));
}

/* A row's band in its option's own window colour, with its name. */
static struct gfx_rect row_band(struct sheet *sh, int row, const char *label, uint32_t window)
{
    struct gfx_rect band = gfx_rect_make(8, HEAD_H + row * ROW_H, LABEL_W + sh->cols * COL_W,
                                         ROW_H - 4);
    gfx_fill_rect(&sh->s, band, window);
    gfx_draw_text_in(&sh->s, f13b, gfx_rect_make(18, band.y, LABEL_W - 18, band.h), label,
                     GFX_ALIGN_LEFT, gfx_rgb(0xFF, 0xFF, 0xFF));
    return band;
}

/* The cell of column c in a row band. */
static struct gfx_rect cell(struct gfx_rect band, int c)
{
    return gfx_rect_make(LABEL_W + c * COL_W, band.y, COL_W, band.h);
}

static void sheet_end(struct sheet *sh, const char *folder)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s.bmp", folder, sh->name);
    size_t size = gfx_bmp_encoded_size(sh->s.width, sh->s.height, false);
    void *out = malloc(size);
    int64_t n = out ? gfx_bmp_encode(&sh->s, gfx_surface_rect(&sh->s), false, out, size) : -1;
    FILE *f = n > 0 ? fopen(path, "wb") : NULL;
    if (f == NULL || fwrite(out, 1, (size_t)n, f) != (size_t)n || fclose(f) != 0) {
        fprintf(stderr, "look_sheets: can't write %s\n", path);
        exit(1);
    }
    free(out);
    free(sh->s.pixels);
    printf("look_sheets: %s\n", path);
}

/* --------------------------------------------- option B: Argus/Fluent -- */

/* Argus's dark design values (its resources/theme.json and widgets.rs,
 * read for their numbers only): window #202020; control faces white at
 * 6 %, 8.5 % hovered, 3 % pressed; edges white 7 %, 12 % strong; accent
 * #4CC2FF with near-black text on it; 4 px corners; 32 px tall. */
#define B_WINDOW        gfx_rgb(0x20, 0x20, 0x20)
#define B_FACE          gfx_rgba(0xFF, 0xFF, 0xFF, 0x0F)
#define B_FACE_HOVER    gfx_rgba(0xFF, 0xFF, 0xFF, 0x16)
#define B_FACE_PRESS    gfx_rgba(0xFF, 0xFF, 0xFF, 0x08)
#define B_CHECKED       gfx_rgba(0xFF, 0xFF, 0xFF, 0x1F)
#define B_EDGE          gfx_rgba(0xFF, 0xFF, 0xFF, 0x12)
#define B_EDGE_STRONG   gfx_rgba(0xFF, 0xFF, 0xFF, 0x1F)
#define B_EDGE_BOTTOM   gfx_rgba(0xFF, 0xFF, 0xFF, 0x2A)
#define B_TEXT          gfx_rgb(0xFF, 0xFF, 0xFF)
#define B_TEXT_2        gfx_rgb(0xC8, 0xC8, 0xC8)
#define B_TEXT_OFF      gfx_rgba(0xFF, 0xFF, 0xFF, 0x5C)
#define B_ACCENT        gfx_rgb(0x4C, 0xC2, 0xFF)
#define B_ACCENT_HOVER  gfx_rgb(0x47, 0xB1, 0xE8)
#define B_ACCENT_PRESS  gfx_rgb(0x42, 0xA1, 0xD2)
#define B_ON_ACCENT     gfx_rgb(0x00, 0x00, 0x00)
#define B_DANGER        gfx_rgb(0xC4, 0x2B, 0x1C)
#define B_DANGER_HOVER  gfx_rgb(0xD0, 0x3A, 0x2B)
#define B_OFF_FACE      gfx_rgba(0xFF, 0xFF, 0xFF, 0x0A)
#define B_FIELD_FOCUS   gfx_rgb(0x1C, 0x1C, 0x1C)
#define B_RADIUS        4

enum state { NORMAL, HOVER, PRESSED, FOCUSED, DISABLED, STATES };

/* Fluent's focus ring: 2 px, outside the control, a gap of 1 px. */
static void b_focus_ring(struct gfx_surface *s, struct gfx_rect r, int32_t radius)
{
    struct gfx_rect o = gfx_rect_make(r.x - 3, r.y - 3, r.w + 6, r.h + 6);
    gfx_draw_round_rect(s, o, radius + 3, 2, B_TEXT);
}

enum b_tone { B_PLAIN, B_ACCENTED, B_DANGEROUS };

static void b_button(struct gfx_surface *s, struct gfx_rect r, const char *label,
                     enum b_tone tone, enum state st)
{
    uint32_t face, text = B_TEXT;
    if (tone == B_ACCENTED) {
        face = st == HOVER ? B_ACCENT_HOVER : st == PRESSED ? B_ACCENT_PRESS : B_ACCENT;
        text = B_ON_ACCENT;
    } else if (tone == B_DANGEROUS) {
        face = st == HOVER ? B_DANGER_HOVER : B_DANGER;
    } else {
        face = st == HOVER ? B_FACE_HOVER : st == PRESSED ? B_FACE_PRESS : B_FACE;
    }
    if (st == DISABLED) {
        face = tone == B_PLAIN ? B_OFF_FACE : gfx_rgba(0xFF, 0xFF, 0xFF, 0x28);
        text = B_TEXT_OFF;
    }
    gfx_fill_round_rect(s, r, B_RADIUS, face);
    if (tone == B_PLAIN) {
        gfx_draw_round_rect(s, r, B_RADIUS, 1, B_EDGE);
        if (st != PRESSED && st != DISABLED)        /* Fluent's slightly lighter bottom edge */
            gfx_draw_hline(s, r.x + 3, r.y + r.h - 1, r.w - 6, B_EDGE_BOTTOM);
    }
    if (st == PRESSED && tone == B_PLAIN)
        text = B_TEXT_2;
    gfx_draw_text_in(s, f13, r, label, GFX_ALIGN_CENTER, text);
    if (st == FOCUSED)
        b_focus_ring(s, r, B_RADIUS);
}

static void b_field(struct gfx_surface *s, struct gfx_rect r, const char *text,
                    const char *placeholder, enum state st)
{
    uint32_t face = st == FOCUSED ? B_FIELD_FOCUS : st == HOVER ? B_FACE_HOVER : B_FACE;
    if (st == DISABLED)
        face = B_OFF_FACE;
    gfx_fill_round_rect(s, r, B_RADIUS, face);
    gfx_draw_round_rect(s, r, B_RADIUS, 1, B_EDGE);
    struct gfx_rect t = gfx_rect_make(r.x + 11, r.y, r.w - 22, r.h);
    const char *shown = text && text[0] ? text : placeholder;
    uint32_t color = text && text[0] ? (st == DISABLED ? B_TEXT_OFF : B_TEXT) : B_TEXT_OFF;
    gfx_draw_text_in(s, f13, t, shown, GFX_ALIGN_LEFT, color);
    if (st == FOCUSED) {                            /* the accent bottom, 2 px */
        gfx_fill_rect(s, gfx_rect_make(r.x + 1, r.y + r.h - 2, r.w - 2, 2), B_ACCENT);
        int32_t cx = t.x + (text && text[0] ? gfx_text_width(f13, text) : 0) + 1;
        gfx_draw_vline(s, cx, r.y + 8, r.h - 16, B_TEXT);
    } else if (st != DISABLED) {                    /* a stronger bottom hairline */
        gfx_draw_hline(s, r.x + 2, r.y + r.h - 1, r.w - 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
    }
}

/* Fluent's check box: 20 px, 4 px corners; checked: accent with a dark mark. */
static void b_check(struct gfx_surface *s, int32_t x, int32_t cy, bool on, enum state st)
{
    struct gfx_rect box = gfx_rect_make(x, cy - 10, 20, 20);
    if (on) {
        uint32_t face = st == HOVER ? B_ACCENT_HOVER : st == PRESSED ? B_ACCENT_PRESS : B_ACCENT;
        if (st == DISABLED)
            face = gfx_rgba(0xFF, 0xFF, 0xFF, 0x28);
        gfx_fill_round_rect(s, box, B_RADIUS, face);
        look_check(s, (float)x + 10.0f, (float)cy, st == DISABLED ? B_TEXT_OFF : B_ON_ACCENT);
    } else {
        gfx_fill_round_rect(s, box, B_RADIUS, st == HOVER ? B_FACE_HOVER : B_OFF_FACE);
        gfx_draw_round_rect(s, box, B_RADIUS, 1,
                            st == DISABLED ? B_EDGE : gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
    }
    if (st == FOCUSED)
        b_focus_ring(s, box, B_RADIUS);
}

/* Fluent's radio: 20 px; chosen: an accent ring round a dark dot. */
static void b_radio(struct gfx_surface *s, int32_t x, int32_t cy, bool on, enum state st)
{
    float cx = (float)x + 10.0f, fy = (float)cy;
    if (on) {
        uint32_t ring = st == DISABLED ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x28) :
                        st == HOVER ? B_ACCENT_HOVER : st == PRESSED ? B_ACCENT_PRESS : B_ACCENT;
        gfx_fill_circle(s, cx, fy, 10.0f, ring);
        float dot = st == HOVER ? 5.0f : st == PRESSED ? 3.5f : 4.0f;
        gfx_fill_circle(s, cx, fy, dot, st == DISABLED ? B_TEXT_OFF : B_ON_ACCENT);
    } else {
        gfx_fill_circle(s, cx, fy, 10.0f, st == HOVER ? B_FACE_HOVER : B_OFF_FACE);
        gfx_draw_circle(s, cx, fy, 9.5f, 1.0f,
                        st == DISABLED ? B_EDGE : gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
    }
    if (st == FOCUSED)
        gfx_draw_circle(s, cx, fy, 13.0f, 2.0f, B_TEXT);
}

/* Fluent's toggle switch: 40 x 20 pill; off: an outline and a grey knob;
 * on: accent with a dark knob; the knob grows when hovered. */
static void b_switch(struct gfx_surface *s, int32_t x, int32_t cy, bool on, enum state st)
{
    struct gfx_rect r = gfx_rect_make(x, cy - 10, 40, 20);
    float knob = st == HOVER ? 7.0f : st == PRESSED ? 7.0f : 6.0f;
    if (on) {
        uint32_t face = st == DISABLED ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x28) :
                        st == HOVER ? B_ACCENT_HOVER : st == PRESSED ? B_ACCENT_PRESS : B_ACCENT;
        gfx_fill_round_rect(s, r, 10, face);
        gfx_fill_circle(s, (float)x + 30.0f, (float)cy, knob,
                        st == DISABLED ? B_TEXT_OFF : B_ON_ACCENT);
    } else {
        gfx_fill_round_rect(s, r, 10, st == HOVER ? B_FACE_HOVER : B_OFF_FACE);
        gfx_draw_round_rect(s, r, 10, 1, st == DISABLED ? B_EDGE : gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
        gfx_fill_circle(s, (float)x + 10.0f, (float)cy, knob,
                        st == DISABLED ? B_TEXT_OFF : gfx_rgba(0xFF, 0xFF, 0xFF, 0xC8));
    }
    if (st == FOCUSED)
        b_focus_ring(s, r, 10);
}

/* --------------------------------------------- option A: today's look -- */

static unsigned a_flags(enum state st)
{
    return st == HOVER ? LOOK_HOT : st == PRESSED ? (LOOK_HOT | LOOK_DOWN) :
           st == FOCUSED ? LOOK_FOCUS : st == DISABLED ? LOOK_OFF : 0;
}

/* Task Manager's check box (taskmgr/settings_page.c), the only one today;
 * hover and focus as look does them for other controls. */
static void a_check(struct gfx_surface *s, int32_t x, int32_t cy, bool on, enum state st)
{
    struct gfx_rect box = gfx_rect_make(x, cy - 9, 18, 18);
    if (on) {
        gfx_fill_round_rect(s, box, 4, st == DISABLED ? LOOK_DISABLED :
                            st == HOVER ? LOOK_ACCENT_HOVER :
                            st == PRESSED ? LOOK_ACCENT_PRESSED : LOOK_ACCENT);
        look_check(s, (float)x + 9.0f, (float)cy, gfx_rgb(0xFF, 0xFF, 0xFF));
    } else {
        if (st == HOVER || st == PRESSED)
            gfx_fill_round_rect(s, box, 4, st == HOVER ? LOOK_HOVER : LOOK_PRESSED);
        gfx_draw_round_rect(s, box, 4, 1, st == DISABLED ? LOOK_SEPARATOR : LOOK_FIELD_BORDER);
    }
    if (st == FOCUSED)
        look_focus_ring(s, box, 4);
}

/* Task Manager's radio button (taskmgr/settings_page.c). */
static void a_radio(struct gfx_surface *s, int32_t x, int32_t cy, bool on, enum state st)
{
    float cx = (float)x + 9.0f, fy = (float)cy;
    uint32_t accent = st == DISABLED ? LOOK_DISABLED : st == HOVER ? LOOK_ACCENT_HOVER :
                      st == PRESSED ? LOOK_ACCENT_PRESSED : LOOK_ACCENT;
    gfx_fill_circle(s, cx, fy, 9.0f, on ? accent : LOOK_FIELD_BORDER);
    gfx_fill_circle(s, cx, fy, on ? 7.5f : 8.0f,
                    on ? accent : (st == HOVER ? gfx_rgb(0x3A, 0x3A, 0x3A) : LOOK_WINDOW));
    if (on)
        gfx_fill_circle(s, cx, fy, 3.5f, gfx_rgb(0xFF, 0xFF, 0xFF));
    if (st == FOCUSED)
        look_focus_ring(s, gfx_rect_make(x, cy - 9, 18, 18), 9);
}

/* ------------------------------------------------------------ batch 1 -- */

static const char *const button_states[] = { "Normal", "Hover", "Pressed", "Focused (keyboard)",
                                             "Disabled" };

static void sheet_buttons(const char *out)
{
    struct sheet sh;
    sheet_begin(&sh, "1-buttons", "Buttons - normal, primary (the default), danger",
                button_states, 5, 6);
    static const char *const labels[] = { "Cancel", "Save", "Delete" };
    static const char *const rows[] = { "A  normal", "A  primary", "A  danger",
                                         "B  normal", "B  primary", "B  danger" };
    for (int row = 0; row < 6; row++) {
        bool b = row >= 3;
        struct gfx_rect band = row_band(&sh, row, rows[row], b ? B_WINDOW : LOOK_WINDOW);
        for (int c = 0; c < STATES; c++) {
            struct gfx_rect place = cell(band, c);
            int32_t w = b ? 96 : look_button_width(labels[row % 3]);
            if (w < 88)
                w = 88;
            int32_t h = b ? 32 : LOOK_BUTTON_H;
            struct gfx_rect r = gfx_rect_make(place.x + (place.w - w) / 2,
                                              place.y + (place.h - h) / 2, w, h);
            if (b)
                b_button(&sh.s, r, labels[row % 3], (enum b_tone)(row % 3), (enum state)c);
            else
                look_button(&sh.s, r, labels[row % 3], (enum look_button_style)(row % 3),
                            a_flags((enum state)c));
        }
    }
    sheet_end(&sh, out);
}

static void sheet_fields(const char *out)
{
    static const char *const states[] = { "Empty (hint)", "With text", "Hover", "Focused (typing)",
                                          "Disabled" };
    struct sheet sh;
    sheet_begin(&sh, "1-textbox", "Text box - one line", states, 5, 2);
    for (int row = 0; row < 2; row++) {
        bool b = row == 1;
        struct gfx_rect band = row_band(&sh, row, b ? "B  Argus" : "A  today", b ? B_WINDOW
                                                                                  : LOOK_WINDOW);
        for (int c = 0; c < 5; c++) {
            struct gfx_rect place = cell(band, c);
            int32_t h = b ? 32 : LOOK_FIELD_H;
            struct gfx_rect r = gfx_rect_make(place.x + 8, place.y + (place.h - h) / 2,
                                              place.w - 16, h);
            const char *text = c == 0 ? "" : "Notes";
            enum state st = c == 2 ? HOVER : c == 3 ? FOCUSED : c == 4 ? DISABLED : NORMAL;
            if (b)
                b_field(&sh.s, r, text, "Search", st);
            else
                look_field(&sh.s, r, text, strlen(text), strlen(text), strlen(text), "Search",
                           a_flags(st));
        }
    }
    sheet_end(&sh, out);
}

typedef void (*small_control)(struct gfx_surface *, int32_t, int32_t, bool, enum state);

static void small_sheet(const char *out, const char *name, const char *title, small_control a,
                        small_control b, const char *label_off, const char *label_on)
{
    static const char *const states[] = { "Off", "Off, hover", "On", "On, hover", "Focused",
                                          "Disabled off", "Disabled on" };
    struct sheet sh;
    sheet_begin(&sh, name, title, states, 7, 2);
    for (int row = 0; row < 2; row++) {
        bool is_b = row == 1;
        struct gfx_rect band = row_band(&sh, row, is_b ? "B  Argus" : "A  today",
                                        is_b ? B_WINDOW : LOOK_WINDOW);
        for (int c = 0; c < 7; c++) {
            static const bool on[] = { false, false, true, true, true, false, true };
            static const enum state st[] = { NORMAL, HOVER, NORMAL, HOVER, FOCUSED, DISABLED,
                                             DISABLED };
            struct gfx_rect place = cell(band, c);
            int32_t x = place.x + 22, cy = place.y + place.h / 2;
            (is_b ? b : a)(&sh.s, x, cy, on[c], st[c]);
            int32_t text_x = x + (strcmp(name, "1-switch") == 0 ? 50 : 30);
            gfx_draw_text_in(&sh.s, f13, gfx_rect_make(text_x, place.y, place.x + place.w - text_x,
                                                       place.h),
                             on[c] ? label_on : label_off, GFX_ALIGN_LEFT,
                             st[c] == DISABLED ? (is_b ? B_TEXT_OFF : LOOK_DISABLED)
                                               : (is_b ? B_TEXT : LOOK_TEXT));
        }
    }
    sheet_end(&sh, out);
}

/* Today's switch is look_switch (right edge, centre): wrap it. */
static void a_switch(struct gfx_surface *s, int32_t x, int32_t cy, bool on, enum state st)
{
    look_switch(s, x + 40, cy, on, a_flags(st));
}


/* ----------------------------- batch 1 decided: B shapes, Kovalen colours -- */

/* The owner's choice (16 December 2026): buttons A, text box B, check box
 * B, radio A, switch A. One window has one accent and one focus ring, so
 * the B text box and check box are drawn again in A's: the accent
 * LOOK_ACCENT (white marks on it) and look's focus ring. */
static bool m_field_no_caret;          /* the caller draws the caret itself */

static void m_field(struct gfx_surface *s, struct gfx_rect r, const char *text,
                    const char *placeholder, enum state st)
{
    uint32_t face = st == FOCUSED ? gfx_rgb(0x22, 0x22, 0x22) :
                    st == HOVER ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x16) : gfx_rgba(0xFF, 0xFF, 0xFF, 0x0F);
    if (st == DISABLED)
        face = gfx_rgba(0xFF, 0xFF, 0xFF, 0x0A);
    gfx_fill_round_rect(s, r, B_RADIUS, face);
    gfx_draw_round_rect(s, r, B_RADIUS, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
    struct gfx_rect t = gfx_rect_make(r.x + 11, r.y, r.w - 22, r.h);
    const char *shown = text && text[0] ? text : placeholder;
    uint32_t color = text && text[0] ? (st == DISABLED ? LOOK_DISABLED : LOOK_TEXT) : LOOK_TEXT_3;
    gfx_draw_text_in(s, f13, t, shown, GFX_ALIGN_LEFT, color);
    if (st == FOCUSED) {
        gfx_fill_rect(s, gfx_rect_make(r.x + 1, r.y + r.h - 2, r.w - 2, 2), LOOK_ACCENT);
        int32_t cx = t.x + (text && text[0] ? gfx_text_width(f13, text) : 0) + 1;
        if (!m_field_no_caret)
            gfx_draw_vline(s, cx, r.y + 8, r.h - 16, LOOK_TEXT);
    } else if (st != DISABLED) {
        gfx_draw_hline(s, r.x + 2, r.y + r.h - 1, r.w - 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
    }
}

static void m_check(struct gfx_surface *s, int32_t x, int32_t cy, bool on, enum state st)
{
    struct gfx_rect box = gfx_rect_make(x, cy - 10, 20, 20);
    if (on) {
        uint32_t face = st == DISABLED ? LOOK_DISABLED : st == HOVER ? LOOK_ACCENT_HOVER :
                        st == PRESSED ? LOOK_ACCENT_PRESSED : LOOK_ACCENT;
        gfx_fill_round_rect(s, box, B_RADIUS, face);
        look_check(s, (float)x + 10.0f, (float)cy, gfx_rgb(0xFF, 0xFF, 0xFF));
    } else {
        gfx_fill_round_rect(s, box, B_RADIUS, st == HOVER ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x16)
                                                          : gfx_rgba(0xFF, 0xFF, 0xFF, 0x0A));
        gfx_draw_round_rect(s, box, B_RADIUS, 1,
                            st == DISABLED ? LOOK_SEPARATOR : gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
    }
    if (st == FOCUSED)
        look_focus_ring(s, box, B_RADIUS);
}

static void sheet_decided(const char *out)
{
    static const char *const states[] = { "Normal", "Hover", "On / focused", "Disabled", "" };
    struct sheet sh;
    sheet_begin(&sh, "1-decided", "Your batch 1 together: B text box and check box in Kovalen's "
                "accent (bottom row) vs as Argus drew them (top row)", states, 5, 4);
    for (int row = 0; row < 4; row++) {
        bool argus = row < 2;
        static const char *const names[] = { "Argus colours", "Argus colours",
                                             "Kovalen colours", "Kovalen colours" };
        struct gfx_rect band = row_band(&sh, row, names[row], LOOK_WINDOW);
        for (int c = 0; c < 4; c++) {
            struct gfx_rect place = cell(band, c);
            enum state st = c == 1 ? HOVER : c == 2 ? FOCUSED : c == 3 ? DISABLED : NORMAL;
            if (row % 2 == 0) {
                struct gfx_rect r = gfx_rect_make(place.x + 8, place.y + 14, place.w - 16, 32);
                (argus ? b_field : m_field)(&sh.s, r, c == 0 ? "" : "Notes", "Search", st);
            } else {
                int32_t x = place.x + 22, cy = place.y + place.h / 2;
                (argus ? b_check : m_check)(&sh.s, x, cy, c >= 2, st);
                gfx_draw_text_in(&sh.s, f13, gfx_rect_make(x + 30, place.y, 90, place.h),
                                 "Wrap lines", GFX_ALIGN_LEFT,
                                 st == DISABLED ? LOOK_DISABLED : LOOK_TEXT);
            }
        }
        /* Your A choices beside them, for the whole picture. */
        struct gfx_rect last = cell(band, 4);
        if (row % 2 == 0)
            look_button(&sh.s, gfx_rect_make(last.x + 30, last.y + 15, 90, LOOK_BUTTON_H),
                        "Save", LOOK_BUTTON_PRIMARY, 0);
        else {
            a_radio(&sh.s, last.x + 14, last.y + last.h / 2, true, NORMAL);
            look_switch(&sh.s, last.x + 110, last.y + last.h / 2, true, 0);
        }
    }
    sheet_end(&sh, out);
}

/* ------------------------------------------------------------ batch 2 -- */

/* Batch 2 is drawn in the decided colours (Kovalen's accent, look's focus
 * ring); A rows are today's most common look (the theme survey of TK1),
 * B rows Fluent/Argus shapes. */
#define F_HOVER    gfx_rgba(0xFF, 0xFF, 0xFF, 0x0F)
#define F_SELECT   gfx_rgba(0xFF, 0xFF, 0xFF, 0x18)
#define F_PRESS    gfx_rgba(0xFF, 0xFF, 0xFF, 0x0A)

enum row_state { R_NORMAL, R_HOVER, R_SELECTED, R_SELECTED_AWAY, R_CURSOR, ROW_STATES };

static const char *const row_states[] = { "Normal", "Hover", "Selected", "Selected, window "
                                          "not focused", "Keyboard cursor" };

/* One list row: a name and a size, in r. */
static void row_text(struct gfx_surface *s, struct gfx_rect r, bool on_accent)
{
    gfx_draw_text_in(s, f13, gfx_rect_make(r.x + 12, r.y, r.w - 60, r.h), "notes.txt",
                     GFX_ALIGN_LEFT, LOOK_TEXT);
    gfx_draw_text_in(s, f13, gfx_rect_make(r.x, r.y, r.w - 10, r.h), "4 KB", GFX_ALIGN_RIGHT,
                     on_accent ? LOOK_TEXT : LOOK_TEXT_2);
}

/* A1: Task Manager, System Monitor, Disks - accent at 70/255, radius 5. */
static void list_a1(struct gfx_surface *s, struct gfx_rect r, enum row_state st)
{
    if (st == R_HOVER)
        look_hover(s, r, 5, LOOK_HOT);
    if (st == R_SELECTED)
        gfx_fill_round_rect(s, r, 5, gfx_rgba(0x2D, 0x7D, 0xD2, 0x70));
    if (st == R_SELECTED_AWAY)
        gfx_fill_round_rect(s, r, 5, gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
    if (st == R_CURSOR)
        look_focus_ring(s, r, 5);
    row_text(s, r, st == R_SELECTED);
}

/* A2: Search - the solid accent, square. */
static void list_a2(struct gfx_surface *s, struct gfx_rect r, enum row_state st)
{
    if (st == R_HOVER)
        gfx_fill_rect(s, r, gfx_rgba(0xFF, 0xFF, 0xFF, 0x14));
    if (st == R_SELECTED || st == R_SELECTED_AWAY)
        gfx_fill_rect(s, r, st == R_SELECTED ? LOOK_ACCENT : gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
    if (st == R_CURSOR)
        gfx_draw_rect(s, r, 1, LOOK_ACCENT);
    row_text(s, r, st == R_SELECTED);
}

/* B: Fluent - a quiet face and a short accent bar at the left. */
static void list_b(struct gfx_surface *s, struct gfx_rect r, enum row_state st)
{
    if (st == R_HOVER)
        gfx_fill_round_rect(s, r, 4, F_HOVER);
    if (st == R_SELECTED || st == R_SELECTED_AWAY) {
        gfx_fill_round_rect(s, r, 4, F_SELECT);
        if (st == R_SELECTED)
            gfx_fill_round_rect(s, gfx_rect_make(r.x + 1, r.y + r.h / 2 - 8, 3, 16), 1,
                                LOOK_ACCENT);
    }
    if (st == R_CURSOR)
        look_focus_ring(s, r, 4);
    row_text(s, r, false);
}

typedef void (*row_painter)(struct gfx_surface *, struct gfx_rect, enum row_state);

static void sheet_list(const char *out)
{
    struct sheet sh;
    sheet_begin(&sh, "2-list", "List and table rows - the selected row (today's apps use 6 "
                "different looks)", row_states, 5, 3);
    static const char *const names[] = { "A1  today (most apps)", "A2  Search",
                                         "B  Argus / Fluent" };
    static const row_painter paint[] = { list_a1, list_a2, list_b };
    static const int32_t heights[] = { 30, 30, 32 };
    for (int row = 0; row < 3; row++) {
        struct gfx_rect band = row_band(&sh, row, names[row], LOOK_WINDOW);
        for (int c = 0; c < ROW_STATES; c++) {
            struct gfx_rect place = cell(band, c);
            struct gfx_rect r = gfx_rect_make(place.x + 6, place.y + (place.h - heights[row]) / 2,
                                              place.w - 12, heights[row]);
            paint[row](&sh.s, r, (enum row_state)c);
        }
    }
    sheet_end(&sh, out);
}

/* Column headers. */
enum head_state { H_NORMAL, H_HOVER, H_SORTED, H_PRESSED, HEAD_STATES };

static void head_a_label(struct gfx_surface *s, struct gfx_rect r, enum head_state st,
                         const char *label);

static void head_a(struct gfx_surface *s, struct gfx_rect r, enum head_state st)
{
    head_a_label(s, r, st, "Size");
}

static void head_a_label(struct gfx_surface *s, struct gfx_rect r, enum head_state st,
                         const char *label)
{
    if (st == H_HOVER || st == H_PRESSED)
        look_hover(s, r, 5, st == H_PRESSED ? (LOOK_HOT | LOOK_DOWN) : LOOK_HOT);
    gfx_draw_text_in(s, f11, gfx_rect_make(r.x + 10, r.y, r.w - 30, r.h), label, GFX_ALIGN_LEFT,
                     st == H_SORTED ? LOOK_TEXT : LOOK_TEXT_3);
    if (st == H_SORTED)
        look_chevron(s, (float)(r.x + r.w - 14), (float)r.y + (float)r.h / 2.0f, 1, LOOK_TEXT_2);
    gfx_draw_hline(s, r.x, r.y + r.h - 1, r.w, LOOK_SEPARATOR);
}

static void head_b(struct gfx_surface *s, struct gfx_rect r, enum head_state st)
{
    if (st == H_HOVER || st == H_PRESSED)
        gfx_fill_rect(s, r, st == H_PRESSED ? F_PRESS : F_HOVER);
    gfx_draw_text_in(s, f13, gfx_rect_make(r.x + 12, r.y, r.w - 30, r.h), "Size", GFX_ALIGN_LEFT,
                     st == H_SORTED ? LOOK_TEXT : LOOK_TEXT_2);
    if (st == H_SORTED)
        look_chevron(s, (float)(r.x + r.w - 14), (float)r.y + (float)r.h / 2.0f, 1, LOOK_TEXT_2);
    gfx_draw_vline(s, r.x + r.w - 1, r.y + 6, r.h - 12, gfx_rgba(0xFF, 0xFF, 0xFF, 0x1F));
    gfx_draw_hline(s, r.x, r.y + r.h - 1, r.w, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
}

static void sheet_header(const char *out)
{
    static const char *const states[] = { "Normal", "Hover", "Sorted by it", "Pressed" };
    struct sheet sh;
    sheet_begin(&sh, "2-header", "Table column header", states, 4, 2);
    for (int row = 0; row < 2; row++) {
        struct gfx_rect band = row_band(&sh, row, row ? "B  Argus / Fluent" : "A  today",
                                        LOOK_WINDOW);
        for (int c = 0; c < HEAD_STATES; c++) {
            struct gfx_rect place = cell(band, c);
            int32_t h = row ? 32 : 28;
            struct gfx_rect r = gfx_rect_make(place.x + 6, place.y + (place.h - h) / 2,
                                              place.w - 12, h);
            (row ? head_b : head_a)(&sh.s, r, (enum head_state)c);
        }
    }
    sheet_end(&sh, out);
}

/* Scroll bars, vertical, beside a strip of list. */
enum bar_state { S_IDLE, S_NEAR, S_THUMB, S_DRAG, BAR_STATES };

static void bar_b(struct gfx_surface *s, struct gfx_rect r, enum bar_state st)
{
    /* Argus: an overlay bar, 4 px thin at rest, 6 px and a faint track
     * when the pointer comes near; no arrows. */
    bool near = st != S_IDLE;
    if (near)
        gfx_fill_round_rect(s, gfx_rect_make(r.x + r.w - 10, r.y, 10, r.h), 5,
                            gfx_rgba(0xFF, 0xFF, 0xFF, 0x0A));
    int32_t thick = near ? 6 : 4;
    uint32_t color = st == S_DRAG ? gfx_rgba(0xFF, 0xFF, 0xFF, 0xA0) :
                     st == S_THUMB ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x80) :
                                     gfx_rgba(0xFF, 0xFF, 0xFF, 0x5C);
    gfx_fill_round_rect(s, gfx_rect_make(r.x + r.w - 2 - thick, r.y + 12, thick, 22), thick / 2,
                        color);
}

static void sheet_scroll(const char *out)
{
    static const char *const states[] = { "At rest", "Pointer near", "On the thumb",
                                          "Dragging" };
    struct sheet sh;
    sheet_begin(&sh, "2-scrollbar", "Scroll bar", states, 4, 2);
    for (int row = 0; row < 2; row++) {
        struct gfx_rect band = row_band(&sh, row, row ? "B  Argus (thin)" : "A  today (look)",
                                        LOOK_WINDOW);
        for (int c = 0; c < BAR_STATES; c++) {
            struct gfx_rect place = cell(band, c);
            struct gfx_rect list = gfx_rect_make(place.x + 20, place.y + 2, 110, place.h - 4);
            gfx_fill_rect(&sh.s, list, LOOK_EDITOR);
            for (int i = 0; i < 3; i++)
                gfx_draw_text(&sh.s, f11, list.x + 8, list.y + 4 + i * 17, "a line of text",
                              LOOK_TEXT_2);
            if (row == 0) {
                struct look_scrollbar sb = { 0 };
                sb.rect = gfx_rect_make(list.x + list.w - LOOK_SCROLLBAR_SIZE, list.y,
                                        LOOK_SCROLLBAR_SIZE, list.h);
                sb.vertical = true;
                sb.total = 300;
                sb.visible = 100;
                sb.position = 60;
                sb.hot = c == S_IDLE ? LOOK_SCROLL_NONE :
                         c == S_NEAR ? LOOK_SCROLL_PAGE_FORWARD : LOOK_SCROLL_THUMB;
                sb.pressed = c == S_DRAG;
                look_scrollbar_draw(&sh.s, &sb);
            } else {
                bar_b(&sh.s, list, (enum bar_state)c);
            }
        }
    }
    sheet_end(&sh, out);
}

/* Tabs. */
static void tab_b(struct gfx_surface *s, struct gfx_rect r, enum state st, bool on)
{
    if (st == HOVER || st == PRESSED)
        gfx_fill_round_rect(s, r, 4, st == PRESSED ? F_PRESS : F_HOVER);
    uint32_t color = st == DISABLED ? LOOK_DISABLED : on ? LOOK_TEXT : LOOK_TEXT_2;
    gfx_draw_text_in(s, on ? f13b : f13, r, "Details", GFX_ALIGN_CENTER, color);
    if (on)                                         /* a short 2 px accent line under it */
        gfx_fill_round_rect(s, gfx_rect_make(r.x + r.w / 2 - 8, r.y + r.h - 2, 16, 2), 1,
                            LOOK_ACCENT);
    if (st == FOCUSED)
        look_focus_ring(s, r, 4);
}

static void sheet_tabs(const char *out)
{
    static const char *const states[] = { "Normal", "Hover", "Pressed", "Chosen", "Chosen, focused",
                                          "Disabled" };
    struct sheet sh;
    sheet_begin(&sh, "2-tabs", "Tabs", states, 6, 2);
    for (int row = 0; row < 2; row++) {
        struct gfx_rect band = row_band(&sh, row, row ? "B  Argus / Fluent" : "A  today (look)",
                                        LOOK_WINDOW);
        for (int c = 0; c < 6; c++) {
            static const enum state st[] = { NORMAL, HOVER, PRESSED, NORMAL, FOCUSED, DISABLED };
            bool on = c == 3 || c == 4;
            struct gfx_rect place = cell(band, c);
            struct gfx_rect r = gfx_rect_make(place.x + 25, place.y + 14, 100, 32);
            if (row)
                tab_b(&sh.s, r, st[c], on);
            else
                look_tab(&sh.s, r, "Details", a_flags(st[c]) | (on ? LOOK_ON : 0));
        }
    }
    sheet_end(&sh, out);
}

/* Sidebar navigation. */
static void nav_b(struct gfx_surface *s, struct gfx_rect r, enum state st, bool on)
{
    if (on)
        gfx_fill_round_rect(s, r, 4, st == HOVER ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x20) : F_SELECT);
    else if (st == HOVER || st == PRESSED)
        gfx_fill_round_rect(s, r, 4, st == PRESSED ? F_PRESS : F_HOVER);
    if (on)
        gfx_fill_round_rect(s, gfx_rect_make(r.x + 1, r.y + r.h / 2 - 8, 3, 16), 1, LOOK_ACCENT);
    if (st == FOCUSED)
        look_focus_ring(s, r, 4);
}

static void sheet_nav(const char *out)
{
    static const char *const states[] = { "Normal", "Hover", "Here (chosen)", "Here, hover",
                                          "Focused" };
    struct sheet sh;
    sheet_begin(&sh, "2-sidebar", "Sidebar navigation - \"you are here\"", states, 5, 2);
    for (int row = 0; row < 2; row++) {
        struct gfx_rect band = row_band(&sh, row, row ? "B  Argus / Fluent" : "A  today (look)",
                                        LOOK_SIDEBAR);
        for (int c = 0; c < 5; c++) {
            static const enum state st[] = { NORMAL, HOVER, NORMAL, HOVER, FOCUSED };
            bool on = c >= 2;
            struct gfx_rect place = cell(band, c);
            struct gfx_rect r = gfx_rect_make(place.x + 8, place.y + 12, place.w - 16, 36);
            if (row)
                nav_b(&sh.s, r, st[c], on);
            else
                look_nav_item(&sh.s, r, a_flags(st[c]) | (on ? LOOK_ON : 0));
            gfx_draw_text_in(&sh.s, f13, gfx_rect_make(r.x + 14, r.y, r.w - 14, r.h), "Network",
                             GFX_ALIGN_LEFT, LOOK_TEXT);
        }
    }
    sheet_end(&sh, out);
}

/* ------------------------------------------------------------ batch 3 -- */

/* Whole components, A and B side by side in two panels. */
#define PANEL_W 470

static void pair_begin(struct sheet *sh, const char *name, const char *title, int32_t panel_h)
{
    int32_t w = 16 + 2 * PANEL_W + 16 + 16, h = 50 + 26 + panel_h + 16;
    uint32_t *pixels = calloc((size_t)w * (size_t)h, 4);
    if (pixels == NULL || !gfx_surface_init(&sh->s, pixels, w, h, w)) {
        fprintf(stderr, "look_sheets: no memory\n");
        exit(1);
    }
    sh->name = name;
    gfx_clear(&sh->s, gfx_rgb(0x18, 0x18, 0x18));
    gfx_draw_text(&sh->s, f16b, 16, 14, title, LOOK_TEXT);
}

/* Panel 0 (A) or 1 (B): its title over it, filled with `ground`. */
static struct gfx_rect panel(struct sheet *sh, int i, const char *label, int32_t h, uint32_t ground)
{
    struct gfx_rect r = gfx_rect_make(16 + i * (PANEL_W + 16), 76, PANEL_W, h);
    gfx_draw_text(&sh->s, f13b, r.x, 50, label, LOOK_TEXT);
    gfx_fill_rect(&sh->s, r, ground);
    return r;
}

/* A flat tool button with an optional label (a square for the icon). */
static void tool_a(struct gfx_surface *s, int32_t x, int32_t y, const char *label, bool hot)
{
    int32_t w = 28 + gfx_text_width(f13, label) + 12;
    struct gfx_rect r = gfx_rect_make(x, y, w, 32);
    look_button(s, r, NULL, LOOK_BUTTON_FLAT, hot ? LOOK_HOT : 0);
    gfx_draw_round_rect(s, gfx_rect_make(x + 9, y + 9, 14, 14), 3, 1, LOOK_TEXT_2);
    gfx_draw_text_in(s, f13, gfx_rect_make(x + 30, y, w - 30, 32), label, GFX_ALIGN_LEFT,
                     LOOK_TEXT);
}

static void tool_b(struct gfx_surface *s, int32_t x, int32_t y, const char *label, bool hot)
{
    int32_t w = 28 + gfx_text_width(f13, label) + 12;
    struct gfx_rect r = gfx_rect_make(x, y, w, 32);
    if (hot)
        gfx_fill_round_rect(s, r, 4, F_HOVER);
    gfx_draw_round_rect(s, gfx_rect_make(x + 9, y + 9, 14, 14), 3, 1, LOOK_TEXT_2);
    gfx_draw_text_in(s, f13, gfx_rect_make(x + 30, y, w - 30, 32), label, GFX_ALIGN_LEFT,
                     LOOK_TEXT);
}

static void sheet_bars(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "3-bars", "Tool bar (top) and status bar (bottom) of a window", 230);
    for (int i = 0; i < 2; i++) {
        struct gfx_rect p = panel(&sh, i, i ? "B  Argus / Fluent: the window's own colour, "
                                              "no line" : "A  today: 48 px, a band and a line",
                                  230, LOOK_WINDOW);
        int32_t bar_h = 48;
        if (i == 0) {
            gfx_fill_rect(&sh.s, gfx_rect_make(p.x, p.y, p.w, bar_h), LOOK_TOOLBAR);
            gfx_draw_hline(&sh.s, p.x, p.y + bar_h - 1, p.w, gfx_rgba(0, 0, 0, 0x60));
        } else {
            gfx_draw_hline(&sh.s, p.x + 12, p.y + bar_h - 1, p.w - 24,
                           gfx_rgba(0xFF, 0xFF, 0xFF, 0x0C));
        }
        int32_t x = p.x + 8;
        static const char *const tools[] = { "New", "Open", "Save" };
        for (int t = 0; t < 3; t++) {
            (i ? tool_b : tool_a)(&sh.s, x, p.y + 8, tools[t], t == 1);
            x += 28 + gfx_text_width(f13, tools[t]) + 12 + 4;
        }
        gfx_draw_text_in(&sh.s, f13, gfx_rect_make(p.x, p.y + bar_h, p.w, 230 - bar_h - 28),
                         "(the window's content)", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        struct gfx_rect st = gfx_rect_make(p.x, p.y + 230 - 28, p.w, 28);
        if (i == 0) {
            gfx_fill_rect(&sh.s, st, LOOK_TOOLBAR);
            gfx_draw_hline(&sh.s, st.x, st.y, st.w, LOOK_SEPARATOR);
            gfx_draw_text_in(&sh.s, f11, gfx_rect_make(st.x + 10, st.y, st.w - 20, st.h),
                             "12 items, 3 selected", GFX_ALIGN_LEFT, LOOK_TEXT_2);
        } else {
            gfx_draw_text_in(&sh.s, f11, gfx_rect_make(st.x + 14, st.y, st.w - 28, st.h),
                             "12 items, 3 selected", GFX_ALIGN_LEFT, LOOK_TEXT_3);
        }
    }
    sheet_end(&sh, out);
}

static void menu_b(struct gfx_surface *s, struct gfx_rect r, int hot_row)
{
    /* Fluent: 8 px corners, a soft shadow, rows 32 px with inset 4 px pills. */
    gfx_draw_shadow(s, gfx_rect_make(r.x, r.y + 4, r.w, r.h), 8, 16, gfx_rgba(0, 0, 0, 0x90));
    gfx_fill_round_rect(s, r, 8, gfx_rgb(0x2C, 0x2C, 0x2C));
    gfx_draw_round_rect(s, r, 8, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x14));
    static const char *const items[] = { "Cut", "Copy", "Paste", "", "Select all" };
    static const char *const keys[] = { "Ctrl+X", "Ctrl+C", "Ctrl+V", "", "Ctrl+A" };
    int32_t y = r.y + 4;
    for (int i = 0; i < 5; i++) {
        if (items[i][0] == '\0') {
            gfx_draw_hline(s, r.x + 1, y + 4, r.w - 2, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
            y += 9;
            continue;
        }
        struct gfx_rect row = gfx_rect_make(r.x + 4, y, r.w - 8, 32);
        if (i == hot_row) {
            gfx_fill_round_rect(s, row, 4, F_HOVER);
            gfx_fill_round_rect(s, gfx_rect_make(row.x, row.y + 9, 3, 14), 1, LOOK_ACCENT);
        }
        gfx_draw_text_in(s, f13, gfx_rect_make(row.x + 12, row.y, 120, 32), items[i],
                         GFX_ALIGN_LEFT, i == 2 ? LOOK_DISABLED : LOOK_TEXT);
        gfx_draw_text_in(s, f13, gfx_rect_make(row.x, row.y, row.w - 12, 32), keys[i],
                         GFX_ALIGN_RIGHT, LOOK_TEXT_3);
        y += 32;
    }
}

static void sheet_menu(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "3-menu", "Menus and context menus (\"Paste\" disabled, \"Copy\" under "
               "the pointer)", 230);
    struct gfx_rect a = panel(&sh, 0, "A  today (look_menu)", 230, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Argus / Fluent", 230, LOOK_WINDOW);
    /* A: a menu bar with "Edit" open. */
    look_menu_bar(&sh.s, gfx_rect_make(a.x, a.y, a.w, LOOK_MENU_BAR_H));
    look_menu_title(&sh.s, gfx_rect_make(a.x + 6, a.y + 2, 44, LOOK_MENU_BAR_H - 4), "File", 0);
    look_menu_title(&sh.s, gfx_rect_make(a.x + 52, a.y + 2, 44, LOOK_MENU_BAR_H - 4), "Edit",
                    LOOK_ON);
    struct gfx_rect m = gfx_rect_make(a.x + 52, a.y + LOOK_MENU_BAR_H + 4, 230, 4 * 28 + 9 + 8);
    look_menu(&sh.s, m);
    static const char *const items[] = { "Cut", "Copy", "Paste", "", "Select all" };
    static const char *const keys[] = { "Ctrl+X", "Ctrl+C", "Ctrl+V", "", "Ctrl+A" };
    int32_t y = m.y + 4;
    for (int i = 0; i < 5; i++) {
        if (items[i][0] == '\0') {
            look_menu_separator(&sh.s, m.x, y, m.w);
            y += 9;
            continue;
        }
        look_menu_item(&sh.s, gfx_rect_make(m.x, y, m.w, LOOK_MENU_ROW), items[i], keys[i],
                       i == 1 ? LOOK_HOT : i == 2 ? LOOK_OFF : 0);
        y += LOOK_MENU_ROW;
    }
    /* B: the same, Fluent's way. */
    gfx_draw_hline(&sh.s, b.x, b.y + 30 - 1, b.w, gfx_rgba(0xFF, 0xFF, 0xFF, 0x0C));
    gfx_draw_text_in(&sh.s, f13, gfx_rect_make(b.x + 6, b.y, 44, 30), "File", GFX_ALIGN_CENTER,
                     LOOK_TEXT);
    gfx_fill_round_rect(&sh.s, gfx_rect_make(b.x + 52, b.y + 3, 44, 24), 4, F_SELECT);
    gfx_draw_text_in(&sh.s, f13, gfx_rect_make(b.x + 52, b.y, 44, 30), "Edit", GFX_ALIGN_CENTER,
                     LOOK_TEXT);
    menu_b(&sh.s, gfx_rect_make(b.x + 52, b.y + 34, 230, 4 * 32 + 9 + 8), 1);
    sheet_end(&sh, out);
}

static void sheet_tooltip(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "3-tooltip", "Tooltip", 110);
    struct gfx_rect a = panel(&sh, 0, "A  today (Task Manager: a flyout, bold first line)", 110,
                              LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Argus / Fluent", 110, LOOK_WINDOW);
    struct gfx_rect ta = gfx_rect_make(a.x + 40, a.y + 26, 220, 48);
    look_flyout(&sh.s, ta, 6);
    gfx_draw_text(&sh.s, f13b, ta.x + 10, ta.y + 7, "Memory", LOOK_TEXT);
    gfx_draw_text(&sh.s, f13, ta.x + 10, ta.y + 25, "4.1 GB of 16 GB in use", LOOK_TEXT_2);
    struct gfx_rect tb = gfx_rect_make(b.x + 40, b.y + 26, 220, 48);
    gfx_draw_shadow(&sh.s, gfx_rect_make(tb.x, tb.y + 2, tb.w, tb.h), 6, 10,
                    gfx_rgba(0, 0, 0, 0x80));
    gfx_fill_round_rect(&sh.s, tb, 6, gfx_rgb(0x2C, 0x2C, 0x2C));
    gfx_draw_round_rect(&sh.s, tb, 6, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x14));
    gfx_draw_text(&sh.s, f13, tb.x + 10, tb.y + 7, "Memory", LOOK_TEXT);
    gfx_draw_text(&sh.s, f11, tb.x + 10, tb.y + 27, "4.1 GB of 16 GB in use", LOOK_TEXT_2);
    sheet_end(&sh, out);
}

static void sheet_dialog(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "3-dialog", "Dialog (a question with two answers)", 250);
    struct gfx_rect a = panel(&sh, 0, "A  today (look_dialog)", 250, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Argus / Fluent: a footer band for the buttons", 250,
                              LOOK_WINDOW);
    look_dim(&sh.s, a);
    struct gfx_rect da = gfx_rect_make(a.x + 45, a.y + 30, 380, 180);
    int32_t y = look_dialog(&sh.s, da, "Delete \"notes.txt\"?");
    gfx_draw_text_wrapped(&sh.s, f13, gfx_rect_make(da.x + 22, y + 10, da.w - 44, 60),
                          "It goes to the bin; you can put it back from there.", GFX_ALIGN_LEFT,
                          LOOK_TEXT_2);
    look_button(&sh.s, gfx_rect_make(da.x + da.w - 22 - 90 - 8 - 90, da.y + da.h - 22 - 30, 90,
                                     30), "Cancel", LOOK_BUTTON_NORMAL, 0);
    look_button(&sh.s, gfx_rect_make(da.x + da.w - 22 - 90, da.y + da.h - 22 - 30, 90, 30),
                "Delete", LOOK_BUTTON_DANGER, 0);
    look_dim(&sh.s, b);
    struct gfx_rect db = gfx_rect_make(b.x + 45, b.y + 30, 380, 180);
    gfx_draw_shadow(&sh.s, db, 8, 18, gfx_rgba(0, 0, 0, 0x90));
    gfx_fill_round_rect(&sh.s, db, 8, gfx_rgb(0x2B, 0x2B, 0x2B));
    struct gfx_rect foot = gfx_rect_make(db.x, db.y + db.h - 64, db.w, 64);
    gfx_fill_round_rect(&sh.s, foot, 8, gfx_rgb(0x20, 0x20, 0x20));
    gfx_fill_rect(&sh.s, gfx_rect_make(foot.x, foot.y, foot.w, 8), gfx_rgb(0x20, 0x20, 0x20));
    gfx_draw_hline(&sh.s, foot.x, foot.y, foot.w, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
    gfx_draw_round_rect(&sh.s, db, 8, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x14));
    gfx_draw_text(&sh.s, gfx_font_get(GFX_FONT_SANS_BOLD, 20), db.x + 24, db.y + 22,
                  "Delete \"notes.txt\"?", LOOK_TEXT);
    gfx_draw_text_wrapped(&sh.s, f13, gfx_rect_make(db.x + 24, db.y + 58, db.w - 48, 50),
                          "It goes to the bin; you can put it back from there.", GFX_ALIGN_LEFT,
                          LOOK_TEXT_2);
    int32_t bw = (db.w - 48 - 8) / 2;
    look_button(&sh.s, gfx_rect_make(foot.x + 24, foot.y + 16, bw, 32), "Delete",
                LOOK_BUTTON_DANGER, 0);
    look_button(&sh.s, gfx_rect_make(foot.x + 24 + bw + 8, foot.y + 16, bw, 32), "Cancel",
                LOOK_BUTTON_NORMAL, 0);
    sheet_end(&sh, out);
}

static void sheet_card(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "3-card", "Card (a group of settings or a readout)", 150);
    struct gfx_rect a = panel(&sh, 0, "A  today (look_card: lighter grey, 8 px)", 150,
                              LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Argus / Fluent: a faint layer, 6 px", 150,
                              B_WINDOW);
    for (int i = 0; i < 2; i++) {
        struct gfx_rect p = i ? b : a;
        struct gfx_rect c = gfx_rect_make(p.x + 30, p.y + 20, p.w - 60, 110);
        if (i == 0) {
            look_card(&sh.s, c);
        } else {
            gfx_fill_round_rect(&sh.s, c, 6, gfx_rgba(0xFF, 0xFF, 0xFF, 0x09));
            gfx_draw_round_rect(&sh.s, c, 6, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
        }
        gfx_draw_text(&sh.s, f11, c.x + 16, c.y + 14, "MEMORY", LOOK_TEXT_3);
        gfx_draw_text(&sh.s, gfx_font_get(GFX_FONT_SANS_BOLD, 28), c.x + 16, c.y + 34, "26 %",
                      LOOK_TEXT);
        gfx_draw_text(&sh.s, f13, c.x + 16, c.y + 78, "4.1 GB of 16 GB", LOOK_TEXT_2);
    }
    sheet_end(&sh, out);
}

/* A progress bar: A as Settings' usage bar (8 px, round), B Fluent's
 * thin line (3 px fill on a 1 px track). */
static void progress_a(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, int permille,
                       uint32_t color)
{
    gfx_fill_round_rect(s, gfx_rect_make(x, y, w, 8), 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x18));
    gfx_fill_round_rect(s, gfx_rect_make(x, y, w * permille / 1000, 8), 4, color);
}

static void progress_b(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, int permille,
                       uint32_t color)
{
    gfx_fill_rect(s, gfx_rect_make(x, y + 1, w, 1), gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
    gfx_fill_round_rect(s, gfx_rect_make(x, y, w * permille / 1000, 3), 1, color);
}

/* Fluent's slider: a 4 px track, a 20 px knob: a dark ring round an
 * accent dot that grows when hovered. */
static void slider_b(struct gfx_surface *s, struct gfx_rect r, int permille, bool hot)
{
    int32_t cy = r.y + r.h / 2, fill = r.w * permille / 1000;
    gfx_fill_round_rect(s, gfx_rect_make(r.x, cy - 2, r.w, 4), 2, gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
    gfx_fill_round_rect(s, gfx_rect_make(r.x, cy - 2, fill, 4), 2, LOOK_ACCENT);
    float kx = (float)(r.x + fill);
    gfx_fill_circle(s, kx, (float)cy, 10.0f, gfx_rgb(0x45, 0x45, 0x45));
    gfx_fill_circle(s, kx, (float)cy, 9.0f, gfx_rgb(0x2C, 0x2C, 0x2C));
    gfx_fill_circle(s, kx, (float)cy, hot ? 7.0f : 5.0f, LOOK_ACCENT);
}

static void sheet_progress(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "3-progress-slider", "Progress bar (40 %, 80 % warning, 95 % danger) and "
               "slider (at rest, under the pointer)", 190);
    struct gfx_rect a = panel(&sh, 0, "A  today (Settings' usage bar; look_slider)", 190,
                              LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Argus / Fluent", 190, LOOK_WINDOW);
    static const int levels[] = { 400, 800, 950 };
    const uint32_t colors[] = { LOOK_ACCENT, LOOK_WARNING, LOOK_DANGER };
    for (int i = 0; i < 3; i++) {
        progress_a(&sh.s, a.x + 30, a.y + 24 + i * 22, a.w - 60, levels[i], colors[i]);
        progress_b(&sh.s, b.x + 30, b.y + 24 + i * 22, b.w - 60, levels[i], colors[i]);
    }
    look_slider(&sh.s, gfx_rect_make(a.x + 30, a.y + 100, a.w - 60, 28), 400, 0);
    look_slider(&sh.s, gfx_rect_make(a.x + 30, a.y + 140, a.w - 60, 28), 700, LOOK_HOT);
    slider_b(&sh.s, gfx_rect_make(b.x + 30, b.y + 100, b.w - 60, 28), 400, false);
    slider_b(&sh.s, gfx_rect_make(b.x + 30, b.y + 140, b.w - 60, 28), 700, true);
    sheet_end(&sh, out);
}

/* ------------------------------------------------------------ batch 4 -- */

/* A small window in the decided look, with the sizes of one option:
 * tool bar, sidebar width, nav item height, page margin, row height. */
struct density {
    const char *name;
    int32_t bar_h, side_w, nav_h, margin, row_h;
};

static void mini_window(struct gfx_surface *s, struct gfx_rect w, const struct density *d)
{
    gfx_fill_rect(s, w, LOOK_WINDOW);
    gfx_fill_rect(s, gfx_rect_make(w.x, w.y, w.w, d->bar_h), LOOK_TOOLBAR);
    gfx_draw_hline(s, w.x, w.y + d->bar_h - 1, w.w, gfx_rgba(0, 0, 0, 0x60));
    tool_a(s, w.x + 8, w.y + (d->bar_h - 32) / 2, "New", false);
    tool_a(s, w.x + 80, w.y + (d->bar_h - 32) / 2, "Open", false);
    struct gfx_rect side = gfx_rect_make(w.x, w.y + d->bar_h, d->side_w, w.h - d->bar_h - 28);
    gfx_fill_rect(s, side, LOOK_SIDEBAR);
    static const char *const nav[] = { "Processes", "Performance", "Services" };
    for (int i = 0; i < 3; i++) {
        struct gfx_rect r = gfx_rect_make(side.x + 8, side.y + 8 + i * (d->nav_h + 4),
                                          side.w - 16, d->nav_h);
        look_nav_item(s, r, i == 0 ? LOOK_ON : 0);
        gfx_draw_text_in(s, f13, gfx_rect_make(r.x + 12, r.y, r.w - 12, r.h), nav[i],
                         GFX_ALIGN_LEFT, LOOK_TEXT);
    }
    int32_t x = side.x + side.w + d->margin, cw = w.x + w.w - d->margin - x;
    int32_t y = side.y + d->margin;
    head_a(s, gfx_rect_make(x, y, cw, 28), H_SORTED);
    y += 28;
    for (int i = 0; i < 5 && y + d->row_h <= side.y + side.h; i++, y += d->row_h)
        list_a1(s, gfx_rect_make(x, y, cw, d->row_h), i == 1 ? R_SELECTED : R_NORMAL);
    struct gfx_rect st = gfx_rect_make(w.x, w.y + w.h - 28, w.w, 28);
    gfx_fill_rect(s, st, LOOK_TOOLBAR);
    gfx_draw_hline(s, st.x, st.y, st.w, LOOK_SEPARATOR);
    gfx_draw_text_in(s, f11, gfx_rect_make(st.x + 10, st.y, st.w - 20, st.h),
                     "152 processes", GFX_ALIGN_LEFT, LOOK_TEXT_2);
}

static void sheet_sizes(const char *out)
{
    static const struct density opts[] = {
        { "A  compact (Task Manager today): bar 48, sidebar 200, item 36, margin 12, rows 28",
          48, 200, 36, 12, 28 },
        { "B  standard (most apps): bar 48, sidebar 212, item 36, margin 16, rows 30",
          48, 212, 36, 16, 30 },
        { "C  roomy (Settings, Fluent): bar 56, sidebar 240, item 40, margin 24, rows 32",
          56, 240, 40, 24, 32 },
    };
    int32_t ww = 640, wh = 300, w = 16 + ww + 16, h = 40 + 3 * (wh + 40) + 8;
    struct sheet sh;
    uint32_t *pixels = calloc((size_t)w * (size_t)h, 4);
    if (pixels == NULL || !gfx_surface_init(&sh.s, pixels, w, h, w))
        exit(1);
    sh.name = "4-sizes";
    gfx_clear(&sh.s, gfx_rgb(0x18, 0x18, 0x18));
    gfx_draw_text(&sh.s, f16b, 16, 12, "Window sizes: one choice for every app (the same "
                  "controls, three densities)", LOOK_TEXT);
    for (int i = 0; i < 3; i++) {
        int32_t y = 40 + i * (wh + 40);
        gfx_draw_text(&sh.s, f13b, 16, y + 8, opts[i].name, LOOK_TEXT);
        mini_window(&sh.s, gfx_rect_make(16, y + 32, ww, wh), &opts[i]);
    }
    sheet_end(&sh, out);
}

static void sheet_type(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "4-type", "Text sizes (Inter; the same font everywhere)", 330);
    struct gfx_rect a = panel(&sh, 0, "A  today's five named sizes, and one more", 330,
                              LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  A, plus the sizes apps use without a name", 330,
                              LOOK_WINDOW);
    struct row { const char *name; enum gfx_font_style style; int32_t size; const char *text; };
    static const struct row base[] = {
        { "caption 11", GFX_FONT_SANS, 11, "Hints, status bars, headers" },
        { "body 13", GFX_FONT_SANS, 13, "Nearly everything" },
        { "strong 13", GFX_FONT_SANS_BOLD, 13, "Labels that matter" },
        { "subtitle 16", GFX_FONT_SANS_BOLD, 16, "Dialog titles" },
        { "title 20", GFX_FONT_SANS_BOLD, 20, "Page titles" },
        { "display 28", GFX_FONT_SANS_BOLD, 28, "42 %  (big readouts)" },
    };
    static const struct row extra[] = {
        { "title 20 regular", GFX_FONT_SANS, 20, "Calendar's dates" },
        { "display 28 regular", GFX_FONT_SANS, 28, "3.14159" },
    };
    for (int panel_i = 0; panel_i < 2; panel_i++) {
        struct gfx_rect p = panel_i ? b : a;
        int32_t y = p.y + 14;
        int count = 6 + (panel_i ? 2 : 0);
        for (int i = 0; i < count; i++) {
            const struct row *r = i < 6 ? &base[i] : &extra[i - 6];
            const struct gfx_font *f = gfx_font_get(r->style, r->size);
            gfx_draw_text(&sh.s, f11, p.x + 14, y + (f->line_height - 14) / 2, r->name,
                          i >= 6 ? LOOK_WARNING : LOOK_TEXT_3);
            gfx_draw_text(&sh.s, f, p.x + 140, y, r->text, LOOK_TEXT);
            y += f->line_height + 8;
        }
    }
    gfx_draw_text(&sh.s, f11, a.x + 14, a.y + a.h - 22, "Numbers in tables and readouts "
                  "use fixed-width digits in both (Argus' idea)", LOOK_TEXT_3);
    sheet_end(&sh, out);
}

/* A legend and a small curve per resource colour. */
static void palette_panel(struct gfx_surface *s, struct gfx_rect p, const char *const *names,
                          const uint32_t *colors, int count)
{
    for (int i = 0; i < count; i++) {
        int32_t y = p.y + 16 + i * 34;
        gfx_fill_round_rect(s, gfx_rect_make(p.x + 14, y + 3, 12, 12), 3, colors[i]);
        gfx_draw_text(s, f13, p.x + 34, y, names[i], LOOK_TEXT);
        int32_t gx = p.x + 150, gw = p.w - 170;
        int32_t prev_y = y + 18;
        for (int k = 1; k <= 20; k++) {
            int32_t x0 = gx + (k - 1) * gw / 20, x1 = gx + k * gw / 20;
            int32_t ny = y + 4 + (int32_t)(((k * 37 + i * 53) % 17));
            gfx_draw_line_smooth(s, (float)x0, (float)prev_y, (float)x1, (float)ny, 1.6f,
                                 colors[i]);
            prev_y = ny;
        }
    }
}

static void sheet_resources(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "4-resources", "One colour per resource, the same in every app (Task "
               "Manager, System Monitor)", 230);
    struct gfx_rect a = panel(&sh, 0, "A  today (Task Manager's graphs)", 230, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Argus's (chosen to work for red-green colour "
                              "blindness)", 230, LOOK_WINDOW);
    static const char *const names_a[] = { "CPU", "Memory", "Disk", "Network", "Sound",
                                           "GPU (none today)" };
    const uint32_t colors_a[] = { gfx_rgb(0x2D, 0x7D, 0xD2), gfx_rgb(0xA8, 0x6B, 0xE0),
                                  gfx_rgb(0x4C, 0xC3, 0x6E), gfx_rgb(0xE8, 0x9A, 0x3C),
                                  gfx_rgb(0xE0, 0x5C, 0x8A), gfx_rgb(0x60, 0x60, 0x60) };
    static const char *const names_b[] = { "CPU", "Memory", "Disk", "Network", "GPU",
                                           "Temperature" };
    const uint32_t colors_b[] = { gfx_rgb(0x46, 0xCF, 0xF4), gfx_rgb(0x9B, 0x8C, 0xFF),
                                  gfx_rgb(0xF4, 0xB4, 0x46), gfx_rgb(0x4F, 0xD1, 0x8B),
                                  gfx_rgb(0xFF, 0x7A, 0xA8), gfx_rgb(0xFF, 0x8B, 0x66) };
    palette_panel(&sh.s, a, names_a, colors_a, 6);
    palette_panel(&sh.s, b, names_b, colors_b, 6);
    sheet_end(&sh, out);
}

/* ------------------------------------------------------------ batch 5 -- */

/* Small helpers for "a box you click", in A (look's button face, 7 px) or
 * B (Fluent: 32 px, 4 px corners, the decided text box's face). */
static void face_a(struct gfx_surface *s, struct gfx_rect r, enum state st)
{
    look_button(s, r, NULL, LOOK_BUTTON_NORMAL, a_flags(st));
}

static void face_b(struct gfx_surface *s, struct gfx_rect r, enum state st)
{
    uint32_t face = st == HOVER ? B_FACE_HOVER : st == PRESSED ? B_FACE_PRESS :
                    st == DISABLED ? B_OFF_FACE : B_FACE;
    gfx_fill_round_rect(s, r, B_RADIUS, face);
    gfx_draw_round_rect(s, r, B_RADIUS, 1, B_EDGE);
    if (st != DISABLED)
        gfx_draw_hline(s, r.x + 3, r.y + r.h - 1, r.w - 6, B_EDGE_BOTTOM);
    if (st == FOCUSED)
        look_focus_ring(s, r, B_RADIUS);
}

static uint32_t ink(enum state st)
{
    return st == DISABLED ? LOOK_DISABLED : LOOK_TEXT;
}

/* A drop-down list, closed: the value and a chevron. */
static void combo_label(struct gfx_surface *s, struct gfx_rect r, bool b, enum state st,
                        const char *label)
{
    (b ? face_b : face_a)(s, r, st);
    gfx_draw_text_in(s, f13, gfx_rect_make(r.x + 12, r.y, r.w - 36, r.h), label,
                     GFX_ALIGN_LEFT, ink(st));
    look_chevron(s, (float)(r.x + r.w - 16), (float)r.y + (float)r.h / 2.0f, 1,
                 st == DISABLED ? LOOK_DISABLED : LOOK_TEXT_2);
}

static void combo(struct gfx_surface *s, struct gfx_rect r, bool b, enum state st)
{
    combo_label(s, r, b, st, "Medium");
}

static void combo_open(struct gfx_surface *s, struct gfx_rect field, bool b)
{
    combo(s, field, b, NORMAL);
    static const char *const items[] = { "Small", "Medium", "Large" };
    if (!b) {
        struct gfx_rect m = gfx_rect_make(field.x, field.y + field.h + 4, field.w, 3 * 28 + 8);
        look_menu(s, m);
        for (int i = 0; i < 3; i++)
            look_menu_item(s, gfx_rect_make(m.x, m.y + 4 + i * 28, m.w, 28), items[i], NULL,
                           i == 1 ? LOOK_ON : i == 2 ? LOOK_HOT : 0);
    } else {
        /* Fluent opens the list over the field, the chosen item where the
         * field was, marked with the accent bar. */
        struct gfx_rect m = gfx_rect_make(field.x, field.y - 36, field.w, 3 * 32 + 8);
        gfx_draw_shadow(s, gfx_rect_make(m.x, m.y + 4, m.w, m.h), 8, 16, gfx_rgba(0, 0, 0, 0x90));
        gfx_fill_round_rect(s, m, 8, gfx_rgb(0x2C, 0x2C, 0x2C));
        gfx_draw_round_rect(s, m, 8, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x14));
        for (int i = 0; i < 3; i++) {
            struct gfx_rect row = gfx_rect_make(m.x + 4, m.y + 4 + i * 32, m.w - 8, 32);
            if (i == 1)
                gfx_fill_round_rect(s, row, 4, F_SELECT),
                gfx_fill_round_rect(s, gfx_rect_make(row.x, row.y + 9, 3, 14), 1, LOOK_ACCENT);
            else if (i == 2)
                gfx_fill_round_rect(s, row, 4, F_HOVER);
            gfx_draw_text_in(s, f13, gfx_rect_make(row.x + 12, row.y, row.w, 32), items[i],
                             GFX_ALIGN_LEFT, LOOK_TEXT);
        }
    }
}

/* A spin box: a number field with arrows. A: up/down chevrons stacked at
 * the right; B: Fluent's NumberBox, "-" and "+" buttons inside. */
static void spin(struct gfx_surface *s, struct gfx_rect r, bool b, enum state st)
{
    if (!b) {
        look_field(s, r, "12", 2, 2, 2, NULL, a_flags(st == HOVER ? NORMAL : st));
        if (st == HOVER)
            look_hover(s, gfx_rect_make(r.x + r.w - 24, r.y + 2, 22, r.h / 2 - 2), 4, LOOK_HOT);
        look_chevron(s, (float)(r.x + r.w - 13), (float)r.y + (float)r.h * 0.30f, 0, LOOK_TEXT_2);
        look_chevron(s, (float)(r.x + r.w - 13), (float)r.y + (float)r.h * 0.70f, 1, LOOK_TEXT_2);
    } else {
        uint32_t face = st == FOCUSED ? gfx_rgb(0x22, 0x22, 0x22) : st == HOVER ? B_FACE_HOVER :
                        st == DISABLED ? B_OFF_FACE : B_FACE;
        gfx_fill_round_rect(s, r, B_RADIUS, face);
        gfx_draw_round_rect(s, r, B_RADIUS, 1, B_EDGE);
        gfx_draw_text_in(s, f13, gfx_rect_make(r.x + 11, r.y, 40, r.h), "12", GFX_ALIGN_LEFT,
                         ink(st));
        for (int k = 0; k < 2; k++) {
            struct gfx_rect bt = gfx_rect_make(r.x + r.w - 62 + k * 30, r.y + 4, 26, r.h - 8);
            if (st == HOVER && k == 1)
                gfx_fill_round_rect(s, bt, 4, F_HOVER);
            gfx_draw_text_in(s, f16b, bt, k ? "+" : "-", GFX_ALIGN_CENTER,
                             st == DISABLED ? LOOK_DISABLED : LOOK_TEXT_2);
        }
        if (st == FOCUSED)
            gfx_fill_rect(s, gfx_rect_make(r.x + 1, r.y + r.h - 2, r.w - 2, 2), LOOK_ACCENT);
        else if (st != DISABLED)
            gfx_draw_hline(s, r.x + 2, r.y + r.h - 1, r.w - 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
    }
}

static void sheet_combo_spin(const char *out)
{
    static const char *const states[] = { "Normal", "Hover", "Focused", "Disabled" };
    struct sheet sh;
    sheet_begin(&sh, "5-dropdown-spin", "Drop-down list and spin box (neither exists as a "
                "control today: A is made from today's parts)", states, 4, 4);
    static const char *const names[] = { "A  drop-down", "B  drop-down", "A  spin box",
                                         "B  spin box" };
    for (int row = 0; row < 4; row++) {
        struct gfx_rect band = row_band(&sh, row, names[row], LOOK_WINDOW);
        for (int c = 0; c < 4; c++) {
            static const enum state st[] = { NORMAL, HOVER, FOCUSED, DISABLED };
            struct gfx_rect place = cell(band, c);
            struct gfx_rect r = gfx_rect_make(place.x + 10, place.y + (place.h - 32) / 2,
                                              place.w - 20, 32);
            if (row < 2)
                combo(&sh.s, r, row == 1, st[c]);
            else
                spin(&sh.s, r, row == 3, st[c]);
        }
    }
    sheet_end(&sh, out);

    struct sheet open;
    pair_begin(&open, "5-dropdown-open", "The drop-down list, open (\"Medium\" chosen, "
               "\"Large\" under the pointer)", 190);
    struct gfx_rect a = panel(&open, 0, "A  look's menu under the field", 190, LOOK_WINDOW);
    struct gfx_rect b = panel(&open, 1, "B  Fluent: the list over the field", 190, LOOK_WINDOW);
    combo_open(&open.s, gfx_rect_make(a.x + 30, a.y + 30, 200, 32), false);
    combo_open(&open.s, gfx_rect_make(b.x + 30, b.y + 66, 200, 32), true);
    sheet_end(&open, out);
}

/* A month: A the taskbar's calendar (desktop/calendar.c, its dark look);
 * B Fluent's CalendarView. The 1st of December 2026 is a Tuesday. */
static void month(struct gfx_surface *s, struct gfx_rect p, bool b)
{
    int32_t cw = b ? 40 : 38, ch = b ? 40 : 30;
    int32_t x0 = p.x + (p.w - 7 * cw) / 2, y = p.y + 12;
    if (!b) {
        gfx_draw_text(s, f13b, x0 + 4, y + 6, "December 2026", LOOK_TEXT);
        for (int side = 0; side < 2; side++) {
            float cx = (float)(x0 + 7 * cw - 46 + side * 30), cy = (float)y + 14.0f;
            float dx = side ? 3.0f : -3.0f;
            gfx_draw_line_smooth(s, cx - dx, cy - 5.0f, cx + dx, cy, 2.0f, LOOK_TEXT_2);
            gfx_draw_line_smooth(s, cx + dx, cy, cx - dx, cy + 5.0f, 2.0f, LOOK_TEXT_2);
        }
    } else {
        gfx_draw_text(s, f13b, x0 + 8, y + 6, "December 2026", LOOK_TEXT);
        look_chevron(s, (float)(x0 + 7 * cw - 46), (float)y + 14.0f, 0, LOOK_TEXT_2);
        look_chevron(s, (float)(x0 + 7 * cw - 16), (float)y + 14.0f, 1, LOOK_TEXT_2);
        gfx_draw_hline(s, p.x + 8, y + 34, p.w - 16, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
    }
    y += b ? 42 : 36;
    static const char *const initials[] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    for (int i = 0; i < 7; i++)
        gfx_draw_text_in(s, f11, gfx_rect_make(x0 + i * cw, y, cw, 18), initials[i],
                         GFX_ALIGN_CENTER, i >= 5 ? LOOK_TEXT_3 : LOOK_TEXT_2);
    y += 22;
    for (int i = 0; i < 42; i++) {
        int day = i - 1 + 1;                    /* grid starts Monday 30 Nov */
        bool here = i >= 1 && i <= 31;
        int shown = here ? day : (i < 1 ? 30 : i - 31);
        struct gfx_rect r = gfx_rect_make(x0 + (i % 7) * cw, y + (i / 7) * ch, cw, ch);
        float cx = (float)r.x + (float)cw / 2.0f, cy = (float)r.y + (float)ch / 2.0f - (b ? 0 : 1);
        bool today = here && day == 16, sel = here && day == 22, hot = here && day == 10;
        bool busy = here && (day == 4 || day == 9 || day == 22 || day == 24);
        float rad = b ? 16.0f : 14.0f;
        if (today)
            gfx_fill_circle(s, cx, cy, rad, LOOK_ACCENT);
        else if (sel && !b)
            gfx_fill_circle(s, cx, cy, rad, gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
        else if (sel && b)
            gfx_draw_circle(s, cx, cy, rad - 0.5f, 1.5f, LOOK_ACCENT);
        else if (hot)
            gfx_fill_circle(s, cx, cy, rad, gfx_rgba(0xFF, 0xFF, 0xFF, b ? 0x0F : 0x18));
        char num[4];
        snprintf(num, sizeof num, "%d", shown);
        uint32_t color = !here ? LOOK_TEXT_3 : (i % 7) >= 5 ? LOOK_TEXT_2 : LOOK_TEXT;
        gfx_draw_text_in(s, today ? f13b : f13, gfx_rect_make(r.x, r.y, r.w, r.h - (b ? 0 : 4)),
                         num, GFX_ALIGN_CENTER, today ? LOOK_TEXT : color);
        if (busy && !b)
            gfx_fill_circle(s, cx, (float)r.y + (float)ch - 6.0f, 2.0f, LOOK_ACCENT);
        if (busy && b)
            gfx_fill_circle(s, cx, (float)r.y + (float)ch - 5.0f, 1.8f,
                            today ? LOOK_TEXT : LOOK_TEXT_2);
    }
}

static void sheet_calendar(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "5-calendar", "Calendar (today the 16th, the 22nd chosen, the pointer on "
               "the 10th; a dot: days with events)", 330);
    struct gfx_rect a = panel(&sh, 0, "A  the taskbar's calendar (as you asked)", 330,
                              LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Fluent: bigger round cells, the chosen day a ring",
                              330, LOOK_WINDOW);
    look_flyout(&sh.s, gfx_rect_make(a.x + 80, a.y + 6, 310, 318), 10);
    month(&sh.s, gfx_rect_make(a.x + 80, a.y + 6, 310, 318), false);
    month(&sh.s, gfx_rect_make(b.x + 60, b.y + 6, 350, 318), true);
    sheet_end(&sh, out);
}

/* Date and time pickers, closed. */
static void sheet_datetime(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "5-date-time", "Date picker (opens the calendar above) and time picker "
               "(24-hour)", 150);
    struct gfx_rect a = panel(&sh, 0, "A  a field and a button, from today's parts", 150,
                              LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Fluent: a box with parts you pick", 150, LOOK_WINDOW);
    /* A: look fields with a calendar or clock glyph button. */
    struct gfx_rect da = gfx_rect_make(a.x + 30, a.y + 30, 220, LOOK_FIELD_H);
    look_field(&sh.s, da, "2026-12-22", 10, 10, 10, NULL, 0);
    gfx_draw_round_rect(&sh.s, gfx_rect_make(da.x + da.w - 26, da.y + 8, 16, 14), 2, 1,
                        LOOK_TEXT_2);
    gfx_draw_hline(&sh.s, da.x + da.w - 26, da.y + 12, 16, LOOK_TEXT_2);
    struct gfx_rect ta = gfx_rect_make(a.x + 30, a.y + 84, 120, LOOK_FIELD_H);
    spin(&sh.s, ta, false, NORMAL);
    gfx_fill_rect(&sh.s, gfx_rect_make(ta.x + 6, ta.y + 4, 60, ta.h - 8), gfx_rgb(0x22, 0x22, 0x22));
    gfx_draw_text_in(&sh.s, f13, gfx_rect_make(ta.x + 10, ta.y, 70, ta.h), "14:30",
                     GFX_ALIGN_LEFT, LOOK_TEXT);
    /* B: Fluent's segmented boxes. */
    struct gfx_rect db = gfx_rect_make(b.x + 30, b.y + 30, 260, 32);
    face_b(&sh.s, db, NORMAL);
    static const char *const parts[] = { "22", "December", "2026" };
    static const int32_t pw[] = { 50, 130, 80 };
    int32_t x = db.x;
    for (int i = 0; i < 3; i++) {
        gfx_draw_text_in(&sh.s, f13, gfx_rect_make(x, db.y, pw[i], db.h), parts[i],
                         GFX_ALIGN_CENTER, LOOK_TEXT);
        if (i < 2)
            gfx_draw_vline(&sh.s, x + pw[i], db.y + 1, db.h - 2, B_EDGE);
        x += pw[i];
    }
    struct gfx_rect tb = gfx_rect_make(b.x + 30, b.y + 84, 140, 32);
    face_b(&sh.s, tb, HOVER);
    gfx_draw_text_in(&sh.s, f13, gfx_rect_make(tb.x, tb.y, 70, 32), "14", GFX_ALIGN_CENTER,
                     LOOK_TEXT);
    gfx_draw_vline(&sh.s, tb.x + 70, tb.y + 1, 30, B_EDGE);
    gfx_draw_text_in(&sh.s, f13, gfx_rect_make(tb.x + 70, tb.y, 70, 32), "30", GFX_ALIGN_CENTER,
                     LOOK_TEXT);
    sheet_end(&sh, out);
}

/* Colours: A Paint's square swatches; B round swatches with a ring. */
static void sheet_colour(const char *out)
{
    const uint32_t colors[] = {
        gfx_rgb(0, 0, 0), gfx_rgb(0x4A, 0x4A, 0x4A), gfx_rgb(0x8C, 0x1C, 0x1C),
        gfx_rgb(0xE5, 0x39, 0x35), gfx_rgb(0xF5, 0x7C, 0x00), gfx_rgb(0xFD, 0xD8, 0x35),
        gfx_rgb(0x2E, 0x9E, 0x4B), gfx_rgb(0x1E, 0x88, 0xE5), gfx_rgb(0x28, 0x35, 0x93),
        gfx_rgb(0x8E, 0x24, 0xAA), gfx_rgb(0xFF, 0xFF, 0xFF), gfx_rgb(0xB0, 0xB0, 0xB0),
        gfx_rgb(0x8D, 0x6E, 0x63), gfx_rgb(0xF4, 0x8F, 0xB1), gfx_rgb(0xFF, 0xB7, 0x4D),
        gfx_rgb(0xFF, 0xF5, 0x9D), gfx_rgb(0xAE, 0xD5, 0x81), gfx_rgb(0x81, 0xD4, 0xFA),
        gfx_rgb(0x79, 0x86, 0xCB), gfx_rgb(0xCE, 0x93, 0xD8) };
    struct sheet sh;
    pair_begin(&sh, "5-colour", "Colour picker (the 8th colour chosen, the 4th under the "
               "pointer)", 130);
    struct gfx_rect a = panel(&sh, 0, "A  Paint's swatches", 130, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  round swatches, the chosen one ringed", 130,
                              LOOK_WINDOW);
    for (int i = 0; i < 20; i++) {
        int col = i % 10, row = i / 10;
        struct gfx_rect r = gfx_rect_make(a.x + 30 + col * 26, a.y + 30 + row * 26, 20, 20);
        gfx_fill_rect(&sh.s, r, colors[i]);
        gfx_draw_rect(&sh.s, r, 1, i == 3 ? LOOK_TEXT : gfx_rgba(0xFF, 0xFF, 0xFF, 0x40));
        if (i == 7)
            gfx_draw_rect(&sh.s, gfx_rect_inset(r, -3), 2, LOOK_ACCENT);
        float cx = (float)(b.x + 40 + col * 30), cy = (float)(b.y + 40 + row * 30);
        if (i == 7)
            gfx_draw_circle(&sh.s, cx, cy, 13.0f, 2.0f, LOOK_TEXT);
        if (i == 3)
            gfx_draw_circle(&sh.s, cx, cy, 13.0f, 1.0f, gfx_rgba(0xFF, 0xFF, 0xFF, 0x60));
        gfx_fill_circle(&sh.s, cx, cy, 10.0f, colors[i]);
        gfx_draw_circle(&sh.s, cx, cy, 10.0f, 1.0f, gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
    }
    look_button(&sh.s, gfx_rect_make(a.x + 30, a.y + 90, 130, LOOK_BUTTON_H), "More colours...",
                LOOK_BUTTON_NORMAL, 0);
    face_b(&sh.s, gfx_rect_make(b.x + 26, b.y + 88, 130, 32), NORMAL);
    gfx_draw_text_in(&sh.s, f13, gfx_rect_make(b.x + 26, b.y + 88, 130, 32), "More colours...",
                     GFX_ALIGN_CENTER, LOOK_TEXT);
    sheet_end(&sh, out);
}

/* Segmented control: A Settings' (settings/widgets.c ui_segmented), B
 * Fluent's: the chosen part a lighter face with a short accent line. */
static void segmented(struct gfx_surface *s, int32_t x, int32_t cy, bool b, int hot, bool off,
                      bool focus)
{
    static const char *const labels[] = { "List", "Icons", "Details" };
    int32_t widths[3], total = 4;
    for (int i = 0; i < 3; i++)
        total += (widths[i] = gfx_text_width(f13, labels[i]) + 28);
    struct gfx_rect r = gfx_rect_make(x, cy - 15, total, 30);
    if (!b) {
        gfx_fill_round_rect(s, r, 8, gfx_rgba(0, 0, 0, 0x38));
        gfx_draw_round_rect(s, r, 8, 1, LOOK_FIELD_BORDER);
    } else {
        gfx_fill_round_rect(s, r, 4, B_FACE);
        gfx_draw_round_rect(s, r, 4, 1, B_EDGE);
    }
    int32_t sx = r.x + 2;
    for (int i = 0; i < 3; i++) {
        struct gfx_rect seg = gfx_rect_make(sx, r.y + 2, widths[i], r.h - 4);
        bool sel = i == 1;
        if (sel && !b)
            gfx_fill_round_rect(s, seg, 6, off ? gfx_rgba(0x80, 0x80, 0x80, 0x50) : LOOK_ACCENT);
        else if (sel && b) {
            gfx_fill_round_rect(s, seg, 3, gfx_rgba(0xFF, 0xFF, 0xFF, 0x18));
            if (!off)
                gfx_fill_round_rect(s, gfx_rect_make(seg.x + seg.w / 2 - 8, seg.y + seg.h - 3, 16,
                                                     3), 1, LOOK_ACCENT);
        } else if (i == hot)
            gfx_fill_round_rect(s, seg, b ? 3 : 6, b ? F_HOVER : LOOK_HOVER);
        uint32_t color = off ? LOOK_DISABLED : sel ? LOOK_TEXT : LOOK_TEXT_2;
        gfx_draw_text_in(s, sel ? f13b : f13, seg, labels[i], GFX_ALIGN_CENTER, color);
        if (focus && sel)
            look_focus_ring(s, seg, b ? 3 : 6);
        sx += widths[i];
    }
}

static void sheet_segmented(const char *out)
{
    static const char *const states[] = { "\"Icons\" chosen", "Pointer on \"Details\"",
                                          "Focused", "Disabled" };
    struct sheet sh;
    sheet_begin(&sh, "5-segmented", "Segmented control (2-4 choices in one bar)", states, 4, 2);
    for (int row = 0; row < 2; row++) {
        struct gfx_rect band = row_band(&sh, row, row ? "B  Fluent" : "A  Settings' today",
                                        LOOK_WINDOW);
        for (int c = 0; c < 4; c++) {
            struct gfx_rect place = cell(band, c);
            segmented(&sh.s, place.x - 20, place.y + place.h / 2, row == 1, c == 1 ? 2 : -1,
                      c == 3, c == 2);
        }
    }
    sheet_end(&sh, out);
}

/* ------------------------------------------------------------ batch 6 -- */

/* Glyphs drawn with lines (no icon files are needed for the sheets). */
static void glyph_search(struct gfx_surface *s, float cx, float cy, uint32_t c)
{
    gfx_draw_circle(s, cx - 1.5f, cy - 1.5f, 5.0f, 1.5f, c);
    gfx_draw_line_smooth(s, cx + 2.2f, cy + 2.2f, cx + 6.0f, cy + 6.0f, 1.6f, c);
}

static void glyph_eye(struct gfx_surface *s, float cx, float cy, uint32_t c)
{
    gfx_draw_line_smooth(s, cx - 8, cy, cx - 3, cy - 4.5f, 1.4f, c);
    gfx_draw_line_smooth(s, cx - 3, cy - 4.5f, cx + 3, cy - 4.5f, 1.4f, c);
    gfx_draw_line_smooth(s, cx + 3, cy - 4.5f, cx + 8, cy, 1.4f, c);
    gfx_draw_line_smooth(s, cx - 8, cy, cx - 3, cy + 4.5f, 1.4f, c);
    gfx_draw_line_smooth(s, cx - 3, cy + 4.5f, cx + 3, cy + 4.5f, 1.4f, c);
    gfx_draw_line_smooth(s, cx + 3, cy + 4.5f, cx + 8, cy, 1.4f, c);
    gfx_fill_circle(s, cx, cy, 2.2f, c);
}

static void glyph_x(struct gfx_surface *s, float cx, float cy, uint32_t c)
{
    gfx_draw_line_smooth(s, cx - 4, cy - 4, cx + 4, cy + 4, 1.4f, c);
    gfx_draw_line_smooth(s, cx - 4, cy + 4, cx + 4, cy - 4, 1.4f, c);
}

/* The decided text box (batch 1: B shape, Kovalen's colours): m_field.
 * A multi-line box: A Notepad's editing area (LOOK_EDITOR, square, no
 * edge); B the decided text box grown to several lines. */
static void multiline(struct gfx_surface *s, struct gfx_rect r, bool b, bool focused)
{
    static const char *const lines[] = { "Shopping list:", "- bread", "- apples" };
    if (!b) {
        gfx_fill_rect(s, r, LOOK_EDITOR);
        if (focused)
            look_focus_ring(s, r, 0);
    } else {
        gfx_fill_round_rect(s, r, 4, focused ? gfx_rgb(0x22, 0x22, 0x22)
                                             : gfx_rgba(0xFF, 0xFF, 0xFF, 0x0F));
        gfx_draw_round_rect(s, r, 4, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
        if (focused)
            gfx_fill_rect(s, gfx_rect_make(r.x + 1, r.y + r.h - 2, r.w - 2, 2), LOOK_ACCENT);
        else
            gfx_draw_hline(s, r.x + 2, r.y + r.h - 1, r.w - 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x8A));
    }
    for (int i = 0; i < 3; i++)
        gfx_draw_text(s, f13, r.x + 11, r.y + 8 + i * 19, lines[i], LOOK_TEXT);
    if (focused)
        gfx_draw_vline(s, r.x + 12 + gfx_text_width(f13, lines[2]), r.y + 8 + 2 * 19, 16,
                       LOOK_TEXT);
}

static void sheet_text(const char *out)
{
    static const char *const states[] = { "Normal", "Focused (typing)" };
    struct sheet sh;
    pair_begin(&sh, "6-multiline", "Multi-line text box", 120);
    struct gfx_rect a = panel(&sh, 0, "A  Notepad's editing area (darker, square, no edge)", 120,
                              LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  the decided text box, grown to several lines", 120,
                              LOOK_WINDOW);
    for (int i = 0; i < 2; i++) {
        multiline(&sh.s, gfx_rect_make(a.x + 20 + i * 225, a.y + 28, 205, 76), false, i == 1);
        multiline(&sh.s, gfx_rect_make(b.x + 20 + i * 225, b.y + 28, 205, 76), true, i == 1);
        gfx_draw_text(&sh.s, f11, a.x + 20 + i * 225, a.y + 8, states[i], LOOK_TEXT_3);
        gfx_draw_text(&sh.s, f11, b.x + 20 + i * 225, b.y + 8, states[i], LOOK_TEXT_3);
    }
    sheet_end(&sh, out);
}

static void sheet_password_search(const char *out)
{
    static const char *const states[] = { "Empty", "Typed", "Focused", "Shown (eye held)" };
    struct sheet sh;
    sheet_begin(&sh, "6-password-search", "Password box (system-owned) and search box, both on "
                "the decided text box", states, 4, 4);
    static const char *const names[] = { "A  password: dots", "B  password: dots + eye",
                                         "A  search: glass left", "B  search: glass right, x" };
    for (int row = 0; row < 4; row++) {
        struct gfx_rect band = row_band(&sh, row, names[row], LOOK_WINDOW);
        for (int c = 0; c < 4; c++) {
            struct gfx_rect place = cell(band, c);
            struct gfx_rect r = gfx_rect_make(place.x + 8, place.y + (place.h - 32) / 2,
                                              place.w - 16, 32);
            enum state st = c == 2 ? FOCUSED : NORMAL;
            if (row < 2) {
                if (c == 3 && row == 0) {
                    gfx_draw_text_in(&sh.s, f11, r, "(no eye)", GFX_ALIGN_CENTER, LOOK_TEXT_3);
                    continue;
                }
                const char *shown = c == 0 ? "" : c == 3 ? "hunter2" : " ";
                m_field(&sh.s, r, shown, "Password", st);
                if (c == 1 || c == 2) {                     /* dots over the field's text */
                    gfx_fill_rect(&sh.s, gfx_rect_make(r.x + 8, r.y + 6, 60, r.h - 10),
                                  st == FOCUSED ? gfx_rgb(0x22, 0x22, 0x22) : gfx_rgb(0x3A, 0x3A, 0x3A));
                    for (int k = 0; k < 7; k++)
                        gfx_fill_circle(&sh.s, (float)(r.x + 16 + k * 10), (float)r.y + 16.0f,
                                        3.2f, LOOK_TEXT);
                }
                if (row == 1 && c > 0)
                    glyph_eye(&sh.s, (float)(r.x + r.w - 18), (float)r.y + 16.0f,
                              c == 3 ? LOOK_TEXT : LOOK_TEXT_2);
            } else {
                bool b = row == 3;
                const char *typed = c == 0 ? "" : "notes";
                struct gfx_rect t = r;
                if (!b)
                    t = gfx_rect_make(r.x, r.y, r.w, r.h);
                m_field_no_caret = true;
                m_field(&sh.s, t, "", "", st);
                m_field_no_caret = false;
                int32_t tx = b ? r.x + 11 : r.x + 30;
                gfx_draw_text_in(&sh.s, f13, gfx_rect_make(tx, r.y, r.w - 60, r.h),
                                 typed[0] ? typed : "Search", GFX_ALIGN_LEFT,
                                 typed[0] ? LOOK_TEXT : LOOK_TEXT_3);
                if (st == FOCUSED)
                    gfx_draw_vline(&sh.s, tx + gfx_text_width(f13, typed) + 1, r.y + 8,
                                   r.h - 16, LOOK_TEXT);
                glyph_search(&sh.s, b ? (float)(r.x + r.w - 16) : (float)(r.x + 15),
                             (float)r.y + 16.0f, LOOK_TEXT_2);
                if (b && typed[0])
                    glyph_x(&sh.s, (float)(r.x + r.w - 40), (float)r.y + 16.0f, LOOK_TEXT_2);
            }
        }
    }
    sheet_end(&sh, out);
}

static void sheet_label_link_badge(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "6-label-link-badge", "Label, link and badge", 170);
    struct gfx_rect a = panel(&sh, 0, "A  from today's palette", 170, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Fluent", 170, LOOK_WINDOW);
    for (int i = 0; i < 2; i++) {
        struct gfx_rect p = i ? b : a;
        gfx_draw_text(&sh.s, f13, p.x + 20, p.y + 16, "Label: plain text", LOOK_TEXT);
        gfx_draw_text(&sh.s, f13, p.x + 200, p.y + 16, "secondary text", LOOK_TEXT_2);
        /* Links: normal and under the pointer. */
        if (i == 0) {
            gfx_draw_text(&sh.s, f13, p.x + 20, p.y + 50, "Open settings", LOOK_ACCENT_HOVER);
            int32_t w = gfx_draw_text(&sh.s, f13, p.x + 200, p.y + 50, "Open settings",
                                      gfx_rgb(0x6A, 0xAE, 0xF0));
            gfx_draw_hline(&sh.s, p.x + 200, p.y + 66, w - (p.x + 200), gfx_rgb(0x6A, 0xAE, 0xF0));
        } else {
            gfx_draw_text(&sh.s, f13, p.x + 26, p.y + 50, "Open settings", gfx_rgb(0x6A, 0xAE, 0xF0));
            struct gfx_rect hb = gfx_rect_make(p.x + 194, p.y + 44, 104, 28);
            gfx_fill_round_rect(&sh.s, hb, 4, F_HOVER);
            gfx_draw_text(&sh.s, f13, p.x + 200, p.y + 50, "Open settings",
                          gfx_rgb(0x6A, 0xAE, 0xF0));
        }
        gfx_draw_text(&sh.s, f11, p.x + 340, p.y + 52, "(hover)", LOOK_TEXT_3);
        /* Badges: a count, a dot, a status. */
        int32_t y = p.y + 100;
        gfx_draw_text(&sh.s, f13, p.x + 20, y + 4, "Updates", LOOK_TEXT);
        if (i == 0) {
            gfx_fill_round_rect(&sh.s, gfx_rect_make(p.x + 90, y + 3, 24, 18), 9, LOOK_ACCENT);
            gfx_draw_text_in(&sh.s, f11, gfx_rect_make(p.x + 90, y + 3, 24, 18), "3",
                             GFX_ALIGN_CENTER, LOOK_TEXT);
            look_badge(&sh.s, p.x + 150, y + 2, 20, LOOK_BADGE_WARNING);
            look_badge(&sh.s, p.x + 180, y + 2, 20, LOOK_BADGE_ERROR);
            look_badge(&sh.s, p.x + 210, y + 2, 20, LOOK_BADGE_INFO);
        } else {
            gfx_fill_round_rect(&sh.s, gfx_rect_make(p.x + 90, y + 5, 16, 16), 8, LOOK_ACCENT);
            gfx_draw_text_in(&sh.s, f11, gfx_rect_make(p.x + 90, y + 5, 16, 16), "3",
                             GFX_ALIGN_CENTER, LOOK_TEXT);
            gfx_fill_circle(&sh.s, (float)(p.x + 160), (float)(y + 13), 4.0f, LOOK_DANGER);
            gfx_fill_round_rect(&sh.s, gfx_rect_make(p.x + 180, y + 4, 70, 20), 4,
                                gfx_rgba(0xF0, 0xB4, 0x3C, 0x30));
            gfx_draw_text_in(&sh.s, f11, gfx_rect_make(p.x + 180, y + 4, 70, 20), "Warning",
                             GFX_ALIGN_CENTER, LOOK_WARNING);
        }
        gfx_draw_text(&sh.s, f11, p.x + 20, y + 40, i ? "a count, a dot, a status tag"
                                                     : "a count, look's round status badges",
                      LOOK_TEXT_3);
    }
    sheet_end(&sh, out);
}

/* An image (a little landscape) and the frame/group pieces. */
static void picture_fill(struct gfx_surface *s, struct gfx_rect r)
{
    gfx_fill_gradient(s, r, gfx_rgb(0x3A, 0x6E, 0xA5), gfx_rgb(0x9C, 0xC9, 0xE8), true);
    gfx_fill_circle(s, (float)(r.x + r.w - 24), (float)(r.y + 20), 9.0f, gfx_rgb(0xFF, 0xE0, 0x8A));
    for (int x = 0; x < r.w; x++) {
        int32_t h = 16 + (x * 7 % 23) / 2 + (x > r.w / 2 ? (x - r.w / 2) / 3 : (r.w / 2 - x) / 4);
        if (h > r.h)
            h = r.h;
        gfx_draw_vline(s, r.x + x, r.y + r.h - h, h, gfx_rgb(0x2E, 0x6B, 0x3C));
    }
}

static void sheet_image_group(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "6-image-separator-group", "Image box, separator, group box", 210);
    struct gfx_rect a = panel(&sh, 0, "A  square image; look's separator; a card with a "
                              "title above", 210, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  rounded image with an edge; a faint line; a titled "
                              "frame", 210, LOOK_WINDOW);
    struct gfx_rect ia = gfx_rect_make(a.x + 20, a.y + 20, 130, 90);
    picture_fill(&sh.s, ia);
    struct gfx_surface sub;
    struct gfx_rect ib = gfx_rect_make(b.x + 20, b.y + 20, 130, 90);
    gfx_surface_sub(&sh.s, ib, &sub);
    picture_fill(&sub, gfx_rect_make(0, 0, ib.w, ib.h));
    /* round the B corners by painting the panel colour outside an 8 px radius */
    for (int k = 0; k < 4; k++) {
        int32_t cx = k % 2 ? ib.x + ib.w - 8 : ib.x + 8, cy = k / 2 ? ib.y + ib.h - 8 : ib.y + 8;
        for (int32_t yy = 0; yy < 8; yy++)
            for (int32_t xx = 0; xx < 8; xx++) {
                int32_t px = k % 2 ? cx + xx : cx - 1 - xx, py = k / 2 ? cy + yy : cy - 1 - yy;
                float dx = (float)xx + 0.5f, dy = (float)yy + 0.5f;
                if (dx * dx + dy * dy > 64.0f)
                    gfx_put_pixel(&sh.s, px, py, LOOK_WINDOW);
            }
    }
    gfx_draw_round_rect(&sh.s, ib, 8, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x18));
    /* Separators. */
    look_separator(&sh.s, a.x + 20, a.y + 130, 180);
    gfx_draw_hline(&sh.s, b.x + 20, b.y + 130, 180, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
    gfx_draw_text(&sh.s, f11, a.x + 20, a.y + 138, "separator", LOOK_TEXT_3);
    gfx_draw_text(&sh.s, f11, b.x + 20, b.y + 138, "separator", LOOK_TEXT_3);
    /* Group boxes. */
    gfx_draw_text(&sh.s, f11, a.x + 230, a.y + 14, "DISPLAY", LOOK_TEXT_3);
    look_card(&sh.s, gfx_rect_make(a.x + 230, a.y + 32, 220, 120));
    gfx_draw_text(&sh.s, f13, a.x + 246, a.y + 48, "Brightness", LOOK_TEXT);
    gfx_draw_text(&sh.s, f13, a.x + 246, a.y + 80, "Night light", LOOK_TEXT);
    struct gfx_rect fb = gfx_rect_make(b.x + 230, b.y + 24, 220, 128);
    gfx_draw_round_rect(&sh.s, fb, 6, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
    gfx_fill_rect(&sh.s, gfx_rect_make(fb.x + 10, fb.y - 8, 62, 16), LOOK_WINDOW);
    gfx_draw_text(&sh.s, f13b, fb.x + 14, fb.y - 9, "Display", LOOK_TEXT);
    gfx_draw_text(&sh.s, f13, fb.x + 16, fb.y + 24, "Brightness", LOOK_TEXT);
    gfx_draw_text(&sh.s, f13, fb.x + 16, fb.y + 56, "Night light", LOOK_TEXT);
    sheet_end(&sh, out);
}

/* ------------------------------------------------------------ batch 7 -- */

/* A chevron that points right (closed) or down (open), System Monitor's
 * way (sysmon/view_sensors.c). */
static void tree_chevron(struct gfx_surface *s, float cx, float cy, bool open, uint32_t c)
{
    look_chevron(s, cx, cy, open ? 1 : 3, c);
}

static void folder_glyph(struct gfx_surface *s, int32_t x, int32_t cy, uint32_t c)
{
    gfx_fill_round_rect(s, gfx_rect_make(x, cy - 5, 16, 11), 2, c);
    gfx_fill_round_rect(s, gfx_rect_make(x, cy - 7, 7, 4), 1, c);
}

/* A tree: A today's (rows of the decided list, a chevron, 16 px indent);
 * B Fluent's (the same rows plus faint guide lines down each level). */
static void tree(struct gfx_surface *s, struct gfx_rect p, bool b)
{
    struct node { int level; bool folder, open; const char *name; } nodes[] = {
        { 0, true, true, "Home" }, { 1, true, true, "Documents" }, { 2, false, false, "notes.txt" },
        { 2, false, false, "plan.odt" }, { 1, true, false, "Music" }, { 1, true, false, "Photos" },
        { 0, true, false, "Computer" } };
    int32_t y = p.y + 12;
    for (size_t i = 0; i < sizeof nodes / sizeof nodes[0]; i++, y += 28) {
        struct gfx_rect row = gfx_rect_make(p.x + 12, y, p.w - 24, 28);
        if (i == 2)
            gfx_fill_round_rect(s, row, 5, gfx_rgba(0x2D, 0x7D, 0xD2, 0x70));
        else if (i == 4)
            look_hover(s, row, 5, LOOK_HOT);
        int32_t x = row.x + 8 + nodes[i].level * 18;
        if (b)
            for (int l = 1; l <= nodes[i].level; l++)
                gfx_draw_vline(s, row.x + 8 + (l - 1) * 18 + 6, y, 28,
                               gfx_rgba(0xFF, 0xFF, 0xFF, 0x18));
        if (nodes[i].folder)
            tree_chevron(s, (float)x + 6.0f, (float)y + 14.0f, nodes[i].open, LOOK_TEXT_2);
        x += 16;
        if (nodes[i].folder)
            folder_glyph(s, x, y + 14, gfx_rgb(0xE8, 0xB8, 0x4A));
        else
            gfx_draw_round_rect(s, gfx_rect_make(x + 2, y + 6, 12, 16), 2, 1, LOOK_TEXT_2);
        gfx_draw_text_in(s, f13, gfx_rect_make(x + 24, y, row.w, 28), nodes[i].name,
                         GFX_ALIGN_LEFT, LOOK_TEXT);
    }
}

static void sheet_tree(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "7-tree", "Tree view (\"notes.txt\" chosen, the pointer on \"Music\")", 220);
    struct gfx_rect a = panel(&sh, 0, "A  today's rows and chevrons (System Monitor's sensors)",
                              220, LOOK_SIDEBAR);
    struct gfx_rect b = panel(&sh, 1, "B  the same, with faint guide lines per level", 220,
                              LOOK_SIDEBAR);
    tree(&sh.s, a, false);
    tree(&sh.s, b, true);
    sheet_end(&sh, out);
}

/* An editable data grid: a header, rows, one cell being edited. A: the
 * decided table (no grid lines), the edited cell a decided text box;
 * B: grid lines between cells and a focused-cell outline. */
static void grid(struct gfx_surface *s, struct gfx_rect p, bool b)
{
    static const char *const heads[] = { "Name", "Quantity", "Price" };
    static const char *const cells[4][3] = { { "Bread", "2", "1.90" }, { "Apples", "6", "3.20" },
                                             { "Milk", "1", "0.99" }, { "Tea", "1", "4.50" } };
    int32_t cw[] = { 180, 110, 110 }, x0 = p.x + 20, y = p.y + 14;
    int32_t x = x0;
    for (int c = 0; c < 3; c++) {
        head_a_label(s, gfx_rect_make(x, y, cw[c], 28), c == 0 ? H_SORTED : H_NORMAL, heads[c]);
        x += cw[c];
    }
    y += 28;
    for (int r = 0; r < 4; r++, y += 28) {
        struct gfx_rect row = gfx_rect_make(x0, y, cw[0] + cw[1] + cw[2], 28);
        if (r == 1 && !b)
            gfx_fill_round_rect(s, row, 5, gfx_rgba(0x2D, 0x7D, 0xD2, 0x70));
        if (b && r == 1)
            gfx_fill_rect(s, row, gfx_rgba(0xFF, 0xFF, 0xFF, 0x0C));
        x = x0;
        for (int c = 0; c < 3; c++) {
            struct gfx_rect cell_r = gfx_rect_make(x, y, cw[c], 28);
            if (b)
                gfx_draw_rect(s, cell_r, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
            bool editing = r == 2 && c == 1;
            if (editing) {
                m_field(s, gfx_rect_make(x + 2, y + 1, cw[c] - 4, 26), "1", "", FOCUSED);
            } else {
                gfx_draw_text_in(s, f13, gfx_rect_make(x + 10, y, cw[c] - 20, 28), cells[r][c],
                                 c == 0 ? GFX_ALIGN_LEFT : GFX_ALIGN_RIGHT, LOOK_TEXT);
            }
            if (b && r == 1 && c == 2)
                gfx_draw_rect(s, cell_r, 2, LOOK_ACCENT);
            x += cw[c];
        }
    }
}

static void sheet_grid(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "7-data-grid", "Data grid with editable cells (row 2 chosen, a quantity "
               "being typed)", 190);
    struct gfx_rect a = panel(&sh, 0, "A  the decided table: rows, no grid lines", 190,
                              LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  grid lines, the current cell outlined", 190,
                              LOOK_WINDOW);
    grid(&sh.s, a, false);
    grid(&sh.s, b, true);
    sheet_end(&sh, out);
}

/* Tiles: A Files' icon view (selected accent at 0xB0, 8 px); B a card per
 * tile with a faint face, the selected one ringed with the accent. */
static void sheet_tiles(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "7-tiles", "Grid of icons or tiles (the 2nd chosen, the 3rd under the "
               "pointer)", 150);
    struct gfx_rect a = panel(&sh, 0, "A  Files' icon view", 150, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  tiles as faint cards, the chosen one ringed", 150,
                              LOOK_WINDOW);
    static const char *const names[] = { "Documents", "Music", "Photos", "notes.txt" };
    for (int i = 0; i < 4; i++) {
        struct gfx_rect ta = gfx_rect_make(a.x + 14 + i * 112, a.y + 20, 104, 100);
        struct gfx_rect tb = gfx_rect_make(b.x + 14 + i * 112, b.y + 20, 104, 100);
        if (i == 1)
            gfx_fill_round_rect(&sh.s, ta, 8, gfx_rgba(0x2D, 0x7D, 0xD2, 0xB0));
        else if (i == 2)
            look_hover(&sh.s, ta, 8, LOOK_HOT);
        gfx_fill_round_rect(&sh.s, tb, 6, i == 2 ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x14)
                                                 : gfx_rgba(0xFF, 0xFF, 0xFF, 0x09));
        gfx_draw_round_rect(&sh.s, tb, 6, i == 1 ? 2 : 1,
                            i == 1 ? LOOK_ACCENT : gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
        for (int k = 0; k < 2; k++) {
            struct gfx_rect t = k ? tb : ta;
            if (i < 3) {
                gfx_fill_round_rect(&sh.s, gfx_rect_make(t.x + 30, t.y + 22, 44, 32), 4,
                                    gfx_rgb(0xE8, 0xB8, 0x4A));
                gfx_fill_round_rect(&sh.s, gfx_rect_make(t.x + 30, t.y + 17, 18, 8), 2,
                                    gfx_rgb(0xE8, 0xB8, 0x4A));
            } else {
                gfx_fill_round_rect(&sh.s, gfx_rect_make(t.x + 36, t.y + 14, 32, 42), 3,
                                    gfx_rgb(0xDD, 0xE6, 0xF2));
            }
            gfx_draw_text_in(&sh.s, f13, gfx_rect_make(t.x, t.y + 64, t.w, 22), names[i],
                             GFX_ALIGN_CENTER, LOOK_TEXT);
        }
    }
    sheet_end(&sh, out);
}

/* Calendar month cells and event chips: A the Calendar app's
 * (calendar/views.c); B rounded cells with gaps, chips with a colour bar. */
static void month_cells(struct gfx_surface *s, struct gfx_rect p, bool b)
{
    const uint32_t ev[] = { gfx_rgb(0x36, 0x89, 0xE6), gfx_rgb(0x68, 0xB7, 0x23),
                            gfx_rgb(0xF3, 0x73, 0x29), gfx_rgb(0xA5, 0x6D, 0xE2) };
    int32_t cw = 62, ch = 78, gx = p.x + 12, gy = p.y + 26;
    static const char *const wd[] = { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
    for (int i = 0; i < 7; i++)
        gfx_draw_text_in(s, f11, gfx_rect_make(gx + i * cw, p.y + 4, cw, 20), wd[i],
                         GFX_ALIGN_CENTER, i >= 5 ? LOOK_TEXT_3 : LOOK_TEXT_2);
    for (int cell_i = 0; cell_i < 14; cell_i++) {
        int day = 14 + cell_i;
        struct gfx_rect r = gfx_rect_make(gx + (cell_i % 7) * cw, gy + (cell_i / 7) * ch, cw, ch);
        bool we = cell_i % 7 >= 5, today = day == 16, sel = day == 22;
        if (!b) {
            if (we)
                gfx_fill_rect(s, r, gfx_rgba(0, 0, 0, 0x22));
            gfx_draw_rect(s, r, 1, gfx_rgba(0x80, 0x80, 0x80, 0x28));
            if (sel) {
                gfx_fill_round_rect(s, gfx_rect_inset(r, 2), 6, gfx_rgba(0xFF, 0xFF, 0xFF, 0x10));
                gfx_draw_round_rect(s, gfx_rect_inset(r, 2), 6, 1, LOOK_ACCENT);
            }
        } else {
            struct gfx_rect in = gfx_rect_inset(r, 2);
            gfx_fill_round_rect(s, in, 6, we ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x05)
                                             : gfx_rgba(0xFF, 0xFF, 0xFF, 0x0A));
            if (sel)
                gfx_draw_round_rect(s, in, 6, 2, LOOK_ACCENT);
        }
        char num[4];
        snprintf(num, sizeof num, "%d", day);
        struct gfx_rect nr = gfx_rect_make(r.x + 6, r.y + 5, 24, 22);
        if (today) {
            gfx_fill_circle(s, (float)nr.x + 12.0f, (float)nr.y + 11.0f, 11.0f, LOOK_ACCENT);
            gfx_draw_text_in(s, f13b, nr, num, GFX_ALIGN_CENTER, LOOK_TEXT);
        } else {
            gfx_draw_text_in(s, f13, nr, num, GFX_ALIGN_CENTER, we ? LOOK_TEXT_2 : LOOK_TEXT);
        }
        /* Chips: an all-day one on the 16th, timed ones on the 17th and 22nd. */
        struct chip { int day; bool all; int color; const char *text; } chips[] = {
            { 16, true, 2, "Release" }, { 17, false, 0, "09:00 Plan" }, { 22, false, 1, "13:00 Ana" },
            { 22, false, 3, "16:00 Rev" } };
        int k = 0;
        for (size_t j = 0; j < sizeof chips / sizeof chips[0]; j++) {
            if (chips[j].day != day)
                continue;
            struct gfx_rect c = gfx_rect_make(r.x + 4, r.y + 30 + k * 20, r.w - 8, 18);
            uint32_t col = ev[chips[j].color];
            if (!b) {
                if (chips[j].all) {
                    gfx_fill_round_rect(s, c, 4, gfx_with_alpha(col, 0xD0));
                    gfx_draw_text_in(s, f11, gfx_rect_make(c.x + 6, c.y, c.w - 8, c.h),
                                     chips[j].text, GFX_ALIGN_LEFT, LOOK_TEXT);
                } else {
                    gfx_fill_circle(s, (float)c.x + 7.0f, (float)c.y + 9.0f, 3.5f, col);
                    gfx_draw_text_in(s, f11, gfx_rect_make(c.x + 14, c.y, c.w - 14, c.h),
                                     chips[j].text, GFX_ALIGN_LEFT, LOOK_TEXT_2);
                }
            } else {
                gfx_fill_round_rect(s, c, 4, gfx_with_alpha(col, chips[j].all ? 0x70 : 0x30));
                gfx_fill_round_rect(s, gfx_rect_make(c.x, c.y, 3, c.h), 1, col);
                gfx_draw_text_in(s, f11, gfx_rect_make(c.x + 7, c.y, c.w - 8, c.h),
                                 chips[j].text, GFX_ALIGN_LEFT, LOOK_TEXT);
            }
            k++;
        }
    }
}

static void sheet_month_cells(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "7-calendar-cells", "Calendar app: month cells and event chips (today the "
               "16th, the 22nd chosen)", 200);
    struct gfx_rect a = panel(&sh, 0, "A  the Calendar app today", 200, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  rounded cells with gaps, chips with a colour bar", 200,
                              LOOK_WINDOW);
    month_cells(&sh.s, a, false);
    month_cells(&sh.s, b, true);
    sheet_end(&sh, out);
}

/* Breadcrumb: A Files' path bar (a field, 8 px, crumbs with chevrons,
 * the last bold); B Fluent's BreadcrumbBar (no field, just the crumbs). */
static void crumbs(struct gfx_surface *s, struct gfx_rect bar, bool b)
{
    static const char *const parts[] = { "Home", "Documents", "Letters" };
    if (!b) {
        gfx_fill_round_rect(s, bar, 8, LOOK_FIELD);
        gfx_draw_round_rect(s, bar, 8, 1, LOOK_FIELD_BORDER);
    }
    int32_t x = bar.x + 4;
    for (int i = 0; i < 3; i++) {
        bool last = i == 2;
        const struct gfx_font *f = last ? f13b : f13;
        int32_t w = gfx_text_width(f, parts[i]) + 20;
        struct gfx_rect c = gfx_rect_make(x, bar.y + 3, w, bar.h - 6);
        if (i == 1)
            gfx_fill_round_rect(s, c, b ? 4 : 6, b ? F_HOVER : LOOK_HOVER);
        gfx_draw_text_in(s, f, c, parts[i], GFX_ALIGN_CENTER, last ? LOOK_TEXT : LOOK_TEXT_2);
        x += w;
        if (!last) {
            look_chevron(s, (float)x + 7.0f, (float)bar.y + (float)bar.h / 2.0f, 3, LOOK_TEXT_3);
            x += 14;
        }
    }
}

/* Expander: A a header row with a chevron at the left (System Monitor's
 * groups), content indented under it; B Fluent's: a card header with the
 * chevron at the right, the content in a panel joined below. */
static void expander(struct gfx_surface *s, struct gfx_rect p, bool b)
{
    if (!b) {
        struct gfx_rect h = gfx_rect_make(p.x + 14, p.y, p.w - 28, 30);
        tree_chevron(s, (float)h.x + 10.0f, (float)h.y + 15.0f, true, LOOK_TEXT_2);
        gfx_draw_text_in(s, f13b, gfx_rect_make(h.x + 24, h.y, h.w, h.h), "Advanced",
                         GFX_ALIGN_LEFT, LOOK_TEXT);
        gfx_draw_text(s, f13, h.x + 24, h.y + 38, "Proxy server", LOOK_TEXT_2);
        gfx_draw_text(s, f13, h.x + 24, h.y + 62, "MTU", LOOK_TEXT_2);
        struct gfx_rect h2 = gfx_rect_make(p.x + 14, p.y + 90, p.w - 28, 30);
        look_hover(s, h2, 5, LOOK_HOT);
        tree_chevron(s, (float)h2.x + 10.0f, (float)h2.y + 15.0f, false, LOOK_TEXT_2);
        gfx_draw_text_in(s, f13b, gfx_rect_make(h2.x + 24, h2.y, h2.w, h2.h), "Diagnostics",
                         GFX_ALIGN_LEFT, LOOK_TEXT);
    } else {
        struct gfx_rect h = gfx_rect_make(p.x + 14, p.y, p.w - 28, 40);
        gfx_fill_round_rect(s, gfx_rect_make(h.x, h.y, h.w, 112), 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x06));
        gfx_fill_round_rect(s, h, 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x0F));
        gfx_draw_round_rect(s, gfx_rect_make(h.x, h.y, h.w, 112), 4, 1,
                            gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
        gfx_draw_text_in(s, f13, gfx_rect_make(h.x + 14, h.y, h.w, h.h), "Advanced",
                         GFX_ALIGN_LEFT, LOOK_TEXT);
        look_chevron(s, (float)(h.x + h.w - 18), (float)h.y + 20.0f, 0, LOOK_TEXT_2);
        gfx_draw_text(s, f13, h.x + 14, h.y + 52, "Proxy server", LOOK_TEXT_2);
        gfx_draw_text(s, f13, h.x + 14, h.y + 78, "MTU", LOOK_TEXT_2);
        struct gfx_rect h2 = gfx_rect_make(p.x + 14, p.y + 120, p.w - 28, 40);
        gfx_fill_round_rect(s, h2, 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x16));
        gfx_draw_round_rect(s, h2, 4, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
        gfx_draw_text_in(s, f13, gfx_rect_make(h2.x + 14, h2.y, h2.w, h2.h), "Diagnostics",
                         GFX_ALIGN_LEFT, LOOK_TEXT);
        look_chevron(s, (float)(h2.x + h2.w - 18), (float)h2.y + 20.0f, 1, LOOK_TEXT_2);
    }
}

static void sheet_crumbs_expander(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "7-breadcrumb-expander", "Breadcrumb path (pointer on \"Documents\") and "
               "expander (one open, one closed under the pointer)", 240);
    struct gfx_rect a = panel(&sh, 0, "A  Files' path bar; System Monitor's groups", 240,
                              LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Fluent: bare crumbs; card-style expanders", 240,
                              LOOK_WINDOW);
    crumbs(&sh.s, gfx_rect_make(a.x + 14, a.y + 14, 300, 32), false);
    crumbs(&sh.s, gfx_rect_make(b.x + 14, b.y + 14, 300, 32), true);
    expander(&sh.s, gfx_rect_make(a.x, a.y + 66, a.w, 170), false);
    expander(&sh.s, gfx_rect_make(b.x, b.y + 62, b.w, 170), true);
    sheet_end(&sh, out);
}

/* ------------------------------------------------------------ batch 8 -- */

static const int wave[] = { 22, 30, 26, 41, 38, 55, 47, 60, 52, 66, 58, 44, 49, 37, 42, 35,
                            48, 63, 70, 61, 54, 59, 45, 40 };

/* A line graph of one resource (CPU, the decided cyan). A: Task Manager's
 * (grid lines, the line over a flat translucent fill, in a card); B:
 * Argus's (no grid, a smooth curve over a fill that fades out, the big
 * number above). */
static void line_graph(struct gfx_surface *s, struct gfx_rect p, bool b)
{
    uint32_t cpu = gfx_rgb(0x46, 0xCF, 0xF4);
    struct gfx_rect g = gfx_rect_make(p.x + 20, p.y + 50, p.w - 40, 110);
    if (!b) {
        look_card(s, gfx_rect_make(p.x + 10, p.y + 8, p.w - 20, 166));
        gfx_draw_text(s, f13b, p.x + 22, p.y + 18, "CPU", LOOK_TEXT);
        gfx_draw_text(s, f13, p.x + p.w - 70, p.y + 18, "35 %", LOOK_TEXT_2);
        for (int k = 0; k <= 4; k++)
            gfx_draw_hline(s, g.x, g.y + k * g.h / 4, g.w, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
        gfx_draw_rect(s, g, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
    } else {
        gfx_draw_text(s, f11, p.x + 22, p.y + 12, "CPU", LOOK_TEXT_3);
        gfx_draw_text(s, gfx_font_get(GFX_FONT_SANS_BOLD, 28), p.x + 22, p.y + 24 - 2, "35 %",
                      LOOK_TEXT);
    }
    int n = (int)(sizeof wave / sizeof wave[0]);
    for (int i = 0; i < n - 1; i++) {
        float x0 = (float)g.x + (float)i * (float)g.w / (float)(n - 1);
        float x1 = (float)g.x + (float)(i + 1) * (float)g.w / (float)(n - 1);
        float y0 = (float)(g.y + g.h) - (float)wave[i] * (float)g.h / 80.0f;
        float y1 = (float)(g.y + g.h) - (float)wave[i + 1] * (float)g.h / 80.0f;
        for (int x = (int)x0; x < (int)x1; x++) {
            float t = ((float)x - x0) / (x1 - x0);
            int32_t top = (int32_t)(y0 + (y1 - y0) * t);
            if (!b) {
                gfx_draw_vline(s, x, top, g.y + g.h - top, gfx_with_alpha(cpu, 0x30));
            } else {
                for (int32_t y = top; y < g.y + g.h; y++) {
                    uint32_t a = (uint32_t)(0x50 - 0x50 * (y - top) / (g.y + g.h - top + 1));
                    gfx_put_pixel(s, x, y, gfx_with_alpha(cpu, a));
                }
            }
        }
        gfx_draw_line_smooth(s, x0, y0, x1, y1, b ? 2.0f : 1.6f, cpu);
    }
}

static void bar_graph(struct gfx_surface *s, struct gfx_rect p, bool b)
{
    static const int vals[] = { 40, 65, 30, 80, 55, 20, 70 };
    static const char *const days[] = { "M", "T", "W", "T", "F", "S", "S" };
    uint32_t disk = gfx_rgb(0xF4, 0xB4, 0x46);
    int32_t base = p.y + p.h - 26, bw = b ? 26 : 30, gap = b ? 22 : 18;
    if (!b)
        gfx_draw_hline(s, p.x + 20, base, 7 * (bw + gap), gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
    for (int i = 0; i < 7; i++) {
        int32_t h = vals[i] * (p.h - 50) / 100, x = p.x + 24 + i * (bw + gap);
        struct gfx_rect bar = gfx_rect_make(x, base - h, bw, h);
        if (!b)
            gfx_fill_rect(s, bar, gfx_with_alpha(disk, i == 3 ? 0xFF : 0xC0));
        else
            gfx_fill_round_rect(s, bar, 6, gfx_with_alpha(disk, i == 3 ? 0xFF : 0x90));
        gfx_draw_text_in(s, f11, gfx_rect_make(x, base + 4, bw, 16), days[i], GFX_ALIGN_CENTER,
                         LOOK_TEXT_3);
        if (b && i == 3) {
            char v[8];
            snprintf(v, sizeof v, "%d", vals[i]);
            gfx_draw_text_in(s, f11, gfx_rect_make(x - 4, base - h - 18, bw + 8, 16), v,
                             GFX_ALIGN_CENTER, LOOK_TEXT);
        }
    }
}

static void sheet_graphs(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "8-graphs", "Graphs in the decided resource colours (line: CPU; bars: "
               "disk, the 4th day under the pointer)", 330);
    struct gfx_rect a = panel(&sh, 0, "A  Task Manager's: grid lines, a flat fill, in a card",
                              330, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Argus's: no grid, a fading fill, the big number", 330,
                              LOOK_WINDOW);
    line_graph(&sh.s, a, false);
    line_graph(&sh.s, b, true);
    bar_graph(&sh.s, gfx_rect_make(a.x, a.y + 180, a.w, 150), false);
    bar_graph(&sh.s, gfx_rect_make(b.x, b.y + 180, b.w, 150), true);
    sheet_end(&sh, out);
}

/* Busy spinner: A a ring with an accent arc (look's stroke widths); B
 * Fluent's ProgressRing: a thin accent arc alone, no track. */
static void arc(struct gfx_surface *s, float cx, float cy, float r, float from, float to,
                float width, uint32_t c)
{
    for (float a = from; a < to; a += 0.08f)
        gfx_draw_line_smooth(s, cx + r * cosf(a), cy + r * sinf(a), cx + r * cosf(a + 0.08f),
                             cy + r * sinf(a + 0.08f), width, c);
}

static void sheet_feedback(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "8-spinner-infobar-toast", "Busy spinner, info bar (a warning) and "
               "notification toast", 300);
    struct gfx_rect a = panel(&sh, 0, "A  from today's parts; Calendar's banner; the desktop's "
                              "toast", 300, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Fluent's ring, InfoBar and toast", 300, LOOK_WINDOW);
    /* Spinners (one frame of the turning arc). */
    gfx_draw_circle(&sh.s, (float)(a.x + 40), (float)(a.y + 34), 12.0f, 3.0f,
                    gfx_rgba(0xFF, 0xFF, 0xFF, 0x20));
    arc(&sh.s, (float)(a.x + 40), (float)(a.y + 34), 12.0f, -1.6f, 0.5f, 3.0f, LOOK_ACCENT);
    gfx_draw_text(&sh.s, f13, a.x + 64, a.y + 26, "Looking for disks...", LOOK_TEXT_2);
    arc(&sh.s, (float)(b.x + 40), (float)(b.y + 34), 12.0f, -1.6f, 1.2f, 2.0f, LOOK_ACCENT);
    gfx_draw_text(&sh.s, f13, b.x + 64, b.y + 26, "Looking for disks...", LOOK_TEXT_2);
    /* Info bars. */
    struct gfx_rect ia = gfx_rect_make(a.x, a.y + 70, a.w, 30);
    gfx_fill_rect(&sh.s, ia, gfx_mix(LOOK_WARNING, LOOK_WINDOW, 0x40));
    look_separator(&sh.s, ia.x, ia.y, ia.w);
    gfx_draw_text_in(&sh.s, f13, gfx_rect_make(ia.x + 14, ia.y, ia.w - 60, ia.h),
                     "2 lines of events.txt couldn't be read.", GFX_ALIGN_LEFT, LOOK_TEXT);
    glyph_x(&sh.s, (float)(ia.x + ia.w - 24), (float)ia.y + 15.0f, LOOK_TEXT);
    struct gfx_rect ib = gfx_rect_make(b.x + 14, b.y + 66, b.w - 28, 48);
    gfx_fill_round_rect(&sh.s, ib, 4, gfx_mix(LOOK_WARNING, LOOK_WINDOW, 0x30));
    gfx_draw_round_rect(&sh.s, ib, 4, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x12));
    look_badge(&sh.s, ib.x + 12, ib.y + 14, 20, LOOK_BADGE_WARNING);
    gfx_draw_text(&sh.s, f13b, ib.x + 42, ib.y + 8, "Some events weren't read", LOOK_TEXT);
    gfx_draw_text(&sh.s, f13, ib.x + 42, ib.y + 26, "2 lines of events.txt; kept aside.",
                  LOOK_TEXT_2);
    glyph_x(&sh.s, (float)(ib.x + ib.w - 18), (float)ib.y + 16.0f, LOOK_TEXT_2);
    /* Toasts. */
    struct gfx_rect ta = gfx_rect_make(a.x + 90, a.y + 150, 300, 76);
    gfx_draw_shadow(&sh.s, ta, 10, 14, gfx_rgba(0, 0, 0, 0x80));
    look_flyout(&sh.s, ta, 10);
    gfx_fill_round_rect(&sh.s, gfx_rect_make(ta.x + 14, ta.y + 14, 32, 32), 8, LOOK_ACCENT);
    gfx_draw_text(&sh.s, f13b, ta.x + 58, ta.y + 14, "Download finished", LOOK_TEXT);
    gfx_draw_text(&sh.s, f13, ta.x + 58, ta.y + 34, "notes.txt is in Downloads.", LOOK_TEXT_2);
    gfx_draw_text(&sh.s, f11, ta.x + ta.w - 46, ta.y + 15, "14:30", LOOK_TEXT_3);
    struct gfx_rect tb = gfx_rect_make(b.x + 90, b.y + 150, 300, 96);
    gfx_draw_shadow(&sh.s, gfx_rect_make(tb.x, tb.y + 4, tb.w, tb.h), 8, 16, gfx_rgba(0, 0, 0, 0x90));
    gfx_fill_round_rect(&sh.s, tb, 8, gfx_rgb(0x2C, 0x2C, 0x2C));
    gfx_draw_round_rect(&sh.s, tb, 8, 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x14));
    gfx_fill_round_rect(&sh.s, gfx_rect_make(tb.x + 14, tb.y + 12, 16, 16), 4, LOOK_ACCENT);
    gfx_draw_text(&sh.s, f11, tb.x + 38, tb.y + 13, "Fetch", LOOK_TEXT_2);
    glyph_x(&sh.s, (float)(tb.x + tb.w - 18), (float)tb.y + 20.0f, LOOK_TEXT_2);
    gfx_draw_text(&sh.s, f13b, tb.x + 14, tb.y + 38, "Download finished", LOOK_TEXT);
    gfx_draw_text(&sh.s, f13, tb.x + 14, tb.y + 60, "notes.txt is in Downloads.", LOOK_TEXT_2);
    sheet_end(&sh, out);
}

/* Splitter and empty page. */
static void sheet_layout(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "8-splitter-empty", "Splitter (two panes; the right one under the pointer) "
               "and an empty page", 300);
    struct gfx_rect a = panel(&sh, 0, "A  a line that shows a grip under the pointer; Files' "
                              "empty page", 300, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  Fluent: a wider accent bar under the pointer; a "
                              "smaller note with a button", 300, LOOK_WINDOW);
    for (int i = 0; i < 2; i++) {
        struct gfx_rect p = i ? b : a;
        struct gfx_rect left = gfx_rect_make(p.x, p.y, 150, 120);
        gfx_fill_rect(&sh.s, left, LOOK_SIDEBAR);
        int32_t sx = left.x + left.w;
        gfx_draw_vline(&sh.s, sx, p.y, 120, LOOK_SEPARATOR);
        if (!i) {
            look_hover(&sh.s, gfx_rect_make(sx - 4, p.y + 40, 9, 40), 4, LOOK_HOT);
            for (int k = 0; k < 3; k++)
                gfx_fill_circle(&sh.s, (float)sx + 0.5f, (float)(p.y + 52 + k * 8), 1.5f,
                                LOOK_TEXT_2);
        } else {
            gfx_fill_round_rect(&sh.s, gfx_rect_make(sx - 2, p.y + 30, 4, 60), 2, LOOK_ACCENT);
        }
        gfx_draw_text(&sh.s, f11, left.x + 12, left.y + 10, "left pane", LOOK_TEXT_3);
        gfx_draw_text(&sh.s, f11, sx + 12, left.y + 10, "right pane", LOOK_TEXT_3);
        /* Empty page under the splitter demo. */
        int32_t cx = p.x + p.w / 2, cy = p.y + 190;
        if (!i) {
            folder_glyph(&sh.s, cx - 8, cy - 22, gfx_rgb(0x55, 0x55, 0x58));
            gfx_fill_round_rect(&sh.s, gfx_rect_make(cx - 28, cy - 34, 56, 40), 6,
                                gfx_rgb(0x55, 0x55, 0x58));
            gfx_fill_round_rect(&sh.s, gfx_rect_make(cx - 28, cy - 40, 24, 10), 3,
                                gfx_rgb(0x55, 0x55, 0x58));
            gfx_draw_text_in(&sh.s, f16b, gfx_rect_make(p.x, cy + 14, p.w, 24),
                             "This folder is empty", GFX_ALIGN_CENTER, LOOK_TEXT_2);
            gfx_draw_text_in(&sh.s, f13, gfx_rect_make(p.x, cy + 40, p.w, 20),
                             "Drop files here, or use New.", GFX_ALIGN_CENTER, LOOK_TEXT_3);
        } else {
            gfx_fill_round_rect(&sh.s, gfx_rect_make(cx - 16, cy - 22, 32, 24), 4,
                                gfx_rgb(0x55, 0x55, 0x58));
            gfx_draw_text_in(&sh.s, f13b, gfx_rect_make(p.x, cy + 8, p.w, 20),
                             "This folder is empty", GFX_ALIGN_CENTER, LOOK_TEXT);
            gfx_draw_text_in(&sh.s, f13, gfx_rect_make(p.x, cy + 30, p.w, 20),
                             "Drop files here, or create one.", GFX_ALIGN_CENTER, LOOK_TEXT_2);
            look_button(&sh.s, gfx_rect_make(cx - 50, cy + 58, 100, LOOK_BUTTON_H), "New file",
                        LOOK_BUTTON_NORMAL, 0);
        }
    }
    sheet_end(&sh, out);
}

/* ------------------------------------------------------------ batch 9 -- */

/* System Monitor's status card (sysmon/view_diagnostics.c): a card with a
 * 4 px bar of the status colour at the left, a round mark, an area tag, a
 * bold title and the detail. Included as it is (the owner's request). */
static void status_card(struct gfx_surface *s, struct gfx_rect r, uint32_t color, int mark,
                        const char *area, const char *title, const char *detail)
{
    look_card(s, r);
    gfx_fill_round_rect(s, gfx_rect_make(r.x + 1, r.y + 1, 4, r.h - 2), 2, color);
    float cx = (float)r.x + 30.5f, cy = (float)r.y + 22.5f;
    gfx_fill_circle(s, cx, cy, 10.0f, gfx_with_alpha(color, 0x40));
    if (mark == 0) {
        gfx_draw_line_smooth(s, cx - 5, cy, cx - 1.5f, cy + 3.5f, 1.8f, color);
        gfx_draw_line_smooth(s, cx - 1.5f, cy + 3.5f, cx + 5, cy - 4, 1.8f, color);
    } else if (mark == 1) {
        gfx_draw_line_smooth(s, cx, cy - 5.5f, cx, cy + 1.5f, 2.0f, color);
        gfx_fill_circle(s, cx, cy + 5, 1.3f, color);
    } else {
        gfx_fill_circle(s, cx, cy - 5, 1.3f, color);
        gfx_draw_line_smooth(s, cx, cy - 1.5f, cx, cy + 5.5f, 2.0f, color);
    }
    int32_t tx = r.x + 52, aw = gfx_text_width(f11, area) + 16;
    struct gfx_rect pill = gfx_rect_make(tx, r.y + 12, aw, 18);
    gfx_fill_round_rect(s, pill, 9, gfx_rgba(0xFF, 0xFF, 0xFF, 0x14));
    gfx_draw_text_in(s, f11, pill, area, GFX_ALIGN_CENTER, LOOK_TEXT_2);
    gfx_draw_text(s, f13b, tx + aw + 8, r.y + 12, title, LOOK_TEXT);
    gfx_draw_text(s, f13, tx, r.y + 34, detail, LOOK_TEXT_2);
}

static void sheet_status_cards(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "9-status-card", "Status card (System Monitor's Diagnostics), included as "
               "it is", 150);
    struct gfx_rect a = panel(&sh, 0, "A problem and something to look at", 150, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "Information and all good", 150, LOOK_WINDOW);
    status_card(&sh.s, gfx_rect_make(a.x + 12, a.y + 10, a.w - 24, 62), LOOK_DANGER, 1, "Disk",
                "Writes keep failing", "usb1 is read-only now; nothing was lost.");
    status_card(&sh.s, gfx_rect_make(a.x + 12, a.y + 80, a.w - 24, 62), LOOK_WARNING, 1,
                "Battery", "Worn: 61 % of its design", "Expect shorter time on battery.");
    status_card(&sh.s, gfx_rect_make(b.x + 12, b.y + 10, b.w - 24, 62), LOOK_ACCENT, 2,
                "Firmware", "BIOS G8CN17WW", "Released 2023; no newer one is known.");
    status_card(&sh.s, gfx_rect_make(b.x + 12, b.y + 80, b.w - 24, 62), LOOK_GOOD, 0, "Memory",
                "No errors", "16 GB, all of it in use by Kovalen.");
    sheet_end(&sh, out);
}

/* A tabbed control: tabs with their page. A the decided tabs above a card;
 * B browser-style tabs joined to the page, each closable, a "+". */
static void sheet_tabview(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "9-tab-view", "Tabbed control (tabs with their page; \"Details\" shown, "
               "the pointer on \"Files\")", 190);
    struct gfx_rect a = panel(&sh, 0, "A  the decided tabs over a card", 190, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "B  tabs joined to their page, closable", 190,
                              LOOK_WINDOW);
    static const char *const tabs[] = { "General", "Details", "Files" };
    for (int i = 0; i < 3; i++)
        look_tab(&sh.s, gfx_rect_make(a.x + 16 + i * 96, a.y + 12, 90, 32), tabs[i],
                 i == 1 ? LOOK_ON : i == 2 ? LOOK_HOT : 0);
    look_card(&sh.s, gfx_rect_make(a.x + 16, a.y + 54, a.w - 32, 120));
    gfx_draw_text(&sh.s, f13, a.x + 32, a.y + 70, "The Details page.", LOOK_TEXT_2);
    /* B: the page a shade lighter, the chosen tab the same shade and open
     * into it; others flat with a hover face; x on each, + at the end. */
    struct gfx_rect page = gfx_rect_make(b.x + 16, b.y + 50, b.w - 32, 124);
    gfx_fill_round_rect(&sh.s, page, 6, gfx_rgb(0x33, 0x33, 0x33));
    int32_t x = b.x + 16;
    for (int i = 0; i < 3; i++) {
        struct gfx_rect t = gfx_rect_make(x, b.y + 16, 110, 34);
        if (i == 1)
            gfx_fill_round_rect(&sh.s, gfx_rect_make(t.x, t.y, t.w, t.h + 8), 6,
                                gfx_rgb(0x33, 0x33, 0x33));
        else if (i == 2)
            gfx_fill_round_rect(&sh.s, gfx_rect_make(t.x + 2, t.y + 3, t.w - 4, t.h - 6), 4,
                                F_HOVER);
        gfx_draw_text_in(&sh.s, i == 1 ? f13b : f13, gfx_rect_make(t.x + 12, t.y, t.w - 34, t.h),
                         tabs[i], GFX_ALIGN_LEFT, i == 1 ? LOOK_TEXT : LOOK_TEXT_2);
        glyph_x(&sh.s, (float)(t.x + t.w - 16), (float)t.y + 17.0f, LOOK_TEXT_3);
        x += 112;
    }
    gfx_draw_text_in(&sh.s, f16b, gfx_rect_make(x + 4, b.y + 16, 28, 34), "+", GFX_ALIGN_CENTER,
                     LOOK_TEXT_2);
    gfx_draw_text(&sh.s, f13, page.x + 16, page.y + 18, "The Details page.", LOOK_TEXT_2);
    sheet_end(&sh, out);
}

/* Photos' "..." button and its menu (imgview/ui.c draw_menu: look_menu). */
static void sheet_more_menu(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "9-more-menu", "Photos' \"...\" menu: already the decided menu (batch 3), "
               "shown to confirm", 210);
    struct gfx_rect a = panel(&sh, 0, "The \"...\" button, open", 210, LOOK_WINDOW);
    struct gfx_rect b = panel(&sh, 1, "The same menu from a right-click", 210, LOOK_WINDOW);
    struct gfx_rect more = gfx_rect_make(a.x + a.w - 60, a.y + 10, 36, 32);
    look_button(&sh.s, more, NULL, LOOK_BUTTON_FLAT, LOOK_ON);
    for (int k = 0; k < 3; k++)
        gfx_fill_circle(&sh.s, (float)(more.x + 11 + k * 7), (float)more.y + 16.0f, 1.8f,
                        LOOK_TEXT);
    static const char *const items[] = { "Rotate left", "Rotate right", "", "Set as wallpaper",
                                         "Show in Files", "", "Move to Trash" };
    static const char *const keys[] = { "Ctrl+L", "Ctrl+R", "", "", "", "", "Del" };
    for (int pass = 0; pass < 2; pass++) {
        struct gfx_rect m = pass == 0 ? gfx_rect_make(a.x + a.w - 24 - 220, a.y + 46, 220, 0)
                                      : gfx_rect_make(b.x + 120, b.y + 24, 220, 0);
        m.h = 5 * LOOK_MENU_ROW + 2 * LOOK_MENU_SEPARATOR + 2 * LOOK_MENU_PAD;
        look_menu(&sh.s, m);
        int32_t y = m.y + LOOK_MENU_PAD;
        for (int i = 0; i < 7; i++) {
            if (items[i][0] == '\0') {
                look_menu_separator(&sh.s, m.x, y, m.w);
                y += LOOK_MENU_SEPARATOR;
                continue;
            }
            look_menu_item(&sh.s, gfx_rect_make(m.x, y, m.w, LOOK_MENU_ROW), items[i], keys[i],
                           i == 3 && pass == 0 ? LOOK_HOT : 0);
            y += LOOK_MENU_ROW;
        }
    }
    gfx_fill_circle(&sh.s, (float)(b.x + 116), (float)(b.y + 22), 3.0f, LOOK_TEXT);
    sheet_end(&sh, out);
}

/* File and folder choosers (system-owned, TOOLKIT.md section 9; TK5),
 * built from the decided controls. */
static void chooser(struct gfx_surface *s, struct gfx_rect w, bool b, bool folder)
{
    look_dialog(s, w, folder ? "Choose a folder" : "Open");
    int32_t top = w.y + 54;
    struct gfx_rect list;
    if (!b) {
        struct gfx_rect side = gfx_rect_make(w.x + 12, top, 140, w.h - 54 - 104);
        gfx_fill_round_rect(s, side, 6, LOOK_SIDEBAR);
        static const char *const places[] = { "Home", "Documents", "Pictures", "USB stick" };
        for (int i = 0; i < 4; i++) {
            struct gfx_rect r = gfx_rect_make(side.x + 6, side.y + 6 + i * 34, side.w - 12, 30);
            look_nav_item(s, r, i == 1 ? LOOK_ON : 0);
            gfx_draw_text_in(s, f13, gfx_rect_make(r.x + 10, r.y, r.w, r.h), places[i],
                             GFX_ALIGN_LEFT, LOOK_TEXT);
        }
        crumbs(s, gfx_rect_make(side.x + side.w + 8, top - 4, 300, 30), true);
        list = gfx_rect_make(side.x + side.w + 8, top + 30, w.x + w.w - 12 - side.x - side.w - 8,
                             side.h - 30);
    } else {
        combo_label(s, gfx_rect_make(w.x + 16, top, 180, 30), false, NORMAL, "Documents");
        list = gfx_rect_make(w.x + 16, top + 40, w.w - 32, w.h - 54 - 40 - 104);
    }
    gfx_fill_rect(s, list, LOOK_EDITOR);
    head_a_label(s, gfx_rect_make(list.x, list.y, list.w, 28), H_SORTED, "Name");
    static const char *const names[] = { "Letters", "Taxes", "notes.txt", "plan.odt" };
    for (int i = 0; i < 4; i++) {
        bool is_folder = i < 2;
        if (folder && !is_folder)
            continue;
        struct gfx_rect row = gfx_rect_make(list.x + 4, list.y + 30 + i * 28, list.w - 8, 28);
        if (i == (folder ? 0 : 2))
            gfx_fill_round_rect(s, row, 5, gfx_rgba(0x2D, 0x7D, 0xD2, 0x70));
        if (is_folder)
            folder_glyph(s, row.x + 8, row.y + 14, gfx_rgb(0xE8, 0xB8, 0x4A));
        else
            gfx_draw_round_rect(s, gfx_rect_make(row.x + 10, row.y + 6, 12, 16), 2, 1, LOOK_TEXT_2);
        gfx_draw_text_in(s, f13, gfx_rect_make(row.x + 32, row.y, row.w, row.h), names[i],
                         GFX_ALIGN_LEFT, LOOK_TEXT);
    }
    int32_t fy = w.y + w.h - 20 - LOOK_BUTTON_H;
    if (!folder) {                  /* the name and the kind, a row above the buttons */
        int32_t ny = fy - 40;
        gfx_draw_text(s, f13, w.x + 16, ny + 8, "Name", LOOK_TEXT_2);
        m_field(s, gfx_rect_make(w.x + 60, ny, w.w - 60 - 16 - 130 - 8, 32), "notes.txt", "",
                NORMAL);
        combo_label(s, gfx_rect_make(w.x + w.w - 16 - 130, ny, 130, 30), false, NORMAL,
                    "Text files");
    } else {
        gfx_draw_text(s, f13, w.x + 16, fy + 6, "Letters", LOOK_TEXT_2);
    }
    const char *ok = folder ? "Choose" : "Open";
    look_button(s, gfx_rect_make(w.x + w.w - 22 - 80, fy, 80, LOOK_BUTTON_H), ok,
                LOOK_BUTTON_PRIMARY, 0);
    look_button(s, gfx_rect_make(w.x + w.w - 22 - 80 - 8 - 80, fy, 80, LOOK_BUTTON_H), "Cancel",
                LOOK_BUTTON_NORMAL, 0);
}

static void sheet_choosers(const char *out)
{
    for (int folder = 0; folder < 2; folder++) {
        struct sheet sh;
        pair_begin(&sh, folder ? "9-open-folder" : "9-open-file",
                   folder ? "Choose-a-folder dialog (only folders listed)"
                          : "Open-file dialog (today Notepad and Paint only ask for a path)", 360);
        struct gfx_rect a = panel(&sh, 0, "A  like the Files app: places at the left", 360,
                                  gfx_rgb(0x1A, 0x1A, 0x1A));
        struct gfx_rect b = panel(&sh, 1, "B  compact: a place drop-down over the list", 360,
                                  gfx_rgb(0x1A, 0x1A, 0x1A));
        chooser(&sh.s, gfx_rect_make(a.x + 10, a.y + 10, a.w - 20, 340), false, folder);
        chooser(&sh.s, gfx_rect_make(b.x + 10, b.y + 10, b.w - 20, 340), true, folder);
        sheet_end(&sh, out);
    }
}

/* HSV to the surface's colour. */
static uint32_t hsv(float h, float s, float v)
{
    float c = v * s, x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f)), m = v - c;
    float r = 0, g = 0, b = 0;
    if (h < 60) r = c, g = x; else if (h < 120) r = x, g = c; else if (h < 180) g = c, b = x;
    else if (h < 240) g = x, b = c; else if (h < 300) r = x, b = c; else r = c, b = x;
    return gfx_rgb((uint32_t)((r + m) * 255), (uint32_t)((g + m) * 255), (uint32_t)((b + m) * 255));
}

/* The colour dialog: A Paint's Edit colours (paint/dialogs.c): swatches,
 * a saturation/value square, a vertical hue bar, fields, new|old;
 * B Fluent's ColorPicker: a larger square, a horizontal hue slider, a
 * round preview, a hex field. */
static void sheet_colour_dialog(const char *out)
{
    struct sheet sh;
    pair_begin(&sh, "9-colour-dialog", "Colour dialog (choosing a blue)", 410);
    struct gfx_rect a = panel(&sh, 0, "A  Paint's \"Edit colours\"", 410, gfx_rgb(0x1A, 0x1A, 0x1A));
    struct gfx_rect b = panel(&sh, 1, "B  Fluent's colour picker", 410, gfx_rgb(0x1A, 0x1A, 0x1A));
    struct gfx_rect da = gfx_rect_make(a.x + 6, a.y + 6, a.w - 12, 398);
    int32_t y = look_dialog(&sh.s, da, "Edit colours");
    gfx_draw_text(&sh.s, f11, da.x + 20, y + 2, "Basic colours", LOOK_TEXT_3);
    for (int i = 0; i < 20; i++)
        gfx_fill_rect(&sh.s, gfx_rect_make(da.x + 20 + (i % 5) * 22, y + 20 + (i / 5) * 22, 18, 18),
                      hsv((float)(i * 18), i % 3 ? 0.8f : 0.4f, i % 2 ? 0.9f : 0.6f));
    gfx_draw_text(&sh.s, f11, da.x + 20, y + 112, "Custom colours", LOOK_TEXT_3);
    for (int i = 0; i < 5; i++)
        gfx_draw_rect(&sh.s, gfx_rect_make(da.x + 20 + i * 22, y + 130, 18, 18), 1,
                      gfx_rgba(0x80, 0x80, 0x80, 0x60));
    int32_t sq = 170, sx = da.x + 150, sy = y + 4;
    for (int yy = 0; yy < sq; yy++)
        for (int xx = 0; xx < sq; xx++)
            gfx_put_pixel(&sh.s, sx + xx, sy + yy, hsv(210.0f, (float)xx / sq, 1.0f - (float)yy / sq));
    for (int yy = 0; yy < sq; yy++)
        gfx_draw_hline(&sh.s, sx + sq + 10, sy + yy, 18, hsv(360.0f * yy / sq, 1, 1));
    gfx_draw_circle(&sh.s, (float)(sx + 120), (float)(sy + 40), 5.0f, 1.5f, LOOK_TEXT);
    gfx_draw_rect(&sh.s, gfx_rect_make(sx + sq + 8, sy + 98, 22, 4), 1, LOOK_TEXT);
    gfx_fill_rect(&sh.s, gfx_rect_make(sx, sy + sq + 10, 85, 26), hsv(210, 0.7f, 0.75f));
    gfx_fill_rect(&sh.s, gfx_rect_make(sx + 85, sy + sq + 10, 85, 26), hsv(30, 0.7f, 0.9f));
    static const char *const labels[] = { "Hue", "Sat", "Val", "Red", "Grn", "Blu" };
    static const char *const vals[] = { "210", "70", "75", "57", "124", "191" };
    for (int i = 0; i < 6; i++) {
        int32_t fx = da.x + 20 + (i % 3) * 100, fy = y + 222 + (i / 3) * 34;
        gfx_draw_text(&sh.s, f11, fx, fy + 8, labels[i], LOOK_TEXT_2);
        m_field(&sh.s, gfx_rect_make(fx + 28, fy, 56, 28), vals[i], "", NORMAL);
    }
    gfx_draw_text(&sh.s, f11, da.x + 20, y + 158, "Hex", LOOK_TEXT_2);
    m_field(&sh.s, gfx_rect_make(da.x + 46, y + 150, 90, 28), "397CBF", "", NORMAL);
    look_button(&sh.s, gfx_rect_make(da.x + 20, da.y + da.h - 50, 170, LOOK_BUTTON_H),
                "Add to custom colours", LOOK_BUTTON_NORMAL, 0);
    look_button(&sh.s, gfx_rect_make(da.x + da.w - 22 - 70, da.y + da.h - 50, 70, LOOK_BUTTON_H),
                "OK", LOOK_BUTTON_PRIMARY, 0);
    look_button(&sh.s, gfx_rect_make(da.x + da.w - 22 - 148, da.y + da.h - 50, 70,
                                     LOOK_BUTTON_H), "Cancel", LOOK_BUTTON_NORMAL, 0);
    /* B */
    struct gfx_rect db = gfx_rect_make(b.x + 6, b.y + 6, b.w - 12, 398);
    y = look_dialog(&sh.s, db, "Choose a colour");
    int32_t bs = 220, bx = db.x + 22, by = y + 4;
    for (int yy = 0; yy < bs; yy++)
        for (int xx = 0; xx < bs; xx++)
            gfx_put_pixel(&sh.s, bx + xx, by + yy, hsv(210.0f, (float)xx / bs, 1.0f - (float)yy / bs));
    gfx_draw_circle(&sh.s, (float)(bx + 154), (float)(by + 55), 7.0f, 2.0f, LOOK_TEXT);
    struct gfx_rect hue = gfx_rect_make(bx, by + bs + 14, bs, 10);
    for (int xx = 0; xx < bs; xx++)
        gfx_draw_vline(&sh.s, hue.x + xx, hue.y, hue.h, hsv(360.0f * xx / bs, 1, 1));
    gfx_fill_circle(&sh.s, (float)(hue.x + bs * 210 / 360), (float)hue.y + 5.0f, 9.0f,
                    gfx_rgb(0x2C, 0x2C, 0x2C));
    gfx_fill_circle(&sh.s, (float)(hue.x + bs * 210 / 360), (float)hue.y + 5.0f, 6.0f,
                    hsv(210, 1, 1));
    gfx_fill_circle(&sh.s, (float)(bx + bs + 70), (float)(by + 40), 34.0f, hsv(210, 0.7f, 0.75f));
    gfx_draw_text(&sh.s, f11, bx + bs + 30, by + 92, "Hex", LOOK_TEXT_2);
    m_field(&sh.s, gfx_rect_make(bx + bs + 30, by + 110, 100, 30), "#397CBF", "", NORMAL);
    look_button(&sh.s, gfx_rect_make(bx + bs + 30, by + 150, 100, LOOK_BUTTON_H), "More",
                LOOK_BUTTON_NORMAL, 0);
    look_button(&sh.s, gfx_rect_make(db.x + db.w - 22 - 70, db.y + db.h - 50, 70, LOOK_BUTTON_H),
                "OK", LOOK_BUTTON_PRIMARY, 0);
    look_button(&sh.s, gfx_rect_make(db.x + db.w - 22 - 148, db.y + db.h - 50, 70,
                                     LOOK_BUTTON_H), "Cancel", LOOK_BUTTON_NORMAL, 0);
    sheet_end(&sh, out);
}

int main(int argc, char **argv)
{
    if (argc != 4 || (strcmp(argv[3], "1") != 0 && strcmp(argv[3], "2") != 0 &&
                      strcmp(argv[3], "3") != 0 &&
                      strcmp(argv[3], "4") != 0 &&
                      strcmp(argv[3], "5") != 0 &&
                      strcmp(argv[3], "6") != 0 &&
                      strcmp(argv[3], "7") != 0 &&
                      strcmp(argv[3], "8") != 0 &&
                      strcmp(argv[3], "9") != 0)) {
        fprintf(stderr, "usage: look_sheets FONTS.kfp OUT_FOLDER 1|2|3|4|5|6|7|8|9\n");
        return 2;
    }
    load_fonts(argv[1]);
    f11 = gfx_font_get(GFX_FONT_SANS, 11);
    f13 = gfx_font_get(GFX_FONT_SANS, 13);
    f13b = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    f16b = gfx_font_get(GFX_FONT_SANS_BOLD, 16);
    if (strcmp(argv[3], "9") == 0) {
        sheet_status_cards(argv[2]);
        sheet_tabview(argv[2]);
        sheet_more_menu(argv[2]);
        sheet_choosers(argv[2]);
        sheet_colour_dialog(argv[2]);
        return 0;
    }
    if (strcmp(argv[3], "8") == 0) {
        sheet_graphs(argv[2]);
        sheet_feedback(argv[2]);
        sheet_layout(argv[2]);
        return 0;
    }
    if (strcmp(argv[3], "7") == 0) {
        sheet_tree(argv[2]);
        sheet_grid(argv[2]);
        sheet_tiles(argv[2]);
        sheet_month_cells(argv[2]);
        sheet_crumbs_expander(argv[2]);
        return 0;
    }
    if (strcmp(argv[3], "6") == 0) {
        sheet_text(argv[2]);
        sheet_password_search(argv[2]);
        sheet_label_link_badge(argv[2]);
        sheet_image_group(argv[2]);
        return 0;
    }
    if (strcmp(argv[3], "5") == 0) {
        sheet_combo_spin(argv[2]);
        sheet_calendar(argv[2]);
        sheet_datetime(argv[2]);
        sheet_colour(argv[2]);
        sheet_segmented(argv[2]);
        return 0;
    }
    if (strcmp(argv[3], "4") == 0) {
        sheet_sizes(argv[2]);
        sheet_type(argv[2]);
        sheet_resources(argv[2]);
        return 0;
    }
    if (strcmp(argv[3], "3") == 0) {
        sheet_bars(argv[2]);
        sheet_menu(argv[2]);
        sheet_tooltip(argv[2]);
        sheet_dialog(argv[2]);
        sheet_card(argv[2]);
        sheet_progress(argv[2]);
        return 0;
    }
    if (strcmp(argv[3], "2") == 0) {
        sheet_list(argv[2]);
        sheet_header(argv[2]);
        sheet_scroll(argv[2]);
        sheet_tabs(argv[2]);
        sheet_nav(argv[2]);
        return 0;
    }
    sheet_buttons(argv[2]);
    sheet_fields(argv[2]);
    small_sheet(argv[2], "1-checkbox", "Check box", a_check, b_check, "Wrap lines", "Wrap lines");
    small_sheet(argv[2], "1-radio", "Radio button", a_radio, b_radio, "Small", "Large");
    small_sheet(argv[2], "1-switch", "Switch (on/off)", a_switch, b_switch, "Off", "On");
    sheet_decided(argv[2]);
    return 0;
}
