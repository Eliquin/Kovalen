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

static void head_a(struct gfx_surface *s, struct gfx_rect r, enum head_state st)
{
    if (st == H_HOVER || st == H_PRESSED)
        look_hover(s, r, 5, st == H_PRESSED ? (LOOK_HOT | LOOK_DOWN) : LOOK_HOT);
    gfx_draw_text_in(s, f11, gfx_rect_make(r.x + 10, r.y, r.w - 30, r.h), "Size", GFX_ALIGN_LEFT,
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

int main(int argc, char **argv)
{
    if (argc != 4 || (strcmp(argv[3], "1") != 0 && strcmp(argv[3], "2") != 0)) {
        fprintf(stderr, "usage: look_sheets FONTS.kfp OUT_FOLDER 1|2\n");
        return 2;
    }
    load_fonts(argv[1]);
    f11 = gfx_font_get(GFX_FONT_SANS, 11);
    f13 = gfx_font_get(GFX_FONT_SANS, 13);
    f13b = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    f16b = gfx_font_get(GFX_FONT_SANS_BOLD, 16);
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
