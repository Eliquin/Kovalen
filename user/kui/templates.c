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
};

const struct kui_template *kui_template_builtin(enum kui_kind kind, uint8_t variant)
{
    switch (kind) {
    case KUI_BUTTON:
        return &builtin[variant <= KUI_BUTTON_FLAT ? variant : 0];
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
