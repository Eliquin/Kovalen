/*
 * templates.c - the built-in controls' templates: the trees of parts that
 * draw them (kui.h "templates"; TOOLKIT.md 6b: the system's own controls
 * use the same mechanism an app's templates do). The look is the owner's
 * (docs/DEFAULT_LOOK.md batch 1): every colour and size is a theme token,
 * so the dark and light themes draw them.
 *
 *   button   look_button: a 30-point face (7-point corners), the label
 *            centred 16 points in; normal (a faint face and a hairline
 *            edge), primary (the accent), danger (red), flat (a face only
 *            under the pointer). Drawn this way, a button gives exactly
 *            the pixels the core's TK1 button did (the sample's golden
 *            images didn't change).
 *   check box  B: a 20-point box, 4-point corners; off an outline on a
 *            faint face; on the accent with a white check.
 *   switch   A (look_switch): a 40 x 22 pill, a white 18-point knob at
 *            the left, at the right and on the accent when on; the label
 *            before it (a settings row).
 *   radio    A: an 18-point circle with an outline; on the accent with a
 *            white dot.
 * TK2b (DEFAULT_LOOK batches 3, 5, 6, 8):
 *   icon button  a flat 30-point square showing the control's mark or image.
 *   tool button  (TK4c) flat, its mark or image (a shape in its colour)
 *            before the label: Disks' tool bar.
 *   link     the light accent, underlined (and lighter) under the pointer.
 *   badge    a count: an accent pill, 18 points tall, Sans 11 white; a
 *            status: look_badge's round sign (i, !, x, ?) on its colour,
 *            20 points by default and round at any size, the sign half
 *            the badge's height (never under the subtitle font).
 *   progress Settings' bar: 8 points, round ends, a faint track, the
 *            accent fill (100 points wide unless given a width); the
 *            warning or danger colours at the program's
 *            levels (.warn_at, .danger_at).
 *   slider   look_slider: a 6-point track, the accent fill, a near-white
 *            knob with a soft shadow that grows under the pointer, the
 *            focus ring round the knob.
 *   segment  Settings' segmented control: the chosen part a solid accent
 *            pill (6 points) with bold white text, the others grey with
 *            look's pill on hover; the track is kui_segmented's.
 *   spinner  a faint 3-point ring with a turning accent arc, 24 points.
 * TK2c (DEFAULT_LOOK batches 1, 5, 6):
 *   bare text box (1.12) the text alone on its parent's ground: the Run box.
 *   text box the decided B box: 32 points, 4-point corners, a faint face
 *            with an edge and a stronger bottom hairline; hover a step
 *            lighter; focused the face darkens and a 2-point accent line
 *            runs along the bottom (no ring); 200 points wide unless given
 *            a width. Search: a magnifier at the left.
 *   password the text box with dots and an eye at the right that shows the
 *            text while held (system-owned: never restyled).
 *   text area Notepad's editing area: the editor colour, square, no edge,
 *            look's focus ring.
 *   spin box the text box with up and down chevrons stacked at its right;
 *            the half under the pointer lights.
 * TK2d (DEFAULT_LOOK batches 2, 7; rows and tiles are styled in style.c):
 *   header   a column header: 28 points, Sans 11 in the third grey, 10 in;
 *            sorted: white with a chevron; look's pill on hover and press.
 *   disclosure a tree's chevron: right when closed, down when open.
 * TK2e (DEFAULT_LOOK batches 2, 3, 5, 9; pop-ups' faces are paint.c's):
 *   menu item  look_menu_item: 28-point rows, the hover pill (white 0x22)
 *            inset 5, a check mark for "on", the shortcut right-aligned in
 *            the third grey; a submenu's chevron.
 *   choice   a drop-down list's row (B): 32 points, 4-point pills inset 4,
 *            the chosen one marked by a 3 x 14 accent bar.
 *   menu title  look_menu_title: look's pill on hover, pressed while open.
 *   drop-down   look's button face with the value at the left and a chevron.
 *   tab      A: the chosen tab a lit pill, bold, with a 24 x 3 accent bar
 *            under it; B (with its page): the chosen tab the page's colour,
 *            open into the page.
 *   nav      look_nav_item: "you are here" the solid accent, white text.
 * TK2f (DEFAULT_LOOK batches 7, 8):
 *   splitter A: a 1-point line in an 8-point strip; under the pointer and
 *            while dragged look's hover pill (8 x 28) on it, with a
 *            three-dot grip.
 *   crumb    B: a bare crumb, a 4-point hover pill; the last one bold (two
 *            labels take room, as the segment's, so bold moves nothing).
 *   crumb-edit  the room after the crumbs: no face.
 *   expander A: System Monitor's group header: the chevron at the left
 *            (right closed, down open), the label bold, look's hover pill.
 * TK2g (DEFAULT_LOOK batch 5):
 *   day      A (the taskbar's calendar): a 38 x 30 cell; today a solid
 *            accent circle (28 points) with bold white text, the chosen
 *            day a white 0x30 circle, hover 0x18; other months' days in
 *            the third grey, weekends a step fainter; a dot under days
 *            with events; a ring round the chosen day while the keys
 *            move it.
 *   swatch   B: a 20-point round swatch with a faint edge; the chosen one
 *            ringed (2 points, with a gap), the hovered one a faint ring.
 */
#include "kui/internal.h"

#define PROPS(...) { .size = sizeof(struct kui_props), __VA_ARGS__ }
#define BIND(...) (__VA_ARGS__)
#define B(p) KUI_PROP_BIT(p)
#define SETTERS(list) .setters = (list), .setter_count = sizeof(list) / sizeof((list)[0])

/* --------------------------------------------------------------- button -- */

#define BUTTON_FACE_PROPS(face)                                                      \
    PROPS(.width = KUI_GROW, .height = KUI_SIZED(KUI_S_BUTTON_HEIGHT),               \
          .pad = { .left = 16, .right = 16 }, .background = face)

#define BUTTON_LABEL                                                                 \
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,                        \
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),                                      \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER) }

static const struct kui_setter normal_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(0, KUI_PR_BORDER, KUI_C_SEPARATOR),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_BUTTON_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_BUTTON_PRESSED),
};
static const struct kui_part button_normal_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),
      .props = BUTTON_FACE_PROPS(KUI_TOKEN(KUI_C_BUTTON)), SETTERS(normal_face) },
    BUTTON_LABEL,
};

static const struct kui_setter primary_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_ACCENT_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_ACCENT_PRESSED),
    KUI_SET(KUI_ST_DISABLED, 0, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA, KUI_C_ACCENT | 0x60u << 16),
};
static const struct kui_setter on_accent_label[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ON_ACCENT),
    KUI_SET(KUI_ST_DISABLED, 0, KUI_PR_COLOR, KUI_V_TOKEN_ALPHA, KUI_C_ON_ACCENT | 0x90u << 16),
};
static const struct kui_part button_primary_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),
      .props = BUTTON_FACE_PROPS(KUI_TOKEN(KUI_C_ACCENT)), SETTERS(primary_face) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER),
      SETTERS(on_accent_label) },
};

static const struct kui_setter danger_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_BUTTON_DANGER_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_BUTTON_DANGER_PRESSED),
    KUI_SET(KUI_ST_DISABLED, 0, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA,
            KUI_C_BUTTON_DANGER | 0x50u << 16),
};
static const struct kui_part button_danger_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),
      .props = BUTTON_FACE_PROPS(KUI_TOKEN(KUI_C_BUTTON_DANGER)), SETTERS(danger_face) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER),
      SETTERS(on_accent_label) },
};

static const struct kui_setter flat_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_part button_flat_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),
      .props = BUTTON_FACE_PROPS(((struct kui_color){ 0, 0 })), SETTERS(flat_face) },
    BUTTON_LABEL,
};

/* ------------------------------------------------------------ check box -- */

static const struct kui_setter check_box[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS_BOX),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_BOX_HOVER),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_BORDER, KUI_C_SEPARATOR),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ACCENT),
    KUI_SET_ARGB(KUI_ST_CHECKED, KUI_PR_BORDER, 0),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_ACCENT_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_ACCENT_PRESSED),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_DISABLED, KUI_PR_BACKGROUND, KUI_C_DISABLED),
};
/* a white mark, only when on */
static const struct kui_setter check_mark[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ON_ACCENT),
    KUI_SET(0, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 1),
};
static const struct kui_part checkbox_parts[] = {
    { .kind = KUI_ROW, .depth = 0,
      .props = PROPS(.width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) },
    { .kind = KUI_STACK, .depth = 1, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER),
      .props = PROPS(.width = KUI_SIZED(KUI_S_CHECK), .height = KUI_SIZED(KUI_S_CHECK),
                     .background = KUI_TOKEN(KUI_C_BOX_OFF),
                     .border = KUI_TOKEN(KUI_C_BOX_BOTTOM)),
      SETTERS(check_box) },
    { .kind = KUI_MARK, .depth = 2, .props = PROPS(.width = KUI_GROW, .height = KUI_GROW,
                                                   .mark = KUI_MARK_CHECK),
      SETTERS(check_mark) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT), .props = PROPS(.width = KUI_GROW) },
};

/* --------------------------------------------------------------- switch -- */

static const struct kui_setter switch_track[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 11),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ACCENT),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_ACCENT_HOVER),
    KUI_SET(KUI_ST_DISABLED, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA,
            KUI_C_SWITCH_OFF | 0x60u << 16),
    KUI_SET(KUI_ST_DISABLED | KUI_ST_CHECKED, 0, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA,
            KUI_C_ACCENT | 0x60u << 16),
};
static const struct kui_setter knob_off[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_SWITCH_KNOB),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_SWITCH_KNOB_OFF),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter knob_on[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_SWITCH_KNOB),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_SWITCH_KNOB_OFF),
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_part switch_parts[] = {
    { .kind = KUI_ROW, .depth = 0,
      .props = PROPS(.width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT), .props = PROPS(.width = KUI_GROW) },
    { .kind = KUI_STACK, .depth = 1, .flags = KUI_PART_RING, .bind = B(KUI_PR_BACKGROUND),
      .props = PROPS(.width = KUI_SIZED(KUI_S_SWITCH_WIDTH),
                     .height = KUI_SIZED(KUI_S_SWITCH_HEIGHT), .pad = KUI_EDGES(2),
                     .background = KUI_TOKEN(KUI_C_SWITCH_OFF)),
      SETTERS(switch_track) },
    /* the knob at each end: a row each, so each can sit at its own side */
    { .kind = KUI_ROW, .depth = 2,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER) },
    { .kind = KUI_MARK, .depth = 3,
      .props = PROPS(.width = KUI_FIXED(18), .height = KUI_FIXED(18), .mark = KUI_MARK_DOT),
      SETTERS(knob_off) },
    { .kind = KUI_ROW, .depth = 2,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_x = KUI_END,
                     .align_y = KUI_CENTER) },
    { .kind = KUI_MARK, .depth = 3,
      .props = PROPS(.width = KUI_FIXED(18), .height = KUI_FIXED(18), .mark = KUI_MARK_DOT),
      SETTERS(knob_on) },
};

/* ---------------------------------------------------------------- radio -- */

static const struct kui_setter radio_circle[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 9),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_BOX_HOVER),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_BORDER, KUI_C_SEPARATOR),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ACCENT),
    KUI_SET_ARGB(KUI_ST_CHECKED, KUI_PR_BORDER, 0),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_ACCENT_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_ACCENT_PRESSED),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_DISABLED, KUI_PR_BACKGROUND, KUI_C_DISABLED),
};
static const struct kui_part radio_parts[] = {
    { .kind = KUI_ROW, .depth = 0,
      .props = PROPS(.width = KUI_GROW, .gap = 8, .align_y = KUI_CENTER) },
    { .kind = KUI_STACK, .depth = 1, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER),
      .props = PROPS(.width = KUI_SIZED(KUI_S_RADIO), .height = KUI_SIZED(KUI_S_RADIO),
                     .border = KUI_TOKEN(KUI_C_FIELD_BORDER)),
      SETTERS(radio_circle) },
    { .kind = KUI_ROW, .depth = 2,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER) },
    { .kind = KUI_MARK, .depth = 3,
      .props = PROPS(.width = KUI_FIXED(7), .height = KUI_FIXED(7), .mark = KUI_MARK_DOT),
      SETTERS(check_mark) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT), .props = PROPS(.width = KUI_GROW) },
};

/* ---------------------------------------------------------- icon button -- */

static const struct kui_setter icon_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
static const struct kui_part button_icon_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_SIZED(KUI_S_BUTTON_HEIGHT),
                     .height = KUI_SIZED(KUI_S_BUTTON_HEIGHT), .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER),
      SETTERS(flat_face) },
    { .kind = KUI_MARK, .depth = 1, .show = KUI_SHOW_MARK, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)), SETTERS(icon_ink) },
    { .kind = KUI_IMAGE, .depth = 1, .show = KUI_SHOW_IMAGE,
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)) },
};

/* ---------------------------------------------------------- tool button -- */

/* A tool bar's button (TK4c, Disks' look_button flat with icon_action):
 * flat, 30 points, 10 in from the left, the icon (16 points: its .mark,
 * or its .image as a shape in the button's .color), 6 points, the label,
 * 8 to the right - today's "text + 40" wide. Only the icon takes the
 * button's colour (Disks: a red sign for what destroys, a white label). */
static const struct kui_part button_tool_parts[] = {
    { .kind = KUI_ROW, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),
      .props = PROPS(.height = KUI_SIZED(KUI_S_BUTTON_HEIGHT),
                     .pad = { .left = 10, .right = 8 }, .gap = 6, .align_y = KUI_CENTER),
      SETTERS(flat_face) },
    { .kind = KUI_STACK, .depth = 1,
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)) },
    { .kind = KUI_MARK, .depth = 2, .show = KUI_SHOW_MARK, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)), SETTERS(icon_ink) },
    { .kind = KUI_IMAGE, .depth = 2, .show = KUI_SHOW_IMAGE, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16)), SETTERS(icon_ink) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = B(KUI_PR_FONT),
      .props = PROPS(.height = KUI_GROW) },
};

/* ----------------------------------------------------------------- link -- */

static const struct kui_setter link_text[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_LINK),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_COLOR, KUI_C_LINK_HOVER),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
static const struct kui_setter link_line[] = {
    KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_LINK_HOVER),
    KUI_SET(0, KUI_ST_HOT, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter link_ring[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 3),
};
static const struct kui_part link_parts[] = {
    { .kind = KUI_COLUMN, .depth = 0, .flags = KUI_PART_RING, .props = PROPS(.gap = 0),
      SETTERS(link_ring) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT), .props = PROPS(.width = KUI_GROW),
      SETTERS(link_text) },
    { .kind = KUI_BOX, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(1)), SETTERS(link_line) },
};

/* ---------------------------------------------------------------- badge -- */

static const struct kui_setter pill_radius[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 9),
};
static const struct kui_setter white_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ON_ACCENT),
};
static const struct kui_part badge_count_parts[] = {
    { .kind = KUI_STACK, .depth = 0,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.height = KUI_FIXED(18), .min_width = 18, .pad = { .left = 6, .right = 6 },
                     .background = KUI_TOKEN(KUI_C_ACCENT)),
      SETTERS(pill_radius) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER,
                     .font = KUI_FONT(KUI_F_CAPTION)),
      SETTERS(white_ink) },
};

/* A status badge is round at any size (owner, 23 December 2026; K577):
 * a radius far past any badge's half (the most a layout file can write,
 * so the template still saves and loads), which the drawing clamps to half
 * the shorter side - a circle for a square badge, a pill for a wide one.
 * Its sign grows with it (style.c, badge_sign). */
#define ROUND_RADIUS KUI_THEME_SIZE_MAX   /* 512: the most a layout file can say */
static const struct kui_setter round_badge[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, ROUND_RADIUS),
};
#define STATUS_BADGE(name, face, sign)                                               \
    static const struct kui_part name[] = {                                          \
        { .kind = KUI_STACK, .depth = 0, .bind = B(KUI_PR_BACKGROUND),               \
          .props = PROPS(.width = KUI_FIXED(20), .height = KUI_FIXED(20),            \
                         .background = KUI_TOKEN(face)),                             \
          SETTERS(round_badge) },                                                    \
        { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_TEXT, .text = (sign),      \
          .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER, \
                         .font = KUI_FONT(KUI_F_SUBTITLE)),                          \
          SETTERS(white_ink) },                                                      \
    }
STATUS_BADGE(badge_info_parts, KUI_C_ACCENT, "i");
STATUS_BADGE(badge_warning_parts, KUI_C_WARNING, "!");
STATUS_BADGE(badge_error_parts, KUI_C_DANGER, "\xC3\x97");
STATUS_BADGE(badge_question_parts, KUI_C_ACCENT, "?");

/* ------------------------------------------------------------- progress -- */

static const struct kui_setter bar_radius[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 4),
};
static const struct kui_setter bar_fill[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 4),
    KUI_SET_TOKEN(KUI_ST_WARNING, KUI_PR_BACKGROUND, KUI_C_WARNING),
    KUI_SET_TOKEN(KUI_ST_DANGER, KUI_PR_BACKGROUND, KUI_C_DANGER),
};
static const struct kui_part progress_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .bind = B(KUI_PR_BACKGROUND),
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(8), .min_width = 100,
                     .background = KUI_TOKEN(KUI_C_PROGRESS_TRACK)),
      SETTERS(bar_radius) },
    { .kind = KUI_BOX, .depth = 1, .fill = KUI_FILL_VALUE, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.height = KUI_GROW, .background = KUI_TOKEN(KUI_C_ACCENT)),
      SETTERS(bar_fill) },
};

/* --------------------------------------------------------------- slider -- */

static const struct kui_setter slider_track_look[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 3),
};
static const struct kui_setter slider_fill[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 3),
    KUI_SET(KUI_ST_DISABLED, 0, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA, KUI_C_DISABLED | 0x80u << 16),
};
/* the knob: 16 points, 18 under the pointer; its shadow the same, a point
 * lower (each in a row padded so its centre runs along the track) */
static const struct kui_setter knob_small[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_KNOB),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_KNOB_OFF),
    KUI_SET(KUI_ST_HOT, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter knob_big[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 9),
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_KNOB),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_KNOB_OFF),
    KUI_SET(0, KUI_ST_HOT, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter shadow_small[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_KNOB_SHADOW),
    KUI_SET(KUI_ST_HOT, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter shadow_big[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_KNOB_SHADOW),
    KUI_SET(0, KUI_ST_HOT, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
#define KNOB_ROW(down, inset)                                                          \
    { .kind = KUI_ROW, .depth = 1,                                                   \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,   \
                     .pad = { .left = (inset), .right = (inset), .top = (down) }) }
#define KNOB(size, list, ring)                                                       \
    { .kind = KUI_MARK, .depth = 2, .fill = KUI_FILL_POSITION, .flags = (ring),      \
      .props = PROPS(.width = KUI_FIXED(size), .height = KUI_FIXED(size),            \
                     .mark = KUI_MARK_DOT),                                          \
      SETTERS(list) }
static const struct kui_part slider_parts[] = {
    { .kind = KUI_STACK, .depth = 0,
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(22), .min_width = 100) },
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,
                     .pad = { .left = 9, .right = 9 }) },
    { .kind = KUI_STACK, .depth = 2, .bind = B(KUI_PR_BACKGROUND),
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(6),
                     .background = KUI_TOKEN(KUI_C_SLIDER_TRACK)),
      SETTERS(slider_track_look) },
    { .kind = KUI_BOX, .depth = 3, .fill = KUI_FILL_VALUE,
      .props = PROPS(.height = KUI_GROW, .background = KUI_TOKEN(KUI_C_ACCENT)),
      SETTERS(slider_fill) },
    KNOB_ROW(2, 1), KNOB(16, shadow_small, 0),
    KNOB_ROW(0, 1), KNOB(16, knob_small, 0),
    KNOB_ROW(2, 0), KNOB(18, shadow_big, 0),
    KNOB_ROW(0, 0), KNOB(18, knob_big, KUI_PART_RING),
};

/* -------------------------------------------------------------- segment -- */

static const struct kui_setter segment_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 6),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ACCENT),
};
static const struct kui_setter segment_plain[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_2),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter segment_chosen[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ON_ACCENT),
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_part segment_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.height = KUI_FIXED(28), .pad = { .left = 14, .right = 14 }),
      SETTERS(segment_face) },
    /* both labels take room, so choosing one doesn't move anything */
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER),
      SETTERS(segment_plain) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER,
                     .font = KUI_FONT(KUI_F_STRONG)),
      SETTERS(segment_chosen) },
};

/* -------------------------------------------------------------- spinner -- */

static const struct kui_setter spinner_ring[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_HOVER),
};
static const struct kui_setter spinner_arc[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ACCENT),
};
static const struct kui_part spinner_parts[] = {
    { .kind = KUI_STACK, .depth = 0,
      .props = PROPS(.width = KUI_FIXED(24), .height = KUI_FIXED(24)) },
    { .kind = KUI_MARK, .depth = 1, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .mark = KUI_MARK_RING),
      SETTERS(spinner_ring) },
    { .kind = KUI_MARK, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .mark = KUI_MARK_ARC),
      SETTERS(spinner_arc) },
};

/* ------------------------------------------------------------- text box -- */

static const struct kui_setter box_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS_BOX),
    KUI_SET(KUI_ST_HOT, KUI_ST_FOCUSED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_BOX_HOVER),
    KUI_SET_TOKEN(KUI_ST_FOCUSED, KUI_PR_BACKGROUND, KUI_C_BOX_FOCUSED),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_BACKGROUND, KUI_C_BOX_OFF),
};
static const struct kui_setter box_hairline[] = {
    KUI_SET(KUI_ST_FOCUSED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
    KUI_SET(KUI_ST_DISABLED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter box_focus_line[] = {
    KUI_SET(0, KUI_ST_FOCUSED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter box_ink[] = {
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
static const struct kui_setter quiet_ink[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_3),
};
static const struct kui_setter over_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 3),
    KUI_SET_TOKEN(KUI_ST_OVER, KUI_PR_BACKGROUND, KUI_C_HOVER),
};

#define BOX_ROOT(min)                                                                \
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_NO_RING,                      \
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),            \
      .props = PROPS(.width = KUI_GROW, .height = KUI_SIZED(KUI_S_BOX_HEIGHT),       \
                     .min_width = (min), .background = KUI_TOKEN(KUI_C_BOX),          \
                     .border = KUI_TOKEN(KUI_C_BOX_EDGE)),                           \
      SETTERS(box_face) }
#define BOX_ROW(gap_pt)                                                              \
    { .kind = KUI_ROW, .depth = 1,                                                   \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,   \
                     .pad = { .left = 11, .right = 11 }, .gap = (gap_pt)) }
#define BOX_EDITOR(d)                                                                \
    { .kind = KUI_EDITOR, .depth = (d), .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),    \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW), SETTERS(box_ink) }
/* the bottom hairline and, focused, the accent line (look_sheets' m_field) */
#define BOX_LINES                                                                    \
    { .kind = KUI_ROW, .depth = 1,                                                   \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_END,      \
                     .pad = { .left = 2, .right = 2 }) },                            \
    { .kind = KUI_BOX, .depth = 2,                                                   \
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(1),                      \
                     .background = KUI_TOKEN(KUI_C_BOX_BOTTOM)),                     \
      SETTERS(box_hairline) },                                                       \
    { .kind = KUI_ROW, .depth = 1,                                                   \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_END,      \
                     .pad = { .left = 1, .right = 1 }) },                            \
    { .kind = KUI_BOX, .depth = 2,                                                   \
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(2),                      \
                     .background = KUI_TOKEN(KUI_C_ACCENT)),                         \
      SETTERS(box_focus_line) }

static const struct kui_part field_parts[] = {
    BOX_ROOT(200), BOX_ROW(0), BOX_EDITOR(2), BOX_LINES,
};
/* 1.12, bare (the Run box; owner, 29 December 2026: "the textbox is like
 * not there, but it really is"): the editor alone on the parent's ground
 * - no face, no edge, no lines, at rest, hovered or focused; the caret,
 * the text, the placeholder and the selection still show, and a click
 * anywhere in its box focuses it. NO_RING: no ring of its own, but high
 * contrast rings it while focused (TK9: the focus ring always shows). */
static const struct kui_part field_bare_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_NO_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_GROW, .height = KUI_SIZED(KUI_S_BOX_HEIGHT),
                     .min_width = 200) },
    BOX_ROW(0), BOX_EDITOR(2),
};
static const struct kui_part search_parts[] = {
    BOX_ROOT(200), BOX_ROW(8),
    { .kind = KUI_MARK, .depth = 2,
      .props = PROPS(.width = KUI_FIXED(14), .height = KUI_FIXED(14), .mark = KUI_MARK_SEARCH),
      SETTERS(quiet_ink) },
    BOX_EDITOR(2), BOX_LINES,
};
static const struct kui_part password_parts[] = {
    BOX_ROOT(200),
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,
                     .pad = { .left = 11, .right = 4 }, .gap = 6) },
    BOX_EDITOR(2),
    /* the eye: held, the password shows (core.c: KUI_PART_REVEAL) */
    { .kind = KUI_STACK, .depth = 2, .flags = KUI_PART_REVEAL,
      .props = PROPS(.width = KUI_FIXED(24), .height = KUI_FIXED(24), .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER),
      SETTERS(over_face) },
    { .kind = KUI_MARK, .depth = 3,
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(16), .mark = KUI_MARK_EYE),
      SETTERS(quiet_ink) },
    BOX_LINES,
};

/* ----------------------------------------------------------- text area -- */

static const struct kui_part textarea_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) |
                                             B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .min_width = 200,
                     .min_height = 100, .background = KUI_TOKEN(KUI_C_EDITOR)) },
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .pad = KUI_EDGES(8)) },
    BOX_EDITOR(2),
};

/* ------------------------------------------------------------ spin box -- */

#define SPIN_HALF(flag, which)                                                       \
    { .kind = KUI_STACK, .depth = 3, .flags = (flag),                                \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_x = KUI_CENTER,   \
                     .align_y = KUI_CENTER),                                         \
      SETTERS(over_face) },                                                          \
    { .kind = KUI_MARK, .depth = 4,                                                  \
      .props = PROPS(.width = KUI_FIXED(10), .height = KUI_FIXED(10), .mark = (which)), \
      SETTERS(icon_ink) }
static const struct kui_part spinbox_parts[] = {
    BOX_ROOT(100),
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,
                     .pad = { .left = 11, .right = 3, .top = 3, .bottom = 3 }, .gap = 4) },
    BOX_EDITOR(2),
    { .kind = KUI_COLUMN, .depth = 2,
      .props = PROPS(.width = KUI_FIXED(18), .height = KUI_GROW) },
    SPIN_HALF(KUI_PART_UP, KUI_MARK_CHEVRON_UP),
    SPIN_HALF(KUI_PART_DOWN, KUI_MARK_CHEVRON_DOWN),
    BOX_LINES,
};

/* -------------------------------------------------------------- header -- */

static const struct kui_setter header_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS_ROW),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_setter header_label[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_3),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_COLOR, KUI_C_TEXT),
};
static const struct kui_setter sorted_mark[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
#define HEADER_PARTS(name, chevron)                                                  \
    static const struct kui_part name[] = {                                          \
        { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,                     \
          .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),                           \
          .props = PROPS(.width = KUI_GROW, .height = KUI_SIZED(KUI_S_HEADER_HEIGHT), \
                         .pad = { .left = 10, .right = 6 }),                         \
          SETTERS(header_face) },                                                    \
        { .kind = KUI_ROW, .depth = 1,                                               \
          .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER, \
                         .gap = 4) },                                                \
        { .kind = KUI_TEXT, .depth = 2, .source = KUI_SRC_LABEL,                     \
          .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),                                  \
          .props = PROPS(.width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION)),        \
          SETTERS(header_label) },                                                   \
        { .kind = KUI_MARK, .depth = 2,                                              \
          .props = PROPS(.width = KUI_FIXED(10), .height = KUI_FIXED(10), .mark = (chevron)), \
          SETTERS(sorted_mark) },                                                    \
    }
HEADER_PARTS(header_up_parts, KUI_MARK_CHEVRON_UP);
HEADER_PARTS(header_down_parts, KUI_MARK_CHEVRON_DOWN);

/* ---------------------------------------------------------- disclosure -- */

static const struct kui_setter fold_closed[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_2),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter fold_open[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_2),
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_part disclosure_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_FIXED(18), .height = KUI_FIXED(18), .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER),
      SETTERS(over_face) },
    { .kind = KUI_MARK, .depth = 1,
      .props = PROPS(.width = KUI_FIXED(12), .height = KUI_FIXED(12),
                     .mark = KUI_MARK_CHEVRON_RIGHT),
      SETTERS(fold_closed) },
    { .kind = KUI_MARK, .depth = 1,
      .props = PROPS(.width = KUI_FIXED(12), .height = KUI_FIXED(12),
                     .mark = KUI_MARK_CHEVRON_DOWN),
      SETTERS(fold_open) },
};

/* ------------------------------------------------------------ menu item -- */

static const struct kui_setter menu_pill[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 5),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_MENU_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_setter menu_keys[] = {      /* the keyboard's place */
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 5),
    KUI_SET(KUI_ST_FOCUSED, KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_MENU_HOVER),
};
static const struct kui_setter menu_check[] = {
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter quiet_label[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_3),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
};
#define MENU_ROOT(tall, side)                                                        \
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_NO_RING,                      \
      .props = PROPS(.width = KUI_GROW, .height = tall,                              \
                     .pad = { .left = (side), .right = (side) }) }
#define MENU_PILL(list)                                                              \
    { .kind = KUI_STACK, .depth = 1, .bind = B(KUI_PR_BACKGROUND),                   \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW), SETTERS(list) }
#define MENU_ROW(end_pad)                                                            \
    { .kind = KUI_ROW, .depth = 2,                                                   \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,   \
                     .gap = 3, .pad = { .right = (end_pad) }) }
/* The leading column: the check mark while checked, and (1.11) the item's
 * own .mark, an icon, in the same 22 points (a menu sets one or the other) */
#define MENU_CHECK                                                                   \
    { .kind = KUI_STACK, .depth = 3,                                                 \
      .props = PROPS(.width = KUI_FIXED(22), .height = KUI_GROW) },                  \
    { .kind = KUI_MARK, .depth = 4,                                                  \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .mark = KUI_MARK_CHECK), \
      SETTERS(menu_check) },                                                         \
    { .kind = KUI_MARK, .depth = 4, .show = KUI_SHOW_MARK, .bind = B(KUI_PR_COLOR),  \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW) }
#define MENU_LABEL                                                                   \
    { .kind = KUI_TEXT, .depth = 3, .source = KUI_SRC_LABEL,                         \
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT), .props = PROPS(.width = KUI_GROW) }

/* a menu's item: the focus is the pill too (the keys move it), no ring */
static const struct kui_part menu_item_parts[] = {
    MENU_ROOT(KUI_SIZED(KUI_S_MENU_ROW), 5),
    { .kind = KUI_STACK, .depth = 1, .bind = B(KUI_PR_BACKGROUND),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW), SETTERS(menu_keys) },
    MENU_PILL(menu_pill) /* depth 1 again: a second pill over the first */,
    MENU_ROW(9), MENU_CHECK, MENU_LABEL,
    { .kind = KUI_TEXT, .depth = 3, .source = KUI_SRC_DETAIL,
      .props = PROPS(.pad = { .left = 24 }), SETTERS(quiet_label) },
};
static const struct kui_part submenu_item_parts[] = {
    MENU_ROOT(KUI_SIZED(KUI_S_MENU_ROW), 5),
    { .kind = KUI_STACK, .depth = 1, .bind = B(KUI_PR_BACKGROUND),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW), SETTERS(menu_keys) },
    MENU_PILL(menu_pill),
    MENU_ROW(9), MENU_CHECK, MENU_LABEL,
    { .kind = KUI_MARK, .depth = 3,
      .props = PROPS(.width = KUI_FIXED(10), .height = KUI_FIXED(10),
                     .mark = KUI_MARK_CHEVRON_RIGHT),
      SETTERS(icon_ink) },
};
static const struct kui_setter choice_pill[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 4),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_MENU_HOVER),
    KUI_SET(KUI_ST_FOCUSED, KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_MENU_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_setter choice_bar[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 1),
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_part choice_item_parts[] = {
    MENU_ROOT(KUI_FIXED(32), 4),
    MENU_PILL(choice_pill),
    { .kind = KUI_ROW, .depth = 2,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER,
                     .gap = 9, .pad = { .left = 4, .right = 8 }) },
    { .kind = KUI_BOX, .depth = 3,
      .props = PROPS(.width = KUI_FIXED(3), .height = KUI_FIXED(14),
                     .background = KUI_TOKEN(KUI_C_ACCENT)),
      SETTERS(choice_bar) },
    MENU_LABEL,
};

/* ----------------------------------------------------- menu title, bars -- */

static const struct kui_setter title_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 6),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_part menu_title_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.height = KUI_GROW, .pad = { .left = 10, .right = 10 }),
      SETTERS(title_face) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER) },
};

static const struct kui_setter dropdown_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET_TOKEN(0, KUI_PR_BORDER, KUI_C_SEPARATOR),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_BUTTON_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_BUTTON_PRESSED),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_BUTTON_PRESSED),
};
static const struct kui_part dropdown_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_BORDER) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_GROW, .height = KUI_SIZED(KUI_S_BUTTON_HEIGHT),
                     .min_width = 120, .pad = { .left = 12, .right = 10 },
                     .background = KUI_TOKEN(KUI_C_BUTTON)),
      SETTERS(dropdown_face) },
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_CENTER, .gap = 8) },
    { .kind = KUI_TEXT, .depth = 2, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT), .props = PROPS(.width = KUI_GROW) },
    { .kind = KUI_MARK, .depth = 2,
      .props = PROPS(.width = KUI_FIXED(10), .height = KUI_FIXED(10),
                     .mark = KUI_MARK_CHEVRON_DOWN),
      SETTERS(icon_ink) },
};

/* ----------------------------------------------------------- tabs, nav -- */

static const struct kui_setter tab_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_TAB_CHOSEN),
};
static const struct kui_setter page_tab_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 6),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_BOX),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_CARD),
};
static const struct kui_setter tab_plain_label[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_2),
    KUI_SET_TOKEN(KUI_ST_DISABLED, KUI_PR_COLOR, KUI_C_DISABLED),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter tab_bold_label[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter tab_bar[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 1),
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter tab_foot[] = {          /* squares the bottom corners */
    KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_CARD),
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
#define TAB_LABELS                                                                   \
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,                         \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER), \
      SETTERS(tab_plain_label) },                                                    \
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,                         \
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER, \
                     .font = KUI_FONT(KUI_F_STRONG)),                                \
      SETTERS(tab_bold_label) }
static const struct kui_part tab_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.height = KUI_SIZED(KUI_S_TAB_HEIGHT), .pad = { .left = 14, .right = 14 }),
      SETTERS(tab_face) },
    TAB_LABELS,
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_x = KUI_CENTER,
                     .align_y = KUI_END) },
    { .kind = KUI_BOX, .depth = 2,
      .props = PROPS(.width = KUI_FIXED(24), .height = KUI_FIXED(3),
                     .background = KUI_TOKEN(KUI_C_ACCENT)),
      SETTERS(tab_bar) },
};
static const struct kui_part page_tab_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.height = KUI_SIZED(KUI_S_TAB_HEIGHT), .pad = { .left = 14, .right = 14 }),
      SETTERS(page_tab_face) },
    /* the lower corners square, so it opens into the page */
    { .kind = KUI_ROW, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_y = KUI_END,
                     .pad = { .left = 0, .right = 0 }) },
    { .kind = KUI_BOX, .depth = 2,
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(6)), SETTERS(tab_foot) },
    TAB_LABELS,
};

static const struct kui_setter nav_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ACCENT),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_ACCENT_PRESSED),
};
static const struct kui_setter nav_label[] = {
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_COLOR, KUI_C_ON_ACCENT),
};
static const struct kui_part nav_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_GROW, .height = KUI_SIZED(KUI_S_NAV_ITEM_HEIGHT),
                     .pad = { .left = 12, .right = 12 }),
      SETTERS(nav_face) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW), SETTERS(nav_label) },
};

/* ------------------------------------------------------------- splitter -- */

static const struct kui_setter split_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 4),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
/* the grip shows only under the pointer or while dragged */
static const struct kui_setter split_grip[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_2),
    KUI_SET(0, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
    KUI_SET(KUI_ST_HOT, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 1),
    KUI_SET(KUI_ST_PRESSED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 1),
};
static const struct kui_part splitter_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .props = PROPS(.width = KUI_FIXED(8), .height = KUI_GROW, .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER) },
    { .kind = KUI_BOX, .depth = 1,
      .props = PROPS(.width = KUI_FIXED(1), .height = KUI_GROW,
                     .background = KUI_TOKEN(KUI_C_SEPARATOR)) },
    { .kind = KUI_STACK, .depth = 1, .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_FIXED(8), .height = KUI_FIXED(28), .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER),
      SETTERS(split_face) },
    { .kind = KUI_MARK, .depth = 2,
      .props = PROPS(.width = KUI_FIXED(4), .height = KUI_FIXED(16), .mark = KUI_MARK_GRIP),
      SETTERS(split_grip) },
};
static const struct kui_part splitter_rows_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(8), .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER) },
    { .kind = KUI_BOX, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(1),
                     .background = KUI_TOKEN(KUI_C_SEPARATOR)) },
    { .kind = KUI_STACK, .depth = 1, .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_FIXED(28), .height = KUI_FIXED(8), .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER),
      SETTERS(split_face) },
    { .kind = KUI_MARK, .depth = 2,
      .props = PROPS(.width = KUI_FIXED(16), .height = KUI_FIXED(4), .mark = KUI_MARK_GRIP),
      SETTERS(split_grip) },
};

/* ---------------------------------------------------------------- crumb -- */

static const struct kui_setter crumb_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 4),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_setter crumb_plain[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT_2),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter crumb_last[] = {
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_part crumb_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.height = KUI_FIXED(28), .pad = { .left = 8, .right = 8 }),
      SETTERS(crumb_face) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER),
      SETTERS(crumb_plain) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER,
                     .font = KUI_FONT(KUI_F_STRONG)),
      SETTERS(crumb_last) },
};
static const struct kui_part crumb_edit_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(28)) },
};

/* ------------------------------------------------------------- expander -- */

static const struct kui_setter expander_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 6),
    KUI_SET_TOKEN(KUI_ST_HOT, KUI_PR_BACKGROUND, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_PRESSED, KUI_PR_BACKGROUND, KUI_C_PRESSED),
};
static const struct kui_part expander_parts[] = {
    { .kind = KUI_ROW, .depth = 0, .flags = KUI_PART_RING,
      .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_GROW, .height = KUI_FIXED(30), .gap = 6,
                     .pad = { .left = 6, .right = 8 }, .align_y = KUI_CENTER),
      SETTERS(expander_face) },
    { .kind = KUI_STACK, .depth = 1,
      .props = PROPS(.width = KUI_FIXED(12), .height = KUI_FIXED(12)) },
    { .kind = KUI_MARK, .depth = 2,
      .props = PROPS(.width = KUI_FIXED(12), .height = KUI_FIXED(12),
                     .mark = KUI_MARK_CHEVRON_RIGHT),
      SETTERS(fold_closed) },
    { .kind = KUI_MARK, .depth = 2,
      .props = PROPS(.width = KUI_FIXED(12), .height = KUI_FIXED(12),
                     .mark = KUI_MARK_CHEVRON_DOWN),
      SETTERS(fold_open) },
    { .kind = KUI_TEXT, .depth = 1, .source = KUI_SRC_LABEL,
      .bind = B(KUI_PR_COLOR) | B(KUI_PR_FONT),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .font = KUI_FONT(KUI_F_STRONG)) },
};

/* ------------------------------------------------------------------ day -- */

static const struct kui_setter day_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 14),
    KUI_SET(KUI_ST_HOT, 0, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA, KUI_C_TEXT | 0x18u << 16),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_BACKGROUND, KUI_V_TOKEN_ALPHA, KUI_C_TEXT | 0x30u << 16),
    KUI_SET_TOKEN(KUI_ST_TODAY, KUI_PR_BACKGROUND, KUI_C_ACCENT),
};
static const struct kui_setter day_number[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET_TOKEN(KUI_ST_WEEKEND, KUI_PR_COLOR, KUI_C_TEXT_2),
    KUI_SET_TOKEN(KUI_ST_OUTSIDE, KUI_PR_COLOR, KUI_C_TEXT_3),
    KUI_SET(KUI_ST_TODAY, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter day_today[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ON_ACCENT),
    KUI_SET(0, KUI_ST_TODAY, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter day_ring[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ACCENT),
    KUI_SET_TOKEN(KUI_ST_TODAY, KUI_PR_COLOR, KUI_C_ON_ACCENT),
    KUI_SET(0, KUI_ST_FOCUSED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter day_dot[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_ACCENT),
    KUI_SET_TOKEN(KUI_ST_TODAY, KUI_PR_COLOR, KUI_C_ON_ACCENT),
    KUI_SET(0, KUI_ST_MARKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_part day_parts[] = {
    { .kind = KUI_STACK, .depth = 0,
      .props = PROPS(.width = KUI_FIXED(38), .height = KUI_FIXED(30), .align_x = KUI_CENTER,
                     .pad = { .top = 1 }) },
    { .kind = KUI_STACK, .depth = 1, .bind = B(KUI_PR_BACKGROUND) | B(KUI_PR_RADIUS),
      .props = PROPS(.width = KUI_FIXED(28), .height = KUI_FIXED(28)), SETTERS(day_face) },
    { .kind = KUI_TEXT, .depth = 2, .source = KUI_SRC_LABEL, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER),
      SETTERS(day_number) },
    { .kind = KUI_TEXT, .depth = 2, .source = KUI_SRC_LABEL, .bind = B(KUI_PR_COLOR),
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .text_align = KUI_CENTER,
                     .font = KUI_FONT(KUI_F_STRONG)),
      SETTERS(day_today) },
    { .kind = KUI_MARK, .depth = 2,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .mark = KUI_MARK_HALO),
      SETTERS(day_ring) },
    { .kind = KUI_COLUMN, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .align_x = KUI_CENTER,
                     .align_y = KUI_END, .pad = { .bottom = 3 }) },
    { .kind = KUI_MARK, .depth = 2,
      .props = PROPS(.width = KUI_FIXED(4), .height = KUI_FIXED(4), .mark = KUI_MARK_DOT),
      SETTERS(day_dot) },
};

/* --------------------------------------------------------------- swatch -- */

static const struct kui_setter swatch_chosen[] = {
    KUI_SET_TOKEN(0, KUI_PR_COLOR, KUI_C_TEXT),
    KUI_SET(0, KUI_ST_CHECKED, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter swatch_hover[] = {
    KUI_SET(0, 0, KUI_PR_COLOR, KUI_V_TOKEN_ALPHA, KUI_C_TEXT | 0x40u << 16),
    KUI_SET(0, KUI_ST_HOT, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
    KUI_SET(KUI_ST_CHECKED, 0, KUI_PR_VISIBLE, KUI_V_BOOL, 0),
};
static const struct kui_setter swatch_face[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 10),
    KUI_SET(0, 0, KUI_PR_BORDER, KUI_V_TOKEN_ALPHA, KUI_C_TEXT | 0x30u << 16),
};
static const struct kui_part swatch_parts[] = {
    { .kind = KUI_STACK, .depth = 0, .flags = KUI_PART_RING,
      .props = PROPS(.width = KUI_FIXED(28), .height = KUI_FIXED(28), .align_x = KUI_CENTER,
                     .align_y = KUI_CENTER) },
    { .kind = KUI_MARK, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .mark = KUI_MARK_HALO),
      SETTERS(swatch_chosen) },
    { .kind = KUI_MARK, .depth = 1,
      .props = PROPS(.width = KUI_GROW, .height = KUI_GROW, .mark = KUI_MARK_HALO),
      SETTERS(swatch_hover) },
    { .kind = KUI_BOX, .depth = 1, .bind = B(KUI_PR_BACKGROUND),
      .props = PROPS(.width = KUI_FIXED(20), .height = KUI_FIXED(20)), SETTERS(swatch_face) },
};

/* ------------------------------------------------------------- the list -- */

#define TEMPLATE(n, list) { .size = sizeof(struct kui_template), .name = (n), .parts = (list), \
                            .part_count = sizeof(list) / sizeof((list)[0]) }

static const struct kui_template builtin[] = {
    TEMPLATE("button", button_normal_parts),
    TEMPLATE("button-primary", button_primary_parts),
    TEMPLATE("button-danger", button_danger_parts),
    TEMPLATE("button-flat", button_flat_parts),
    TEMPLATE("checkbox", checkbox_parts),
    TEMPLATE("switch", switch_parts),
    TEMPLATE("radio", radio_parts),
    TEMPLATE("button-icon", button_icon_parts),        /* 7 */
    TEMPLATE("link", link_parts),
    TEMPLATE("badge", badge_count_parts),              /* 9 */
    TEMPLATE("badge-info", badge_info_parts),
    TEMPLATE("badge-warning", badge_warning_parts),
    TEMPLATE("badge-error", badge_error_parts),
    TEMPLATE("badge-question", badge_question_parts),
    TEMPLATE("progress", progress_parts),              /* 14 */
    TEMPLATE("slider", slider_parts),
    TEMPLATE("segment", segment_parts),
    TEMPLATE("spinner", spinner_parts),
    TEMPLATE("field", field_parts),                    /* 18 */
    TEMPLATE("field-search", search_parts),
    TEMPLATE("password", password_parts),
    TEMPLATE("textarea", textarea_parts),
    TEMPLATE("spinbox", spinbox_parts),
    TEMPLATE("header", header_up_parts),               /* 23 */
    TEMPLATE("header-down", header_down_parts),
    TEMPLATE("disclosure", disclosure_parts),
    TEMPLATE("menu-item", menu_item_parts),            /* 26 */
    TEMPLATE("menu-item-submenu", submenu_item_parts),
    TEMPLATE("menu-item-choice", choice_item_parts),
    TEMPLATE("menu-title", menu_title_parts),          /* 29 */
    TEMPLATE("dropdown", dropdown_parts),
    TEMPLATE("tab", tab_parts),                        /* 31 */
    TEMPLATE("tab-page", page_tab_parts),
    TEMPLATE("nav", nav_parts),                        /* 33 */
    TEMPLATE("splitter", splitter_parts),              /* 34 */
    TEMPLATE("splitter-rows", splitter_rows_parts),
    TEMPLATE("crumb", crumb_parts),                    /* 36 */
    TEMPLATE("crumb-edit", crumb_edit_parts),
    TEMPLATE("expander", expander_parts),              /* 38 */
    TEMPLATE("day", day_parts),                        /* 39 */
    TEMPLATE("swatch", swatch_parts),                  /* 40 */
    TEMPLATE("button-tool", button_tool_parts),        /* 41 */
    TEMPLATE("field-bare", field_bare_parts),          /* 42 (1.12) */
};

const struct kui_template *kui_template_builtin(enum kui_kind kind, uint8_t variant)
{
    switch (kind) {
    case KUI_BUTTON:
        return variant == KUI_BUTTON_ICON ? &builtin[7]
             : variant == KUI_BUTTON_TOOL ? &builtin[41]
                                          : &builtin[variant <= KUI_BUTTON_FLAT ? variant : 0];
    case KUI_LINK:
        return &builtin[8];
    case KUI_BADGE:
        return &builtin[9 + (variant <= KUI_BADGE_QUESTION ? variant : 0)];
    case KUI_PROGRESS:
        return &builtin[14];
    case KUI_SLIDER:
        return &builtin[15];
    case KUI_SEGMENT:
        return &builtin[16];
    case KUI_SPINNER:
        return &builtin[17];
    case KUI_FIELD:
        return &builtin[variant == KUI_FIELD_SEARCH ? 19 : variant == KUI_FIELD_BARE ? 42 : 18];
    case KUI_PASSWORD:
        return &builtin[20];
    case KUI_TEXTAREA:
        return &builtin[21];
    case KUI_SPINBOX:
        return &builtin[22];
    case KUI_HEADER:
        return &builtin[variant == 1 ? 24 : 23];
    case KUI_DISCLOSURE:
        return &builtin[variant == KUI_DISCLOSURE_HEADER ? 38 : 25];
    case KUI_SPLITTER:
        return &builtin[variant == KUI_SPLIT_ROWS ? 35 : 34];
    case KUI_CRUMB:
        return &builtin[variant == KUI_CRUMB_EDIT ? 37 : 36];
    case KUI_DAY:
        return &builtin[39];
    case KUI_SWATCH:
        return &builtin[40];
    case KUI_MENU_ITEM:
        return &builtin[26 + (variant <= KUI_MENU_ITEM_CHOICE ? variant : 0)];
    case KUI_MENU_TITLE:
        return &builtin[29];
    case KUI_DROPDOWN:
        return &builtin[30];
    case KUI_TAB:
        return &builtin[variant == KUI_TAB_PAGE ? 32 : 31];
    case KUI_NAV:
        return &builtin[33];
    case KUI_CHECKBOX:
        return &builtin[4];
    case KUI_SWITCH:
        return &builtin[5];
    case KUI_RADIO:
        return &builtin[6];
    default:
        return NULL;
    }
}
