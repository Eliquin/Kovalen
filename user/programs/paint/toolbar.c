/*
 * toolbar.c - the tool bar under the menus: a flat "ribbon-lite".
 *
 * It is one row of GROUPS, each with a small label under it:
 *
 *   Clipboard   Paste, Cut, Copy
 *   Image       Select (drop-down: rectangle, free-form, all, invert,
 *               delete, transparent), Crop, Resize and skew, Rotate/flip
 *   Tools       pencil, fill, text, eraser, colour picker, magnifier
 *   Brushes     round, two calligraphy nibs, airbrush, marker
 *   Shapes      twelve shapes, and the Outline / Fill drop-downs
 *               (while the text tool is in use: the Text group instead -
 *               font, size, transparent or opaque background)
 *   Size        the stroke width drop-down
 *   Colours     colour 1 and colour 2, the palette and the custom
 *               colours, Edit colours
 *
 * Every control is an ITEM: a rectangle with an action. The layout is
 * worked out when the window changes size (toolbar_layout); painting and
 * hit testing just walk the items. When the window is too narrow, groups
 * fold into a single button whose drop-down lists their choices
 * (brushes first, then shapes, tools, image).
 *
 * The icons are drawn here with the gfx library's smooth lines and
 * shapes - LearnOS's own simple pictograms, no image files.
 */
#include "paint.h"

enum action {
    ACT_NONE, ACT_COMMAND, ACT_SELECT_MENU, ACT_ROTATE_MENU, ACT_TOOL, ACT_BRUSH, ACT_SHAPE,
    ACT_OUTLINE_MENU, ACT_FILL_MENU, ACT_SIZE_MENU, ACT_COLOR_SLOT, ACT_SWATCH, ACT_CUSTOM,
    ACT_GROUP_MENU, ACT_FACE, ACT_TEXT_SIZE_MENU, ACT_TEXT_OPAQUE,
    /* popup-only */
    ACT_SET_OUTLINE, ACT_SET_FILL, ACT_SET_SIZE, ACT_SET_TEXT_SIZE,
};

enum icon {
    IC_NONE, IC_PASTE, IC_CUT, IC_COPY, IC_SELECT, IC_SELECT_FREE, IC_CROP, IC_RESIZE,
    IC_ROTATE, IC_PENCIL, IC_FILL, IC_TEXT, IC_ERASER, IC_PICKER, IC_MAGNIFIER, IC_BRUSH,
    IC_CALLI_1, IC_CALLI_2, IC_AIRBRUSH, IC_MARKER, IC_SIZE, IC_WHEEL, IC_SHAPES,
    IC_SHAPE_FIRST,                     /* + shape kind */
};

enum item_kind {
    ITEM_BIG,                           /* icon over a label (maybe a drop-down) */
    ITEM_SMALL,                         /* an icon                        */
    ITEM_SMALL_LABEL,                   /* an icon and a label             */
    ITEM_TEXT,                          /* a label (maybe a drop-down)     */
    ITEM_SWATCH,                        /* a colour                        */
    ITEM_COLOR_SLOT,                    /* colour 1 / colour 2             */
};

struct item {
    enum item_kind kind;
    enum action    action;
    int            value;
    struct gfx_rect r;
    int            icon;
    const char    *label;
    bool           dropdown;
    const char    *hint;
};

#define MAX_ITEMS 96
#define MAX_GROUPS 8
static struct item items[MAX_ITEMS];
static int item_count;
static struct {
    const char     *label;
    struct gfx_rect r;
} groups[MAX_GROUPS];
static int group_count;
static int hover = -1, pressed = -1;
static bool laid_out_for_text;          /* the layout has the Text group */

/* Group numbers (for folding). */
enum { G_CLIPBOARD, G_IMAGE, G_TOOLS, G_BRUSHES, G_SHAPES, G_SIZE, G_COLORS, G_COUNT };
static const char *const group_names[G_COUNT] = {
    "Clipboard", "Image", "Tools", "Brushes", "Shapes", "Size", "Colours",
};

#define ROW_1   8                       /* small items: two rows           */
#define ROW_2   40
#define SMALL   28
#define BIG_H   60
#define GAP     2
#define GROUP_PAD 7

/* ------------------------------------------------------------- icons -- */

/* Smooth lines in an icon's own 20 x 20 coordinates. */
static struct gfx_surface *icon_s;
static float icon_x, icon_y;
static uint32_t icon_c;

static void L(float x0, float y0, float x1, float y1, float w)
{
    gfx_draw_line_smooth(icon_s, icon_x + x0, icon_y + y0, icon_x + x1, icon_y + y1, w, icon_c);
}

static void Lc(float x0, float y0, float x1, float y1, float w, uint32_t c)
{
    gfx_draw_line_smooth(icon_s, icon_x + x0, icon_y + y0, icon_x + x1, icon_y + y1, w, c);
}

static void R(float x, float y, float w, float h, uint32_t c)
{
    gfx_fill_rect(icon_s, gfx_rect_make((int32_t)(icon_x + x), (int32_t)(icon_y + y), (int32_t)w,
                                        (int32_t)h), c);
}

static void dashed_line(float x0, float y0, float x1, float y1)
{
    for (int i = 0; i < 6; i += 2) {
        float a = (float)i / 6.0f, b = (float)(i + 1) / 6.0f;
        L(x0 + (x1 - x0) * a, y0 + (y1 - y0) * a, x0 + (x1 - x0) * b, y0 + (y1 - y0) * b, 1.3f);
    }
}

/* A shape's pictogram (also used in the folded Shapes drop-down). */
void icon_shape(struct gfx_surface *s, struct gfx_rect r, enum shape_kind k, uint32_t color)
{
    icon_s = s;
    icon_c = color;
    icon_x = (float)r.x + (float)(r.w - 20) / 2.0f;
    icon_y = (float)r.y + (float)(r.h - 20) / 2.0f;
    float w = 1.4f;
    switch (k) {
    case SHAPE_LINE:
        L(3, 17, 17, 3, w);
        break;
    case SHAPE_CURVE: {
        float px = 3, py = 16;
        for (int i = 1; i <= 12; i++) {
            float u = (float)i / 12.0f, v = 1 - u;
            float x = v * v * v * 3 + 3 * u * v * v * 6 + 3 * u * u * v * 14 + u * u * u * 17;
            float y = v * v * v * 16 + 3 * u * v * v * -2 + 3 * u * u * v * 22 + u * u * u * 4;
            L(px, py, x, y, w);
            px = x;
            py = y;
        }
        break;
    }
    case SHAPE_RECT:
        L(3, 5, 17, 5, w); L(17, 5, 17, 15, w); L(17, 15, 3, 15, w); L(3, 15, 3, 5, w);
        break;
    case SHAPE_ROUND_RECT:
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)icon_x + 2, (int32_t)icon_y + 4, 16, 12), 4,
                            1, color);
        break;
    case SHAPE_ELLIPSE:
        gfx_draw_circle(s, icon_x + 10, icon_y + 10, 7.0f, w, color);
        break;
    case SHAPE_POLYGON:
        L(3, 15, 6, 4, w); L(6, 4, 14, 7, w); L(14, 7, 17, 15, w); L(17, 15, 9, 12, w);
        L(9, 12, 3, 15, w);
        break;
    default: {
        struct fpoint p[12];
        int n = shape_outline(k, 3, 3, 17, 17, p);
        for (int i = 0; i < n; i++)
            L(p[i].x, p[i].y, p[(i + 1) % n].x, p[(i + 1) % n].y, w);
        break;
    }
    }
}

static void icon_draw(struct gfx_surface *s, struct gfx_rect r, int icon, uint32_t c)
{
    if (icon >= IC_SHAPE_FIRST) {
        icon_shape(s, r, (enum shape_kind)(icon - IC_SHAPE_FIRST), c);
        return;
    }
    icon_s = s;
    icon_c = c;
    icon_x = (float)r.x + (float)(r.w - 20) / 2.0f;
    icon_y = (float)r.y + (float)(r.h - 20) / 2.0f;
    uint32_t accent = LOOK_ACCENT, light = gfx_rgb(0xDD, 0xE6, 0xF2);
    switch (icon) {
    case IC_PASTE:
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)icon_x + 2, (int32_t)icon_y + 3, 13, 16), 2,
                            1, c);
        R(5, 1, 7, 4, c);
        R(8, 8, 10, 11, light);
        Lc(10, 11, 16, 11, 1, accent);
        Lc(10, 14, 16, 14, 1, accent);
        break;
    case IC_CUT:
        gfx_draw_circle(s, icon_x + 6, icon_y + 15, 2.6f, 1.5f, c);
        gfx_draw_circle(s, icon_x + 14, icon_y + 15, 2.6f, 1.5f, c);
        L(7.5f, 12.8f, 14, 2, 1.5f);
        L(12.5f, 12.8f, 6, 2, 1.5f);
        break;
    case IC_COPY:
        gfx_draw_rect(s, gfx_rect_make((int32_t)icon_x + 2, (int32_t)icon_y + 2, 10, 12), 1, c);
        R(7, 6, 11, 13, LOOK_TOOLBAR);
        gfx_draw_rect(s, gfx_rect_make((int32_t)icon_x + 7, (int32_t)icon_y + 6, 11, 13), 1, c);
        break;
    case IC_SELECT:
        dashed_line(2, 4, 18, 4); dashed_line(18, 4, 18, 16);
        dashed_line(18, 16, 2, 16); dashed_line(2, 16, 2, 4);
        break;
    case IC_SELECT_FREE:
        for (int i = 0; i < 16; i += 2) {
            float a0 = (float)i * 6.2832f / 16.0f, a1 = (float)(i + 1) * 6.2832f / 16.0f;
            L(10 + 8 * gfx_cos(a0), 10 + 6 * gfx_sin(a0), 10 + 8 * gfx_cos(a1),
              10 + 6 * gfx_sin(a1), 1.3f);
        }
        break;
    case IC_CROP:
        L(6, 1, 6, 14, 2); L(6, 14, 19, 14, 2);
        L(1, 6, 14, 6, 2); L(14, 6, 14, 19, 2);
        break;
    case IC_RESIZE:
        gfx_draw_rect(s, gfx_rect_make((int32_t)icon_x + 1, (int32_t)icon_y + 10, 9, 9), 1, c);
        dashed_line(1, 2, 18, 2); dashed_line(18, 2, 18, 19);
        L(7, 13, 15, 5, 1.5f); L(15, 5, 10, 5, 1.5f); L(15, 5, 15, 10, 1.5f);
        break;
    case IC_ROTATE: {
        float px = 10 + 7 * gfx_cos(3.6f), py = 10 + 7 * gfx_sin(3.6f);
        for (int i = 1; i <= 12; i++) {
            float a = 3.6f + (float)i * 0.42f;
            float x = 10 + 7 * gfx_cos(a), y = 10 + 7 * gfx_sin(a);
            L(px, py, x, y, 1.6f);
            px = x;
            py = y;
        }
        L(px, py, px - 4, py - 1, 1.6f);
        L(px, py, px + 0.5f, py - 4.5f, 1.6f);
        break;
    }
    case IC_PENCIL:
        Lc(5, 15, 14, 6, 4.5f, gfx_rgb(0xF2, 0xB8, 0x3A));
        Lc(14, 6, 16.5f, 3.5f, 4.5f, gfx_rgb(0xE8, 0x8A, 0x9A));
        Lc(5, 15, 2.5f, 17.5f, 2.2f, c);
        break;
    case IC_FILL:
        L(3, 9, 9, 3, 1.5f); L(9, 3, 16, 10, 1.5f); L(16, 10, 10, 16, 1.5f); L(10, 16, 3, 9, 1.5f);
        Lc(5, 10, 14, 10, 2.5f, accent);
        gfx_fill_circle(s, icon_x + 17, icon_y + 15.5f, 2.2f, accent);
        break;
    case IC_TEXT: {
        const struct gfx_font *f = gfx_font_get(GFX_FONT_SANS_BOLD, 20);
        gfx_draw_text_in(s, f, r, "A", GFX_ALIGN_CENTER, c);
        break;
    }
    case IC_ERASER:
        Lc(5, 14, 9, 10, 6.5f, gfx_rgb(0xE8, 0x8A, 0x9A));
        Lc(9, 10, 15, 4, 6.5f, light);
        L(2, 18.5f, 18, 18.5f, 1);
        break;
    case IC_PICKER:
        L(3, 17, 12, 8, 1.8f);
        L(12, 8, 16, 4, 5);
        L(10, 6, 14, 10, 1.5f);
        break;
    case IC_MAGNIFIER:
        gfx_draw_circle(s, icon_x + 8, icon_y + 8, 5.5f, 2, c);
        L(12, 12, 17.5f, 17.5f, 3);
        break;
    case IC_BRUSH:
        L(3, 16, 7, 10, 3); L(7, 10, 12, 12, 3); L(12, 12, 17, 4, 3);
        break;
    case IC_CALLI_1:
    case IC_CALLI_2:
        for (int i = 0; i < 4; i++) {
            float o = (float)i * 0.8f, oy = icon == IC_CALLI_1 ? -o : o;
            L(3 + o, 15 + oy, 8 + o, 8 + oy, 1);
            L(8 + o, 8 + oy, 12 + o, 13 + oy, 1);
            L(12 + o, 13 + oy, 16 + o, 6 + oy, 1);
        }
        break;
    case IC_AIRBRUSH: {
        static const int8_t dots[][2] = {
            { 10, 10 }, { 6, 8 }, { 13, 6 }, { 8, 13 }, { 14, 12 }, { 4, 11 }, { 11, 3 },
            { 16, 9 }, { 7, 4 }, { 12, 16 }, { 5, 15 }, { 16, 15 }, { 9, 7 }, { 3, 6 },
        };
        for (size_t i = 0; i < sizeof dots / sizeof dots[0]; i++)
            gfx_fill_circle(s, icon_x + dots[i][0], icon_y + dots[i][1], 1.1f, c);
        break;
    }
    case IC_MARKER:
        Lc(3, 13, 17, 7, 6, gfx_rgba(0xF2, 0xD0, 0x3A, 0xB0));
        L(3, 16, 17, 16, 1);
        break;
    case IC_SIZE:
        L(2, 4, 18, 4, 1); L(2, 8, 18, 8, 2); L(2, 12.5f, 18, 12.5f, 3); L(2, 17.5f, 18, 17.5f, 4);
        break;
    case IC_WHEEL: {
        static const uint32_t wheel[6] = { 0xFFE53935, 0xFFFDD835, 0xFF43A047, 0xFF00ACC1,
                                           0xFF1E88E5, 0xFF8E24AA };
        for (int i = 0; i < 6; i++) {
            float a = (float)i * 6.2832f / 6.0f - 1.5708f;
            gfx_fill_circle(s, icon_x + 10 + 6 * gfx_cos(a), icon_y + 10 + 6 * gfx_sin(a), 3.2f,
                            wheel[i]);
        }
        break;
    }
    case IC_SHAPES:
        gfx_draw_circle(s, icon_x + 7, icon_y + 7, 5, 1.4f, c);
        L(9, 17, 18, 17, 1.4f); L(18, 17, 18, 9, 1.4f); L(18, 9, 9, 9, 1.4f); L(9, 9, 9, 17, 1.4f);
        break;
    default:
        break;
    }
}

/* ----------------------------------------------------------- layout -- */

static int add(enum item_kind kind, enum action action, int value, struct gfx_rect r, int icon,
               const char *label, const char *hint)
{
    if (item_count == MAX_ITEMS)
        return -1;
    struct item *it = &items[item_count];
    memset(it, 0, sizeof *it);
    it->kind = kind;
    it->action = action;
    it->value = value;
    it->r = r;
    it->icon = icon;
    it->label = label;
    it->hint = hint;
    return item_count++;
}

static int add_command(enum item_kind kind, enum command c, struct gfx_rect r, int icon,
                       const char *label, const char *hint)
{
    return add(kind, ACT_COMMAND, (int)c, r, icon, label, hint);
}

static const char *const tool_hints[TOOL_COUNT] = {
    [TOOL_PENCIL]    = "Pencil: draw free-form lines (left: colour 1, right: colour 2)",
    [TOOL_FILL]      = "Fill: fill an area of one colour (left: colour 1, right: colour 2)",
    [TOOL_TEXT]      = "Text: drag out a box and type; click outside to finish",
    [TOOL_ERASER]    = "Eraser: paint with colour 2",
    [TOOL_PICKER]    = "Colour picker: take a colour from the picture (left: 1, right: 2)",
    [TOOL_MAGNIFIER] = "Magnifier: left click zooms in, right click zooms out",
};
static const int tool_icons[TOOL_COUNT] = {
    [TOOL_PENCIL] = IC_PENCIL, [TOOL_FILL] = IC_FILL, [TOOL_TEXT] = IC_TEXT,
    [TOOL_ERASER] = IC_ERASER, [TOOL_PICKER] = IC_PICKER, [TOOL_MAGNIFIER] = IC_MAGNIFIER,
};
static const enum tool tool_order[6] = { TOOL_PENCIL, TOOL_FILL, TOOL_TEXT, TOOL_ERASER,
                                         TOOL_PICKER, TOOL_MAGNIFIER };
static const char *const brush_names[BRUSH_COUNT] = {
    "Brush", "Calligraphy brush 1", "Calligraphy brush 2", "Airbrush", "Marker",
};
static const char *const brush_hints[BRUSH_COUNT] = {
    "Brush: a round brush", "Calligraphy brush: a slanted nib (/)",
    "Calligraphy brush: a slanted nib (\\)", "Airbrush: sprays dots while held",
    "Marker: see-through ink",
};
static const int brush_icons[BRUSH_COUNT] = { IC_BRUSH, IC_CALLI_1, IC_CALLI_2, IC_AIRBRUSH,
                                              IC_MARKER };
static const char *const face_names[FACE_COUNT] = { "Sans", "Bold", "Mono" };

/* The width of a folded group's button. */
#define FOLDED_W 62

/* Lay out group g at x; returns its width. Folded: one drop-down. */
static int32_t layout_group(int g, int32_t x, int32_t top, bool folded)
{
    int32_t y1 = top + ROW_1, y2 = top + ROW_2;
    int32_t start = x;
    if (folded) {
        static const int folded_icons[G_COUNT] = { IC_PASTE, IC_SELECT, IC_PENCIL, IC_BRUSH,
                                                   IC_SHAPES, IC_SIZE, IC_WHEEL };
        int i = add(ITEM_BIG, ACT_GROUP_MENU, g, gfx_rect_make(x, top + 6, FOLDED_W, BIG_H),
                    folded_icons[g], group_names[g], "The choices of this group");
        if (i >= 0)
            items[i].dropdown = true;
        return FOLDED_W;
    }
    switch (g) {
    case G_CLIPBOARD:
        add_command(ITEM_BIG, CMD_PASTE, gfx_rect_make(x, top + 6, 46, BIG_H), IC_PASTE, "Paste",
                    "Paste (Ctrl+V): a picture from the clipboard");
        x += 46 + GAP;
        add_command(ITEM_SMALL_LABEL, CMD_CUT, gfx_rect_make(x, y1, 64, SMALL), IC_CUT, "Cut",
                    "Cut (Ctrl+X): the selection to the clipboard");
        add_command(ITEM_SMALL_LABEL, CMD_COPY, gfx_rect_make(x, y2, 64, SMALL), IC_COPY, "Copy",
                    "Copy (Ctrl+C): the selection to the clipboard");
        x += 64;
        break;
    case G_IMAGE: {
        int i = add(ITEM_BIG, ACT_SELECT_MENU, 0, gfx_rect_make(x, top + 6, 52, BIG_H),
                    app.tool == TOOL_SELECT_FREE ? IC_SELECT_FREE : IC_SELECT, "Select",
                    "Select: an area to move, copy or change (drop-down: more)");
        if (i >= 0)
            items[i].dropdown = true;
        x += 52 + GAP;
        /* Crop, Resize, Rotate: three short rows, one under the other. */
        add_command(ITEM_SMALL_LABEL, CMD_CROP, gfx_rect_make(x, top + 6, 84, 20), IC_CROP,
                    "Crop", "Crop (Ctrl+Shift+X): keep only the selection");
        add_command(ITEM_SMALL_LABEL, CMD_RESIZE, gfx_rect_make(x, top + 26, 84, 20), IC_RESIZE,
                    "Resize", "Resize and skew (Ctrl+W)");
        i = add(ITEM_SMALL_LABEL, ACT_ROTATE_MENU, 0, gfx_rect_make(x, top + 46, 84, 20),
                IC_ROTATE, "Rotate", "Rotate or flip the picture or the selection");
        if (i >= 0)
            items[i].dropdown = true;
        x += 84;
        break;
    }
    case G_TOOLS:
        for (int i = 0; i < 6; i++) {
            enum tool t = tool_order[i];
            add(ITEM_SMALL, ACT_TOOL, t,
                gfx_rect_make(x + (i % 3) * (SMALL + GAP), i < 3 ? y1 : y2, SMALL, SMALL),
                tool_icons[t], NULL, tool_hints[t]);
        }
        x += 3 * SMALL + 2 * GAP;
        break;
    case G_BRUSHES:
        for (int i = 0; i < BRUSH_COUNT; i++)
            add(ITEM_SMALL, ACT_BRUSH, i,
                gfx_rect_make(x + (i % 3) * (SMALL + GAP), i < 3 ? y1 : y2, SMALL, SMALL),
                brush_icons[i], NULL, brush_hints[i]);
        x += 3 * SMALL + 2 * GAP;
        break;
    case G_SHAPES:
        if (app.tool == TOOL_TEXT) {
            /* The Text group takes the Shapes group's place. */
            for (int i = 0; i < FACE_COUNT; i++)
                add(ITEM_TEXT, ACT_FACE, i, gfx_rect_make(x + i * 52, y1, 50, SMALL), 0,
                    face_names[i], "The text's font");
            int i = add(ITEM_TEXT, ACT_TEXT_SIZE_MENU, 0, gfx_rect_make(x, y2, 76, SMALL), 0,
                        NULL, "The text's size");
            if (i >= 0)
                items[i].dropdown = true;
            add(ITEM_TEXT, ACT_TEXT_OPAQUE, 0, gfx_rect_make(x + 80, y2, 74, SMALL), 0, NULL,
                "Background: transparent, or filled with colour 2");
            x += 3 * 52 - 2;
            break;
        }
        for (int i = 0; i < SHAPE_COUNT; i++)
            add(ITEM_SMALL, ACT_SHAPE, i,
                gfx_rect_make(x + (i % 6) * (SMALL + GAP), i < 6 ? y1 : y2, SMALL, SMALL),
                IC_SHAPE_FIRST + i, NULL, shape_name((enum shape_kind)i));
        x += 6 * SMALL + 5 * GAP + 6;
        {
            int i = add(ITEM_TEXT, ACT_OUTLINE_MENU, 0, gfx_rect_make(x, y1, 84, SMALL), 0,
                        "Outline", "Shape outline: none, or solid in colour 1");
            if (i >= 0)
                items[i].dropdown = true;
            i = add(ITEM_TEXT, ACT_FILL_MENU, 0, gfx_rect_make(x, y2, 84, SMALL), 0, "Fill",
                    "Shape fill: none, or solid in colour 2");
            if (i >= 0)
                items[i].dropdown = true;
        }
        x += 84;
        break;
    case G_SIZE: {
        int i = add(ITEM_BIG, ACT_SIZE_MENU, 0, gfx_rect_make(x, top + 6, 48, BIG_H), IC_SIZE,
                    "Size", "Size: the width of lines, brushes and the eraser");
        if (i >= 0)
            items[i].dropdown = true;
        x += 48;
        break;
    }
    case G_COLORS:
        add(ITEM_COLOR_SLOT, ACT_COLOR_SLOT, 0, gfx_rect_make(x, top + 6, 46, BIG_H), 0,
            "Colour 1", "Colour 1: the left button's (and outlines')");
        x += 46 + GAP;
        add(ITEM_COLOR_SLOT, ACT_COLOR_SLOT, 1, gfx_rect_make(x, top + 6, 46, BIG_H), 0,
            "Colour 2", "Colour 2: the right button's, the eraser's and fills'");
        x += 46 + 6;
        for (int i = 0; i < PALETTE_COUNT; i++)
            add(ITEM_SWATCH, ACT_SWATCH, i,
                gfx_rect_make(x + (i % 10) * 20, top + 7 + (i / 10) * 20, 18, 18), 0, NULL,
                "Pick this colour (left: colour 1, right: colour 2)");
        for (int i = 0; i < CUSTOM_COUNT; i++)
            add(ITEM_SWATCH, ACT_CUSTOM, i, gfx_rect_make(x + i * 20, top + 47, 18, 18), 0, NULL,
                "A custom colour (Edit colours adds them)");
        x += 10 * 20 + 6;
        add_command(ITEM_BIG, CMD_EDIT_COLORS, gfx_rect_make(x, top + 6, 50, BIG_H), IC_WHEEL,
                    "Edit", "Edit colours: mix any colour");
        x += 50;
        break;
    default:
        break;
    }
    return x - start;
}

void toolbar_layout(void)
{
    struct gfx_rect bar = app.view.toolbar;
    item_count = 0;
    group_count = 0;
    hover = pressed = -1;
    laid_out_for_text = app.tool == TOOL_TEXT;
    if (gfx_rect_empty(bar))
        return;
    /* Measure: lay out unfolded, and fold groups while it is too wide. */
    static const int fold_order[] = { G_BRUSHES, G_SHAPES, G_TOOLS, G_IMAGE, G_CLIPBOARD };
    bool folded[G_COUNT] = { false };
    for (size_t round = 0; round <= sizeof fold_order / sizeof fold_order[0]; round++) {
        item_count = 0;
        group_count = 0;
        int32_t x = bar.x + 6;
        for (int g = 0; g < G_COUNT; g++) {
            int32_t w = layout_group(g, x + GROUP_PAD, bar.y, folded[g]);
            groups[group_count].label = group_names[g];
            groups[group_count].r = gfx_rect_make(x, bar.y, w + 2 * GROUP_PAD, bar.h);
            group_count++;
            x += w + 2 * GROUP_PAD;
        }
        if (x <= bar.x + bar.w || round == sizeof fold_order / sizeof fold_order[0])
            break;
        folded[fold_order[round]] = true;
    }
}

void toolbar_damage(void)
{
    /* The Text group takes the Shapes group's place while the text tool
     * is in use: lay out again when that changes. */
    if (laid_out_for_text != (app.tool == TOOL_TEXT))
        toolbar_layout();
    view_damage(app.view.toolbar);
}

/* --------------------------------------------------------- painting -- */

static bool item_on(const struct item *it)
{
    switch (it->action) {
    case ACT_TOOL:   return app.tool == (enum tool)it->value;
    case ACT_BRUSH:  return app.tool == TOOL_BRUSH && app.brush == (enum brush)it->value;
    case ACT_SHAPE:  return app.tool == TOOL_SHAPE && app.shape_kind == (enum shape_kind)it->value;
    case ACT_SELECT_MENU:
        return app.tool == TOOL_SELECT_RECT || app.tool == TOOL_SELECT_FREE;
    case ACT_FACE:   return app.face == (enum text_face)it->value;
    case ACT_GROUP_MENU:
        return (it->value == G_BRUSHES && app.tool == TOOL_BRUSH) ||
               (it->value == G_SHAPES && app.tool == TOOL_SHAPE);
    default:         return false;
    }
}

static bool item_enabled(const struct item *it)
{
    if (it->action == ACT_COMMAND)
        return command_enabled((enum command)it->value);
    if (it->action == ACT_CUSTOM)
        return it->value < app.custom_count;
    return true;
}

static void item_paint(struct gfx_surface *s, int index)
{
    const struct item *it = &items[index];
    bool enabled = item_enabled(it);
    unsigned flags = (index == hover && enabled ? LOOK_HOT : 0) |
                     (index == pressed && index == hover ? LOOK_DOWN : 0) |
                     (item_on(it) ? LOOK_ON : 0);
    uint32_t fg = enabled ? LOOK_TEXT : LOOK_DISABLED;
    struct gfx_rect r = it->r;
    switch (it->kind) {
    case ITEM_BIG: {
        look_hover(s, r, 6, flags);
        if (flags & LOOK_ON)
            gfx_draw_round_rect(s, r, 6, 1, LOOK_ACCENT);
        icon_draw(s, gfx_rect_make(r.x, r.y + 6, r.w, 24), it->icon, fg);
        char label[32];
        snprintf(label, sizeof label, "%s", it->label ? it->label : "");
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(r.x + 2, r.y + 32, r.w - 4, 16), label,
                         GFX_ALIGN_CENTER, fg);
        if (it->dropdown)
            look_chevron(s, (float)r.x + (float)r.w / 2.0f, (float)(r.y + 52), 1, LOOK_TEXT_2);
        break;
    }
    case ITEM_SMALL:
        look_hover(s, r, 5, flags);
        if (flags & LOOK_ON) {
            gfx_fill_round_rect(s, r, 5, gfx_rgba(0x2D, 0x7D, 0xD2, 0x60));
            gfx_draw_round_rect(s, r, 5, 1, LOOK_ACCENT);
        }
        icon_draw(s, gfx_rect_make(r.x + (r.w - 20) / 2, r.y + (r.h - 20) / 2, 20, 20), it->icon,
                  fg);
        break;
    case ITEM_SMALL_LABEL:
        look_hover(s, r, 5, flags);
        icon_draw(s, gfx_rect_make(r.x + 4, r.y + (r.h - 20) / 2, 20, 20), it->icon, fg);
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(r.x + 28, r.y, r.w - 28, r.h), it->label,
                         GFX_ALIGN_LEFT, fg);
        if (it->dropdown)
            look_chevron(s, (float)(r.x + r.w - 8), (float)r.y + (float)r.h / 2.0f, 1,
                         LOOK_TEXT_2);
        break;
    case ITEM_TEXT: {
        char label[40];
        const char *text = it->label;
        if (it->action == ACT_TEXT_SIZE_MENU) {
            snprintf(label, sizeof label, "%d px", (int)app.text_size);
            text = label;
        } else if (it->action == ACT_TEXT_OPAQUE) {
            text = app.text_opaque ? "Opaque" : "Transparent";
        }
        look_hover(s, r, 5, flags);
        if (flags & LOOK_ON) {
            gfx_fill_round_rect(s, r, 5, gfx_rgba(0x2D, 0x7D, 0xD2, 0x60));
            gfx_draw_round_rect(s, r, 5, 1, LOOK_ACCENT);
        }
        gfx_draw_text_in(s, fonts.ui, gfx_rect_make(r.x + 6, r.y, r.w - (it->dropdown ? 20 : 12),
                                                    r.h), text, GFX_ALIGN_LEFT, fg);
        if (it->dropdown)
            look_chevron(s, (float)(r.x + r.w - 9), (float)r.y + (float)r.h / 2.0f, 1,
                         LOOK_TEXT_2);
        break;
    }
    case ITEM_SWATCH: {
        bool custom = it->action == ACT_CUSTOM;
        if (custom && it->value >= app.custom_count) {
            gfx_draw_rect(s, r, 1, gfx_rgba(0x80, 0x80, 0x80, 0x60));
            break;
        }
        uint32_t c = custom ? app.custom[it->value] : palette[it->value];
        gfx_fill_rect(s, r, c);
        gfx_draw_rect(s, r, 1, index == hover ? LOOK_TEXT : gfx_rgba(0xFF, 0xFF, 0xFF, 0x40));
        break;
    }
    case ITEM_COLOR_SLOT: {
        look_hover(s, r, 6, flags);
        struct gfx_rect sw = gfx_rect_make(r.x + 9, r.y + 6, 28, 28);
        gfx_fill_rect(s, sw, app.color[it->value]);
        gfx_draw_rect(s, gfx_rect_inset(sw, 1), 1, gfx_rgba(0xFF, 0xFF, 0xFF, 0x70));
        char label[16];
        snprintf(label, sizeof label, "Colour");
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x, r.y + 36, r.w, 12), label,
                         GFX_ALIGN_CENTER, LOOK_TEXT_2);
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x, r.y + 47, r.w, 12),
                         it->value == 0 ? "1" : "2", GFX_ALIGN_CENTER, LOOK_TEXT_2);
        break;
    }
    }
}

void toolbar_paint(struct gfx_surface *s, struct gfx_rect clip)
{
    struct gfx_rect bar = app.view.toolbar;
    struct gfx_rect c = gfx_rect_intersect(clip, bar);
    if (gfx_rect_empty(c))
        return;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(c, saved));
    gfx_fill_rect(s, c, LOOK_TOOLBAR);
    gfx_draw_hline(s, bar.x, bar.y + bar.h - 1, bar.w, gfx_rgba(0, 0, 0, 0x70));
    for (int g = 0; g < group_count; g++) {
        struct gfx_rect r = groups[g].r;
        gfx_draw_text_in(s, fonts.small, gfx_rect_make(r.x, bar.y + bar.h - 20, r.w, 16),
                         g == G_SHAPES && app.tool == TOOL_TEXT ? "Text" : groups[g].label,
                         GFX_ALIGN_CENTER, LOOK_TEXT_3);
        if (g + 1 < group_count)
            look_separator_v(s, r.x + r.w - 1, bar.y + 8, bar.h - 16);
    }
    for (int i = 0; i < item_count; i++)
        if (gfx_rect_overlaps(items[i].r, c))
            item_paint(s, i);
    gfx_set_clip(s, saved);
}

const char *toolbar_hint(void)
{
    return hover >= 0 ? items[hover].hint : NULL;
}

/* ------------------------------------------------------------- popup -- */

/* A drop-down list under a tool bar item. */
struct popup_item {
    const char *label;
    enum action action;
    int         value;
    bool        checked;
    bool        enabled;
    int         icon;                   /* IC_*, or -1 - line width preview */
    int         line_width;
};
#define POPUP_MAX 16
static struct {
    bool              open;
    struct gfx_rect   r;
    struct popup_item items[POPUP_MAX];
    int               count, hover;
    char              labels[POPUP_MAX][24];
} popup;

bool toolbar_popup_open(void)
{
    return popup.open;
}

void toolbar_popup_close(void)
{
    if (!popup.open)
        return;
    view_damage(look_flyout_extent(popup.r));
    popup.open = false;
}

static void popup_add(const char *label, enum action action, int value, bool checked,
                      bool enabled, int icon)
{
    if (popup.count == POPUP_MAX)
        return;
    struct popup_item *p = &popup.items[popup.count++];
    p->label = label;
    p->action = action;
    p->value = value;
    p->checked = checked;
    p->enabled = enabled;
    p->icon = icon;
    p->line_width = 0;
}

static void popup_command(const char *label, enum command c)
{
    popup_add(label, ACT_COMMAND, (int)c, command_checked(c), command_enabled(c), 0);
}

static void popup_show(struct gfx_rect under)
{
    int32_t w = 220;
    int32_t h = 2 * LOOK_MENU_PAD + popup.count * LOOK_MENU_ROW;
    int32_t x = under.x;
    if (x + w > app.view.width - 4)
        x = app.view.width - 4 - w;
    if (x < 0)
        x = 0;
    popup.r = gfx_rect_make(x, under.y + under.h + 2, w, h);
    popup.hover = -1;
    popup.open = true;
    view_damage(look_flyout_extent(popup.r));
}

static void open_group_menu(int g, struct gfx_rect under)
{
    popup.count = 0;
    switch (g) {
    case G_CLIPBOARD:
        popup_command("Paste", CMD_PASTE);
        popup_command("Cut", CMD_CUT);
        popup_command("Copy", CMD_COPY);
        break;
    case G_IMAGE:
        popup_command("Rectangle selection", CMD_SELECT_RECT_TOOL);
        popup_command("Free-form selection", CMD_SELECT_FREE_TOOL);
        popup_command("Crop", CMD_CROP);
        popup_command("Resize and skew...", CMD_RESIZE);
        popup_command("Rotate right 90\xC2\xB0", CMD_ROTATE_RIGHT);
        popup_command("Rotate left 90\xC2\xB0", CMD_ROTATE_LEFT);
        popup_command("Flip vertical", CMD_FLIP_VERTICAL);
        popup_command("Flip horizontal", CMD_FLIP_HORIZONTAL);
        break;
    case G_TOOLS:
        for (int i = 0; i < 6; i++) {
            static const char *const names[6] = { "Pencil", "Fill", "Text", "Eraser",
                                                  "Colour picker", "Magnifier" };
            popup_add(names[i], ACT_TOOL, tool_order[i], app.tool == tool_order[i], true,
                      tool_icons[tool_order[i]]);
        }
        break;
    case G_BRUSHES:
        for (int i = 0; i < BRUSH_COUNT; i++)
            popup_add(brush_names[i], ACT_BRUSH, i,
                      app.tool == TOOL_BRUSH && app.brush == (enum brush)i, true, brush_icons[i]);
        break;
    case G_SHAPES:
        for (int i = 0; i < SHAPE_COUNT; i++)
            popup_add(shape_name((enum shape_kind)i), ACT_SHAPE, i,
                      app.tool == TOOL_SHAPE && app.shape_kind == (enum shape_kind)i, true,
                      IC_SHAPE_FIRST + i);
        /* The Outline and Fill drop-downs are folded in too. */
        popup_add("Outline: none", ACT_SET_OUTLINE, STYLE_NONE, app.outline == STYLE_NONE, true, 0);
        popup_add("Outline: solid (colour 1)", ACT_SET_OUTLINE, STYLE_SOLID,
                  app.outline == STYLE_SOLID, true, 0);
        popup_add("Fill: none", ACT_SET_FILL, STYLE_NONE, app.fill == STYLE_NONE, true, 0);
        popup_add("Fill: solid (colour 2)", ACT_SET_FILL, STYLE_SOLID, app.fill == STYLE_SOLID,
                  true, 0);
        break;
    default:
        return;
    }
    popup_show(under);
}

static void open_dropdown(const struct item *it)
{
    popup.count = 0;
    switch (it->action) {
    case ACT_SELECT_MENU:
        popup_command("Rectangle selection", CMD_SELECT_RECT_TOOL);
        popup_command("Free-form selection", CMD_SELECT_FREE_TOOL);
        popup_command("Select all", CMD_SELECT_ALL);
        popup_command("Invert selection", CMD_INVERT_SELECTION);
        popup_command("Delete", CMD_DELETE);
        popup_command("Transparent selection", CMD_TRANSPARENT);
        break;
    case ACT_ROTATE_MENU:
        popup_command("Rotate right 90\xC2\xB0", CMD_ROTATE_RIGHT);
        popup_command("Rotate left 90\xC2\xB0", CMD_ROTATE_LEFT);
        popup_command("Rotate 180\xC2\xB0", CMD_ROTATE_180);
        popup_command("Flip vertical", CMD_FLIP_VERTICAL);
        popup_command("Flip horizontal", CMD_FLIP_HORIZONTAL);
        break;
    case ACT_OUTLINE_MENU:
    case ACT_FILL_MENU: {
        bool outline = it->action == ACT_OUTLINE_MENU;
        enum shape_style st = outline ? app.outline : app.fill;
        enum action set = outline ? ACT_SET_OUTLINE : ACT_SET_FILL;
        popup_add(outline ? "No outline" : "No fill", set, STYLE_NONE, st == STYLE_NONE, true, 0);
        popup_add(outline ? "Solid colour (colour 1)" : "Solid colour (colour 2)", set,
                  STYLE_SOLID, st == STYLE_SOLID, true, 0);
        break;
    }
    case ACT_SIZE_MENU:
        for (int i = 0; i < SIZE_COUNT; i++) {
            snprintf(popup.labels[i], sizeof popup.labels[i], "%d px", (int)size_choices[i]);
            popup_add(popup.labels[i], ACT_SET_SIZE, size_choices[i],
                      app.size == size_choices[i], true, -1);
            popup.items[popup.count - 1].line_width = size_choices[i];
        }
        break;
    case ACT_TEXT_SIZE_MENU:
        for (int i = 0; i < TEXT_SIZE_COUNT; i++) {
            snprintf(popup.labels[i], sizeof popup.labels[i], "%d px", (int)text_sizes[i]);
            popup_add(popup.labels[i], ACT_SET_TEXT_SIZE, text_sizes[i],
                      app.text_size == text_sizes[i], true, 0);
        }
        break;
    default:
        return;
    }
    popup_show(it->r);
}

void toolbar_popup_paint(struct gfx_surface *s, struct gfx_rect clip)
{
    if (!popup.open || !gfx_rect_overlaps(look_flyout_extent(popup.r), clip))
        return;
    look_menu(s, popup.r);
    for (int i = 0; i < popup.count; i++) {
        const struct popup_item *p = &popup.items[i];
        struct gfx_rect row = gfx_rect_make(popup.r.x, popup.r.y + LOOK_MENU_PAD + i * LOOK_MENU_ROW,
                                            popup.r.w, LOOK_MENU_ROW);
        unsigned flags = (!p->enabled ? LOOK_OFF : 0) | (i == popup.hover ? LOOK_HOT : 0) |
                         (p->checked ? LOOK_ON : 0);
        if (p->icon != 0) {
            /* An icon or a line in front of the label (check marks are
             * then shown by the row's own mark). */
            look_menu_item(s, row, "", NULL, flags & ~LOOK_ON);
            if (p->checked)
                gfx_fill_round_rect(s, gfx_rect_inset(row, -3), 5, gfx_rgba(0x2D, 0x7D, 0xD2, 0x50));
            uint32_t fg = p->enabled ? LOOK_TEXT : LOOK_DISABLED;
            if (p->icon > 0)
                icon_draw(s, gfx_rect_make(row.x + 8, row.y + 4, 20, 20), p->icon, fg);
            else
                gfx_fill_rect(s, gfx_rect_make(row.x + 10, row.y + row.h / 2 - p->line_width / 2,
                                               110, p->line_width > 0 ? p->line_width : 1), fg);
            int32_t lx = p->icon > 0 ? row.x + 36 : row.x + 132;
            gfx_draw_text_in(s, fonts.ui, gfx_rect_make(lx, row.y, row.x + row.w - lx - 8, row.h),
                             p->label, GFX_ALIGN_LEFT, fg);
        } else {
            look_menu_item(s, row, p->label, NULL, flags);
        }
    }
}

/* Do what popup item p says. */
static void popup_choose(const struct popup_item *p)
{
    toolbar_popup_close();
    switch (p->action) {
    case ACT_COMMAND:       command_run((enum command)p->value); break;
    case ACT_TOOL:          tool_select((enum tool)p->value); break;
    case ACT_BRUSH:
        app.brush = (enum brush)p->value;
        tool_select(TOOL_BRUSH);
        break;
    case ACT_SHAPE:
        tools_commit();
        app.shape_kind = (enum shape_kind)p->value;
        tool_select(TOOL_SHAPE);
        break;
    case ACT_SET_OUTLINE:   app.outline = (enum shape_style)p->value; tools_refresh_live(); break;
    case ACT_SET_FILL:      app.fill = (enum shape_style)p->value; tools_refresh_live(); break;
    case ACT_SET_SIZE:      app.size = p->value; tools_refresh_live(); break;
    case ACT_SET_TEXT_SIZE: app.text_size = p->value; tools_refresh_live(); break;
    default:                break;
    }
    toolbar_damage();
}

bool toolbar_popup_pointer(const struct input_event *e)
{
    if (!popup.open)
        return false;
    int hit = -1;
    if (gfx_rect_contains(popup.r, e->x, e->y)) {
        int i = (e->y - popup.r.y - LOOK_MENU_PAD) / LOOK_MENU_ROW;
        if (i >= 0 && i < popup.count && popup.items[i].enabled)
            hit = i;
    }
    if (hit != popup.hover) {
        popup.hover = hit;
        view_damage(popup.r);
    }
    bool pressed_now = (e->changed & e->buttons & BUTTON_LEFT) != 0;
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (released && hit >= 0) {
        struct popup_item p = popup.items[hit];
        popup_choose(&p);
    } else if (pressed_now && !gfx_rect_contains(popup.r, e->x, e->y)) {
        toolbar_popup_close();
        /* A click on another tool bar item is handled as usual. */
        return gfx_rect_contains(app.view.toolbar, e->x, e->y) ? toolbar_pointer(e) : true;
    }
    return true;
}

/* ------------------------------------------------------------ pointer -- */

static void item_click(const struct item *it, int button)
{
    switch (it->action) {
    case ACT_COMMAND:
        command_run((enum command)it->value);
        break;
    case ACT_TOOL:
        tool_select((enum tool)it->value);
        break;
    case ACT_BRUSH:
        app.brush = (enum brush)it->value;
        if (app.tool == TOOL_BRUSH)
            toolbar_damage();
        tool_select(TOOL_BRUSH);
        break;
    case ACT_SHAPE:
        /* A shape still being adjusted is finished first (its colours,
         * outline, fill and size can change; its kind can't). */
        tools_commit();
        app.shape_kind = (enum shape_kind)it->value;
        tool_select(TOOL_SHAPE);
        break;
    case ACT_COLOR_SLOT:
        dialog_colors(it->value);           /* edit that colour */
        break;
    case ACT_SWATCH:
        app.color[button] = palette[it->value];
        tools_refresh_live();
        break;
    case ACT_CUSTOM:
        if (it->value < app.custom_count) {
            app.color[button] = app.custom[it->value];
            tools_refresh_live();
        }
        break;
    case ACT_FACE:
        app.face = (enum text_face)it->value;
        tools_refresh_live();
        break;
    case ACT_TEXT_OPAQUE:
        app.text_opaque = !app.text_opaque;
        tools_refresh_live();
        break;
    case ACT_GROUP_MENU:
        open_group_menu(it->value, it->r);
        break;
    default:
        open_dropdown(it);
        break;
    }
    toolbar_damage();
    view_damage(app.view.status);
}

/*
 * SPLIT BUTTONS: Select, and Brushes and Shapes when folded, are two
 * buttons in one, as in the classic ribbon: the icon part chooses the
 * tool, the label and chevron below it open the drop-down.
 */
static bool split_top(const struct item *it, int32_t y)
{
    bool split = it->action == ACT_SELECT_MENU ||
                 (it->action == ACT_GROUP_MENU && (it->value == G_BRUSHES || it->value == G_SHAPES));
    return split && it->kind == ITEM_BIG && y < it->r.y + 30;
}

bool toolbar_pointer(const struct input_event *e)
{
    int hit = -1;
    if (gfx_rect_contains(app.view.toolbar, e->x, e->y))
        for (int i = 0; i < item_count; i++)
            if (gfx_rect_contains(items[i].r, e->x, e->y) && item_enabled(&items[i])) {
                hit = i;
                break;
            }
    if (hit != hover) {
        if (hover >= 0)
            view_damage(gfx_rect_inset(items[hover].r, 2));
        if (hit >= 0)
            view_damage(gfx_rect_inset(items[hit].r, 2));
        hover = hit;
        view_damage(app.view.status);       /* the hint */
    }
    uint32_t down = e->changed & e->buttons & (BUTTON_LEFT | BUTTON_RIGHT);
    uint32_t up = e->changed & ~e->buttons & (BUTTON_LEFT | BUTTON_RIGHT);
    if (down) {
        pressed = hit;
        if (hit >= 0) {
            view_damage(items[hit].r);
            /* Colours and drop-downs act on press; buttons on release. */
            const struct item *it = &items[hit];
            int button = (down & BUTTON_LEFT) ? 0 : 1;
            if (split_top(it, e->y) && button == 0) {
                /* The top of a split button: the tool itself. */
                pressed = -1;
                if (it->action == ACT_SELECT_MENU)
                    tool_select(app.tool == TOOL_SELECT_FREE ? TOOL_SELECT_FREE
                                                             : TOOL_SELECT_RECT);
                else
                    tool_select(it->value == G_BRUSHES ? TOOL_BRUSH : TOOL_SHAPE);
                toolbar_damage();
            } else if (it->kind == ITEM_SWATCH || it->dropdown || it->action == ACT_GROUP_MENU) {
                pressed = -1;
                item_click(it, button);
            } else if (button == 1) {
                pressed = -1;               /* right click on a button: nothing */
            }
        }
        return hit >= 0 || gfx_rect_contains(app.view.toolbar, e->x, e->y);
    }
    if (up && pressed >= 0) {
        int was = pressed;
        pressed = -1;
        view_damage(items[was].r);
        if (was == hit)
            item_click(&items[was], 0);
        return true;
    }
    return gfx_rect_contains(app.view.toolbar, e->x, e->y);
}
