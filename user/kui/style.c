/*
 * style.c - how a node looks in its state: setters, style classes and
 * templates (kui.h "styles and states", "templates"; TOOLKIT.md 6b).
 *
 * WHAT DECIDES A NODE'S LOOK, later steps winning:
 *   1  its properties as described (.background, .color, .radius ...),
 *      or a part's as its template describes them;
 *   2  for text and marks of a disabled element: the disabled colour;
 *   3  a template part: the part's setters, in its control's state;
 *   4  the style the program gave - the element's classes in order, then
 *      its own .setters. For a template part, the CONTROL's style, and
 *      only for the properties the part binds (part->bind): a program's
 *      .background on a button reaches the button's face, not its label.
 * A setter applies when the state has all its `when` bits and none of its
 * `unless` bits. Setters change how things look, never where they are, so
 * a state change redraws without a new layout - which is also why the
 * font is taken only from setters that hold in every state (when and
 * unless 0): text must measure the same in every state.
 *
 * Under a high-contrast theme, forced colours have the last word (below,
 * "forced colours").
 *
 * Everything a program gives - classes, templates, setters - is checked
 * when it is given (a setter out of range, a template whose depths don't
 * make a tree) and refused with -EINVAL, so drawing never meets a bad one.
 */
#include "kui/internal.h"

#define FRAME_SETTERS_MAX (64u * 1024u)
#define CLASSES_TEXT_MAX  256

int kui__fail(struct kui_ui *ui, int error)
{
    if (ui->error == 0)
        ui->error = error;
    return error;
}

/* What each control kind is: drawn by a template; takes the pointer and
 * keyboard; has an on/off state. */
#define CONTROL    1u
#define INPUT      2u
#define CHECKABLE  4u
static uint8_t kind_traits(uint8_t kind)
{
    switch (kind) {
    case KUI_BUTTON:
    case KUI_LINK:
    case KUI_SLIDER:
    case KUI_SPLITTER:
        return CONTROL | INPUT;
    case KUI_CHECKBOX:
    case KUI_SWITCH:
    case KUI_RADIO:
    case KUI_SEGMENT:
    case KUI_SWATCH:
        return CONTROL | INPUT | CHECKABLE;
    case KUI_DAY:                       /* chosen by its calendar's keys: no Tab stop */
        return CONTROL | INPUT | CHECKABLE;
    case KUI_FIELD:
    case KUI_PASSWORD:
    case KUI_TEXTAREA:
    case KUI_SPINBOX:
        return CONTROL | INPUT;
    case KUI_HEADER:
    case KUI_DISCLOSURE:
    case KUI_MENU_ITEM:
    case KUI_MENU_TITLE:
    case KUI_DROPDOWN:
    case KUI_TAB:
    case KUI_NAV:
    case KUI_CRUMB:
        return CONTROL | INPUT | CHECKABLE;
    case KUI_ITEM:
    case KUI_CELL:
    case KUI_SHARE:
        return INPUT | CHECKABLE;       /* a face of their own, no template */
    case KUI_BADGE:
    case KUI_PROGRESS:
    case KUI_SPINNER:
        return CONTROL;
    default:
        return 0;
    }
}

bool kui__is_control(uint8_t kind)
{
    return (kind_traits(kind) & CONTROL) != 0;
}

bool kui__takes_input(uint8_t kind)
{
    return (kind_traits(kind) & INPUT) != 0;
}

bool kui__checkable(uint8_t kind)
{
    return (kind_traits(kind) & CHECKABLE) != 0;
}

static bool checkable(uint8_t kind)
{
    return kui__checkable(kind);
}

uint32_t kui__state(const struct kui_ui *ui, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
    if (n->owner != KUI_NONE)
        n = &ui->nodes[n->owner];
    uint32_t state = 0;
    if (n->p.flags & KUI_DISABLED)
        state |= KUI_ST_DISABLED;
    if (n->id == ui->hot)
        state |= KUI_ST_HOT;
    if (n->id == ui->pressed && n->id == ui->hot)
        state |= KUI_ST_PRESSED;
    if (n->id == ui->focus)
        state |= KUI_ST_FOCUSED;
    if (checkable(n->kind) && n->p.checked)
        state |= KUI_ST_CHECKED;
    if (kui__is_text(n->kind)) {
        const struct kui_edit *e = ui->records.slots[n->record].edit;
        if (e == NULL ? n->text_len == 0 : e->len == 0)
            state |= KUI_ST_EMPTY;
    }
    if (!ui->window_active)
        state |= KUI_ST_AWAY;
    if (ui->over != 0 && ui->nodes[i].id == ui->over)
        state |= KUI_ST_OVER;           /* this very part */
    if (n->kind == KUI_DAY) {
        if (n->p.variant & KUI_DAY_TODAY)
            state |= KUI_ST_TODAY;
        if (n->p.variant & KUI_DAY_OUTSIDE)
            state |= KUI_ST_OUTSIDE;
        if (n->p.variant & KUI_DAY_MARKED)
            state |= KUI_ST_MARKED;
        if (n->p.variant & KUI_DAY_WEEKEND)
            state |= KUI_ST_WEEKEND;
        /* the keys are its calendar's: the chosen day shows where they are */
        if (n->p.checked && n->parent != KUI_NONE && ui->nodes[n->parent].id == ui->focus &&
            ui->focus_visible)
            state |= KUI_ST_FOCUSED;
    }
    if (n->kind == KUI_PROGRESS) {
        if (n->p.warn_at != 0 && n->p.value >= n->p.warn_at)
            state |= KUI_ST_WARNING;
        if (n->p.danger_at != 0 && n->p.value >= n->p.danger_at)
            state |= KUI_ST_DANGER;
    }
    return state;
}

/* ------------------------------------------------------------ setters -- */

#define STATE_BITS (KUI_ST_HOT | KUI_ST_PRESSED | KUI_ST_FOCUSED | KUI_ST_DISABLED | \
                    KUI_ST_CHECKED | KUI_ST_WARNING | KUI_ST_DANGER | KUI_ST_OVER | \
                    KUI_ST_EMPTY | KUI_ST_AWAY | KUI_ST_TODAY | KUI_ST_OUTSIDE | \
                    KUI_ST_MARKED | KUI_ST_WEEKEND)

static bool is_color(uint8_t prop)
{
    return prop == KUI_PR_BACKGROUND || prop == KUI_PR_BORDER || prop == KUI_PR_COLOR;
}

/* True if a setter can be used: every field in range, value of the
 * property's kind. */
bool kui__setter_valid(const struct kui_setter *s)
{
    if ((s->when & ~STATE_BITS) != 0 || (s->unless & ~STATE_BITS) != 0)
        return false;
    if (s->prop < 1 || s->prop >= KUI_PROP_COUNT)
        return false;
    switch (s->kind) {
    case KUI_V_TOKEN:
        return is_color(s->prop) && s->value < KUI_COLOR_COUNT;
    case KUI_V_TOKEN_ALPHA:
        return is_color(s->prop) && (s->value & 0xFFFFu) < KUI_COLOR_COUNT &&
               (s->value >> 24) == 0;
    case KUI_V_ARGB:
        return is_color(s->prop);
    case KUI_V_POINTS:
        return s->prop == KUI_PR_RADIUS && s->value <= KUI_THEME_SIZE_MAX;
    case KUI_V_SIZE:
        return s->prop == KUI_PR_RADIUS && s->value < KUI_SIZE_COUNT;
    case KUI_V_FONT:
        return s->prop == KUI_PR_FONT && s->value < KUI_FONT_COUNT;
    case KUI_V_BOOL:
        return s->prop == KUI_PR_VISIBLE && s->value <= 1;
    case KUI_V_MIX:
        return is_color(s->prop) && (s->value & 0xFF) < KUI_COLOR_COUNT &&
               ((s->value >> 8) & 0xFF) < KUI_COLOR_COUNT && (s->value >> 24) == 0;
    default:
        return false;
    }
}

static bool applies(const struct kui_setter *s, uint32_t state)
{
    return (state & s->when) == s->when && (state & s->unless) == 0;
}

/* ------------------------------------------- forced colours (1.5, TK9) --
 *
 * Under a high-contrast theme (KUI_THEME_HIGH_CONTRAST: the person turned
 * on Settings > Accessibility > High contrast) the person's need wins over
 * the app's look (TOOLKIT.md 6b, "Limits that protect the user"):
 *   - a colour given by token is the high-contrast theme's already;
 *   - a colour a program gives as 0xAARRGGBB (.background, .border,
 *     .color, a KUI_V_ARGB setter in a class, a template or its own
 *     setters) gives way to the theme's colour for its role: text the text
 *     colour, an edge the edge colour, a face the window's (the accent when
 *     checked); a clear one stays clear. A face that gave way on a control
 *     gets an edge, so the button is still seen;
 *   - text and marks always contrast with what they sit on: below 7:1
 *     (text) or 3:1 (marks, tinted shapes) the ink becomes the theme's
 *     text or on-accent colour, whichever contrasts more - black on the
 *     cyan selection, white on black;
 *   - a disabled control is drawn as disabled: no face, the disabled
 *     colour for its edge and its ink (green on black, never a dim fill);
 *   - KUI_CONTENT_COLORS, swatches and shares keep their colours (they
 *     are the content, like a picture; pictures are never recoloured): a
 *     share's colour is its legend (Disks' partition map), so every
 *     app's share bar keeps telling its parts apart.
 * Only under such a theme: the dark and light looks are untouched.
 */

bool kui__forced(const struct kui_ui *ui)
{
    return (ui->theme.flags & KUI_THEME_HIGH_CONTRAST) != 0;
}

/* Is node n's colour its content (kept under forced colours)? */
static bool content_colors(const struct kui_node *n)
{
    return (n->p.flags & KUI_CONTENT_COLORS) != 0 || n->kind == KUI_SWATCH ||
           n->kind == KUI_SHARE;
}

/* A program's literal colour for property `prop` under forced colours. */
static uint32_t forced_literal(const struct kui_ui *ui, uint32_t value, uint8_t prop,
                               uint32_t state, struct kui_visual *v)
{
    if ((value >> 24) == 0)
        return value;                   /* clear stays clear */
    if (prop == KUI_PR_COLOR)
        return ui->theme.color[KUI_C_TEXT];
    if (prop == KUI_PR_BORDER)
        return ui->theme.color[KUI_C_CARD_BORDER];
    v->forced_face = true;
    return ui->theme.color[(state & KUI_ST_CHECKED) ? KUI_C_ROW_SELECTED : KUI_C_WINDOW];
}

/* sRGB to linear light, times 65535 (WCAG 2's relative luminance; a
 * table, because kui has no pow on Kovalen). */
static const uint16_t linear[256] = {
    0, 20, 40, 60, 80, 99, 119, 139, 159, 179, 199, 219,
    241, 264, 288, 313, 340, 367, 396, 427, 458, 491, 526, 562,
    599, 637, 677, 718, 761, 805, 851, 898, 947, 997, 1048, 1101,
    1156, 1212, 1270, 1330, 1391, 1453, 1517, 1583, 1651, 1720, 1790, 1863,
    1937, 2013, 2090, 2170, 2250, 2333, 2418, 2504, 2592, 2681, 2773, 2866,
    2961, 3058, 3157, 3258, 3360, 3464, 3570, 3678, 3788, 3900, 4014, 4129,
    4247, 4366, 4488, 4611, 4736, 4864, 4993, 5124, 5257, 5392, 5530, 5669,
    5810, 5953, 6099, 6246, 6395, 6547, 6700, 6856, 7014, 7174, 7335, 7500,
    7666, 7834, 8004, 8177, 8352, 8528, 8708, 8889, 9072, 9258, 9445, 9635,
    9828, 10022, 10219, 10417, 10619, 10822, 11028, 11235, 11446, 11658, 11873, 12090,
    12309, 12530, 12754, 12980, 13209, 13440, 13673, 13909, 14146, 14387, 14629, 14874,
    15122, 15371, 15623, 15878, 16135, 16394, 16656, 16920, 17187, 17456, 17727, 18001,
    18277, 18556, 18837, 19121, 19407, 19696, 19987, 20281, 20577, 20876, 21177, 21481,
    21787, 22096, 22407, 22721, 23038, 23357, 23678, 24002, 24329, 24658, 24990, 25325,
    25662, 26001, 26344, 26688, 27036, 27386, 27739, 28094, 28452, 28813, 29176, 29542,
    29911, 30282, 30656, 31033, 31412, 31794, 32179, 32567, 32957, 33350, 33745, 34143,
    34544, 34948, 35355, 35764, 36176, 36591, 37008, 37429, 37852, 38278, 38706, 39138,
    39572, 40009, 40449, 40891, 41337, 41785, 42236, 42690, 43147, 43606, 44069, 44534,
    45002, 45473, 45947, 46423, 46903, 47385, 47871, 48359, 48850, 49344, 49841, 50341,
    50844, 51349, 51858, 52369, 52884, 53401, 53921, 54445, 54971, 55500, 56032, 56567,
    57105, 57646, 58190, 58737, 59287, 59840, 60396, 60955, 61517, 62082, 62650, 63221,
    63795, 64372, 64952, 65535,
};

/* Relative luminance times 65535 * 10000. */
static uint64_t luminance(uint32_t c)
{
    return 2126u * (uint64_t)linear[(c >> 16) & 0xFF] + 7152u * (uint64_t)linear[(c >> 8) & 0xFF] +
           722u * (uint64_t)linear[c & 0xFF];
}

/* True if a and b (opaque) contrast at least tenths / 10 : 1. */
static bool contrasts(uint32_t a, uint32_t b, uint32_t tenths)
{
    uint64_t la = luminance(a), lb = luminance(b);
    uint64_t hi = la > lb ? la : lb, lo = la > lb ? lb : la;
    uint64_t off = 65535u * 10000u / 20u;   /* WCAG's 0.05 */
    return (hi + off) * 10u >= (lo + off) * tenths;
}

/* `c` over the opaque `under`. */
static uint32_t over(uint32_t under, uint32_t c)
{
    uint32_t a = c >> 24;
    return a == 0xFF ? c : gfx_mix(under, c | 0xFF000000u, a) | 0xFF000000u;
}

uint32_t kui__ink_on(const struct kui_ui *ui, uint32_t ink, uint32_t ground, uint32_t tenths)
{
    ground |= 0xFF000000u;
    if ((ink >> 24) == 0 || contrasts(over(ground, ink), ground, tenths))
        return ink;
    uint32_t text = ui->theme.color[KUI_C_TEXT] | 0xFF000000u;
    uint32_t dark = ui->theme.color[KUI_C_ON_ACCENT] | 0xFF000000u;
    /* the one with the higher contrast ratio: (hi + 0.05) / (lo + 0.05)
     * each, compared cross-multiplied (below 2^60: no overflow) */
    uint64_t off = 65535u * 10000u / 20u;
    uint64_t lg = luminance(ground) + off, lt = luminance(text) + off, ld = luminance(dark) + off;
    uint64_t tn = lt > lg ? lt : lg, td = lt > lg ? lg : lt;
    uint64_t dn = ld > lg ? ld : lg, dd = ld > lg ? lg : ld;
    return tn * dd >= dn * td ? text : dark;
}

void kui__ground_pass(struct kui_ui *ui)
{
    if (++ui->ground_next == 0) {       /* wrapped: no old stamp may match */
        for (uint32_t i = 0; i < ui->node_count; i++)
            ui->nodes[i].ground_stamp = 0;
        ui->ground_next = 1;
    }
    ui->ground_stamp = ui->ground_next;
}

void kui__ground_pass_end(struct kui_ui *ui)
{
    ui->ground_stamp = 0;
}

/* What node j's children are drawn on: its own face over its ancestors',
 * as paint_node lays them; a control's parts draw its face, so a control
 * adds none. Kept on the node during a pass (kui__ground_pass), so a
 * frame costs one look per container, not one per text times its depth
 * (review of TK9). `depth` bounds the walk. */
static uint32_t ground_inside(const struct kui_ui *ui, int32_t j, int depth)
{
    uint32_t base = ui->theme.color[KUI_C_WINDOW] | 0xFF000000u;
    if (j == KUI_NONE || j == 0 || depth > KUI_MAX_DEPTH + 1)
        return base;                    /* the window */
    struct kui_node *a = &ui->nodes[j];  /* (the nodes are not the ui's own
                                           bytes: the cache is writable) */
    if (ui->ground_stamp != 0 && a->ground_stamp == ui->ground_stamp)
        return a->ground_in;
    uint32_t face = 0;
    if (a->kind == KUI_LAYER) {
        face = ui->theme.color[a->p.variant == KUI_LAYER_DIALOG ? KUI_C_DIALOG : KUI_C_FLYOUT];
    } else if (!kui__is_control(a->kind)) {
        struct kui_visual av;
        kui__visual(ui, j, &av);        /* forced too: a disabled face is gone */
        face = av.visible ? av.background : 0;
    }
    uint32_t g = (face >> 24) == 0xFF ? face
               : (face >> 24) == 0    ? ground_inside(ui, a->parent, depth + 1)
                                      : over(ground_inside(ui, a->parent, depth + 1), face);
    if (ui->ground_stamp != 0) {
        a->ground_in = g;
        a->ground_stamp = ui->ground_stamp;
    }
    return g;
}

/* What node i is drawn on: its ancestors' faces, from the nearest opaque
 * one (or the window) in (not i's own face). */
uint32_t kui__ground(const struct kui_ui *ui, int32_t i)
{
    return ground_inside(ui, ui->nodes[i].parent, 0);
}

/* The forced colours' last word on node i's look (see above). */
static void force_look(const struct kui_ui *ui, int32_t i, struct kui_visual *v,
                       uint32_t state, bool inked)
{
    const struct kui_node *n = &ui->nodes[i];
    const struct kui_node *c = n->owner != KUI_NONE ? &ui->nodes[n->owner] : n;
    if (content_colors(c))
        return;
    bool shape = n->kind == KUI_IMAGE && v->color != 0;
    if (state & KUI_ST_DISABLED) {
        if ((v->background >> 24) != 0 || (v->border >> 24) != 0)
            v->border = ui->theme.color[KUI_C_DISABLED];
        v->background = 0;
        if (v->color != 0)
            v->color = ui->theme.color[KUI_C_DISABLED];
    } else if (v->forced_face && (v->border >> 24) == 0 && kui__takes_input(c->kind)) {
        v->border = ui->theme.color[KUI_C_CARD_BORDER];
    }
    if ((inked || shape) && v->color != 0)
        v->color = kui__ink_on(ui, v->color, over(kui__ground(ui, i), v->background),
                               n->kind == KUI_TEXT || n->kind == KUI_EDITOR ? 70 : 30);
}

/* Set one property from a (valid) setter. `literal_ok`: a 0xAARRGGBB
 * colour stands (not forced, or content colours). */
static void apply(const struct kui_ui *ui, struct kui_visual *v, const struct kui_setter *s,
                  uint32_t state, bool literal_ok)
{
    uint32_t color = 0;
    switch (s->kind) {
    case KUI_V_TOKEN:
        color = ui->theme.color[s->value];
        break;
    case KUI_V_TOKEN_ALPHA:
        color = gfx_with_alpha(ui->theme.color[s->value & 0xFFFFu], (s->value >> 16) & 0xFF);
        break;
    case KUI_V_ARGB:
        color = literal_ok ? s->value : forced_literal(ui, s->value, s->prop, state, v);
        break;
    case KUI_V_POINTS:
        v->radius = kui__px(ui, (int32_t)s->value);
        return;
    case KUI_V_SIZE:
        v->radius = kui__px(ui, ui->theme.size[s->value]);
        return;
    case KUI_V_FONT:
        v->font = (uint8_t)(s->value + 1);
        return;
    case KUI_V_BOOL:
        v->visible = s->value != 0;
        return;
    case KUI_V_MIX:
        color = gfx_mix(ui->theme.color[s->value & 0xFF], ui->theme.color[(s->value >> 8) & 0xFF],
                        (s->value >> 16) & 0xFF);
        break;
    default:
        return;
    }
    if (s->prop == KUI_PR_BACKGROUND)
        v->background = color;
    else if (s->prop == KUI_PR_BORDER)
        v->border = color;
    else
        v->color = color;
}

/* Apply a list of setters in `state`, only to the properties in `mask`. */
static void apply_all(const struct kui_ui *ui, struct kui_visual *v,
                      const struct kui_setter *list, uint32_t count, uint32_t state,
                      uint32_t mask, bool literal_ok)
{
    for (uint32_t k = 0; k < count; k++) {
        const struct kui_setter *s = &list[k];
        if (!(mask & KUI_PROP_BIT(s->prop)))
            continue;
        if (s->prop == KUI_PR_FONT) {
            if (s->when != 0 || s->unless != 0)
                continue;           /* the font holds in every state (above) */
        } else if (!applies(s, state)) {
            continue;
        }
        apply(ui, v, s, state, literal_ok);
    }
}

/* A property's colour as given: a token's, or the literal (forced). */
static uint32_t prop_color(const struct kui_ui *ui, struct kui_color c, uint32_t fallback,
                           uint8_t prop, uint32_t state, bool literal_ok, struct kui_visual *v)
{
    if (c.kind == 2 && !literal_ok)
        return forced_literal(ui, c.value, prop, state, v);
    return kui__color(ui, c, fallback);
}

/* The program's style of node n (props, classes, setters) onto v. */
static void program_style(const struct kui_ui *ui, const struct kui_node *n,
                          struct kui_visual *v, uint32_t state, uint32_t mask)
{
    bool ok = !kui__forced(ui) || content_colors(n);
    if ((mask & KUI_PROP_BIT(KUI_PR_BACKGROUND)) && n->p.background.kind != 0)
        v->background = prop_color(ui, n->p.background, 0, KUI_PR_BACKGROUND, state, ok, v);
    if ((mask & KUI_PROP_BIT(KUI_PR_BORDER)) && n->p.border.kind != 0)
        v->border = prop_color(ui, n->p.border, 0, KUI_PR_BORDER, state, ok, v);
    if ((mask & KUI_PROP_BIT(KUI_PR_COLOR)) && n->p.color.kind != 0)
        v->color = prop_color(ui, n->p.color, v->color, KUI_PR_COLOR, state, ok, v);
    if ((mask & KUI_PROP_BIT(KUI_PR_RADIUS)) && n->p.radius != 0)
        v->radius = kui__px(ui, n->p.radius);
    if ((mask & KUI_PROP_BIT(KUI_PR_FONT)) && n->p.font != 0)
        v->font = n->p.font;
    if ((mask & KUI_PROP_BIT(KUI_PR_FONT)) && n->p.font_size != 0)
        v->font_size = n->p.font_size;
    for (uint32_t c = 0; c < n->class_count; c++) {
        const struct kui_class *k = &ui->classes[n->classes[c]];
        apply_all(ui, v, k->setters, k->count, state, mask, ok);
    }
    apply_all(ui, v, ui->setters + n->setters, n->setter_count, state, mask, ok);
}

/* The decided looks of list items (kui__visual), as setters. */
static const struct kui_setter row_look[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_SIZE, KUI_S_RADIUS_ROW),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ROW_SELECTED),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_AWAY, KUI_PR_BACKGROUND, KUI_C_ROW_SELECTED_AWAY),
};
static const struct kui_setter grid_row_look[] = {
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_ROW_CHOSEN),
};
static const struct kui_setter tile_look[] = {
    KUI_SET(0, 0, KUI_PR_RADIUS, KUI_V_POINTS, 8),
    KUI_SET(KUI_ST_HOT, KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_V_TOKEN, KUI_C_HOVER),
    KUI_SET_TOKEN(KUI_ST_CHECKED, KUI_PR_BACKGROUND, KUI_C_TILE_SELECTED),
    KUI_SET_TOKEN(KUI_ST_CHECKED | KUI_ST_AWAY, KUI_PR_BACKGROUND, KUI_C_ROW_SELECTED_AWAY),
};
#define ROW_LOOK      (sizeof row_look / sizeof row_look[0])
#define GRID_ROW_LOOK (sizeof grid_row_look / sizeof grid_row_look[0])
#define TILE_LOOK     (sizeof tile_look / sizeof tile_look[0])

/* A status badge's sign grows with the badge (owner, 23 December 2026;
 * K577): half the badge's height in points, never smaller than the font
 * the template gives it (the subtitle's 16 at the default 20 points, so
 * a small badge looks as before; look_badge drew 20 at 40). A size the
 * program set itself is kept. Before layout the rectangle is empty and
 * the template's font stands; the size never changes the layout (the
 * sign fills a fixed badge), so no second pass is needed. */
static void badge_sign(const struct kui_ui *ui, const struct kui_node *n, struct kui_visual *v)
{
    const struct kui_node *owner = &ui->nodes[n->owner];
    if (n->kind != KUI_TEXT || owner->kind != KUI_BADGE || owner->p.variant == KUI_BADGE_COUNT ||
        v->font_size != 0 || n->r.h <= 0 || ui->scale == 0)
        return;
    enum kui_font_token t = v->font != 0 && v->font <= KUI_FONT_COUNT
                          ? (enum kui_font_token)(v->font - 1) : KUI_F_BODY;
    uint32_t given = ui->theme.font[t].size;
    uint32_t half = (uint32_t)(((uint64_t)n->r.h * 100 / ui->scale) / 2);
    if (half > given)
        v->font_size = (uint16_t)(half > 0xFFFF ? 0xFFFF : half);
}

/* Node i's look before the forced colours' last word (kui__visual). */
static void visual_face(const struct kui_ui *ui, int32_t i, struct kui_visual *v)
{
    const struct kui_node *n = &ui->nodes[i];
    uint32_t state = kui__state(ui, i);
    bool inked = n->kind == KUI_TEXT || n->kind == KUI_MARK || n->kind == KUI_EDITOR;
    bool forced = kui__forced(ui);
    v->visible = true;
    v->font = 0;
    v->font_size = n->p.font_size;
    v->forced_face = false;
    if (n->part != NULL) {
        /* the part's own description; the control's style only where bound */
        bool ok = !forced || content_colors(&ui->nodes[n->owner]);
        v->background = prop_color(ui, n->p.background, 0, KUI_PR_BACKGROUND, state, ok, v);
        v->border = prop_color(ui, n->p.border, 0, KUI_PR_BORDER, state, ok, v);
        v->color = prop_color(ui, n->p.color, inked ? ui->theme.color[KUI_C_TEXT] : 0,
                              KUI_PR_COLOR, state, ok, v);
        v->radius = kui__px(ui, n->p.radius);
        v->font = n->p.font;
        if (inked && (state & KUI_ST_DISABLED))
            v->color = ui->theme.color[KUI_C_DISABLED];
        apply_all(ui, v, n->part->setters, n->part->setter_count, state, ~0u, ok);
        if (ui->nodes[n->owner].kind != KUI_PASSWORD)   /* the system's: unstyled */
            program_style(ui, &ui->nodes[n->owner], v, state, n->part->bind);
        badge_sign(ui, n, v);
        /* a shape (a coloured image part: a tool button's icon) is dimmed
         * when disabled whatever colour the program gave it */
        if (n->kind == KUI_IMAGE && v->color != 0 && (state & KUI_ST_DISABLED))
            v->color = ui->theme.color[KUI_C_DISABLED];
        return;
    }
    v->background = 0;
    v->border = 0;
    v->color = inked ? ui->theme.color[KUI_C_TEXT] : 0;
    v->radius = 0;
    if (n->kind == KUI_ITEM) {
        /* the decided rows and tiles (DEFAULT_LOOK batches 2, 7), before the
         * program's own style, which may change them */
        uint8_t list = ui->nodes[n->parent].kind == KUI_LIST ? ui->nodes[n->parent].p.variant : 0;
        const struct kui_setter *look = list == KUI_LIST_TILES ? tile_look
                                      : list == KUI_LIST_GRID ? grid_row_look : row_look;
        uint32_t count = list == KUI_LIST_TILES ? TILE_LOOK : list == KUI_LIST_GRID
                       ? GRID_ROW_LOOK : ROW_LOOK;
        apply_all(ui, v, look, count, state, ~0u, true);
    }
    program_style(ui, n, v, state, ~0u);
    if (inked && (state & KUI_ST_DISABLED))
        v->color = ui->theme.color[KUI_C_DISABLED];
}

/* Only its font, size and radius are read (kui__font, in every layout):
 * the forced colours change colours only, so their ground walk is not
 * paid for there (review of TK9: a frame cost 40-57% more under high
 * contrast, kui_bench --contrast). */
void kui__visual_shape(const struct kui_ui *ui, int32_t i, struct kui_visual *v)
{
    visual_face(ui, i, v);
}

void kui__visual(const struct kui_ui *ui, int32_t i, struct kui_visual *v)
{
    visual_face(ui, i, v);
    if (kui__forced(ui)) {
        const struct kui_node *n = &ui->nodes[i];
        force_look(ui, i, v, kui__state(ui, i),
                   n->kind == KUI_TEXT || n->kind == KUI_MARK || n->kind == KUI_EDITOR);
    }
}

/* --------------------------------------------------- an element's style -- */

static int find_class(const struct kui_ui *ui, const char *name, size_t length)
{
    for (uint32_t c = 0; c < ui->class_count; c++)
        if (strlen(ui->classes[c].name) == length && memcmp(ui->classes[c].name, name, length) == 0)
            return (int)c;
    return -1;
}

void kui__take_style(struct kui_ui *ui, int32_t i, const struct kui_props *p)
{
    struct kui_node *n = &ui->nodes[i];
    n->setters = 0;
    n->setter_count = 0;
    n->class_count = 0;
    if (p == NULL || p->size < sizeof *p)
        return;
    if (p->classes != NULL) {
        const char *c = p->classes;
        size_t at = 0;
        while (at < CLASSES_TEXT_MAX && c[at] != '\0') {
            while (c[at] == ' ')
                at++;
            size_t start = at;
            while (at < CLASSES_TEXT_MAX && c[at] != '\0' && c[at] != ' ')
                at++;
            if (at == start)
                break;
            int found = find_class(ui, c + start, at - start);
            if (found < 0)
                kui__fail(ui, -ENOENT);
            else if (n->class_count == KUI_ELEMENT_CLASSES)
                kui__fail(ui, -E2BIG);
            else
                n->classes[n->class_count++] = (uint16_t)found;
        }
    }
    if (p->setters == NULL || p->setter_count == 0)
        return;
    if (p->setter_count > FRAME_SETTERS_MAX - ui->setter_used) {
        kui__fail(ui, -E2BIG);
        return;
    }
    if (ui->setter_used + p->setter_count > ui->setter_capacity) {
        uint32_t want = ui->setter_capacity ? ui->setter_capacity : 64;
        while (want < ui->setter_used + p->setter_count)
            want *= 2;
        if (want > FRAME_SETTERS_MAX)
            want = FRAME_SETTERS_MAX;
        struct kui_setter *grown = realloc(ui->setters, (size_t)want * sizeof *grown);
        if (grown == NULL) {
            kui__fail(ui, -ENOMEM);
            return;
        }
        ui->setters = grown;
        ui->setter_capacity = want;
    }
    n->setters = ui->setter_used;
    for (uint32_t k = 0; k < p->setter_count; k++) {
        if (!kui__setter_valid(&p->setters[k])) {
            kui__fail(ui, -EINVAL);     /* left out; the rest still apply */
            continue;
        }
        ui->setters[ui->setter_used++] = p->setters[k];
        n->setter_count++;
    }
}

/* ------------------------------------------------------------ classes -- */

static bool name_valid(const char *name)
{
    if (name == NULL || name[0] == '\0')
        return false;
    size_t n = 0;
    for (; name[n] != '\0'; n++) {
        char c = name[n];
        if (n + 1 >= KUI_CLASS_NAME)
            return false;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_'))
            return false;
    }
    return true;
}

int kui_class_add(kui_ui *ui, const char *name, const struct kui_setter *setters,
                  uint32_t count)
{
    if (!name_valid(name) || count > KUI_CLASS_SETTERS || (count > 0 && setters == NULL))
        return -EINVAL;
    for (uint32_t k = 0; k < count; k++)
        if (!kui__setter_valid(&setters[k]))
            return -EINVAL;
    if (find_class(ui, name, strlen(name)) >= 0)
        return -EEXIST;
    if (ui->class_count == KUI_MAX_CLASSES)
        return -E2BIG;
    struct kui_class *c = &ui->classes[ui->class_count];
    c->setters = NULL;
    if (count > 0) {
        c->setters = malloc((size_t)count * sizeof *c->setters);
        if (c->setters == NULL)
            return -ENOMEM;
        memcpy(c->setters, setters, (size_t)count * sizeof *c->setters);
    }
    memcpy(c->name, name, strlen(name) + 1);
    c->count = count;
    ui->class_count++;
    return 0;
}

/* ---------------------------------------------------------- templates -- */

#define TEMPLATE_DEPTH 8

static bool part_kind(uint8_t kind)
{
    return kind == KUI_ROW || kind == KUI_COLUMN || kind == KUI_STACK || kind == KUI_GRID ||
           kind == KUI_TEXT || kind == KUI_BOX || kind == KUI_MARK || kind == KUI_IMAGE ||
           kind == KUI_EDITOR;
}

#define PART_TEXT_MAX 64                /* with the NUL                       */

static bool container(uint8_t kind)
{
    return kind == KUI_ROW || kind == KUI_COLUMN || kind == KUI_STACK || kind == KUI_GRID;
}

/* The first problem with a template, or NULL (checked before it is kept,
 * and in the tests for the built-in ones). */
static const char *template_problem(const struct kui_template *t)
{
    if (t == NULL || t->size < sizeof *t)
        return "not a template";
    if (t->parts == NULL || t->part_count == 0 || t->part_count > KUI_TEMPLATE_PARTS)
        return "it must have 1 to 64 parts";
    uint8_t kinds[TEMPLATE_DEPTH + 1];
    for (uint32_t i = 0; i < t->part_count; i++) {
        const struct kui_part *p = &t->parts[i];
        if (!part_kind(p->kind))
            return "a part of a kind templates can't use";
        if (i == 0 ? p->depth != 0 : (p->depth == 0 || p->depth > t->parts[i - 1].depth + 1))
            return "the depths don't make one tree";
        if (p->depth > TEMPLATE_DEPTH)
            return "deeper than 8";
        if (p->depth > 0 && !container(kinds[p->depth - 1]))
            return "a part inside a part that can't hold one";
        kinds[p->depth] = p->kind;
        if (p->props.size < sizeof p->props)
            return "a part's properties are too short";
        if (p->source > KUI_SRC_DETAIL || p->props.mark >= KUI_MARK_COUNT ||
            (p->flags & ~(KUI_PART_RING | KUI_PART_UP | KUI_PART_DOWN | KUI_PART_REVEAL |
                          KUI_PART_NO_RING)) != 0 || p->fill > KUI_FILL_POSITION ||
            (p->show & ~(KUI_SHOW_MARK | KUI_SHOW_IMAGE)) != 0)
            return "a part's source, mark, fill or flags are out of range";
        if (p->source == KUI_SRC_TEXT) {
            size_t length = 0;
            while (p->text != NULL && length < PART_TEXT_MAX && p->text[length] != '\0')
                length++;
            if (p->text == NULL || length == PART_TEXT_MAX)
                return "a part's text is missing or longer than 63 bytes";
        }
        if ((p->bind & ~(((1u << KUI_PROP_COUNT) - 1) & ~1u)) != 0)
            return "a part binds an unknown property";
        if (p->setter_count > KUI_TEMPLATE_SETTERS || (p->setter_count > 0 && p->setters == NULL))
            return "a part has too many setters";
        for (uint32_t k = 0; k < p->setter_count; k++)
            if (!kui__setter_valid(&p->setters[k]))
                return "a setter is out of range";
        if (p->props.width.mode > KUI_SIZE_TOKEN || p->props.height.mode > KUI_SIZE_TOKEN ||
            (p->props.width.mode == KUI_SIZE_TOKEN && p->props.width.value >= KUI_SIZE_COUNT) ||
            (p->props.height.mode == KUI_SIZE_TOKEN && p->props.height.value >= KUI_SIZE_COUNT))
            return "a part's size is out of range";
    }
    return NULL;
}

int kui_template_add(kui_ui *ui, const struct kui_template *t, uint32_t *id)
{
    if (id == NULL || template_problem(t) != NULL)
        return -EINVAL;
    if (ui->template_count == KUI_MAX_TEMPLATES)
        return -E2BIG;
    /* one block: the template, its parts, every part's setters, the name */
    size_t setters = 0;
    for (uint32_t i = 0; i < t->part_count; i++)
        setters += t->parts[i].setter_count;
    size_t bytes = sizeof(struct kui_template) + t->part_count * sizeof(struct kui_part) +
                   setters * sizeof(struct kui_setter) + KUI_CLASS_NAME +
                   t->part_count * PART_TEXT_MAX;
    uint8_t *block = malloc(bytes);
    if (block == NULL)
        return -ENOMEM;
    struct kui_template *copy = (struct kui_template *)block;
    struct kui_part *parts = (struct kui_part *)(copy + 1);
    struct kui_setter *next = (struct kui_setter *)(parts + t->part_count);
    char *name = (char *)(next + setters);
    char *texts = name + KUI_CLASS_NAME;    /* PART_TEXT_MAX per part */
    *copy = *t;
    copy->parts = parts;
    for (uint32_t i = 0; i < t->part_count; i++) {
        parts[i] = t->parts[i];
        parts[i].props.name = NULL;
        parts[i].props.painter = NULL;
        parts[i].props.setters = NULL;
        parts[i].props.setter_count = 0;
        parts[i].props.classes = NULL;
        parts[i].props.image = NULL;
        if (parts[i].source == KUI_SRC_TEXT) {
            char *copy_text = texts + (size_t)i * PART_TEXT_MAX;
            size_t length = strlen(t->parts[i].text);   /* checked: < 64 */
            memcpy(copy_text, t->parts[i].text, length + 1);
            parts[i].text = copy_text;
        } else {
            parts[i].text = NULL;
        }
        if (parts[i].setter_count > 0) {
            memcpy(next, t->parts[i].setters, parts[i].setter_count * sizeof *next);
            parts[i].setters = next;
            next += parts[i].setter_count;
        } else {
            parts[i].setters = NULL;
        }
    }
    size_t length = 0;
    while (t->name != NULL && length + 1 < KUI_CLASS_NAME && t->name[length] != '\0')
        length++;
    if (length > 0)
        memcpy(name, t->name, length);
    name[length] = '\0';
    copy->name = name;
    ui->templates[ui->template_count++] = copy;
    *id = ui->template_count;
    return 0;
}

const struct kui_template *kui__template_of(const struct kui_ui *ui, int32_t i)
{
    const struct kui_node *n = &ui->nodes[i];
    if (n->p.template_id != 0 && n->p.template_id <= ui->template_count)
        return ui->templates[n->p.template_id - 1];
    return kui_template_builtin((enum kui_kind)n->kind, n->p.variant);
}

void kui__style_free(struct kui_ui *ui)
{
    for (uint32_t c = 0; c < ui->class_count; c++)
        free(ui->classes[c].setters);
    for (uint32_t t = 0; t < ui->template_count; t++)
        free(ui->templates[t]);
    free(ui->setters);
}

/* Give up the classes and templates added after the first `classes` and
 * `templates` (K523: a layout file's install that failed half-way). Only
 * for additions nothing has used yet - no frame in between. */
void kui__style_truncate(struct kui_ui *ui, uint32_t classes, uint32_t templates)
{
    while (ui->class_count > classes) {
        ui->class_count--;
        free(ui->classes[ui->class_count].setters);
        ui->classes[ui->class_count].setters = NULL;
    }
    while (ui->template_count > templates) {
        ui->template_count--;
        free(ui->templates[ui->template_count]);
        ui->templates[ui->template_count] = NULL;
    }
}

/* The problem with a template, or NULL (internal.h: the tests and the
 * layout files' templates). */
const char *kui__template_check(const struct kui_template *t)
{
    return template_problem(t);
}
