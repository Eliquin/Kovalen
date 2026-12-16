/*
 * ui.c - the calculator window: where things go and how they look.
 * See ui.h for the picture.
 *
 * THE LOOK comes from the shared library look/look.h: the palette (dark
 * greys, white text, the accent blue for "="), the hover pill of the
 * memory keys and the history. The keys themselves are drawn here, since
 * only a calculator has them.
 *
 * PAINTING
 * paint(area) draws everything that touches `area`, with the surface's
 * clip set to it: the gfx library never writes a pixel outside the clip,
 * so drawing "everything" into a small area costs little and can never
 * smudge a neighbour. main.c calls it with the whole window after the
 * calculator changed, and with one button's rectangle when only its
 * hover or pressed look changed - then only that button is sent to the
 * screen (see main.c, show()).
 *
 * TWO SYMBOLS THE FONTS DON'T HAVE
 * The fonts (gfx/font.h) cover Latin-1 and common typography, so ×, ÷,
 * ±, ² and the minus sign U+2212 are there - but not the square root
 * sign √ (U+221A) nor the "erase to the left" key symbol ⌫. Both are
 * drawn with anti-aliased lines instead: draw_root() and
 * draw_backspace_icon(). The text functions below (rich_width,
 * draw_rich) know that a "√" in a string means "leave room for, and
 * draw, the root sign", so the expression line "5 + √(9)" measures and
 * draws like any other text.
 */
#include "ui.h"
#include "display_font.h"

struct app app;

/* ------------------------------------------------------------- colours -- */

#define COLOR_BACKGROUND     LOOK_WINDOW
#define COLOR_PANEL          LOOK_SIDEBAR                 /* the history       */
#define COLOR_DISPLAY        gfx_rgb(0x21, 0x21, 0x21)    /* behind the number */
#define COLOR_TEXT           LOOK_TEXT
#define COLOR_TEXT_SECONDARY LOOK_TEXT_2
#define COLOR_TEXT_PRESSED   gfx_rgb(0xD8, 0xD8, 0xD8)
#define COLOR_TEXT_DISABLED  gfx_rgb(0x70, 0x70, 0x70)
#define COLOR_ACCENT         LOOK_ACCENT
#define COLOR_ACCENT_HOVER   LOOK_ACCENT_HOVER
#define COLOR_ACCENT_PRESSED LOOK_ACCENT_PRESSED
#define COLOR_ACCENT_DISABLED gfx_rgb(0x2E, 0x45, 0x5E)
#define COLOR_ACCENT_TEXT    gfx_rgb(0xFF, 0xFF, 0xFF)
#define COLOR_ACCENT_TEXT_PRESSED gfx_rgb(0xDD, 0xEA, 0xF8)
#define COLOR_HOVER_FLAT     LOOK_HOVER                   /* memory row, history */
#define COLOR_PRESSED_FLAT   LOOK_PRESSED
#define COLOR_CLOSE_HOVER    gfx_rgb(0xC8, 0x3C, 0x3C)
#define COLOR_CLOSE_PRESSED  gfx_rgb(0xA8, 0x30, 0x30)

/* Key faces: normal, hover, pressed. Digits are a shade lighter than the
 * operators and functions, so the number pad stands out, as in GNOME's
 * and elementary's calculators. Flat: no edges, no shadows. */
static const uint32_t digit_faces[3] = {
    0xFF464646u, 0xFF505050u, 0xFF3C3C3Cu,
};
static const uint32_t function_faces[3] = {
    0xFF383838u, 0xFF424242u, 0xFF303030u,
};

#define RADIUS          8       /* button corners */
#define GAP             6       /* between grid buttons */
#define MARGIN          10      /* around the grid */
#define HEADER_HEIGHT   40
#define EXPRESSION_HEIGHT 28

/* ---------------------------------------------------------- the keys -- */

/* The grid, row by row. Labels are UTF-8; "\xE2\x88\x9A" is √ and
 * "\xE2\x8C\xAB" is ⌫, both drawn as shapes (see the top). */
static const struct {
    enum calc_key     key;
    const char       *label;
    enum button_style style;
} grid_keys[GRID_ROWS * GRID_COLUMNS] = {
    { CALC_KEY_PERCENT,     "%",                      STYLE_FUNCTION },
    { CALC_KEY_CLEAR_ENTRY, "CE",                     STYLE_FUNCTION },
    { CALC_KEY_CLEAR,       "C",                      STYLE_FUNCTION },
    { CALC_KEY_BACKSPACE,   "\xE2\x8C\xAB",           STYLE_FUNCTION },
    { CALC_KEY_RECIPROCAL,  "1/x",                    STYLE_FUNCTION },
    { CALC_KEY_SQUARE,      "x\xC2\xB2",              STYLE_FUNCTION },
    { CALC_KEY_SQRT,        "\xE2\x88\x9Ax",          STYLE_FUNCTION },
    { CALC_KEY_DIVIDE,      "\xC3\xB7",               STYLE_FUNCTION },
    { CALC_KEY_7,           "7",                      STYLE_DIGIT },
    { CALC_KEY_8,           "8",                      STYLE_DIGIT },
    { CALC_KEY_9,           "9",                      STYLE_DIGIT },
    { CALC_KEY_MULTIPLY,    "\xC3\x97",               STYLE_FUNCTION },
    { CALC_KEY_4,           "4",                      STYLE_DIGIT },
    { CALC_KEY_5,           "5",                      STYLE_DIGIT },
    { CALC_KEY_6,           "6",                      STYLE_DIGIT },
    { CALC_KEY_SUBTRACT,    "\xE2\x88\x92",           STYLE_FUNCTION },
    { CALC_KEY_1,           "1",                      STYLE_DIGIT },
    { CALC_KEY_2,           "2",                      STYLE_DIGIT },
    { CALC_KEY_3,           "3",                      STYLE_DIGIT },
    { CALC_KEY_ADD,         "+",                      STYLE_FUNCTION },
    { CALC_KEY_NEGATE,      "+/\xE2\x88\x92",         STYLE_DIGIT },
    { CALC_KEY_0,           "0",                      STYLE_DIGIT },
    { CALC_KEY_POINT,       ".",                      STYLE_DIGIT },
    { CALC_KEY_EQUALS,      "=",                      STYLE_EQUALS },
};

static const struct {
    enum calc_key key;
    const char   *label;
} memory_keys[MEMORY_BUTTONS] = {
    { CALC_KEY_MEMORY_CLEAR,    "MC" },
    { CALC_KEY_MEMORY_RECALL,   "MR" },
    { CALC_KEY_MEMORY_ADD,      "M+" },
    { CALC_KEY_MEMORY_SUBTRACT, "M\xE2\x88\x92" },
    { CALC_KEY_MEMORY_STORE,    "MS" },
};

/* --------------------------------------------------------------- fonts -- */

static const struct gfx_font *font(enum gfx_font_style style, int32_t size)
{
    return gfx_font_get(style, size);
}

/* The label font for a button of height h: as big as looks right. */
static const struct gfx_font *label_font(int32_t h, bool bold)
{
    enum gfx_font_style style = bold ? GFX_FONT_SANS_BOLD : GFX_FONT_SANS;
    if (h >= 64)
        return font(style, 28);
    if (h >= 48)
        return font(style, 20);
    if (h >= 34)
        return font(style, 16);
    return font(style, 13);
}

/* ---------------------------------------------------------- the layout -- */

static int32_t clamp32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

void layout(void)
{
    struct gfx_surface *s = wm_window_surface(app.window);
    layout_for(s->width, s->height);
}

void layout_for(int32_t width, int32_t height)
{
    int32_t w = width > MIN_WIDTH ? width : MIN_WIDTH;
    int32_t h = height > MIN_HEIGHT ? height : MIN_HEIGHT;
    app.width = w;
    app.height = h;

    /* The history panel takes the right third of a wide window. */
    int32_t calc_w = w;
    app.history_shown = w >= HISTORY_MIN_WIDTH;
    if (app.history_shown) {
        int32_t panel_w = clamp32(w * 36 / 100, 240, 400);
        calc_w = w - panel_w;
        app.history_panel = gfx_rect_make(calc_w, 0, panel_w, h);
        const struct gfx_font *small = font(GFX_FONT_SANS, 13);
        const struct gfx_font *big = font(GFX_FONT_SANS_BOLD, 20);
        app.history_item_height = small->line_height + big->line_height + 22;
        app.history_list = gfx_rect_make(calc_w + 8, HEADER_HEIGHT + 4, panel_w - 16,
                                         h - HEADER_HEIGHT - 4 - 52);
        app.history_clear = gfx_rect_make(w - 12 - 36, h - 12 - 36, 36, 36);
    } else {
        app.history_panel = app.history_list = app.history_clear = gfx_rect_make(0, 0, 0, 0);
    }
    app.close = app.standalone ? gfx_rect_make(w - 46, 0, 46, 32) : gfx_rect_make(0, 0, 0, 0);

    /* Top to bottom: header, expression, display, memory row, grid. */
    app.header = gfx_rect_make(0, 0, calc_w, HEADER_HEIGHT);
    int32_t text_x = MARGIN + 14, text_w = calc_w - 2 * (MARGIN + 14);
    app.expression = gfx_rect_make(text_x, HEADER_HEIGHT, text_w, EXPRESSION_HEIGHT);
    int32_t display_h = clamp32(h * 15 / 100, 52, 96);
    app.display = gfx_rect_make(text_x, HEADER_HEIGHT + EXPRESSION_HEIGHT, text_w, display_h);
    int32_t memory_y = app.display.y + display_h + 12;
    int32_t memory_h = clamp32(h * 6 / 100, 30, 44);
    int32_t grid_y = memory_y + memory_h + 4;

    /* Equal columns and rows; the pixels left over by the division are
     * spread out by computing each EDGE, not each width. */
    int32_t avail_w = calc_w - 2 * MARGIN;
    for (int i = 0; i < MEMORY_BUTTONS; i++) {
        int32_t x0 = MARGIN + avail_w * i / MEMORY_BUTTONS;
        int32_t x1 = MARGIN + avail_w * (i + 1) / MEMORY_BUTTONS;
        struct button *b = &app.buttons[GRID_ROWS * GRID_COLUMNS + i];
        b->key = memory_keys[i].key;
        b->label = memory_keys[i].label;
        b->style = STYLE_MEMORY;
        b->rect = gfx_rect_make(x0 + 1, memory_y, x1 - x0 - 2, memory_h);
    }
    int32_t avail_h = h - grid_y - MARGIN;
    for (int row = 0; row < GRID_ROWS; row++)
        for (int col = 0; col < GRID_COLUMNS; col++) {
            int i = row * GRID_COLUMNS + col;
            int32_t x0 = MARGIN + (avail_w + GAP) * col / GRID_COLUMNS;
            int32_t x1 = MARGIN + (avail_w + GAP) * (col + 1) / GRID_COLUMNS - GAP;
            int32_t y0 = grid_y + (avail_h + GAP) * row / GRID_ROWS;
            int32_t y1 = grid_y + (avail_h + GAP) * (row + 1) / GRID_ROWS - GAP;
            struct button *b = &app.buttons[i];
            b->key = grid_keys[i].key;
            b->label = grid_keys[i].label;
            b->style = grid_keys[i].style;
            b->rect = gfx_rect_make(x0, y0, x1 - x0, y1 - y0);
        }
    scroll_history(0);              /* keep the scroll position valid */
}

int button_for_key(enum calc_key key)
{
    for (int i = 0; i < BUTTON_COUNT; i++)
        if (app.buttons[i].key == key)
            return i;
    return -1;
}

/* ----------------------------------------------------- history panel -- */

static int32_t history_content_height(void)
{
    return app.calc.history_count * app.history_item_height;
}

bool scroll_history(int32_t pixels)
{
    int32_t max = history_content_height() - app.history_list.h;
    if (max < 0)
        max = 0;
    int32_t next = clamp32(app.history_scroll + pixels, 0, max);
    bool moved = next != app.history_scroll;
    app.history_scroll = next;
    return moved;
}

/* Entry i's rectangle (may be partly outside the list: clip to it). */
static struct gfx_rect history_item_rect(int i)
{
    return gfx_rect_make(app.history_list.x,
                         app.history_list.y + i * app.history_item_height - app.history_scroll,
                         app.history_list.w, app.history_item_height - 4);
}

/* ------------------------------------------------------- hit testing -- */

struct target hit_test(int32_t x, int32_t y)
{
    struct target none = { TARGET_NONE, 0 };
    if (x < 0 || y < 0)
        return none;
    if (gfx_rect_contains(app.close, x, y))
        return (struct target){ TARGET_CLOSE, 0 };
    for (int i = 0; i < BUTTON_COUNT; i++)
        if (gfx_rect_contains(app.buttons[i].rect, x, y))
            return (struct target){ TARGET_BUTTON, i };
    if (app.history_shown) {
        if (app.calc.history_count > 0 && gfx_rect_contains(app.history_clear, x, y))
            return (struct target){ TARGET_HISTORY_CLEAR, 0 };
        if (gfx_rect_contains(app.history_list, x, y)) {
            int i = (y - app.history_list.y + app.history_scroll) / app.history_item_height;
            if (i >= 0 && i < app.calc.history_count &&
                gfx_rect_contains(history_item_rect(i), x, y))
                return (struct target){ TARGET_HISTORY, i };
        }
    }
    return none;
}

struct gfx_rect target_rect(struct target t)
{
    switch (t.kind) {
    case TARGET_BUTTON:
        if (t.index >= 0 && t.index < BUTTON_COUNT)
            return app.buttons[t.index].rect;
        break;
    case TARGET_HISTORY:
        return gfx_rect_intersect(history_item_rect(t.index), app.history_list);
    case TARGET_HISTORY_CLEAR:
        return app.history_clear;
    case TARGET_CLOSE:
        return app.close;
    case TARGET_NONE:
    default:
        break;
    }
    return gfx_rect_make(0, 0, 0, 0);
}

/* ------------------------------------------------------ drawn symbols -- */

/* The width the root sign takes in text of this font. */
static int32_t root_width(const struct gfx_font *f)
{
    return f->size * 6 / 10 + 2;
}

/*
 * A square root sign in a line box at (x, y): a short tick, a stroke down
 * to the baseline, a long stroke up to the top of the capitals - and an
 * overbar to x_bar_end if that is further right (for the "√x" key, the
 * bar covers the x).
 */
static void draw_root(struct gfx_surface *s, const struct gfx_font *f, int32_t x, int32_t y,
                      float bar_end, uint32_t color)
{
    float w = (float)root_width(f) - 2.0f;
    float base = (float)(y + f->ascent) - 0.5f;
    float cap = (float)f->size * 0.72f;
    float line = (float)f->size / 14.0f;
    if (line < 1.1f)
        line = 1.1f;
    float x0 = (float)x + 1.0f;
    float ax = x0, ay = base - 0.40f * cap;
    float bx = x0 + 0.20f * w, by = base - 0.50f * cap;
    float cx = x0 + 0.45f * w, cy = base;
    float dx = x0 + 0.95f * w, dy = base - 1.02f * cap;
    gfx_draw_line_smooth(s, ax, ay, bx, by, line * 0.8f, color);
    gfx_draw_line_smooth(s, bx, by, cx, cy, line * 1.25f, color);
    gfx_draw_line_smooth(s, cx, cy, dx, dy, line * 0.9f, color);
    if (bar_end > dx)
        gfx_draw_line_smooth(s, dx, dy, bar_end, dy, line * 0.9f, color);
}

/* The Backspace key's symbol: an arrow-shaped outline with an x in it. */
static void draw_backspace_icon(struct gfx_surface *s, struct gfx_rect r, int32_t size,
                                uint32_t color)
{
    float h = (float)size * 0.80f, w = (float)size * 1.20f;
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float x0 = cx - w / 2.0f, x1 = cx + w / 2.0f, xm = x0 + h / 2.0f;
    float top = cy - h / 2.0f, bottom = cy + h / 2.0f;
    float line = (float)size / 16.0f;
    if (line < 1.1f)
        line = 1.1f;
    gfx_draw_line_smooth(s, x0, cy, xm, top, line, color);
    gfx_draw_line_smooth(s, xm, top, x1, top, line, color);
    gfx_draw_line_smooth(s, x1, top, x1, bottom, line, color);
    gfx_draw_line_smooth(s, x1, bottom, xm, bottom, line, color);
    gfx_draw_line_smooth(s, xm, bottom, x0, cy, line, color);
    float xc = (xm + x1) / 2.0f, d = h * 0.18f;
    gfx_draw_line_smooth(s, xc - d, cy - d, xc + d, cy + d, line, color);
    gfx_draw_line_smooth(s, xc - d, cy + d, xc + d, cy - d, line, color);
}

/* A waste bin, for "clear the history". */
static void draw_bin_icon(struct gfx_surface *s, struct gfx_rect r, uint32_t color)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float line = 1.2f;
    gfx_draw_line_smooth(s, cx - 7, cy - 5, cx + 7, cy - 5, line, color);   /* lid */
    gfx_draw_line_smooth(s, cx - 2.5f, cy - 7.5f, cx + 2.5f, cy - 7.5f, line, color);
    gfx_draw_line_smooth(s, cx - 5.5f, cy - 5, cx - 4.5f, cy + 8, line, color);
    gfx_draw_line_smooth(s, cx + 5.5f, cy - 5, cx + 4.5f, cy + 8, line, color);
    gfx_draw_line_smooth(s, cx - 4.5f, cy + 8, cx + 4.5f, cy + 8, line, color);
    gfx_draw_line_smooth(s, cx - 1.8f, cy - 2, cx - 1.6f, cy + 5, line, color);
    gfx_draw_line_smooth(s, cx + 1.8f, cy - 2, cx + 1.6f, cy + 5, line, color);
}

/* ------------------------------------------------------ text with √ -- */

#define ROOT_UTF8 "\xE2\x88\x9A"
#define ELLIPSIS  "\xE2\x80\xA6"

/* Width of text[0..length) with every "√" drawn as the root sign. */
static int32_t rich_width(const struct gfx_font *f, const char *text, size_t length)
{
    int32_t w = 0;
    size_t start = 0;
    for (size_t i = 0; i + 3 <= length; i++)
        if (memcmp(text + i, ROOT_UTF8, 3) == 0) {
            w += gfx_text_width_n(f, text + start, i - start) + root_width(f);
            start = i + 3;
            i += 2;
        }
    return w + gfx_text_width_n(f, text + start, length - start);
}

/* Draw text[0..length) at (x, y) (line box top-left), "√" as shapes. */
static void draw_rich(struct gfx_surface *s, const struct gfx_font *f, int32_t x, int32_t y,
                      const char *text, size_t length, uint32_t color)
{
    size_t start = 0;
    for (size_t i = 0; i + 3 <= length; i++)
        if (memcmp(text + i, ROOT_UTF8, 3) == 0) {
            x = gfx_draw_text_n(s, f, x, y, text + start, i - start, color);
            draw_root(s, f, x, y, 0, color);
            x += root_width(f);
            start = i + 3;
            i += 2;
        }
    gfx_draw_text_n(s, f, x, y, text + start, length - start, color);
}

/* Right-aligned in r, vertically centred. If it is too wide, the START
 * is cut and replaced by "…": the end of an expression is the part that
 * matters (what is being worked on now). */
static void draw_rich_right(struct gfx_surface *s, const struct gfx_font *f, struct gfx_rect r,
                            const char *text, uint32_t color)
{
    size_t length = strlen(text);
    int32_t y = r.y + (r.h - f->line_height) / 2;
    int32_t w = rich_width(f, text, length);
    if (w <= r.w) {
        draw_rich(s, f, r.x + r.w - w, y, text, length, color);
        return;
    }
    int32_t ellipsis_w = gfx_text_width(f, ELLIPSIS);
    const char *p = text, *end = text + length;
    while (p < end) {
        gfx_utf8_next(&p, end);     /* drop one more character */
        w = rich_width(f, p, (size_t)(end - p));
        if (w + ellipsis_w <= r.w)
            break;
    }
    int32_t x = r.x + r.w - w - ellipsis_w;
    x = gfx_draw_text(s, f, x, y, ELLIPSIS, color);
    draw_rich(s, f, x, y, p, (size_t)(end - p), color);
}

/* ------------------------------------------------------------ buttons -- */

static bool is_operator_symbol(enum calc_key key)
{
    return key == CALC_KEY_ADD || key == CALC_KEY_SUBTRACT || key == CALC_KEY_MULTIPLY ||
           key == CALC_KEY_DIVIDE || key == CALC_KEY_EQUALS;
}

static bool is_target(struct target t, enum target_kind kind, int index)
{
    return t.kind == kind && t.index == index;
}

static void draw_button(struct gfx_surface *s, int index)
{
    const struct button *b = &app.buttons[index];
    struct gfx_rect r = b->rect;
    bool enabled = calc_key_enabled(&app.calc, b->key);
    bool hover = enabled && is_target(app.hover, TARGET_BUTTON, index);
    bool pressed = enabled && ((hover && is_target(app.pressed, TARGET_BUTTON, index)) ||
                               app.flash_button == index);
    int look = pressed ? 2 : hover ? 1 : 0;

    uint32_t text_color = enabled ? COLOR_TEXT : COLOR_TEXT_DISABLED;
    switch (b->style) {
    case STYLE_MEMORY:
        if (look > 0)
            gfx_fill_round_rect(s, r, RADIUS, look == 2 ? COLOR_PRESSED_FLAT : COLOR_HOVER_FLAT);
        if (enabled)
            text_color = COLOR_TEXT_SECONDARY;
        break;
    case STYLE_EQUALS: {
        uint32_t face = !enabled ? COLOR_ACCENT_DISABLED
                      : look == 2 ? COLOR_ACCENT_PRESSED : look == 1 ? COLOR_ACCENT_HOVER
                                                                      : COLOR_ACCENT;
        gfx_fill_round_rect(s, r, RADIUS, face);
        text_color = look == 2 ? COLOR_ACCENT_TEXT_PRESSED : COLOR_ACCENT_TEXT;
        break;
    }
    case STYLE_DIGIT:
    case STYLE_FUNCTION:
    default: {
        const uint32_t *faces = b->style == STYLE_DIGIT ? digit_faces : function_faces;
        gfx_fill_round_rect(s, r, RADIUS, enabled ? faces[look] : gfx_rgb(0x33, 0x33, 0x33));
        if (pressed && enabled)
            text_color = COLOR_TEXT_PRESSED;
        break;
    }
    }

    bool bold = b->style == STYLE_DIGIT && b->key != CALC_KEY_NEGATE;
    const struct gfx_font *f;
    if (b->style == STYLE_MEMORY) {
        f = font(GFX_FONT_SANS, r.h >= 40 ? 16 : 13);
    } else if (is_operator_symbol(b->key)) {
        /* + - x / = are small glyphs: one size up, so they weigh as much
         * as the digits next to them. */
        f = label_font(r.h + 16, false);
    } else {
        f = label_font(r.h, bold);
    }
    if (b->key == CALC_KEY_BACKSPACE) {
        draw_backspace_icon(s, r, f->size, text_color);
    } else if (b->key == CALC_KEY_SQRT) {
        /* "√x": the root sign with its bar over the x. */
        int32_t xw = gfx_text_width(f, "x");
        int32_t total = root_width(f) + xw;
        int32_t x = r.x + (r.w - total) / 2;
        int32_t y = r.y + (r.h - f->line_height) / 2;
        draw_root(s, f, x, y, (float)(x + total) + 1.0f, text_color);
        gfx_draw_text(s, f, x + root_width(f), y, "x", text_color);
    } else {
        gfx_draw_text_in(s, f, r, b->label, GFX_ALIGN_CENTER, text_color);
    }
}

/* -------------------------------------------------------------- parts -- */

static void draw_header(struct gfx_surface *s)
{
    struct gfx_rect title = gfx_rect_make(MARGIN + 6, 0, app.header.w - 24, app.header.h);
    gfx_draw_text_in(s, font(GFX_FONT_SANS_BOLD, 16), title, "Standard", GFX_ALIGN_LEFT,
                     COLOR_TEXT);
}

static void draw_display(struct gfx_surface *s)
{
    const struct calc *c = &app.calc;
    /* The display's dark box, around the expression line and the number. */
    struct gfx_rect box = gfx_rect_make(MARGIN, app.expression.y - 6, app.header.w - 2 * MARGIN,
                                        app.display.y + app.display.h + 4 - (app.expression.y - 6));
    gfx_fill_round_rect(s, box, 10, COLOR_DISPLAY);
    gfx_draw_round_rect(s, box, 10, 1, LOOK_CARD_BORDER);
    draw_rich_right(s, font(GFX_FONT_SANS, 16), app.expression, c->expression,
                    COLOR_TEXT_SECONDARY);

    /* Room for the memory indicator (drawn at the end, once the number's
     * line is known) at the left of the display. */
    struct gfx_rect number = app.display;
    if (c->has_memory) {
        number.x += 28;
        number.w -= 28;
    }

    /* The biggest font that fits the display's height and the number's
     * width: the calculator's own big digits (display_font.c), then the
     * shared fonts. An error message has letters, which the big digit
     * fonts don't have, and is shown smaller anyway, as in Windows. */
    const struct gfx_font *candidates[] = {
        &calc_display_font_64, &calc_display_font_48, &calc_display_font_36,
        font(GFX_FONT_SANS_BOLD, 28), font(GFX_FONT_SANS_BOLD, 20),
        font(GFX_FONT_SANS_BOLD, 16), font(GFX_FONT_SANS_BOLD, 13),
    };
    size_t count = sizeof candidates / sizeof candidates[0];
    size_t first = c->error != CALC_OK ? (app.display.h >= 80 ? 3 : 4) : 0;
    const struct gfx_font *f = candidates[count - 1];
    for (size_t i = first; i < count; i++) {
        if (candidates[i]->line_height > number.h - 2)
            continue;
        if (gfx_text_width(candidates[i], c->display) <= number.w) {
            f = candidates[i];
            break;
        }
    }
    /* Bottom-aligned, like Windows: the number sits on the memory row. */
    struct gfx_rect line = gfx_rect_make(number.x, number.y + number.h - f->line_height - 4,
                                         number.w, f->line_height);
    gfx_draw_text_in(s, f, line, c->display, GFX_ALIGN_RIGHT, COLOR_TEXT);

    /* The memory indicator: a small "M" badge, level with the middle of
     * the number's digits (about 0.36 of the font size above the
     * baseline). */
    if (c->has_memory) {
        int32_t middle = line.y + f->ascent - f->size * 36 / 100;
        struct gfx_rect badge = gfx_rect_make(app.display.x, middle - 10, 22, 20);
        gfx_fill_round_rect(s, badge, 5, gfx_rgba(0x2D, 0x7D, 0xD2, 0x60));
        gfx_draw_text_in(s, font(GFX_FONT_SANS_BOLD, 13), badge, "M", GFX_ALIGN_CENTER,
                         COLOR_TEXT);
    }
}

static void draw_history(struct gfx_surface *s)
{
    if (!app.history_shown)
        return;
    struct gfx_rect panel = app.history_panel;
    gfx_fill_rect(s, panel, COLOR_PANEL);
    gfx_draw_vline(s, panel.x, 0, panel.h, gfx_rgba(0x00, 0x00, 0x00, 0x60));
    gfx_draw_text_in(s, font(GFX_FONT_SANS_BOLD, 16),
                     gfx_rect_make(panel.x + 16, 0, panel.w - 32 - 46, HEADER_HEIGHT), "History",
                     GFX_ALIGN_LEFT, COLOR_TEXT);

    const struct calc *c = &app.calc;
    const struct gfx_font *small = font(GFX_FONT_SANS, 13);
    const struct gfx_font *big = font(GFX_FONT_SANS_BOLD, 20);
    if (c->history_count == 0) {
        gfx_draw_text_wrapped(s, small,
                              gfx_rect_make(app.history_list.x + 8, app.history_list.y + 4,
                                            app.history_list.w - 16, 40),
                              "There's no history yet", GFX_ALIGN_LEFT, COLOR_TEXT_SECONDARY);
        return;
    }

    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, app.history_list);
    for (int i = 0; i < c->history_count; i++) {
        struct gfx_rect r = history_item_rect(i);
        if (!gfx_rect_overlaps(r, s->clip))
            continue;
        if (is_target(app.hover, TARGET_HISTORY, i))
            gfx_fill_round_rect(s, r, RADIUS,
                                is_target(app.pressed, TARGET_HISTORY, i) ? COLOR_PRESSED_FLAT
                                                                          : COLOR_HOVER_FLAT);
        struct gfx_rect text = gfx_rect_make(r.x + 10, r.y + 8, r.w - 20, small->line_height);
        draw_rich_right(s, small, text, c->history[i].expression, COLOR_TEXT_SECONDARY);
        struct gfx_rect result = gfx_rect_make(r.x + 10, text.y + text.h + 4, r.w - 20,
                                               big->line_height);
        gfx_draw_text_in(s, big, result, c->history[i].result, GFX_ALIGN_RIGHT, COLOR_TEXT);
    }
    s->clip = saved;

    /* The bin, to clear the history. */
    struct gfx_rect bin = app.history_clear;
    if (is_target(app.hover, TARGET_HISTORY_CLEAR, 0))
        gfx_fill_round_rect(s, bin, RADIUS,
                            is_target(app.pressed, TARGET_HISTORY_CLEAR, 0) ? COLOR_PRESSED_FLAT
                                                                            : COLOR_HOVER_FLAT);
    draw_bin_icon(s, bin, COLOR_TEXT);
}

/* Standalone (no desktop, no title bar): a close button of our own. */
static void draw_close(struct gfx_surface *s)
{
    if (gfx_rect_empty(app.close))
        return;
    bool hover = is_target(app.hover, TARGET_CLOSE, 0);
    bool pressed = hover && is_target(app.pressed, TARGET_CLOSE, 0);
    uint32_t color = COLOR_TEXT;
    if (hover) {
        gfx_fill_rect(s, app.close, pressed ? COLOR_CLOSE_PRESSED : COLOR_CLOSE_HOVER);
        color = gfx_rgb(0xFF, 0xFF, 0xFF);
    }
    float cx = (float)app.close.x + (float)app.close.w / 2.0f;
    float cy = (float)app.close.y + (float)app.close.h / 2.0f;
    gfx_draw_line_smooth(s, cx - 5, cy - 5, cx + 5, cy + 5, 1.1f, color);
    gfx_draw_line_smooth(s, cx - 5, cy + 5, cx + 5, cy - 5, 1.1f, color);
}

void paint(struct gfx_rect area)
{
    paint_into(wm_window_surface(app.window), area);
}

void paint_into(struct gfx_surface *s, struct gfx_rect area)
{
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, area);
    if (gfx_rect_empty(s->clip)) {
        s->clip = saved;
        return;
    }
    gfx_fill_rect(s, s->clip, COLOR_BACKGROUND);
    draw_header(s);
    draw_display(s);
    for (int i = 0; i < BUTTON_COUNT; i++)
        if (gfx_rect_overlaps(app.buttons[i].rect, s->clip))
            draw_button(s, i);
    draw_history(s);
    draw_close(s);
    s->clip = saved;
}
