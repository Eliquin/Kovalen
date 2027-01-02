/*
 * ui.c - what the Paint window shows, described for Kovalen UI (kui)
 * each frame from the state in paint.h, and the painters of the parts
 * kui has no element for: the canvas, the colour square and the hue bar.
 *
 *   .-------------------------------------------------------------------.
 *   |  File  Edit  View  Image                         garden.bmp        |  menu bar
 *   |-------------------------------------------------------------------|
 *   | [Paste] Cut  | [Select] Crop   | tools | brushes | shapes  Outline |  the ribbon
 *   |         Copy |          Resize |       |         |         Fill    |
 *   |   Clipboard  |      Image      | Tools | Brushes | Shapes  ...     |
 *   |-------------------------------------------------------------------|
 *   |  .-------------------.                                             |  the canvas
 *   |  |  the picture      |                                             |
 *   |  '-------------------'                                             |
 *   |-------------------------------------------------------------------|
 *   |  message           | 10, 20px | 800 x 500px |   100%  -  ===o=  + |  status bar
 *   '-------------------------------------------------------------------'
 *
 * THE CANVAS is one custom element (kui has no element for a zoomed,
 * scrolled picture with tools on it: TOOLKIT.md 6d). It takes the
 * keyboard raw (KUI_RAW_KEYS: the text tool types, Esc cancels, Space
 * pans), follows the pointer with every button (KUI_TRACK and
 * KUI_ALL_BUTTONS: the right draws in colour 2, the middle pans) and both
 * wheels, and hears its
 * size. view.c paints it; the rectangles view.c and tools.c marked as
 * damaged go to kui as its changed parts, so a stroke repaints a few
 * hundred pixels, not the window.
 *
 * THE RIBBON keeps today's layout (TOOLKIT.md: today's look is the
 * reference): groups of buttons with captions, folding into one button
 * each, from the right, when the window is narrow. Its controls are kui
 * buttons and segments drawn by Paint's own templates (ui_setup), with
 * Paint's pictograms (icons.c) as their images; the colours are kui
 * swatches. Everything else is kui's own: the menus, the status bar with
 * its zoom slider, the dialogs (kui dims the window behind them). They
 * follow the person's theme, accent, text size and scale.
 *
 * AGENTS (docs/AI.md 3.1, docs/AGENTS.md; TOOLKIT.md section 9). Every
 * control is named in the meaning tree, and a hidden group "Picture"
 * under the canvas says what the person sees: the picture's name and
 * size, the zoom, the tool, the colours, the selection. Exactly this an
 * agent may do (command_person_only in main.c says the rest, and main.c
 * refuses an agent's message for those again, whatever kui let through):
 * - choose: tools, brushes, shapes, sizes, outline and fill, the text's
 *   font and size, the colours (palette, Edit colours), the selection
 *   tools, Select all and Invert selection;
 * - look: zoom, fit, the pixel grid, the status bar, full screen;
 * - change the picture ONLY with the Image commands - crop, resize and
 *   skew, rotate, flip, the canvas size (Properties): each is one undo
 *   step, and the status line says an agent did it. One that would push
 *   an older undo step out of the history (its step limit or memory) is
 *   refused, said in the status line, nothing changed (audit 18 M2;
 *   history_keeps_undo): an agent never makes the person's earlier
 *   changes impossible to undo.
 * Everything else is KUI_PERSON_ONLY: the File menu and recent files,
 * Exit, Cut/Copy/Paste/Paste from (the clipboard and the person's
 * files), Undo and Redo (they would take back the person's own work),
 * Delete, and every question about the person's unsaved work. An agent
 * can't draw: the canvas takes the person's pointer and keys raw.
 */
#include "paint.h"

#define DIALOG_W      480
#define ELLIPSIS      "\xE2\x80\xA6"    /* "…": a command that asks more     */
#define DEGREE        "\xC2\xB0"
#define TIMES         "\xC3\x97"

/* The ribbon's measures (points), today's. */
#define RIBBON_H      89                /* + the line under it: 90          */
#define GROUP_PAD     7
#define SMALL         28
#define BIG_H         60
#define GAP           2
#define FOLDED_W      62
#define SWATCH        18
#define SWATCH_STEP   20

/* The colour dialog's square and bar (points). */
#define SV_SIZE       220
#define HUE_W         22

/* ----------------------------------------------------------------- ids -- */

enum group { G_CLIPBOARD, G_IMAGE, G_TOOLS, G_BRUSHES, G_SHAPES, G_SIZE, G_COLORS, G_COUNT };

static kui_id root_id(void)
{
    return kui_child_id(0, kui_key("kui-root"));
}

static kui_id page_id(void)
{
    return kui_child_id(root_id(), kui_key("paint"));
}

kui_id ui_canvas_id(void)
{
    return kui_child_id(kui_child_id(page_id(), kui_key("body")), kui_key("canvas"));
}

kui_id ui_menu_title_id(int menu)
{
    return kui_child_id(kui_child_id(page_id(), kui_key("menubar")),
                        kui_key_n("title", (uint64_t)menu));
}

kui_id ui_menu_item_id(enum command c)
{
    return kui_child_id(kui_child_id(root_id(), kui_key_n("menu", app.menu_generation)),
                        kui_key_n("cmd", (uint64_t)c));
}

kui_id ui_context_item_id(enum command c)
{
    return kui_child_id(kui_child_id(root_id(), kui_key_n("context", app.menu_generation)),
                        kui_key_n("cmd", (uint64_t)c));
}

static kui_id group_items_id(enum group g)
{
    return kui_child_id(kui_child_id(kui_child_id(page_id(), kui_key("ribbon")),
                                     kui_key_n("group", (uint64_t)g)),
                        kui_key("items"));
}

static kui_id dropdown_layer_id(void)
{
    return kui_child_id(root_id(), kui_key_n("drop", app.menu_generation));
}

kui_id ui_dropdown_item_id(enum dropdown d, int index)
{
    (void)d;
    return kui_child_id(dropdown_layer_id(), kui_key_n("item", (uint64_t)index));
}

/* Which group a drop-down's button is in, and its key there. */
static enum group dropdown_group(enum dropdown d)
{
    switch (d) {
    case DROP_SELECT: case DROP_ROTATE: case DROP_GROUP_IMAGE: return G_IMAGE;
    case DROP_OUTLINE: case DROP_FILL: case DROP_TEXT_SIZE: case DROP_GROUP_SHAPES:
        return G_SHAPES;
    case DROP_SIZE:              return G_SIZE;
    case DROP_GROUP_CLIPBOARD:   return G_CLIPBOARD;
    case DROP_GROUP_TOOLS:       return G_TOOLS;
    case DROP_GROUP_BRUSHES:     return G_BRUSHES;
    case DROP_GROUP_COLORS:      return G_COLORS;
    default:                     return G_COUNT;
    }
}

/* The column a small button sits in, in its group (its id's parent). */
static kui_id dropdown_parent_id(enum dropdown d)
{
    kui_id items = group_items_id(dropdown_group(d));
    switch (d) {
    case DROP_ROTATE:   return kui_child_id(items, kui_key("small"));
    case DROP_OUTLINE:
    case DROP_FILL:     return kui_child_id(items, kui_key("styles"));
    case DROP_TEXT_SIZE: return kui_child_id(items, kui_key_n("row", 1));
    default:            return items;
    }
}

/* A swatch in the folded Colours group's drop-down (K573). */
kui_id ui_menu_swatch_id(int index)
{
    kui_id grid = kui_child_id(kui_child_id(dropdown_layer_id(), kui_key("palette")),
                               kui_key("swatches"));
    return kui_child_id(kui_child_id(grid, kui_key_n("row", (uint64_t)(index / 10))),
                        kui_key_n("swatch", (uint64_t)index));
}

kui_id ui_dropdown_button_id(enum dropdown d)
{
    return kui_child_id(dropdown_parent_id(d), kui_key_n("drop", (uint64_t)d));
}

kui_id ui_tool_id(enum tool t)
{
    return kui_child_id(kui_child_id(kui_child_id(group_items_id(G_TOOLS), kui_key("rows")),
                                     kui_key_n("row", t >= TOOL_ERASER)),
                        kui_key_n("tool", (uint64_t)t));
}

/* Which choice a message names. A segment sends 1 (kui: "pressing sends
 * .msg with value 1"), so the ribbon's segments are known by their ids;
 * the drop-down menus' items and agents' presses of them carry the
 * choice in .value. */
static kui_id brush_id(int i)
{
    return kui_child_id(kui_child_id(kui_child_id(group_items_id(G_BRUSHES), kui_key("rows")),
                                     kui_key_n("row", (uint64_t)(i >= 3))),
                        kui_key_n("brush", (uint64_t)i));
}

static kui_id shape_id(int i)
{
    return kui_child_id(kui_child_id(kui_child_id(group_items_id(G_SHAPES), kui_key("kinds")),
                                     kui_key_n("row", (uint64_t)(i >= 6))),
                        kui_key_n("shape", (uint64_t)i));
}

static kui_id face_id(int i)
{
    return kui_child_id(kui_child_id(kui_child_id(group_items_id(G_SHAPES), kui_key("rows")),
                                     kui_key_n("row", 0)),
                        kui_key_n("face", (uint64_t)i));
}

int ui_choice(uint32_t msg, kui_id element, int32_t value)
{
    switch (msg) {
    case MSG_TOOL:
        for (int t = 0; t < TOOL_COUNT; t++)
            if (element == ui_tool_id((enum tool)t))
                return t;
        break;
    case MSG_BRUSH:
        for (int i = 0; i < BRUSH_COUNT; i++)
            if (element == brush_id(i))
                return i;
        break;
    case MSG_SHAPE:
        for (int i = 0; i < SHAPE_COUNT; i++)
            if (element == shape_id(i))
                return i;
        break;
    case MSG_FACE:
        for (int i = 0; i < FACE_COUNT; i++)
            if (element == face_id(i))
                return i;
        break;
    case MSG_SLOT:
        for (int i = 0; i < 2; i++)
            if (element == ui_slot_id(i))
                return i;
        break;
    case MSG_DROPDOWN:
        for (int d = 0; d < DROP_COUNT; d++)
            if (element == ui_dropdown_button_id((enum dropdown)d))
                return d;
        return -1;                      /* only the buttons open them */
    default:
        break;
    }
    return value;
}

kui_id ui_slot_id(int which)
{
    return kui_child_id(group_items_id(G_COLORS), kui_key_n("slot", (uint64_t)which));
}

kui_id ui_swatch_id(int index)
{
    return kui_child_id(kui_child_id(kui_child_id(group_items_id(G_COLORS), kui_key("swatches")),
                                     kui_key_n("row", (uint64_t)(index / 10))),
                        kui_key_n("swatch", (uint64_t)index));
}

kui_id ui_zoom_slider_id(void)
{
    return kui_child_id(kui_child_id(page_id(), kui_key("status")), kui_key("zoom-slider"));
}

kui_id ui_dialog_id(void)
{
    return kui_child_id(root_id(), kui_key_n("dialog", app.dialog.generation));
}

kui_id ui_dialog_button_id(int index)
{
    return kui_child_id(kui_child_id(ui_dialog_id(), kui_key("buttons")),
                        kui_key_n("button", (uint64_t)index));
}

kui_id ui_dialog_field_id(void)
{
    return kui_child_id(ui_dialog_id(), kui_key("field"));
}

/* The forms' fields sit in rows (keyed by the field's first row). */
static uint64_t field_row(enum form_field f)
{
    switch (f) {
    case FF_WIDTH: case FF_HEIGHT:          return kui_key("size");
    case FF_HORIZONTAL: case FF_VERTICAL:   return kui_key("resize");
    case FF_SKEW_H: case FF_SKEW_V:         return kui_key("skew");
    case FF_HUE: case FF_SAT: case FF_VAL:  return kui_key("hsv");
    case FF_RED: case FF_GREEN: case FF_BLUE: return kui_key("rgb");
    default:                                return kui_key("hex");
    }
}

static kui_id form_left_id(void)
{
    /* the colour dialog's fields are in its left column */
    return app.dialog.kind == DIALOG_COLORS
               ? kui_child_id(kui_child_id(ui_dialog_id(), kui_key("body")), kui_key("left"))
               : ui_dialog_id();
}

kui_id ui_form_field_id(enum form_field f)
{
    return kui_child_id(kui_child_id(form_left_id(), field_row(f)), kui_key_n("f", (uint64_t)f));
}

kui_id ui_form_option_id(enum form_option o)
{
    if (o == OPT_KEEP_RATIO)
        return kui_child_id(ui_dialog_id(), kui_key("keep"));
    return kui_child_id(kui_child_id(ui_dialog_id(), kui_key("mode")),
                        kui_key_n("opt", (uint64_t)o));
}

static kui_id dialog_right_id(void)
{
    return kui_child_id(kui_child_id(ui_dialog_id(), kui_key("body")), kui_key("right"));
}

kui_id ui_color_square_id(void)
{
    return kui_child_id(kui_child_id(dialog_right_id(), kui_key("pick")), kui_key("square"));
}

kui_id ui_hue_bar_id(void)
{
    return kui_child_id(kui_child_id(dialog_right_id(), kui_key("pick")), kui_key("hue"));
}

/* ------------------------------------------------------------ templates -- */

#define PART_PROPS(...) { .size = sizeof(struct kui_props), __VA_ARGS__ }
#define SETTERS(list) .setters = (list), .setter_count = sizeof(list) / sizeof((list)[0])
#define BIND(p) KUI_PROP_BIT(p)

static uint32_t big_template, big_choice_template, small_template, small_plain_template,
                glyph_template, text_drop_template,
                tool_template, text_choice_template, slot_template, swatch_template;

/* A flat button's face (kui's tool bar buttons): nothing until the
 * pointer is on it. */
static const struct kui_setter flat_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 6),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
/* A choice's face (a tool, a brush, a shape, a font): today's - the
 * chosen one tinted with the accent and edged in it. */
static const struct kui_setter choice_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 5),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_HOVER),
    KUI_SET(KUI_ST_PRESSED, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_PRESSED),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA, KUI_C_ACCENT | 0x60u << 16),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BORDER, KUI_C_ACCENT),
};
/* A big choice (Select, colour 1 and 2): the accent's edge only. */
static const struct kui_setter big_choice_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 6),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BORDER, KUI_C_ACCENT),
};
static const struct kui_setter label_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
static const struct kui_setter caption_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_2),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
static const struct kui_setter swatch_edge[] = {
    KUI_SET(0, 0, KUI_PR_BORDER, KUI_V_TOKEN_ALPHA, KUI_C_TEXT | 0x40u << 16),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BORDER, KUI_C_TEXT),
    KUI_SET(KUI_ST_DISABLED, 0, KUI_PR_BORDER, KUI_V_TOKEN_ALPHA, KUI_C_TEXT | 0x28u << 16),
};

/* A big button: the icon over the label, a chevron under it when it
 * opens a menu (its .mark). */
static int add_big(kui_ui *ui, const char *name, const struct kui_setter *face, uint32_t faces,
                   uint32_t *id)
{
    const struct kui_part parts[] = {
        { .kind = KUI_COLUMN, .depth = 0, .flags = KUI_PART_RING,
          .bind = BIND(KUI_PR_BACKGROUND) | BIND(KUI_PR_BORDER) | BIND(KUI_PR_RADIUS),
          .props = PART_PROPS(.pad = { .top = 8 }, .gap = 2, .align_x = KUI_CENTER),
          .setters = face, .setter_count = faces },
        { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE,
          .props = PART_PROPS(.width = KUI_FIXED(20), .height = KUI_FIXED(20)) },
        { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = BIND(KUI_PR_COLOR),
          .props = PART_PROPS(.width = KUI_GROW, .height = KUI_FIXED(18),
                              .text_align = KUI_CENTER),
          SETTERS(label_ink) },
        { .kind = KUI_MARK, .depth = 1, .show = KUI_SHOW_MARK, .bind = BIND(KUI_PR_COLOR),
          .props = PART_PROPS(.width = KUI_FIXED(8), .height = KUI_FIXED(8)),
          SETTERS(caption_ink) },
    };
    struct kui_template t = { sizeof t, name, parts, sizeof parts / sizeof parts[0] };
    return kui_template_add(ui, &t, id);
}

static int add_templates(kui_ui *ui)
{
    int err = add_big(ui, "paint-big", flat_face, sizeof flat_face / sizeof flat_face[0],
                      &big_template);
    if (err == 0)
        err = add_big(ui, "paint-big-choice", big_choice_face,
                      sizeof big_choice_face / sizeof big_choice_face[0], &big_choice_template);
    if (err < 0)
        return err;
    /* A small button: the icon, the label, a chevron if it opens a menu. */
    const struct kui_part small[] = {
        { .kind = KUI_ROW, .depth = 0, .flags = KUI_PART_RING,
          .bind = BIND(KUI_PR_BACKGROUND) | BIND(KUI_PR_BORDER) | BIND(KUI_PR_RADIUS),
          .props = PART_PROPS(.pad = { .left = 4, .right = 4 }, .gap = 4,
                              .align_y = KUI_CENTER),
          SETTERS(flat_face) },
        { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE,
          .props = PART_PROPS(.width = KUI_FIXED(20), .height = KUI_FIXED(20)) },
        { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = BIND(KUI_PR_COLOR),
          .props = PART_PROPS(.width = KUI_GROW, .height = KUI_GROW), SETTERS(label_ink) },
        { .kind = KUI_MARK, .depth = 1, .show = KUI_SHOW_MARK, .bind = BIND(KUI_PR_COLOR),
          .props = PART_PROPS(.width = KUI_FIXED(8), .height = KUI_FIXED(8)),
          SETTERS(caption_ink) },
    };
    struct kui_template t = { sizeof t, "paint-small", small, sizeof small / sizeof small[0] };
    err = kui_template_add(ui, &t, &small_template);
    if (err < 0)
        return err;
    /* The same without the chevron's room (Cut, Copy, Crop, Resize). */
    t = (struct kui_template){ sizeof t, "paint-small-plain", small, 3 };
    err = kui_template_add(ui, &t, &small_plain_template);
    if (err < 0)
        return err;
    /* A flat square with one character (the status bar's − and +: kui's
     * flat button keeps its label's padding, too wide for 28 points). */
    const struct kui_part glyph[] = {
        { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
          .bind = BIND(KUI_PR_BACKGROUND) | BIND(KUI_PR_BORDER) | BIND(KUI_PR_RADIUS),
          .props = PART_PROPS(.align_x = KUI_CENTER, .align_y = KUI_CENTER),
          SETTERS(flat_face) },
        { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = BIND(KUI_PR_COLOR),
          .props = PART_PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER),
          SETTERS(label_ink) },
    };
    t = (struct kui_template){ sizeof t, "paint-glyph", glyph, sizeof glyph / sizeof glyph[0] };
    err = kui_template_add(ui, &t, &glyph_template);
    if (err < 0)
        return err;
    /* A text with a chevron (Outline, Fill, the text's size). */
    const struct kui_part text_drop[] = {
        small[0],
        { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = BIND(KUI_PR_COLOR),
          .props = PART_PROPS(.width = KUI_GROW, .height = KUI_GROW, .pad = { .left = 2 }),
          SETTERS(label_ink) },
        small[3],
    };
    t = (struct kui_template){ sizeof t, "paint-text-drop", text_drop,
                               sizeof text_drop / sizeof text_drop[0] };
    err = kui_template_add(ui, &t, &text_drop_template);
    if (err < 0)
        return err;
    /* A tool, brush or shape: its icon, the chosen one in the accent. */
    const struct kui_part tool[] = {
        { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
          .bind = BIND(KUI_PR_BACKGROUND) | BIND(KUI_PR_BORDER) | BIND(KUI_PR_RADIUS),
          .props = PART_PROPS(.align_x = KUI_CENTER, .align_y = KUI_CENTER),
          SETTERS(choice_face) },
        { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE,
          .props = PART_PROPS(.width = KUI_FIXED(20), .height = KUI_FIXED(20)) },
    };
    t = (struct kui_template){ sizeof t, "paint-tool", tool, sizeof tool / sizeof tool[0] };
    err = kui_template_add(ui, &t, &tool_template);
    if (err < 0)
        return err;
    /* A choice by name (the text's font, transparent or opaque). */
    const struct kui_part text_choice[] = {
        tool[0],
        { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = BIND(KUI_PR_COLOR),
          .props = PART_PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER),
          SETTERS(label_ink) },
    };
    t = (struct kui_template){ sizeof t, "paint-text-choice", text_choice,
                               sizeof text_choice / sizeof text_choice[0] };
    err = kui_template_add(ui, &t, &text_choice_template);
    if (err < 0)
        return err;
    /* Colour 1 and 2: the colour (its image), "Colour 1" wrapped under it
 * as today ("Colour" over the number). */
    const struct kui_part slot[] = {
        { .kind = KUI_COLUMN, .depth = 0, .flags = KUI_PART_RING,
          .bind = BIND(KUI_PR_BACKGROUND) | BIND(KUI_PR_BORDER) | BIND(KUI_PR_RADIUS),
          .props = PART_PROPS(.pad = { .top = 4 }, .align_x = KUI_CENTER),
          SETTERS(big_choice_face) },
        { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE,
          .props = PART_PROPS(.width = KUI_FIXED(28), .height = KUI_FIXED(28)) },
        { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = BIND(KUI_PR_COLOR),
          .props = PART_PROPS(.width = KUI_GROW, .height = KUI_FIXED(26), .pad = { .top = 1 },
                              .flags = KUI_WRAP, .text_align = KUI_CENTER,
                              .font = KUI_FONT(KUI_F_CAPTION)),
          SETTERS(caption_ink) },
    };
    t = (struct kui_template){ sizeof t, "paint-slot", slot, sizeof slot / sizeof slot[0] };
    err = kui_template_add(ui, &t, &slot_template);
    if (err < 0)
        return err;
    /* A palette colour: a square with a faint edge, a clear one under the
     * pointer (today's). */
    const struct kui_part swatch[] = {
        { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING, .bind = BIND(KUI_PR_BORDER),
          .props = PART_PROPS(.pad = { .left = 1, .top = 1, .right = 1, .bottom = 1 }),
          SETTERS(swatch_edge) },
        { .kind = KUI_BOX, .depth = 1, .bind = BIND(KUI_PR_BACKGROUND),
          .props = PART_PROPS(.width = KUI_GROW, .height = KUI_GROW) },
    };
    t = (struct kui_template){ sizeof t, "paint-swatch", swatch, sizeof swatch / sizeof swatch[0] };
    return kui_template_add(ui, &t, &swatch_template);
}

int ui_setup(kui_ui *ui)
{
    return add_templates(ui);
}

/* ---------------------------------------------------------- the colours -- */

/* Colour 1 and 2 as pictures for their buttons (28 points, today's edge). */
static uint32_t slot_pixels[2][64 * 64];
static struct gfx_surface slot_image[2];

static const struct gfx_surface *slot_picture(int which, uint32_t scale)
{
    int32_t px = (int32_t)((28 * scale + 50) / 100);
    if (px > 64)
        px = 64;
    struct gfx_surface *s = &slot_image[which];
    if (!gfx_surface_init(s, slot_pixels[which], px, px, px))
        return NULL;
    gfx_fill_rect(s, gfx_surface_rect(s), app.color[which] | 0xFF000000u);
    gfx_draw_rect(s, gfx_rect_inset(gfx_surface_rect(s), -1), 1,
                  app.dark ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x70) : gfx_rgba(0x00, 0x00, 0x00, 0x40));
    return s;
}

/* ------------------------------------------------------------ the menus -- */

struct menu_item {
    const char  *label;                 /* NULL: a separator line          */
    const char  *shortcut;
    enum command command;
};

static const struct menu_item file_items[] = {
    { "New",                    "Ctrl+N",       CMD_NEW },
    { "Open" ELLIPSIS,          "Ctrl+O",       CMD_OPEN },
    { "Save",                   "Ctrl+S",       CMD_SAVE },
    { "Save as" ELLIPSIS,       "Ctrl+Shift+S", CMD_SAVE_AS },
    { NULL,                     NULL,           CMD_NONE },
    { "Properties" ELLIPSIS,    "Ctrl+E",       CMD_PROPERTIES },
};

static const struct menu_item edit_items[] = {
    { "Undo",                   "Ctrl+Z",       CMD_UNDO },
    { "Redo",                   "Ctrl+Y",       CMD_REDO },
    { NULL,                     NULL,           CMD_NONE },
    { "Cut",                    "Ctrl+X",       CMD_CUT },
    { "Copy",                   "Ctrl+C",       CMD_COPY },
    { "Paste",                  "Ctrl+V",       CMD_PASTE },
    { "Paste from" ELLIPSIS,    NULL,           CMD_PASTE_FROM },
    { "Delete",                 "Del",          CMD_DELETE },
    { NULL,                     NULL,           CMD_NONE },
    { "Select all",             "Ctrl+A",       CMD_SELECT_ALL },
    { "Invert selection",       NULL,           CMD_INVERT_SELECTION },
    { "Transparent selection",  NULL,           CMD_TRANSPARENT },
};

static const struct menu_item view_items[] = {
    { "Zoom in",                "Ctrl++",       CMD_ZOOM_IN },
    { "Zoom out",               "Ctrl+-",       CMD_ZOOM_OUT },
    { "100%",                   "Ctrl+0",       CMD_ZOOM_100 },
    { "Fit to window",          "Ctrl+9",       CMD_ZOOM_FIT },
    { NULL,                     NULL,           CMD_NONE },
    { "Pixel grid",             "Ctrl+G",       CMD_GRID },
    { "Status bar",             NULL,           CMD_STATUS_BAR },
    { NULL,                     NULL,           CMD_NONE },
    { "Full screen",            "F11",          CMD_FULL_SCREEN },
};

static const struct menu_item image_items[] = {
    { "Crop",                       "Ctrl+Shift+X", CMD_CROP },
    { "Resize and skew" ELLIPSIS,   "Ctrl+W",       CMD_RESIZE },
    { NULL,                         NULL,           CMD_NONE },
    { "Rotate right 90" DEGREE,     NULL,           CMD_ROTATE_RIGHT },
    { "Rotate left 90" DEGREE,      NULL,           CMD_ROTATE_LEFT },
    { "Rotate 180" DEGREE,          NULL,           CMD_ROTATE_180 },
    { "Flip vertical",              NULL,           CMD_FLIP_VERTICAL },
    { "Flip horizontal",            NULL,           CMD_FLIP_HORIZONTAL },
    { NULL,                         NULL,           CMD_NONE },
    { "Edit colours" ELLIPSIS,      NULL,           CMD_EDIT_COLORS },
    { "Swap colours 1 and 2",       "X",            CMD_SWAP_COLORS },
};

#define ITEMS(a) a, sizeof a / sizeof a[0]
static const struct {
    const char             *title;      /* "&File": Alt+F opens it          */
    const struct menu_item *items;
    size_t                  count;
} menus[MENU_COUNT] = {
    { "&File", ITEMS(file_items) },
    { "&Edit", ITEMS(edit_items) },
    { "&View", ITEMS(view_items) },
    { "&Image", ITEMS(image_items) },
};

void recent_label(char *out, size_t size, size_t number, const char *path)
{
    if (size == 0)
        return;
    char head[24];
    int h = snprintf(head, sizeof head, "%zu  ", number);
    size_t head_len = h > 0 ? (size_t)h : 0;
    size_t length = strlen(path);
    if (head_len + length < size) {
        snprintf(out, size, "%s%s", head, path);
        return;
    }
    if (head_len + (sizeof ELLIPSIS - 1) >= size - 1) {
        snprintf(out, size, "%s", head);
        return;
    }
    size_t room = size - 1 - head_len - (sizeof ELLIPSIS - 1);     /* bytes of the end */
    const char *tail = path + length - room;
    while (*tail != '\0' && ((uint8_t)*tail & 0xC0) == 0x80)
        tail++;                         /* to the next character's start */
    snprintf(out, size, "%s" ELLIPSIS "%s", head, tail);
}

static uint32_t command_flags(enum command c)
{
    return (command_enabled(c) ? 0 : KUI_DISABLED) |
           (command_person_only(c) ? KUI_PERSON_ONLY : 0);
}

static void item(kui_ui *ui, const char *label, const char *shortcut, enum command c)
{
    kui_menu_item(ui, label, .key = kui_key_n("cmd", (uint64_t)c), .msg = MSG_COMMAND,
                  .value = (int32_t)c, .detail = shortcut, .checked = command_checked(c),
                  .flags = command_flags(c));
}

/* "Undo Pencil", as the step is called. */
static void undo_item(kui_ui *ui, enum command c, const char *shortcut)
{
    /* (a name only for a step there is: history.c's names are of the
     * steps it keeps) */
    const char *step = c == CMD_UNDO ? (history_can_undo(&app.hist)
                                            ? history_undo_name(&app.hist) : NULL)
                                     : (history_can_redo(&app.hist)
                                            ? history_redo_name(&app.hist) : NULL);
    char label[64];
    snprintf(label, sizeof label, "%s%s%s", c == CMD_UNDO ? "Undo" : "Redo",
             step != NULL && step[0] != '\0' ? " " : "", step != NULL ? step : "");
    item(ui, label, shortcut, c);
}

static void menu(kui_ui *ui)
{
    int m = app.menu_open;
    if (m < 0 || m >= MENU_COUNT)
        return;
    kui_menu(ui, .key = kui_key_n("menu", app.menu_generation), .anchor = ui_menu_title_id(m),
             .msg = MSG_MENU_CLOSE, .name = menus[m].title + (menus[m].title[0] == '&')) {
        for (size_t i = 0; i < menus[m].count; i++) {
            const struct menu_item *it = &menus[m].items[i];
            if (it->label == NULL)
                kui_menu_separator(ui);
            else if (it->command == CMD_UNDO || it->command == CMD_REDO)
                undo_item(ui, it->command, it->shortcut);
            else
                item(ui, it->label, it->shortcut, it->command);
        }
        if (m == 0) {
            const char *const *paths;
            size_t n = app_recent(&paths);
            if (n > 0)
                kui_menu_separator(ui);
            for (size_t i = 0; i < n && i < RECENT_MAX; i++) {
                char label[RECENT_LABEL_MAX];
                recent_label(label, sizeof label, i + 1, paths[i]);
                item(ui, label, NULL, (enum command)(CMD_RECENT_FIRST + (int)i));
            }
            kui_menu_separator(ui);
            item(ui, "Exit", "Ctrl+Q", CMD_EXIT);
        }
    }
}

/* The canvas's right-click menu: what can be done with the selection
 * (Windows' Paint has the same). */
static void context_menu(kui_ui *ui)
{
    if (!app.context_open)
        return;
    kui_menu(ui, .key = kui_key_n("context", app.menu_generation), .msg = MSG_MENU_CLOSE,
             .placement = KUI_PLACE_AT, .at_x = app.context_x, .at_y = app.context_y,
             .name = "Picture") {
        item(ui, "Cut", "Ctrl+X", CMD_CUT);
        item(ui, "Copy", "Ctrl+C", CMD_COPY);
        item(ui, "Paste", "Ctrl+V", CMD_PASTE);
        item(ui, "Delete", "Del", CMD_DELETE);
        kui_menu_separator(ui);
        item(ui, "Select all", "Ctrl+A", CMD_SELECT_ALL);
        item(ui, "Invert selection", NULL, CMD_INVERT_SELECTION);
        item(ui, "Crop", "Ctrl+Shift+X", CMD_CROP);
        kui_menu_separator(ui);
        item(ui, "Rotate right 90" DEGREE, NULL, CMD_ROTATE_RIGHT);
        item(ui, "Rotate left 90" DEGREE, NULL, CMD_ROTATE_LEFT);
        item(ui, "Flip vertical", NULL, CMD_FLIP_VERTICAL);
        item(ui, "Flip horizontal", NULL, CMD_FLIP_HORIZONTAL);
    }
}

static void menu_bar(kui_ui *ui)
{
    kui_menubar(ui, KUI_KEY("menubar")) {
        for (int i = 0; i < MENU_COUNT; i++)
            kui_menu_title(ui, menus[i].title, .key = kui_key_n("title", (uint64_t)i),
                           .checked = app.menu_open == i, .msg = MSG_MENU_TITLE);
        /* The picture's path, as before kui (and without a title bar,
         * full screen, it says what is being edited). */
        char title[FILE_PATH_MAX + 16];
        snprintf(title, sizeof title, "%s%s", history_modified(&app.hist) ? "*" : "",
                 app.path[0] != '\0' ? app.path : "Untitled");
        kui_text(ui, title, KUI_KEY("title"), .width = KUI_GROW, .text_align = KUI_END,
                 .pad = { .right = 12 }, .color = KUI_TOKEN(KUI_C_TEXT_3), .name = title);
    }
}

/*
 * The window's commands: their shortcuts work whatever has the keys (the
 * canvas reads its own keys raw and runs the same commands), and agents
 * see them. What the menus also show needs no second label.
 */
static void commands(kui_ui *ui)
{
    static const struct { const char *name; uint32_t mods, key; enum command c; } list[] = {
        { "New",            KUI_MOD_CTRL,                 'n',  CMD_NEW },
        { "Open",           KUI_MOD_CTRL,                 'o',  CMD_OPEN },
        { "Save",           KUI_MOD_CTRL,                 's',  CMD_SAVE },
        { "Save as",        KUI_MOD_CTRL | KUI_MOD_SHIFT, 's',  CMD_SAVE_AS },
        { "Properties",     KUI_MOD_CTRL,                 'e',  CMD_PROPERTIES },
        { "Exit",           KUI_MOD_CTRL,                 'q',  CMD_EXIT },
        { "Crop",           KUI_MOD_CTRL | KUI_MOD_SHIFT, 'x',  CMD_CROP },
        { "Resize and skew", KUI_MOD_CTRL,                'w',  CMD_RESIZE },
        { "Pixel grid",     KUI_MOD_CTRL,                 'g',  CMD_GRID },
        { "Zoom in",        KUI_MOD_CTRL,                 '=',  CMD_ZOOM_IN },
        { "Zoom out",       KUI_MOD_CTRL,                 '-',  CMD_ZOOM_OUT },
        { "100%",           KUI_MOD_CTRL,                 '0',  CMD_ZOOM_100 },
        { "Fit to window",  KUI_MOD_CTRL,                 '9',  CMD_ZOOM_FIT },
        { "Full screen",    0,                            KUI_KEY_F11, CMD_FULL_SCREEN },
    };
    kui_column(ui, KUI_KEY("commands"), .width = KUI_FIXED(0), .height = KUI_FIXED(0)) {
        for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) {
            enum command c = list[i].c;
            kui_command(ui, .key = kui_key_n("cmd", (uint64_t)c), .name = list[i].name,
                        .shortcut = KUI_SHORTCUT(list[i].mods, list[i].key), .msg = MSG_COMMAND,
                        .value = (int32_t)c, .flags = command_flags(c));
        }
    }
}

/* ----------------------------------------------------------- the ribbon -- */

static const char *const group_names[G_COUNT] = {
    "Clipboard", "Image", "Tools", "Brushes", "Shapes", "Size", "Colours",
};

static const enum tool tool_order[6] = { TOOL_PENCIL, TOOL_FILL, TOOL_TEXT, TOOL_ERASER,
                                         TOOL_PICKER, TOOL_MAGNIFIER };
static const enum icon tool_icons[TOOL_COUNT] = {
    [TOOL_SELECT_RECT] = IC_SELECT, [TOOL_SELECT_FREE] = IC_SELECT_FREE,
    [TOOL_PENCIL] = IC_PENCIL, [TOOL_FILL] = IC_FILL, [TOOL_TEXT] = IC_TEXT,
    [TOOL_ERASER] = IC_ERASER, [TOOL_PICKER] = IC_PICKER, [TOOL_MAGNIFIER] = IC_MAGNIFIER,
    [TOOL_BRUSH] = IC_BRUSH, [TOOL_SHAPE] = IC_SHAPES,
};
static const char *const tool_tips[TOOL_COUNT] = {
    [TOOL_PENCIL]    = "Pencil: draw free-form lines in colour 1",
    [TOOL_FILL]      = "Fill: fill an area of one colour (right-click: colour 2)",
    [TOOL_TEXT]      = "Text: drag out a box and type; click outside to finish",
    [TOOL_ERASER]    = "Eraser: paint with colour 2",
    [TOOL_PICKER]    = "Colour picker: take a colour from the picture (right-click: colour 2)",
    [TOOL_MAGNIFIER] = "Magnifier: a click zooms in; a right-click or Shift+click zooms out",
};
static const enum icon brush_icons[BRUSH_COUNT] = { IC_BRUSH, IC_CALLI_1, IC_CALLI_2,
                                                    IC_AIRBRUSH, IC_MARKER };
static const char *const brush_tips[BRUSH_COUNT] = {
    "Brush: a round brush", "Calligraphy brush: a slanted nib (/)",
    "Calligraphy brush: a slanted nib (\\)", "Airbrush: sprays dots while held",
    "Marker: see-through ink",
};
static const char *const face_names[FACE_COUNT] = { "Sans", "Bold", "Mono" };

/* The groups' widths unfolded (points, without their padding). */
static int32_t group_width(enum group g)
{
    switch (g) {
    case G_CLIPBOARD: return 46 + GAP + 70;
    case G_IMAGE:     return 52 + GAP + 84;
    case G_TOOLS:
    case G_BRUSHES:   return 3 * SMALL + 2 * GAP;
    case G_SHAPES:    return app.tool == TOOL_TEXT ? 3 * 52 - 2 : 6 * SMALL + 5 * GAP + 6 + 84;
    case G_SIZE:      return 48;
    case G_COLORS:    return 46 + GAP + 46 + 6 + 10 * SWATCH_STEP + 6 + 50;
    default:          return 0;
    }
}

/* Which groups fold to one button so the ribbon fits `width` points:
 * brushes first, then shapes, tools, image and the clipboard (today's),
 * then the colours, whose palette moves into a drop-down (K573). */
static void folding(int32_t width, bool folded[G_COUNT])
{
    static const enum group order[] = { G_BRUSHES, G_SHAPES, G_TOOLS, G_IMAGE, G_CLIPBOARD,
                                        G_COLORS };
    for (int g = 0; g < G_COUNT; g++)
        folded[g] = false;
    for (size_t round = 0; round <= sizeof order / sizeof order[0]; round++) {
        int32_t x = 6;
        for (int g = 0; g < G_COUNT; g++)
            x += (folded[g] ? FOLDED_W : group_width((enum group)g)) + 2 * GROUP_PAD;
        if (x <= width || round == sizeof order / sizeof order[0])
            return;
        folded[order[round]] = true;
    }
}

static const struct gfx_surface *icon(enum icon i, bool enabled)
{
    return icon_image(i, enabled);
}

/* A big button (Paste, Edit colours...) running a command. */
static void big_command(kui_ui *ui, const char *label, enum command c, enum icon ic,
                        int32_t w, const char *tip)
{
    bool on = command_enabled(c);
    kui_button(ui, label, .key = kui_key_n("cmd", (uint64_t)c), .template_id = big_template,
               .width = KUI_FIXED(w), .height = KUI_FIXED(BIG_H), .msg = MSG_COMMAND,
               .value = (int32_t)c, .image = icon(ic, on), .image_version = icons_version(),
               .flags = command_flags(c), .tooltip = tip, .name = label);
}

/* A small button with its label (Cut, Copy, Crop, Resize). */
static void small_command(kui_ui *ui, const char *label, enum command c, enum icon ic,
                          int32_t w, int32_t h, const char *tip)
{
    bool on = command_enabled(c);
    kui_button(ui, label, .key = kui_key_n("cmd", (uint64_t)c),
               .template_id = small_plain_template,
               .width = KUI_FIXED(w), .height = KUI_FIXED(h), .msg = MSG_COMMAND,
               .value = (int32_t)c, .image = icon(ic, on), .image_version = icons_version(),
               .flags = command_flags(c), .tooltip = tip, .name = label);
}

/* A button that opens one of the ribbon's menus. */
static void drop_button(kui_ui *ui, const char *label, enum dropdown d, uint32_t template_id,
                        enum icon ic, int32_t w, int32_t h, const char *tip, const char *name)
{
    kui_button(ui, label, .key = kui_key_n("drop", (uint64_t)d), .template_id = template_id,
               .width = KUI_FIXED(w), .height = KUI_FIXED(h), .msg = MSG_DROPDOWN,
               .value = (int32_t)d, .image = ic != IC_NONE ? icon(ic, true) : NULL,
               .image_version = icons_version(), .mark = KUI_MARK_CHEVRON_DOWN,
               .checked = app.dropdown == d, .tooltip = tip, .name = name);
}

static void tool_segment(kui_ui *ui, enum tool t)
{
    kui_radio(ui, "", .key = kui_key_n("tool", (uint64_t)t), .template_id = tool_template,
                .width = KUI_FIXED(SMALL), .height = KUI_FIXED(SMALL), .msg = MSG_TOOL,
                .value = (int32_t)t, .checked = app.tool == t, .image = icon(tool_icons[t], true),
                .image_version = icons_version(), .tooltip = tool_tips[t], .name = tool_name(t));
}

/* The palette and the custom colours: 3 rows of 10 swatches (the
 * Colours group, and its drop-down when the group is folded, K573). */
static void swatch_grid(kui_ui *ui)
{
    kui_column(ui, KUI_KEY("swatches"), .gap = 2, .pad = { .top = 1 }) {
        for (int r = 0; r < 3; r++)
            kui_row(ui, .key = kui_key_n("row", (uint64_t)r), .gap = 2) {
                for (int i = r * 10; i < r * 10 + 10; i++) {
                    bool custom = i >= PALETTE_COUNT;
                    int k = i - PALETTE_COUNT;
                    bool there = !custom || k < app.custom_count;
                    uint32_t c = custom ? (there ? app.custom[k] : 0) : palette[i];
                    char name[32], hex[8];
                    color_to_hex(c, hex);
                    if (there)
                        snprintf(name, sizeof name, "%s%s", custom ? "Custom colour " : "",
                                 hex);
                    else
                        snprintf(name, sizeof name, "Custom colour %d (empty)", k + 1);
                    kui_control_n(ui, KUI_SWATCH,
                                  KUI_P(.key = kui_key_n("swatch", (uint64_t)i),
                                        .template_id = swatch_template,
                                        .width = KUI_FIXED(SWATCH),
                                        .height = KUI_FIXED(SWATCH),
                                        .background = there ? KUI_ARGB(c | 0xFF000000u)
                                                            : (struct kui_color){ 0 },
                                        .msg = MSG_SWATCH, .value = i,
                                        .flags = (there ? 0 : KUI_DISABLED) | KUI_ASKS_MENU,
                                        .tooltip = "Pick this colour (right-click: colour 2)",
                                        .name = name),
                                  NULL, 0);
                }
            }
    }
}

static void group_content(kui_ui *ui, enum group g, bool folded)
{
    if (folded) {
        static const enum icon folded_icons[G_COUNT] = { IC_PASTE, IC_SELECT, IC_PENCIL,
                                                         IC_BRUSH, IC_SHAPES, IC_SIZE, IC_WHEEL };
        static const enum dropdown folded_drop[G_COUNT] = {
            DROP_GROUP_CLIPBOARD, DROP_GROUP_IMAGE, DROP_GROUP_TOOLS, DROP_GROUP_BRUSHES,
            DROP_GROUP_SHAPES, DROP_SIZE, DROP_GROUP_COLORS,
        };
        drop_button(ui, group_names[g], folded_drop[g], big_template, folded_icons[g], FOLDED_W,
                    BIG_H, "The choices of this group", group_names[g]);
        return;
    }
    switch (g) {
    case G_CLIPBOARD:
        big_command(ui, "Paste", CMD_PASTE, IC_PASTE, 46, "Paste (Ctrl+V): a picture from the "
                    "clipboard");
        kui_column(ui, KUI_KEY("small"), .width = KUI_FIXED(70), .pad = { .top = 2 }, .gap = 4) {
            small_command(ui, "Cut", CMD_CUT, IC_CUT, 70, SMALL,
                          "Cut (Ctrl+X): the selection to the clipboard");
            small_command(ui, "Copy", CMD_COPY, IC_COPY, 70, SMALL,
                          "Copy (Ctrl+C): the selection to the clipboard");
        }
        break;
    case G_IMAGE: {
        bool selecting = app.tool == TOOL_SELECT_RECT || app.tool == TOOL_SELECT_FREE;
        kui_radio(ui, "Select", .key = kui_key_n("drop", DROP_SELECT),
                    .template_id = big_choice_template, .width = KUI_FIXED(52),
                    .height = KUI_FIXED(BIG_H), .msg = MSG_DROPDOWN, .value = DROP_SELECT,
                    .checked = selecting, .mark = KUI_MARK_CHEVRON_DOWN,
                    .image = icon(app.tool == TOOL_SELECT_FREE ? IC_SELECT_FREE : IC_SELECT, true),
                    .image_version = icons_version(),
                    .tooltip = "Select: an area to move, copy or change (a menu: more)",
                    .name = "Select");
        kui_column(ui, KUI_KEY("small"), .width = KUI_FIXED(84), .gap = 0) {
            small_command(ui, "Crop", CMD_CROP, IC_CROP, 84, 20,
                          "Crop (Ctrl+Shift+X): keep only the selection");
            small_command(ui, "Resize", CMD_RESIZE, IC_RESIZE, 84, 20, "Resize and skew (Ctrl+W)");
            drop_button(ui, "Rotate", DROP_ROTATE, small_template, IC_ROTATE, 84, 20,
                        "Rotate or flip the picture or the selection", "Rotate or flip");
        }
        break;
    }
    case G_TOOLS:
        kui_column(ui, KUI_KEY("rows"), .gap = 4, .pad = { .top = 2 }) {
            for (int r = 0; r < 2; r++)
                kui_row(ui, .key = kui_key_n("row", (uint64_t)r), .gap = GAP) {
                    for (int i = 0; i < 3; i++)
                        tool_segment(ui, tool_order[r * 3 + i]);
                }
        }
        break;
    case G_BRUSHES:
        kui_column(ui, KUI_KEY("rows"), .gap = 4, .pad = { .top = 2 })
        for (int r = 0; r < 2; r++)
            kui_row(ui, .key = kui_key_n("row", (uint64_t)r), .gap = GAP) {
                for (int i = r * 3; i < BRUSH_COUNT && i < r * 3 + 3; i++)
                    kui_radio(ui, "", .key = kui_key_n("brush", (uint64_t)i),
                                .template_id = tool_template, .width = KUI_FIXED(SMALL),
                                .height = KUI_FIXED(SMALL), .msg = MSG_BRUSH, .value = i,
                                .checked = app.tool == TOOL_BRUSH && app.brush == (enum brush)i,
                                .image = icon(brush_icons[i], true),
                                .image_version = icons_version(), .tooltip = brush_tips[i],
                                .name = brush_name((enum brush)i));
            }
        break;
    case G_SHAPES:
        if (app.tool == TOOL_TEXT) {
            /* the Text group takes the Shapes group's place */
            char size[24];
            snprintf(size, sizeof size, "%d px", (int)app.text_size);
            kui_column(ui, KUI_KEY("rows"), .gap = 4, .pad = { .top = 2 })
            for (int r = 0; r < 2; r++)
                kui_row(ui, .key = kui_key_n("row", (uint64_t)r), .gap = GAP) {
                    if (r == 0) {
                        for (int i = 0; i < FACE_COUNT; i++) {
                            char name[24];
                            snprintf(name, sizeof name, "Font: %s", face_names[i]);
                            kui_radio(ui, face_names[i], .key = kui_key_n("face", (uint64_t)i),
                                        .template_id = text_choice_template,
                                        .width = KUI_FIXED(50), .height = KUI_FIXED(SMALL),
                                        .msg = MSG_FACE, .value = i,
                                        .checked = app.face == (enum text_face)i,
                                        .tooltip = "The text's font", .name = name);
                        }
                    } else {
                        drop_button(ui, size, DROP_TEXT_SIZE, text_drop_template, IC_NONE, 76,
                                    SMALL, "The text's size", "Text size");
                        kui_radio(ui, app.text_opaque ? "Opaque" : "Transparent",
                                    KUI_KEY("opaque"), .template_id = text_choice_template,
                                    .width = KUI_FIXED(76), .height = KUI_FIXED(SMALL),
                                    .msg = MSG_TEXT_OPAQUE, .value = !app.text_opaque,
                                    .checked = app.text_opaque,
                                    .tooltip = "Background: transparent, or filled with colour 2",
                                    .name = "Opaque background");
                    }
                }
            break;
        }
        kui_column(ui, KUI_KEY("kinds"), .gap = 4, .pad = { .top = 2 }) {
            for (int r = 0; r < 2; r++)
                kui_row(ui, .key = kui_key_n("row", (uint64_t)r), .gap = GAP) {
                    for (int i = r * 6; i < r * 6 + 6; i++)
                        kui_radio(ui, "", .key = kui_key_n("shape", (uint64_t)i),
                                    .template_id = tool_template, .width = KUI_FIXED(SMALL),
                                    .height = KUI_FIXED(SMALL), .msg = MSG_SHAPE, .value = i,
                                    .checked = app.tool == TOOL_SHAPE &&
                                               app.shape_kind == (enum shape_kind)i,
                                    .image = icon((enum icon)(IC_SHAPE_FIRST + i), true),
                                    .image_version = icons_version(),
                                    .tooltip = shape_name((enum shape_kind)i),
                                    .name = shape_name((enum shape_kind)i));
                }
        }
        kui_box(ui, .width = KUI_FIXED(6));
        kui_column(ui, KUI_KEY("styles"), .gap = 4, .pad = { .top = 2 }) {
            drop_button(ui, "Outline", DROP_OUTLINE, text_drop_template, IC_NONE, 84, SMALL,
                        "Shape outline: none, or solid in colour 1",
                        app.outline == STYLE_SOLID ? "Outline: solid" : "Outline: none");
            drop_button(ui, "Fill", DROP_FILL, text_drop_template, IC_NONE, 84, SMALL,
                        "Shape fill: none, or solid in colour 2",
                        app.fill == STYLE_SOLID ? "Fill: solid" : "Fill: none");
        }
        break;
    case G_SIZE: {
        char name[24];
        snprintf(name, sizeof name, "Size: %d px", (int)app.size);
        drop_button(ui, "Size", DROP_SIZE, big_template, IC_SIZE, 48, BIG_H,
                    "Size: the width of lines, brushes and the eraser", name);
        break;
    }
    case G_COLORS:
        for (int i = 0; i < 2; i++) {
            char name[40], hex[8];
            color_to_hex(app.color[i], hex);
            snprintf(name, sizeof name, "Colour %d: %s", i + 1, hex);
            kui_radio(ui, i == 0 ? "Colour 1" : "Colour 2", .key = kui_key_n("slot", (uint64_t)i),
                        .template_id = slot_template, .width = KUI_FIXED(46),
                        .height = KUI_FIXED(BIG_H), .msg = MSG_SLOT, .value = i,
                        .checked = app.active_color == i,
                        .image = slot_picture(i, app.scale),
                        .image_version = ((uint64_t)app.color[i] << 8) ^ app.scale ^
                                         ((uint64_t)app.dark << 40),
                        .tooltip = i == 0 ? "Colour 1: what draws (the palette sets the "
                                            "chosen colour)"
                                          : "Colour 2: the eraser's, fills' and the text's "
                                            "background",
                        .name = name);
            if (i == 0)
                kui_box(ui, .width = KUI_FIXED(GAP));
        }
        kui_box(ui, .width = KUI_FIXED(6));
        swatch_grid(ui);
        kui_box(ui, .width = KUI_FIXED(6));
        big_command(ui, "Edit", CMD_EDIT_COLORS, IC_WHEEL, 50, "Edit colours: mix any colour");
        break;
    default:
        break;
    }
}

static void ribbon(kui_ui *ui)
{
    int32_t w = 0, h = 0;
    kui_frame_points(ui, &w, &h);
    bool folded[G_COUNT];
    folding(w, folded);
    kui_row(ui, KUI_KEY("ribbon"), .width = KUI_GROW, .height = KUI_FIXED(RIBBON_H),
            .pad = { .left = 6 }, .background = KUI_TOKEN(KUI_C_TOOLBAR), .name = "Ribbon") {
        for (int g = 0; g < G_COUNT; g++) {
            const char *caption = g == G_SHAPES && app.tool == TOOL_TEXT ? "Text" : group_names[g];
            int32_t gw = folded[g] ? FOLDED_W : group_width((enum group)g);
            kui_column(ui, .key = kui_key_n("group", (uint64_t)g),
                       .width = KUI_FIXED(gw + 2 * GROUP_PAD), .height = KUI_GROW,
                       .pad = { .left = GROUP_PAD, .right = GROUP_PAD, .top = 6 },
                       .name = caption) {
                kui_row(ui, KUI_KEY("items"), .width = KUI_GROW, .height = KUI_FIXED(BIG_H + 4),
                        .gap = GAP)
                    group_content(ui, (enum group)g, folded[g]);
                kui_text(ui, caption, KUI_KEY("caption"), .width = KUI_GROW, .height = KUI_GROW,
                         .text_align = KUI_CENTER, .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
            if (g + 1 < G_COUNT)
                kui_column(ui, .key = kui_key_n("line", (uint64_t)g), .width = KUI_FIXED(1),
                           .height = KUI_GROW, .pad = { .top = 8, .bottom = 8 })
                    kui_separator_v(ui);
        }
    }
    kui_toolbar_line(ui);
}

/* The ribbon's menus: under their buttons. */
static void drop_item(kui_ui *ui, int *index, const char *label, uint32_t msg, int32_t value,
                      bool checked, uint32_t flags)
{
    kui_menu_item(ui, label, .key = kui_key_n("item", (uint64_t)(*index)++), .msg = msg,
                  .value = value, .checked = checked, .flags = flags);
}

static void drop_command(kui_ui *ui, int *index, const char *label, enum command c)
{
    drop_item(ui, index, label, MSG_COMMAND, (int32_t)c, command_checked(c), command_flags(c));
}

static void dropdown_menu(kui_ui *ui)
{
    enum dropdown d = app.dropdown;
    if (d <= DROP_NONE || d >= DROP_COUNT)
        return;
    int n = 0;
    kui_menu(ui, .key = kui_key_n("drop", app.menu_generation),
             .anchor = ui_dropdown_button_id(d), .msg = MSG_MENU_CLOSE, .name = "Choices") {
        switch (d) {
        case DROP_SELECT:
            drop_command(ui, &n, "Rectangle selection", CMD_SELECT_RECT_TOOL);
            drop_command(ui, &n, "Free-form selection", CMD_SELECT_FREE_TOOL);
            kui_menu_separator(ui);
            drop_command(ui, &n, "Select all", CMD_SELECT_ALL);
            drop_command(ui, &n, "Invert selection", CMD_INVERT_SELECTION);
            drop_command(ui, &n, "Delete", CMD_DELETE);
            kui_menu_separator(ui);
            drop_command(ui, &n, "Transparent selection", CMD_TRANSPARENT);
            break;
        case DROP_ROTATE:
            drop_command(ui, &n, "Rotate right 90" DEGREE, CMD_ROTATE_RIGHT);
            drop_command(ui, &n, "Rotate left 90" DEGREE, CMD_ROTATE_LEFT);
            drop_command(ui, &n, "Rotate 180" DEGREE, CMD_ROTATE_180);
            drop_command(ui, &n, "Flip vertical", CMD_FLIP_VERTICAL);
            drop_command(ui, &n, "Flip horizontal", CMD_FLIP_HORIZONTAL);
            break;
        case DROP_OUTLINE:
            drop_item(ui, &n, "No outline", MSG_OUTLINE, STYLE_NONE, app.outline == STYLE_NONE, 0);
            drop_item(ui, &n, "Solid colour (colour 1)", MSG_OUTLINE, STYLE_SOLID,
                      app.outline == STYLE_SOLID, 0);
            break;
        case DROP_FILL:
            drop_item(ui, &n, "No fill", MSG_FILL, STYLE_NONE, app.fill == STYLE_NONE, 0);
            drop_item(ui, &n, "Solid colour (colour 2)", MSG_FILL, STYLE_SOLID,
                      app.fill == STYLE_SOLID, 0);
            break;
        case DROP_SIZE:
            for (int i = 0; i < SIZE_COUNT; i++) {
                char label[16];
                snprintf(label, sizeof label, "%d px", (int)size_choices[i]);
                drop_item(ui, &n, label, MSG_SIZE, size_choices[i], app.size == size_choices[i],
                          0);
            }
            break;
        case DROP_TEXT_SIZE:
            for (int i = 0; i < TEXT_SIZE_COUNT; i++) {
                char label[16];
                snprintf(label, sizeof label, "%d px", (int)text_sizes[i]);
                drop_item(ui, &n, label, MSG_TEXT_SIZE, text_sizes[i],
                          app.text_size == text_sizes[i], 0);
            }
            break;
        case DROP_GROUP_CLIPBOARD:
            drop_command(ui, &n, "Paste", CMD_PASTE);
            drop_command(ui, &n, "Cut", CMD_CUT);
            drop_command(ui, &n, "Copy", CMD_COPY);
            break;
        case DROP_GROUP_IMAGE:
            drop_command(ui, &n, "Rectangle selection", CMD_SELECT_RECT_TOOL);
            drop_command(ui, &n, "Free-form selection", CMD_SELECT_FREE_TOOL);
            drop_command(ui, &n, "Crop", CMD_CROP);
            drop_command(ui, &n, "Resize and skew" ELLIPSIS, CMD_RESIZE);
            drop_command(ui, &n, "Rotate right 90" DEGREE, CMD_ROTATE_RIGHT);
            drop_command(ui, &n, "Rotate left 90" DEGREE, CMD_ROTATE_LEFT);
            drop_command(ui, &n, "Flip vertical", CMD_FLIP_VERTICAL);
            drop_command(ui, &n, "Flip horizontal", CMD_FLIP_HORIZONTAL);
            break;
        case DROP_GROUP_TOOLS:
            for (int i = 0; i < 6; i++)
                drop_item(ui, &n, tool_name(tool_order[i]), MSG_TOOL, tool_order[i],
                          app.tool == tool_order[i], 0);
            break;
        case DROP_GROUP_BRUSHES:
            for (int i = 0; i < BRUSH_COUNT; i++)
                drop_item(ui, &n, brush_name((enum brush)i), MSG_BRUSH, i,
                          app.tool == TOOL_BRUSH && app.brush == (enum brush)i, 0);
            break;
        case DROP_GROUP_SHAPES:
            for (int i = 0; i < SHAPE_COUNT; i++)
                drop_item(ui, &n, shape_name((enum shape_kind)i), MSG_SHAPE, i,
                          app.tool == TOOL_SHAPE && app.shape_kind == (enum shape_kind)i, 0);
            kui_menu_separator(ui);
            drop_item(ui, &n, "Outline: none", MSG_OUTLINE, STYLE_NONE, app.outline == STYLE_NONE,
                      0);
            drop_item(ui, &n, "Outline: solid (colour 1)", MSG_OUTLINE, STYLE_SOLID,
                      app.outline == STYLE_SOLID, 0);
            drop_item(ui, &n, "Fill: none", MSG_FILL, STYLE_NONE, app.fill == STYLE_NONE, 0);
            drop_item(ui, &n, "Fill: solid (colour 2)", MSG_FILL, STYLE_SOLID,
                      app.fill == STYLE_SOLID, 0);
            break;
        case DROP_GROUP_COLORS:
            /* The folded Colours group (K573): which slot the palette
             * sets, the palette itself (Tab reaches it; a swatch picked
             * closes the menu) and Edit colours. */
            drop_item(ui, &n, "Colour 1 (draws)", MSG_SLOT, 0, app.active_color == 0, 0);
            drop_item(ui, &n, "Colour 2 (eraser, fill, text background)", MSG_SLOT, 1,
                      app.active_color == 1, 0);
            kui_menu_separator(ui);
            kui_column(ui, KUI_KEY("palette"), .pad = { 8, 4, 8, 4 }) {
                swatch_grid(ui);
            }
            kui_menu_separator(ui);
            drop_command(ui, &n, "Edit colours" ELLIPSIS, CMD_EDIT_COLORS);
            break;
        default:
            break;
        }
    }
}

/* ------------------------------------------------------------ the canvas -- */

/* The canvas's damage since its painter last ran, as kui's changed parts
 * (kept across frames kui describes in between, so no part is lost). */
static struct gfx_rect changed[24];
static int changed_count;
static bool changed_all;
static uint64_t painted, damage_for, canvas_version;

static void canvas_changes(void)
{
    struct view *v = &app.view;
    if (damage_for != painted) {
        changed_count = 0;
        changed_all = false;
        damage_for = painted;
    }
    if (v->damage_count == 0)
        return;
    for (int i = 0; i < v->damage_count; i++) {
        struct gfx_rect d = v->damage[i];
        if (d.w >= v->width && d.h >= v->height) {
            changed_all = true;
        } else if (!changed_all) {
            int max = (int)(sizeof changed / sizeof changed[0]);
            if (changed_count < max)
                changed[changed_count++] = d;
            else
                changed[max - 1] = gfx_rect_union(changed[max - 1], d);
        }
    }
    v->damage_count = 0;
    canvas_version++;
}

static void paint_canvas(void *user, struct gfx_surface *s, struct gfx_rect r,
                         const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)scale;
    painted++;
    struct gfx_surface sub;
    gfx_surface_sub(s, r, &sub);
    if (sub.pixels == NULL)
        return;
    view_colors(&app.view.colors, theme, app.dark);
    app.view.bar_theme = theme;         /* (for this paint only) */
    if (app.full_screen) {
        view_paint_fullscreen(&sub, sub.clip);
        app.view.bar_theme = NULL;
        return;
    }
    /* (laid out at another size than the view knows yet: the ground until
     * the size message comes, a frame later) */
    if (r.w != app.view.width || r.h != app.view.height)
        gfx_fill_rect(&sub, sub.clip, app.view.colors.ground);
    view_paint_workspace(&sub, sub.clip);
    app.view.bar_theme = NULL;
}

static struct kui_painter canvas_painter = { .paint = paint_canvas };

/* What agents read of the picture: what the person sees, as texts. */
static void picture_shown(kui_ui *ui)
{
    char line[FILE_PATH_MAX + 96], c1[8], c2[8], zoom[16];
    kui_column(ui, KUI_KEY("shown"), .width = KUI_FIXED(0), .height = KUI_FIXED(0),
               .name = "Picture") {
        snprintf(line, sizeof line, "%s%s, %d " TIMES " %d pixels",
                 app.path[0] != '\0' ? app.path : "Untitled",
                 history_modified(&app.hist) ? " (changed, not saved)" : "",
                 (int)app.img.width, (int)app.img.height);
        kui_text(ui, line, KUI_KEY("picture"), .name = line);
        zoom_text(app.view.zoom, zoom, sizeof zoom);
        const char *what = app.tool == TOOL_BRUSH ? brush_name(app.brush)
                         : app.tool == TOOL_SHAPE ? shape_name(app.shape_kind)
                                                  : tool_name(app.tool);
        color_to_hex(app.color[0], c1);
        color_to_hex(app.color[1], c2);
        snprintf(line, sizeof line, "Zoom %s; tool %s, size %d px; colour 1 %s, colour 2 %s",
                 zoom, what, (int)app.size, c1, c2);
        kui_text(ui, line, KUI_KEY("state"), .name = line);
        struct gfx_rect sr = tools_selection_rect();
        if (tools_has_selection() && !gfx_rect_empty(sr))
            snprintf(line, sizeof line, "Selection at %d, %d: %d " TIMES " %d pixels",
                     (int)sr.x, (int)sr.y, (int)sr.w, (int)sr.h);
        else
            snprintf(line, sizeof line, "Nothing selected");
        kui_text(ui, line, KUI_KEY("selection"), .name = line);
    }
}

static void canvas(kui_ui *ui)
{
    canvas_changes();
    canvas_painter.version = canvas_version;
    char name[FILE_PATH_MAX + 32];
    snprintf(name, sizeof name, "Picture: %s",
             app.path[0] != '\0' ? path_base_name(app.path) : "Untitled");
    kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW) {
        kui_custom(ui, KUI_KEY("canvas"), .width = KUI_GROW, .height = KUI_GROW,
                   .painter = &canvas_painter, .msg = MSG_CANVAS, .name = name,
                   .flags = KUI_FOCUSABLE | KUI_RAW_KEYS | KUI_TRACK | KUI_ALL_BUTTONS |
                            KUI_TELL_SIZE | KUI_SIDEWAYS_WHEEL,
                   .changed = changed_count > 0 && !changed_all ? changed : NULL,
                   .changed_count = changed_all ? 0 : (uint32_t)changed_count);
        picture_shown(ui);
    }
}

/* ---------------------------------------------------------- status bar -- */

static void human_size(uint64_t n, char *out, size_t size)
{
    if (n < 1024)
        snprintf(out, size, "%lu bytes", (unsigned long)n);
    else if (n < 1024 * 1024)
        snprintf(out, size, "%lu.%lu KB", (unsigned long)(n / 1024),
                 (unsigned long)(n % 1024 * 10 / 1024));
    else
        snprintf(out, size, "%lu.%lu MB", (unsigned long)(n >> 20),
                 (unsigned long)((n & 0xFFFFF) * 10 >> 20));
}

static void status_part(kui_ui *ui, const char *key, const char *text, int32_t min_w)
{
    kui_box(ui, .width = KUI_FIXED(1), .height = KUI_FIXED(16),
            .background = KUI_TOKEN(KUI_C_SEPARATOR));
    kui_text(ui, text, .key = kui_key(key), .width = KUI_FIT, .min_width = (uint16_t)min_w,
             .pad = { .left = 10, .right = 8 }, .color = KUI_TOKEN(KUI_C_TEXT_2), .name = text);
}

static void status_bar(kui_ui *ui)
{
    if (!app.status_bar)
        return;
    char pos[40] = "", sel[48] = "", size[48], file[48] = "", zoom[16];
    if (app.mouse_in_canvas)
        snprintf(pos, sizeof pos, "%d, %dpx", (int)view_to_canvas_x(app.mouse_x),
                 (int)view_to_canvas_y(app.mouse_y));
    struct gfx_rect sr = tools_selection_rect();
    if (app.drag != DRAG_MARQUEE && !gfx_rect_empty(sr))
        snprintf(sel, sizeof sel, "Selection %d " TIMES " %dpx", (int)sr.w, (int)sr.h);
    if (app.drag == DRAG_CANVAS)
        snprintf(size, sizeof size, "New size %d " TIMES " %dpx", (int)app.canvas_w,
                 (int)app.canvas_h);
    else
        snprintf(size, sizeof size, "%d " TIMES " %dpx", (int)app.img.width, (int)app.img.height);
    if (app.file_size > 0) {
        char h[24];
        human_size(app.file_size, h, sizeof h);
        snprintf(file, sizeof file, "Size on disk: %s", h);
    }
    zoom_text(app.view.zoom, zoom, sizeof zoom);
    int32_t w = 0, h = 0;
    kui_frame_points(ui, &w, &h);
    kui_statusbar(ui, KUI_KEY("status"), .name = "Status") {
        kui_text(ui, app.status, KUI_KEY("message"), .width = KUI_GROW, .pad = { .left = 8 },
                 .color = KUI_TOKEN(app.status_is_error ? KUI_C_DANGER : KUI_C_TEXT),
                 .name = app.status);
        /* Right to left in importance: a narrow window drops the size on
         * disk first, then the selection. */
        status_part(ui, "position", pos, 100);
        if (w >= 840)
            status_part(ui, "selection", sel, 150);
        status_part(ui, "size", size, 140);
        if (w >= 1000)
            status_part(ui, "file", file, 150);
        kui_box(ui, .width = KUI_FIXED(1), .height = KUI_FIXED(16),
                .background = KUI_TOKEN(KUI_C_SEPARATOR));
        kui_text(ui, zoom, KUI_KEY("zoom"), .width = KUI_FIXED(64), .text_align = KUI_END,
                 .pad = { .right = 8 }, .name = zoom);
        /* today's − and + */
        kui_button(ui, "\xE2\x88\x92", KUI_KEY("zoom-out"), .template_id = glyph_template,
                   .width = KUI_FIXED(28), .height = KUI_FIXED(24), .msg = MSG_ZOOM_OUT,
                   .name = "Zoom out",
                   .tooltip = "Zoom out (Ctrl+-)",
                   .flags = app.view.zoom > ZOOM_MIN ? 0 : KUI_DISABLED);
        kui_slider(ui, KUI_KEY("zoom-slider"), .width = KUI_FIXED(110), .min = 0, .max = 1000,
                   .step = 10, .value = (int32_t)zoom_to_permille(app.view.zoom),
                   .msg = MSG_ZOOM_SLIDER, .name = "Zoom");
        kui_button(ui, "+", KUI_KEY("zoom-in"), .template_id = glyph_template,
                   .width = KUI_FIXED(28), .height = KUI_FIXED(24), .msg = MSG_ZOOM_IN,
                   .name = "Zoom in", .tooltip = "Zoom in (Ctrl++)",
                   .flags = app.view.zoom < ZOOM_MAX ? 0 : KUI_DISABLED);
        kui_box(ui, .width = KUI_FIXED(8));
    }
}

/* -------------------------------------------------------------- dialogs -- */

static void dialog_buttons(kui_ui *ui, const struct dialog *d)
{
    const struct gfx_font *body = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
    kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(32), .gap = 8,
            .align_x = KUI_END) {
        if (d->kind == DIALOG_COLORS) {
            kui_button(ui, "Add to custom colours", KUI_KEY("add"), .msg = MSG_ADD_CUSTOM,
                       .height = KUI_FIXED(32), .width = KUI_FIXED(180),
                       .name = "Add to custom colours");
            kui_box(ui, .width = KUI_GROW);
        }
        for (int i = 0; i < d->button_count; i++) {
            /* 96 points, or wider for a longer label (never cut short) */
            int32_t bw = body != NULL ? gfx_text_width(body, d->buttons[i]) + 32 : 96;
            kui_button(ui, d->buttons[i], .key = kui_key_n("button", (uint64_t)i),
                       .variant = i == d->focus ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL,
                       .msg = MSG_DIALOG_BUTTON, .value = i,
                       .width = KUI_FIXED(bw > 96 ? bw : 96), .height = KUI_FIXED(32));
        }
    }
}

static void form_field(kui_ui *ui, enum form_field f, const char *label, int32_t label_w,
                       int32_t field_w, const char *name)
{
    kui_text(ui, label, .key = kui_key_n("label", (uint64_t)f), .width = KUI_FIXED(label_w),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_field(ui, app.dialog.form[f], .key = kui_key_n("f", (uint64_t)f),
              .width = KUI_FIXED(field_w), .height = KUI_FIXED(30), .msg = MSG_DIALOG_FIELD,
              .max_length = FORM_FIELD_MAX - 1, .name = name);
}

static void form_error(kui_ui *ui, const struct dialog *d)
{
    kui_text(ui, d->error, KUI_KEY("error"), .width = KUI_GROW, .flags = KUI_WRAP,
             .height = KUI_FIXED(36), .color = KUI_TOKEN(KUI_C_DANGER), .name = d->error);
}

static void heading(kui_ui *ui, const char *key, const char *text)
{
    kui_text(ui, text, .key = kui_key(key), .font = KUI_FONT(KUI_F_STRONG),
             .height = KUI_FIXED(24), .width = KUI_GROW);
}

static void message_dialog(kui_ui *ui, const struct dialog *d)
{
    int32_t fw = 0, fh = 0;
    kui_frame_points(ui, &fw, &fh);
    int32_t w = DIALOG_W < fw - 16 ? DIALOG_W : fw - 16;
    if (w < 200)
        w = 200;
    bool message = d->kind == DIALOG_MESSAGE;
    int32_t text_w = w - 48 - (message ? 56 : 0);
    const struct gfx_font *body = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
    int32_t text_h = body != NULL ? gfx_text_wrapped_height(body, d->text, text_w) : 40;
    int32_t error_h = d->error[0] != '\0' && body != NULL
                    ? gfx_text_wrapped_height(body, d->error, w - 48) : 0;
    int32_t h = message ? 18 + 24 + 8 + (text_h > 40 ? text_h : 40) + 24 + 32 + 24
                        : 18 + 24 + 12 + text_h + 8 + 32 + 8 + (error_h > 0 ? error_h : 18) +
                          16 + 32 + 24;
    if (h > fh - 16)
        h = fh - 16;
    static const enum kui_badge_style badges[] = {
        [ICON_INFO] = KUI_BADGE_INFO, [ICON_WARNING] = KUI_BADGE_WARNING,
        [ICON_ERROR] = KUI_BADGE_ERROR, [ICON_QUESTION] = KUI_BADGE_QUESTION,
    };
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", d->generation), .msg = MSG_DIALOG,
                              .width = KUI_FIXED(w), .height = KUI_FIXED(h), .name = d->title,
                              .flags = d->person_only ? KUI_PERSON_ONLY : 0,
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    d->title);
    if (message) {
        kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .gap = 16, .pad = { .top = 4 }) {
            kui_badge(ui, "", KUI_KEY("sign"), .variant = badges[d->icon],
                      .width = KUI_FIXED(40), .height = KUI_FIXED(40));
            kui_text(ui, d->text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
                     .height = KUI_FIXED(text_h), .color = KUI_TOKEN(KUI_C_TEXT_2));
        }
    } else {
        kui_text(ui, d->text, KUI_KEY("text"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .height = KUI_FIXED(text_h), .color = KUI_TOKEN(KUI_C_TEXT_2),
                 .pad = { .top = 4 });
        kui_field(ui, d->field, KUI_KEY("field"), .width = KUI_GROW, .height = KUI_FIXED(32),
                  .msg = MSG_DIALOG_FIELD, .max_length = FIELD_MAX - 1, .name = d->text);
        kui_text(ui, d->error, KUI_KEY("error"), .width = KUI_GROW, .flags = KUI_WRAP,
                 .height = KUI_FIXED(error_h > 0 ? error_h : 18),
                 .color = KUI_TOKEN(KUI_C_DANGER), .name = d->error);
    }
    kui_box(ui, .height = KUI_GROW);
    dialog_buttons(ui, d);
    kui_close(ui);
}

static void format_bytes(uint64_t bytes, char *out, size_t size)
{
    if (bytes < 1024)
        snprintf(out, size, "%llu bytes", (unsigned long long)bytes);
    else if (bytes < 1024 * 1024)
        snprintf(out, size, "%llu KB", (unsigned long long)((bytes + 1023) / 1024));
    else
        snprintf(out, size, "%llu.%llu MB", (unsigned long long)(bytes / (1024 * 1024)),
                 (unsigned long long)(bytes % (1024 * 1024) * 10 / (1024 * 1024)));
}

static void properties_dialog(kui_ui *ui, const struct dialog *d)
{
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", d->generation), .msg = MSG_DIALOG,
                              .width = KUI_FIXED(420), .height = KUI_FIXED(388),
                              .name = d->title, .gap = 2,
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    d->title);
    char line[FILE_PATH_MAX + 32], size[40];
    snprintf(line, sizeof line, "File: %s",
             app.path[0] != '\0' ? path_base_name(app.path) : "Untitled (not saved)");
    kui_text(ui, line, KUI_KEY("file"), .width = KUI_GROW, .height = KUI_FIXED(22),
             .color = KUI_TOKEN(KUI_C_TEXT_2), .pad = { .top = 4 });
    /* What Save writes: the name's format (a new picture: BMP). */
    enum picture_format format = picture_format_of(app.path);
    if (app.file_size > 0) {
        format_bytes(app.file_size, size, sizeof size);
        snprintf(line, sizeof line, "Size on disk: %s", size);
    } else if (format == PICTURE_PNG) {
        snprintf(line, sizeof line, "Size when saved: smaller than a BMP (compressed)");
    } else {
        format_bytes(picture_file_size(app.img.width, app.img.height, app.bits), size,
                     sizeof size);
        snprintf(line, sizeof line, "Size when saved: about %s", size);
    }
    kui_text(ui, line, KUI_KEY("disk"), .width = KUI_GROW, .height = KUI_FIXED(22),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    if (format == PICTURE_PNG)
        snprintf(line, sizeof line, "Colours: 24-bit PNG");
    else if (format == PICTURE_BMP || app.path[0] == '\0')
        snprintf(line, sizeof line, "Colours: %d-bit BMP", app.bits);
    else
        snprintf(line, sizeof line, "Colours: %d-bit (saved as BMP or PNG)", app.bits);
    kui_text(ui, line, KUI_KEY("bits"), .width = KUI_GROW, .height = KUI_FIXED(22),
             .color = KUI_TOKEN(KUI_C_TEXT_2));
    kui_box(ui, .height = KUI_FIXED(10));
    heading(ui, "heading", "Image size (pixels)");
    kui_row(ui, KUI_KEY("size"), .width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER,
            .pad = { .top = 4, .bottom = 4 }) {
        form_field(ui, FF_WIDTH, "Width", 62, 100, "Width in pixels");
        kui_box(ui, .width = KUI_FIXED(20));
        form_field(ui, FF_HEIGHT, "Height", 62, 100, "Height in pixels");
    }
    snprintf(line, sizeof line, "At most %d pixels a side, %u million in all.", PAINT_MAX_SIDE,
             PAINT_MAX_PIXELS / (1024 * 1024));
    kui_text(ui, line, KUI_KEY("limit"), .width = KUI_GROW, .height = KUI_FIXED(22),
             .color = KUI_TOKEN(KUI_C_TEXT_3));
    form_error(ui, d);
    kui_box(ui, .height = KUI_GROW);
    dialog_buttons(ui, d);
    kui_close(ui);
}

static void resize_dialog(kui_ui *ui, const struct dialog *d)
{
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", d->generation), .msg = MSG_DIALOG,
                              .width = KUI_FIXED(420), .height = KUI_FIXED(420),
                              .name = d->title, .gap = 4,
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    d->title);
    char line[96];
    snprintf(line, sizeof line, "%s is %d " TIMES " %d pixels.",
             tools_has_selection() ? "The selection" : "The picture", (int)d->base_w,
             (int)d->base_h);
    kui_text(ui, line, KUI_KEY("about"), .width = KUI_GROW, .height = KUI_FIXED(24),
             .color = KUI_TOKEN(KUI_C_TEXT_2), .pad = { .top = 4 });
    kui_row(ui, KUI_KEY("mode"), .width = KUI_GROW, .gap = 16, .align_y = KUI_CENTER,
            .height = KUI_FIXED(30)) {
        kui_text(ui, "Resize", KUI_KEY("label"), .width = KUI_FIXED(74),
                 .font = KUI_FONT(KUI_F_STRONG));
        kui_radio(ui, "Percentage", .key = kui_key_n("opt", OPT_PERCENT), .checked = d->percent,
                  .msg = MSG_DIALOG_OPTION, .value = OPT_PERCENT, .name = "Resize by percentage");
        kui_radio(ui, "Pixels", .key = kui_key_n("opt", OPT_PIXELS), .checked = !d->percent,
                  .msg = MSG_DIALOG_OPTION, .value = OPT_PIXELS, .name = "Resize to pixels");
    }
    const char *unit = d->percent ? "per cent" : "pixels";
    char hname[40], vname[40];
    snprintf(hname, sizeof hname, "Horizontal, %s", unit);
    snprintf(vname, sizeof vname, "Vertical, %s", unit);
    kui_row(ui, KUI_KEY("resize"), .width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) {
        form_field(ui, FF_HORIZONTAL, "Horizontal", 82, 90, hname);
        kui_box(ui, .width = KUI_FIXED(8));
        form_field(ui, FF_VERTICAL, "Vertical", 62, 90, vname);
    }
    kui_checkbox(ui, "Keep aspect ratio", KUI_KEY("keep"), .checked = d->keep_ratio,
                 .msg = MSG_DIALOG_OPTION, .value = OPT_KEEP_RATIO, .name = "Keep aspect ratio");
    kui_box(ui, .height = KUI_FIXED(6));
    heading(ui, "skew-heading", "Skew (degrees)");
    kui_row(ui, KUI_KEY("skew"), .width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) {
        form_field(ui, FF_SKEW_H, "Horizontal", 82, 90, "Horizontal skew, degrees");
        kui_box(ui, .width = KUI_FIXED(8));
        form_field(ui, FF_SKEW_V, "Vertical", 62, 90, "Vertical skew, degrees");
    }
    form_error(ui, d);
    kui_box(ui, .height = KUI_GROW);
    dialog_buttons(ui, d);
    kui_close(ui);
}

/* The colour square (saturation across, value down) and the hue bar,
 * drawn at the element's pixels; the square's pixels are kept for its
 * hue and size (a drag across it changes only the marker). */
static uint32_t *square_pixels;
static int32_t square_w, square_h;
static float square_hue = -1.0f;

static void paint_square(void *user, struct gfx_surface *s, struct gfx_rect r,
                         const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)scale;
    const struct dialog *d = &app.dialog;
    if (r.w <= 1 || r.h <= 1)
        return;
    if (square_pixels == NULL || square_w != r.w || square_h != r.h || square_hue != d->hsv.h) {
        uint32_t *next = square_pixels;
        if (square_w != r.w || square_h != r.h || next == NULL) {
            next = malloc((size_t)r.w * (size_t)r.h * sizeof *next);
            if (next == NULL) {
                gfx_fill_rect(s, r, color_from_hsv((struct hsv){ d->hsv.h, 1.0f, 1.0f }));
                return;             /* (no memory: the hue alone) */
            }
            free(square_pixels);
        }
        square_pixels = next;
        square_w = r.w;
        square_h = r.h;
        for (int32_t y = 0; y < r.h; y++)
            for (int32_t x = 0; x < r.w; x++)
                square_pixels[(size_t)y * (size_t)r.w + (size_t)x] = color_from_hsv((struct hsv){
                    d->hsv.h, (float)x / (float)(r.w - 1), 1.0f - (float)y / (float)(r.h - 1) });
        square_hue = d->hsv.h;
    }
    struct gfx_surface src;
    if (gfx_surface_init(&src, square_pixels, r.w, r.h, r.w))
        gfx_blit(s, r.x, r.y, &src, gfx_surface_rect(&src));
    /* The marker: a ring that shows on light and dark. */
    float cx = (float)r.x + d->hsv.s * (float)(r.w - 1) + 0.5f;
    float cy = (float)r.y + (1.0f - d->hsv.v) * (float)(r.h - 1) + 0.5f;
    gfx_draw_circle(s, cx, cy, 6.0f, 3.0f, gfx_rgb(0, 0, 0));
    gfx_draw_circle(s, cx, cy, 6.0f, 1.5f, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_rect(s, gfx_rect_inset(r, 1), 1, kui_theme_color(theme, KUI_C_FIELD_BORDER));
}

static void paint_hue(void *user, struct gfx_surface *s, struct gfx_rect r,
                      const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)scale;
    if (r.h <= 1)
        return;
    struct gfx_rect bar = gfx_rect_make(r.x + 3, r.y, r.w - 6, r.h);
    for (int32_t y = 0; y < r.h; y++)
        gfx_fill_rect(s, gfx_rect_make(bar.x, r.y + y, bar.w, 1),
                      color_from_hsv((struct hsv){ (float)y * 359.0f / (float)(r.h - 1), 1.0f,
                                                   1.0f }));
    int32_t y = r.y + (int32_t)(app.dialog.hsv.h / 359.0f * (float)(r.h - 1) + 0.5f);
    gfx_fill_rect(s, gfx_rect_make(r.x, y - 2, r.w, 5), gfx_rgb(0, 0, 0));
    gfx_fill_rect(s, gfx_rect_make(r.x + 1, y - 1, r.w - 2, 3), gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_rect(s, gfx_rect_inset(bar, 1), 1, kui_theme_color(theme, KUI_C_FIELD_BORDER));
}

/* New | current, side by side, labelled. */
static void paint_preview(void *user, struct gfx_surface *s, struct gfx_rect r,
                          const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    int32_t half = r.w / 2;
    gfx_fill_rect(s, gfx_rect_make(r.x, r.y, half, r.h), app.dialog.rgb | 0xFF000000u);
    gfx_fill_rect(s, gfx_rect_make(r.x + half, r.y, r.w - half, r.h),
                  app.dialog.original | 0xFF000000u);
    gfx_draw_rect(s, gfx_rect_inset(r, 1), 1, kui_theme_color(theme, KUI_C_FIELD_BORDER));
    /* the labels in black or white, whichever shows on the colour (today's) */
    const struct gfx_font *font = kui_theme_font(theme, KUI_F_CAPTION, scale);
    if (font == NULL)
        return;
    struct hsv n = color_to_hsv(app.dialog.rgb), o = color_to_hsv(app.dialog.original);
    gfx_draw_text_in(s, font, gfx_rect_make(r.x, r.y, half, r.h), "New", GFX_ALIGN_CENTER,
                     n.v > 0.6f && n.s < 0.6f ? 0xFF000000u : 0xFFFFFFFFu);
    gfx_draw_text_in(s, font, gfx_rect_make(r.x + half, r.y, r.w - half, r.h), "Current",
                     GFX_ALIGN_CENTER, o.v > 0.6f && o.s < 0.6f ? 0xFF000000u : 0xFFFFFFFFu);
}

static struct kui_painter square_painter = { .paint = paint_square };
static struct kui_painter hue_painter = { .paint = paint_hue };
static struct kui_painter preview_painter = { .paint = paint_preview };

static void dialog_swatch(kui_ui *ui, int index, uint32_t color, bool there)
{
    char name[32], hex[8];
    color_to_hex(color, hex);
    if (there)
        snprintf(name, sizeof name, "%s%s", index >= PALETTE_COUNT ? "Custom colour " : "", hex);
    else
        snprintf(name, sizeof name, "Custom colour %d (empty)", index - PALETTE_COUNT + 1);
    kui_control_n(ui, KUI_SWATCH,
                  KUI_P(.key = kui_key_n("swatch", (uint64_t)index), .template_id = swatch_template,
                        .width = KUI_FIXED(26), .height = KUI_FIXED(26),
                        .background = there ? KUI_ARGB(color | 0xFF000000u)
                                            : (struct kui_color){ 0 },
                        .msg = MSG_DIALOG_SWATCH, .value = index,
                        .flags = there ? 0 : KUI_DISABLED, .name = name),
                  NULL, 0);
}

static void colors_dialog(kui_ui *ui, const struct dialog *d)
{
    uint64_t v = (uint64_t)d->rgb << 32 | (uint32_t)(d->hsv.h * 100.0f);
    square_painter.version = v ^ (uint64_t)(d->hsv.s * 1000.0f) << 8 ^
                             (uint64_t)(d->hsv.v * 1000.0f) << 20;
    hue_painter.version = v;
    preview_painter.version = (uint64_t)d->rgb << 32 | d->original;
    kui_dialog_open(ui, KUI_P(.key = kui_key_n("dialog", d->generation), .msg = MSG_DIALOG,
                              .width = KUI_FIXED(24 + 10 * 30 + 24 + SV_SIZE + 10 + HUE_W + 24),
                              .height = KUI_FIXED(470), .name = d->title, .gap = 4,
                              .pad = { .left = 24, .top = 18, .right = 24, .bottom = 24 }),
                    d->title);
    kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .gap = 24, .pad = { .top = 8 }) {
        kui_column(ui, KUI_KEY("left"), .width = KUI_FIXED(10 * 30), .gap = 4) {
            heading(ui, "basic", "Basic colours");
            for (int r = 0; r < 2; r++)
                kui_row(ui, .key = kui_key_n("basic-row", (uint64_t)r), .gap = 4) {
                    for (int i = r * 10; i < r * 10 + 10; i++)
                        dialog_swatch(ui, i, palette[i], true);
                }
            kui_box(ui, .height = KUI_FIXED(4));
            heading(ui, "custom", "Custom colours");
            kui_row(ui, KUI_KEY("custom-row"), .gap = 4) {
                for (int i = 0; i < CUSTOM_COUNT; i++)
                    dialog_swatch(ui, PALETTE_COUNT + i, i < app.custom_count ? app.custom[i] : 0,
                                  i < app.custom_count);
            }
            kui_box(ui, .height = KUI_FIXED(8));
            kui_row(ui, KUI_KEY("hsv"), .gap = 6, .align_y = KUI_CENTER) {
                form_field(ui, FF_HUE, "Hue", 34, 56, "Hue, 0 to 359");
                form_field(ui, FF_SAT, "Sat", 34, 56, "Saturation, 0 to 100");
                form_field(ui, FF_VAL, "Val", 34, 56, "Value, 0 to 100");
            }
            kui_row(ui, KUI_KEY("rgb"), .gap = 6, .align_y = KUI_CENTER) {
                form_field(ui, FF_RED, "Red", 34, 56, "Red, 0 to 255");
                form_field(ui, FF_GREEN, "Grn", 34, 56, "Green, 0 to 255");
                form_field(ui, FF_BLUE, "Blu", 34, 56, "Blue, 0 to 255");
            }
            kui_row(ui, KUI_KEY("hex"), .gap = 6, .align_y = KUI_CENTER) {
                form_field(ui, FF_HEX, "Hex", 34, 100, "Hex, #RRGGBB");
            }
        }
        kui_column(ui, KUI_KEY("right"), .gap = 12) {
            kui_row(ui, KUI_KEY("pick"), .gap = 10) {
                kui_custom(ui, KUI_KEY("square"), .width = KUI_FIXED(SV_SIZE),
                           .height = KUI_FIXED(SV_SIZE), .painter = &square_painter,
                           .msg = MSG_COLOR_SQUARE, .flags = KUI_TRACK,
                           .name = "Saturation and value (the fields set them by keys)");
                kui_custom(ui, KUI_KEY("hue"), .width = KUI_FIXED(HUE_W),
                           .height = KUI_FIXED(SV_SIZE), .painter = &hue_painter,
                           .msg = MSG_HUE_BAR, .flags = KUI_TRACK,
                           .name = "Hue (the Hue field sets it by keys)");
            }
            char name[48], now[8], was[8];
            color_to_hex(d->rgb, now);
            color_to_hex(d->original, was);
            snprintf(name, sizeof name, "New colour %s, old colour %s", now, was);
            kui_custom(ui, KUI_KEY("preview"), .width = KUI_FIXED(SV_SIZE + 10 + HUE_W),
                       .height = KUI_FIXED(36), .painter = &preview_painter, .name = name);
        }
    }
    form_error(ui, d);
    kui_box(ui, .height = KUI_GROW);
    dialog_buttons(ui, d);
    kui_close(ui);
}

static void dialog(kui_ui *ui)
{
    const struct dialog *d = &app.dialog;
    switch (d->kind) {
    case DIALOG_MESSAGE:
    case DIALOG_PROMPT:     message_dialog(ui, d); break;
    case DIALOG_PROPERTIES: properties_dialog(ui, d); break;
    case DIALOG_RESIZE:     resize_dialog(ui, d); break;
    case DIALOG_COLORS:     colors_dialog(ui, d); break;
    default:                break;
    }
}

/* ---------------------------------------------------------------- view -- */

void paint_view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    kui_column(ui, KUI_KEY("paint"), .width = KUI_GROW, .height = KUI_GROW,
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        commands(ui);
        if (!app.full_screen) {
            menu_bar(ui);
            ribbon(ui);
        }
        canvas(ui);
        if (!app.full_screen)
            status_bar(ui);
    }
    if (!app.full_screen) {
        menu(ui);
        dropdown_menu(ui);
        context_menu(ui);
    }
    dialog(ui);
}
