/*
 * widgets.c - the Settings app's look: fonts, cards, controls, icons.
 *
 * Everything follows the desktop's Pantheon layout (desktop/panel.c,
 * launcher.c, ui.c's draw_flyout and draw_flat_hover): flat dark
 * surfaces, 1-pixel borders that are barely there, rounded corners, a
 * faint white "pill" under the pointer and one accent colour, the
 * Kovalen blue, for what is selected or switched on. No gradients, no
 * glass. All of it is drawn from shapes - no picture files - so nothing
 * can fail to load and everything is sharp at any size.
 *
 * The palette, cards, buttons, switches and sliders are drawn by the
 * shared library look/look.h, which the other apps (Notepad, Calculator,
 * Task Manager) use too: Settings was its model, so they all match.
 * What is only Settings' own - the control list, segmented controls,
 * text fields with secret dots, the icons - stays here.
 *
 * Each control function both DRAWS the control and ADDS it to the
 * control list (settingsapp.h explains why): drawing and hit-testing can
 * never disagree about where a control is. Headings and rows leave an
 * ANCHOR the same way, so the search can jump to them.
 *
 * Icon designs are given on a 20-unit grid and scaled to the size asked
 * for; x.5 coordinates are pixel centres, which keeps thin lines crisp.
 */
#include "settingsapp.h"

struct fonts fonts;
struct control_state controls = {
    .hover_id = -1, .press_id = -1, .focus_id = -1,
};
struct anchor_state anchors;

void fonts_init(void)
{
    fonts.small = gfx_font_get(GFX_FONT_SANS, 11);
    fonts.normal = gfx_font_get(GFX_FONT_SANS, 13);
    fonts.bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    fonts.medium = gfx_font_get(GFX_FONT_SANS_BOLD, 16);
    fonts.title = gfx_font_get(GFX_FONT_SANS_BOLD, 20);
    fonts.large = gfx_font_get(GFX_FONT_SANS_BOLD, 28);
    fonts.light = gfx_font_get(GFX_FONT_SANS, 28);
}

/* ------------------------------------------------------- the controls -- */

void control_add(struct gfx_rect r, int id, int value, enum control_kind kind, bool enabled)
{
    if (controls.count >= MAX_CONTROLS)
        return;
    struct gfx_rect visible = gfx_rect_intersect(r, controls.clip);
    if (gfx_rect_empty(visible))
        visible = gfx_rect_make(r.x, r.y, 0, 0);    /* listed for Tab, not clickable */
    struct control *c = &controls.list[controls.count++];
    c->rect = visible;
    c->full = r;
    c->id = id;
    c->value = value;
    c->kind = (uint8_t)kind;
    c->enabled = enabled;
    c->field = NULL;
}

void anchor_add(const char *name, struct gfx_rect r)
{
    if (anchors.count >= MAX_ANCHORS || name == NULL || name[0] == '\0')
        return;
    strlcpy(anchors.list[anchors.count].name, name, sizeof anchors.list[0].name);
    anchors.list[anchors.count].rect = r;
    anchors.count++;
}

/* The LAST one of that name: a page may name a whole card after its
 * heading (anchor_add after draw_heading), and the card is the better
 * place to land - its controls get the focus. */
const struct anchor *anchor_find(const char *name)
{
    for (int i = anchors.count - 1; i >= 0; i--)
        if (text_equal(anchors.list[i].name, name))
            return &anchors.list[i];
    return NULL;
}

bool control_hovered(int id, int value)
{
    return controls.hover_id == id && controls.hover_value == value;
}

bool control_pressed(int id, int value)
{
    return controls.press_id == id && controls.press_value == value &&
           control_hovered(id, value);
}

bool control_focused(int id, int value)
{
    return controls.focus_id == id && controls.focus_value == value;
}

void control_focus(int id, int value)
{
    controls.focus_id = id;
    controls.focus_value = value;
}

void draw_focus_ring(struct gfx_surface *s, struct gfx_rect r, int32_t radius)
{
    look_focus_ring(s, r, radius);
}

/* The keyboard focus is shown for buttons and choices only after Tab
 * was used; a text field shows its focus always (it has a caret). */
static bool show_focus(int id, int value)
{
    return controls.focus_visible && control_focused(id, value);
}

/* --------------------------------------------------- cards and text -- */

void draw_card(struct gfx_surface *s, struct gfx_rect r)
{
    look_card(s, r);
}

void draw_separator(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    look_separator(s, x, y, w);
}

int32_t draw_heading(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, const char *text)
{
    gfx_draw_text_fit(s, fonts.bold, x + 2, y, text, w - 4, COLOR_TEXT_2);
    anchor_add(text, gfx_rect_make(x - 6, y - 4, w + 12, fonts.bold->line_height + 8));
    return y + fonts.bold->line_height + 8;
}

int32_t draw_note(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, const char *text)
{
    int32_t h = gfx_draw_text_wrapped(s, fonts.small, gfx_rect_make(x + 2, y, w - 4, 400), text,
                                      GFX_ALIGN_LEFT, COLOR_TEXT_3);
    return y + h;
}

void draw_row(struct gfx_surface *s, struct gfx_rect r, const char *label, const char *detail,
              const char *value)
{
    anchor_add(label, r);
    int32_t value_w = 0;
    if (value != NULL) {
        value_w = gfx_text_width(fonts.normal, value);
        int32_t max = r.w * 3 / 5;
        if (value_w > max)
            value_w = max;
    }
    int32_t label_w = r.w - 32 - (value_w > 0 ? value_w + 16 : 0);
    if (detail != NULL) {
        int32_t top = r.y + (r.h - fonts.normal->line_height - fonts.small->line_height) / 2;
        gfx_draw_text_fit(s, fonts.normal, r.x + 14, top, label, label_w, COLOR_TEXT);
        gfx_draw_text_fit(s, fonts.small, r.x + 14, top + fonts.normal->line_height, detail,
                          label_w, COLOR_TEXT_3);
    } else {
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + 14, r.y, label_w, r.h), label,
                         GFX_ALIGN_LEFT, COLOR_TEXT);
    }
    if (value != NULL)
        gfx_draw_text_in(s, fonts.normal, gfx_rect_make(r.x + r.w - 14 - value_w, r.y, value_w,
                                                        r.h),
                         value, GFX_ALIGN_RIGHT, COLOR_TEXT_2);
}

int32_t draw_table(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                   const char *const *labels, const char *const *values, int count)
{
    draw_card(s, gfx_rect_make(x, y, w, count * ROW_H));
    for (int i = 0; i < count; i++) {
        if (i > 0)
            draw_separator(s, x + CARD_PAD, y + i * ROW_H, w - 2 * CARD_PAD);
        draw_row(s, gfx_rect_make(x, y + i * ROW_H, w, ROW_H), labels[i], NULL, values[i]);
    }
    return y + count * ROW_H + GAP_AFTER_CARD;
}

int32_t draw_hero(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, enum icon_kind icon,
                  const char *title, const char *line, uint32_t dot)
{
    struct gfx_rect card = gfx_rect_make(x, y, w, 88);
    draw_card(s, card);
    draw_category_icon(s, x + 20, y + 18, 52, icon);
    int32_t tx = x + 92, tw = w - 92 - CARD_PAD;
    gfx_draw_text_fit(s, fonts.title, tx, y + 18, title, tw, COLOR_TEXT);
    anchor_add(title, card);
    int32_t ly = y + 18 + fonts.title->line_height + 6;
    if (dot != 0) {
        draw_status_dot(s, (float)tx + 4.0f, (float)ly + (float)fonts.normal->line_height / 2.0f,
                        dot);
        tx += 14;
        tw -= 14;
    }
    gfx_draw_text_fit(s, fonts.normal, tx, ly, line, tw, COLOR_TEXT_2);
    return y + card.h + GAP_AFTER_CARD;
}

void draw_spinner(struct gfx_surface *s, float cx, float cy, float r)
{
    /* Eight dots on a circle; which one is brightest follows the clock,
     * so each frame drawn shows it a step further round. */
    static const float dir[8][2] = {
        { 0.0f, -1.0f }, { 0.7071f, -0.7071f }, { 1.0f, 0.0f }, { 0.7071f, 0.7071f },
        { 0.0f, 1.0f }, { -0.7071f, 0.7071f }, { -1.0f, 0.0f }, { -0.7071f, -0.7071f },
    };
    int lead = (int)(uptime_ms() / 90 % 8);
    float dot = r / 4.0f < 1.2f ? 1.2f : r / 4.0f;
    for (int i = 0; i < 8; i++) {
        int behind = (lead - i + 8) % 8;            /* 0 = the bright one */
        uint32_t alpha = 0xF0 - (uint32_t)behind * 0x1A;
        gfx_fill_circle(s, cx + dir[i][0] * (r - dot), cy + dir[i][1] * (r - dot), dot,
                        gfx_rgba(0xFF, 0xFF, 0xFF, alpha));
    }
}

void draw_status_dot(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    gfx_fill_circle(s, cx, cy, 4.0f, color);
}

/* ----------------------------------------------------------- controls -- */

/* The state flags of the shared look (look/look.h) for control (id, value). */
static unsigned look_flags(int id, int value, bool enabled)
{
    if (!enabled)
        return LOOK_OFF;
    return (control_hovered(id, value) ? LOOK_HOT : 0) |
           (control_pressed(id, value) ? LOOK_DOWN : 0) |
           (show_focus(id, value) ? LOOK_FOCUS : 0);
}

void ui_switch(struct gfx_surface *s, int32_t right, int32_t cy, int id, bool on, bool enabled)
{
    struct gfx_rect r = look_switch(s, right, cy, on, look_flags(id, 0, enabled));
    control_add(r, id, 0, CONTROL_SWITCH, enabled);
}

void ui_slider(struct gfx_surface *s, struct gfx_rect r, int id, uint32_t permille,
               bool enabled)
{
    unsigned flags = look_flags(id, 0, enabled);
    if (enabled && controls.press_id == id)
        flags |= LOOK_DOWN;             /* held, even off the knob */
    look_slider(s, r, permille, flags);
    control_add(r, id, 0, CONTROL_SLIDER, enabled);
}

int32_t segmented_width(const char *const *labels, int count)
{
    int32_t total = 4;
    for (int i = 0; i < count && i < 8; i++)
        total += gfx_text_width(fonts.normal, labels[i]) + 28;
    return total;
}

struct gfx_rect ui_segmented(struct gfx_surface *s, int32_t right, int32_t cy, int id,
                             const char *const *labels, int count, int selected, bool enabled)
{
    int32_t widths[8];
    int32_t total = 4;
    for (int i = 0; i < count && i < 8; i++) {
        widths[i] = gfx_text_width(fonts.normal, labels[i]) + 28;
        total += widths[i];
    }
    struct gfx_rect r = gfx_rect_make(right - total, cy - 15, total, 30);
    gfx_fill_round_rect(s, r, 8, gfx_rgba(0, 0, 0, 0x38));
    gfx_draw_round_rect(s, r, 8, 1, COLOR_FIELD_BORDER);
    int32_t x = r.x + 2;
    for (int i = 0; i < count && i < 8; i++) {
        struct gfx_rect seg = gfx_rect_make(x, r.y + 2, widths[i], r.h - 4);
        uint32_t text = enabled ? COLOR_TEXT : COLOR_DISABLED;
        if (i == selected) {
            gfx_fill_round_rect(s, seg, 6, enabled ? COLOR_ACCENT : gfx_rgba(0x80, 0x80, 0x80, 0x50));
        } else if (enabled && control_hovered(id, i)) {
            gfx_fill_round_rect(s, seg, 6, control_pressed(id, i) ? COLOR_PRESSED : COLOR_HOVER);
        } else if (i > 0 && i - 1 != selected) {
            /* A hairline between two unselected segments. */
            gfx_draw_vline(s, seg.x, seg.y + 6, seg.h - 12, COLOR_SEPARATOR);
        }
        if (i != selected && !enabled)
            text = COLOR_DISABLED;
        else if (i != selected)
            text = COLOR_TEXT_2;
        gfx_draw_text_in(s, i == selected ? fonts.bold : fonts.normal, seg, labels[i],
                         GFX_ALIGN_CENTER, text);
        if (show_focus(id, i))
            draw_focus_ring(s, seg, 6);
        control_add(seg, id, i, CONTROL_CHOICE, enabled);
        x += widths[i];
    }
    return r;
}

int32_t button_width(const char *label)
{
    return gfx_text_width(fonts.normal, label) + 32;
}

void ui_button(struct gfx_surface *s, struct gfx_rect r, int id, int value, const char *label,
               enum button_style style, bool enabled)
{
    static const enum look_button_style styles[] = {
        [BUTTON_NORMAL] = LOOK_BUTTON_NORMAL, [BUTTON_PRIMARY] = LOOK_BUTTON_PRIMARY,
        [BUTTON_DANGER] = LOOK_BUTTON_DANGER,
    };
    look_button(s, r, label, styles[style], look_flags(id, value, enabled));
    control_add(r, id, value, CONTROL_BUTTON, enabled);
}

void ui_field(struct gfx_surface *s, struct gfx_rect r, int id, struct look_edit *f,
              const char *placeholder, bool enabled)
{
    bool focused = enabled && control_focused(id, 0);
    unsigned flags = focused ? LOOK_FOCUS : control_hovered(id, 0) && enabled ? LOOK_HOT : 0;
    look_edit_draw(s, r, f, placeholder, flags);
    int n = controls.count;
    control_add(r, id, 0, CONTROL_FIELD, enabled);
    if (controls.count > n)
        controls.list[n].field = f;
}

bool field_key(struct look_edit *f, const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return false;
    f->flags |= LOOK_EDIT_ASCII;
    bool changed = look_edit_key(f, e);
    bool ctrl = e->modifiers & MOD_CTRL;
    switch (e->key) {
    case KEY_BACKSPACE: case KEY_DELETE: case KEY_LEFT: case KEY_RIGHT: case KEY_HOME:
    case KEY_END:
        return true;
    case KEY_A: case KEY_C: case KEY_X: case KEY_V:
        if (ctrl)
            return true;
        break;
    default:
        break;
    }
    /* A character: typed, or refused (not ASCII, or the field is full). */
    return changed || (e->codepoint >= 0x20 && e->codepoint != 0x7F && !ctrl &&
                       !(e->modifiers & MOD_LEFT_ALT));
}

void field_clear(struct look_edit *f)
{
    volatile char *v = f->text;
    for (size_t i = 0; i < f->size; i++)
        v[i] = 0;
    f->length = f->cursor = f->anchor = 0;
}

void field_set(struct look_edit *f, const char *text)
{
    look_edit_set(f, text);
}

void field_secret(struct look_edit *f, bool secret)
{
    f->flags = secret ? f->flags | LOOK_EDIT_SECRET : f->flags & ~LOOK_EDIT_SECRET;
}

void draw_usage_bar(struct gfx_surface *s, struct gfx_rect r, uint32_t permille)
{
    if (permille > 1000)
        permille = 1000;
    int32_t radius = r.h / 2;
    gfx_fill_round_rect(s, r, radius, gfx_rgba(0xFF, 0xFF, 0xFF, 0x18));
    uint32_t color = permille >= 900 ? COLOR_DANGER : permille >= 750 ? COLOR_WARNING
                                                                     : COLOR_ACCENT;
    int32_t w = (int32_t)((int64_t)r.w * permille / 1000);
    if (w > 0 && w < r.h)
        w = r.h;                        /* a sliver still shows as a dot */
    if (w > 0)
        gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y, w, r.h), radius, color);
}

struct gfx_rect draw_sheet_box(struct gfx_surface *s, struct gfx_rect panel, int32_t w,
                               int32_t h, const char *title)
{
    gfx_fill_rect(s, panel, gfx_rgba(0, 0, 0, 0x90));
    if (w > panel.w - 24)
        w = panel.w - 24;
    struct gfx_rect box = gfx_rect_make(panel.x + (panel.w - w) / 2,
                                        panel.y + (panel.h - h) / 3, w, h);
    if (box.y < panel.y + 12)
        box.y = panel.y + 12;
    gfx_draw_shadow(s, box, 12, 18, gfx_rgba(0, 0, 0, 0x90));
    gfx_fill_round_rect(s, box, 12, gfx_rgb(0x30, 0x30, 0x30));
    gfx_draw_round_rect(s, box, 12, 1, gfx_rgba(0x60, 0x60, 0x60, 0xA0));
    gfx_draw_text(s, fonts.medium, box.x + 22, box.y + 18, title, COLOR_TEXT);
    return box;
}

/* -------------------------------------------------------------- icons -- */

#define U(v)  ((float)(v) * (float)size / 20.0f)
#define PX(v) ((float)x + U(v))
#define PY(v) ((float)y + U(v))
#define LINE(x0, y0, x1, y1, w) \
    gfx_draw_line_smooth(s, PX(x0), PY(y0), PX(x1), PY(y1), U(w), white)

void draw_magnifier(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    gfx_draw_circle(s, cx, cy, 5.0f, 1.5f, color);
    gfx_draw_line_smooth(s, cx + 3.8f, cy + 3.8f, cx + 7.2f, cy + 7.2f, 1.7f, color);
}

void draw_check_badge(struct gfx_surface *s, float cx, float cy, float r)
{
    gfx_fill_circle(s, cx, cy, r, COLOR_ACCENT);
    gfx_draw_circle(s, cx, cy, r, 1.5f, gfx_rgb(0xFF, 0xFF, 0xFF));
    float k = r / 9.0f;
    gfx_draw_line_smooth(s, cx - 4.0f * k, cy + 0.2f * k, cx - 1.2f * k, cy + 3.0f * k, 1.8f * k,
                         gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_line_smooth(s, cx - 1.2f * k, cy + 3.0f * k, cx + 4.2f * k, cy - 3.2f * k, 1.8f * k,
                         gfx_rgb(0xFF, 0xFF, 0xFF));
}

void draw_avatar(struct gfx_surface *s, float cx, float cy, float r, const char *name,
                 bool highlighted)
{
    /* A colour from the name, so each account keeps its own. */
    static const uint32_t colors[] = {
        0xFF2D7DD2, 0xFF8E5CD6, 0xFFD6714B, 0xFF3FA56B, 0xFFC94B8A, 0xFF4BA3B8, 0xFFB89A3B,
    };
    uint32_t hash = 2166136261u;        /* FNV-1a: short names spread well */
    for (const char *p = name; *p != '\0'; p++)
        hash = (hash ^ (uint8_t)*p) * 16777619u;
    uint32_t color = colors[hash % (sizeof colors / sizeof colors[0])];
    if (strcmp(name, "root") == 0)
        color = 0xFF6E6E73;             /* the administrator: plain grey */
    gfx_fill_circle(s, cx, cy, r, color);
    if (highlighted)
        gfx_draw_circle(s, cx, cy, r + 3.0f, 2.0f, COLOR_ACCENT);
    char initial[2] = { name[0] >= 'a' && name[0] <= 'z' ? (char)(name[0] - 32) : name[0], 0 };
    const struct gfx_font *f = r >= 20.0f ? fonts.title : fonts.bold;
    int32_t size = (int32_t)(r * 2.0f);
    gfx_draw_text_in(s, f, gfx_rect_make((int32_t)(cx - r), (int32_t)(cy - r), size, size),
                     initial, GFX_ALIGN_CENTER, gfx_rgb(0xFF, 0xFF, 0xFF));
}

void draw_category_icon(struct gfx_surface *s, int32_t x, int32_t y, int32_t size,
                        enum icon_kind kind)
{
    static const uint32_t tiles[] = {
        [ICON_APPEARANCE] = 0xFF48484C, [ICON_WALLPAPER] = 0xFF1E9BD7,
        [ICON_DISPLAY]    = 0xFF2D7DD2, [ICON_KEYBOARD]  = 0xFF7A7A80,
        [ICON_USERS]      = 0xFF6A5ACD, [ICON_DATETIME]  = 0xFFE0663A,
        [ICON_STORAGE]    = 0xFF5F7C8A, [ICON_ABOUT]     = 0xFF3A9B5C,
        [ICON_NOTIFICATIONS] = 0xFFD9483B, [ICON_NETWORK] = 0xFF2F8FE0,
        [ICON_SOUND]      = 0xFFE0457B, [ICON_MOUSE]     = 0xFF6E7A86,
        [ICON_LOCK]       = 0xFF4A6FA5, [ICON_SECURITY]  = 0xFF2E8B57,
        [ICON_WIFI]       = 0xFF1F7AE0, [ICON_POWER]     = 0xFF3FA34D,
        [ICON_APPS]       = 0xFF3B6FD8, [ICON_ACCESSIBILITY] = 0xFF2B7FB8,
        [ICON_REGION]     = 0xFF2F9E8F, [ICON_AGENTS]    = 0xFF7C5CC8,
    };
    const uint32_t white = gfx_rgb(0xFF, 0xFF, 0xFF);
    gfx_fill_round_rect(s, gfx_rect_make(x, y, size, size), size / 4, tiles[kind]);
    switch (kind) {
    case ICON_APPEARANCE:
        /* A circle, its right half filled: light and dark. */
        gfx_draw_circle(s, PX(10), PY(10), U(5.6), U(1.4), white);
        for (float dy = -5.0f; dy <= 5.0f; dy += 0.5f) {
            float half = 5.0f * 5.0f - dy * dy;
            float w = 0.0f;
            while ((w + 0.25f) * (w + 0.25f) <= half)
                w += 0.25f;
            gfx_draw_line_smooth(s, PX(10), PY(10 + dy), PX(10 + w), PY(10 + dy), U(0.6), white);
        }
        break;
    case ICON_WALLPAPER:
        /* A framed picture: a sun over two hills. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(4), (int32_t)PY(5), (int32_t)U(12),
                                             (int32_t)U(10)),
                            (int32_t)U(1.5), 1, white);
        gfx_fill_circle(s, PX(12.5), PY(8), U(1.4), white);
        LINE(5, 14, 8.5, 9.5, 1.3);
        LINE(8.5, 9.5, 11, 12.5, 1.3);
        LINE(11, 12.5, 12.5, 11, 1.3);
        LINE(12.5, 11, 15, 14, 1.3);
        break;
    case ICON_DISPLAY:
        /* A monitor on a stand. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3.5), (int32_t)PY(4.5),
                                             (int32_t)U(13), (int32_t)U(9)),
                            (int32_t)U(1.2), (int32_t)(U(1.3) + 0.5f), white);
        LINE(10, 13.5, 10, 15.5, 1.3);
        LINE(7, 15.8, 13, 15.8, 1.4);
        break;
    case ICON_KEYBOARD:
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3), (int32_t)PY(6), (int32_t)U(14),
                                             (int32_t)U(8.5)),
                            (int32_t)U(1.4), 1, white);
        for (int row = 0; row < 2; row++)
            for (int col = 0; col < 5; col++)
                gfx_fill_circle(s, PX(5.2 + col * 2.4), PY(8.3 + row * 2.0), U(0.65), white);
        LINE(7, 12.4, 13, 12.4, 1.1);
        break;
    case ICON_USERS:
        /* Two people, one in front of the other. */
        gfx_fill_circle(s, PX(12.8), PY(7.4), U(2.1), gfx_rgba(0xFF, 0xFF, 0xFF, 0xA0));
        LINE(10.5, 13.6, 15.6, 13.6, 2.4);
        gfx_fill_circle(s, PX(8.4), PY(7.8), U(2.6), white);
        gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(4.2), (int32_t)PY(11.6),
                                             (int32_t)U(8.4), (int32_t)U(4.4)),
                            (int32_t)U(2.2), white);
        break;
    case ICON_DATETIME:
        gfx_draw_circle(s, PX(10), PY(10), U(6), U(1.4), white);
        LINE(10, 10, 10, 6.3, 1.4);
        LINE(10, 10, 12.8, 11.6, 1.4);
        break;
    case ICON_STORAGE:
        /* A drive: a box with a light and a slot. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3.5), (int32_t)PY(6.5), (int32_t)U(13),
                                             (int32_t)U(7.5)),
                            (int32_t)U(1.5), (int32_t)(U(1.3) + 0.5f), white);
        gfx_fill_circle(s, PX(13.3), PY(10.25), U(0.9), white);
        LINE(6, 10.25, 10, 10.25, 1.2);
        break;
    case ICON_ABOUT:
        gfx_fill_circle(s, PX(10), PY(6), U(1.3), white);
        LINE(10, 9, 10, 14.5, 2.2);
        LINE(8.5, 9, 10, 9, 1.4);
        break;
    case ICON_NOTIFICATIONS:
        /* A bell: dome, rim, clapper. */
        LINE(6.5, 13, 6.5, 9, 1.4);
        LINE(13.5, 13, 13.5, 9, 1.4);
        LINE(6.5, 9, 8.3, 6.2, 1.4);
        LINE(13.5, 9, 11.7, 6.2, 1.4);
        LINE(8.3, 6.2, 11.7, 6.2, 1.4);
        LINE(5, 13.3, 15, 13.3, 1.4);
        gfx_fill_circle(s, PX(10), PY(15.2), U(1.3), white);
        gfx_fill_circle(s, PX(10), PY(5.2), U(0.9), white);
        break;
    case ICON_NETWORK:
        /* Three computers joined: the network. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(7.5), (int32_t)PY(3.5), (int32_t)U(5),
                                             (int32_t)U(4)), (int32_t)U(0.8), 1, white);
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3), (int32_t)PY(12.5), (int32_t)U(5),
                                             (int32_t)U(4)), (int32_t)U(0.8), 1, white);
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(12), (int32_t)PY(12.5), (int32_t)U(5),
                                             (int32_t)U(4)), (int32_t)U(0.8), 1, white);
        LINE(10, 7.5, 10, 10, 1.2);
        LINE(5.5, 10, 14.5, 10, 1.2);
        LINE(5.5, 10, 5.5, 12.5, 1.2);
        LINE(14.5, 10, 14.5, 12.5, 1.2);
        break;
    case ICON_WIFI: {
        /* A dot and three arcs over it: the Wi-Fi fan. */
        static const float sin_a[5] = { -0.7071f, -0.3827f, 0.0f, 0.3827f, 0.7071f };
        static const float cos_a[5] = { 0.7071f, 0.9239f, 1.0f, 0.9239f, 0.7071f };
        for (int arc = 1; arc <= 3; arc++) {
            float r = 3.6f * (float)arc;
            for (int i = 0; i < 4; i++)
                LINE(10 + r * sin_a[i], 15.2f - r * cos_a[i], 10 + r * sin_a[i + 1],
                     15.2f - r * cos_a[i + 1], 1.5);
        }
        gfx_fill_circle(s, PX(10), PY(15.2), U(1.3), white);
        break;
    }
    case ICON_SOUND:
        /* A speaker with two waves. */
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(4), (int32_t)PY(8), (int32_t)U(2.6),
                                       (int32_t)U(4)), white);
        LINE(6.3, 8.2, 9.5, 5.2, 1.4);
        LINE(6.3, 11.8, 9.5, 14.8, 1.4);
        LINE(9.5, 5.2, 9.5, 14.8, 1.4);
        LINE(12, 8, 12.8, 10, 1.2);
        LINE(12.8, 10, 12, 12, 1.2);
        LINE(14.2, 6.2, 15.6, 10, 1.2);
        LINE(15.6, 10, 14.2, 13.8, 1.2);
        break;
    case ICON_MOUSE:
        /* A mouse: a rounded body with a wheel and a button line. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(6.2), (int32_t)PY(3.5), (int32_t)U(7.6),
                                             (int32_t)U(13)), (int32_t)U(3.8),
                            (int32_t)(U(1.2) + 0.5f), white);
        LINE(10, 4.2, 10, 8.8, 1.0);
        LINE(6.6, 8.8, 13.4, 8.8, 1.0);
        break;
    case ICON_LOCK:
        /* A padlock: shackle and body. */
        LINE(7.2, 9.5, 7.2, 7, 1.5);
        LINE(12.8, 9.5, 12.8, 7, 1.5);
        LINE(7.2, 7, 8.6, 5, 1.5);
        LINE(12.8, 7, 11.4, 5, 1.5);
        LINE(8.6, 5, 11.4, 5, 1.5);
        gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(5.3), (int32_t)PY(9.3), (int32_t)U(9.4),
                                             (int32_t)U(7)), (int32_t)U(1.4), white);
        gfx_fill_circle(s, PX(10), PY(12.8), U(1.1), tiles[kind]);
        break;
    case ICON_SECURITY:
        /* A shield with a check mark. */
        LINE(5, 5.5, 10, 4, 1.5);
        LINE(10, 4, 15, 5.5, 1.5);
        LINE(5, 5.5, 5.4, 10.5, 1.5);
        LINE(15, 5.5, 14.6, 10.5, 1.5);
        LINE(5.4, 10.5, 10, 16, 1.5);
        LINE(14.6, 10.5, 10, 16, 1.5);
        LINE(7.6, 10, 9.4, 11.8, 1.6);
        LINE(9.4, 11.8, 12.6, 8.2, 1.6);
        break;
    case ICON_POWER:
        /* A battery lying down, two thirds full. */
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)PX(3.5), (int32_t)PY(6.5), (int32_t)U(12),
                                             (int32_t)U(7)),
                            (int32_t)U(1.2), (int32_t)(U(1.2) + 0.5f), white);
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(15.5), (int32_t)PY(8.7), (int32_t)U(1.4),
                                       (int32_t)U(2.6)), white);
        gfx_fill_rect(s, gfx_rect_make((int32_t)PX(5.3), (int32_t)PY(8.3), (int32_t)U(5.6),
                                       (int32_t)U(3.4)), white);
        break;
    case ICON_APPS:
        /* Four rounded tiles: the apps. */
        for (int row = 0; row < 2; row++)
            for (int col = 0; col < 2; col++)
                gfx_fill_round_rect(s, gfx_rect_make((int32_t)PX(4.5 + col * 6),
                                                     (int32_t)PY(4.5 + row * 6), (int32_t)U(5),
                                                     (int32_t)U(5)),
                                    (int32_t)U(1.2), white);
        break;
    case ICON_ACCESSIBILITY:
        /* A person with open arms, in a circle. */
        gfx_draw_circle(s, PX(10), PY(10), U(6.4), U(1.2), white);
        gfx_fill_circle(s, PX(10), PY(6.6), U(1.2), white);
        LINE(6.2, 8.6, 13.8, 8.6, 1.3);
        LINE(10, 8.6, 10, 11.6, 1.5);
        LINE(10, 11.6, 8.2, 14.6, 1.3);
        LINE(10, 11.6, 11.8, 14.6, 1.3);
        break;
    case ICON_REGION:
        /* A globe: a circle, its equator and a meridian. */
        gfx_draw_circle(s, PX(10), PY(10), U(6), U(1.3), white);
        LINE(4.2, 10, 15.8, 10, 1.1);
        gfx_draw_circle(s, PX(10), PY(10), U(2.6), U(1.1), white);
        LINE(10, 4, 10, 16, 1.1);
        break;
    case ICON_AGENTS:
        /* Two linked rings: a person and an agent, bonded. */
        gfx_draw_circle(s, PX(7.8), PY(10), U(3.6), U(1.4), white);
        gfx_draw_circle(s, PX(12.2), PY(10), U(3.6), U(1.4), white);
        break;
    }
}
