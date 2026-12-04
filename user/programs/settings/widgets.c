/*
 * widgets.c - the Settings app's look: fonts, cards, controls, icons.
 *
 * Everything follows the desktop's Pantheon layout (desktop/panel.c,
 * launcher.c, ui.c's draw_flyout and draw_flat_hover): flat dark
 * surfaces, 1-pixel borders that are barely there, rounded corners, a
 * faint white "pill" under the pointer and one accent colour, the
 * LearnOS blue, for what is selected or switched on. No gradients, no
 * glass. All of it is drawn from shapes - no picture files - so nothing
 * can fail to load and everything is sharp at any size.
 *
 * Each control function both DRAWS the control and ADDS it to the
 * control list (settingsapp.h explains why): drawing and hit-testing can
 * never disagree about where a control is.
 *
 * Icon designs are given on a 20-unit grid and scaled to the size asked
 * for; x.5 coordinates are pixel centres, which keeps thin lines crisp.
 */
#include "settingsapp.h"

struct fonts fonts;
struct control_state controls = {
    .hover_id = -1, .press_id = -1, .focus_id = -1,
};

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
    gfx_draw_round_rect(s, gfx_rect_inset(r, 3), radius + 3, 2,
                        gfx_rgba(0x2D, 0x7D, 0xD2, 0xD0));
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
    gfx_fill_round_rect(s, r, 8, COLOR_CARD);
    gfx_draw_round_rect(s, r, 8, 1, COLOR_CARD_BORDER);
}

void draw_separator(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    gfx_draw_hline(s, x, y, w, COLOR_SEPARATOR);
}

int32_t draw_heading(struct gfx_surface *s, int32_t x, int32_t y, int32_t w, const char *text)
{
    gfx_draw_text_fit(s, fonts.bold, x + 2, y, text, w - 4, COLOR_TEXT_2);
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

/* ----------------------------------------------------------- controls -- */

void ui_switch(struct gfx_surface *s, int32_t right, int32_t cy, int id, bool on, bool enabled)
{
    struct gfx_rect r = gfx_rect_make(right - 40, cy - 11, 40, 22);
    uint32_t track = on ? COLOR_ACCENT : gfx_rgba(0x78, 0x78, 0x78, 0x80);
    if (!enabled)
        track = gfx_with_alpha(track, 0x60);
    else if (control_hovered(id, 0) && on)
        track = COLOR_ACCENT_HOVER;
    gfx_fill_round_rect(s, r, 11, track);
    float knob_x = on ? (float)(r.x + r.w - 11) : (float)(r.x + 11);
    gfx_fill_circle(s, knob_x, (float)cy, 9.0f,
                    enabled ? gfx_rgb(0xFF, 0xFF, 0xFF) : gfx_rgb(0xA0, 0xA0, 0xA0));
    if (show_focus(id, 0))
        draw_focus_ring(s, r, 11);
    control_add(r, id, 0, CONTROL_SWITCH, enabled);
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
    bool hover = enabled && control_hovered(id, value);
    bool pressed = enabled && control_pressed(id, value);
    uint32_t fill, text = COLOR_TEXT;
    switch (style) {
    case BUTTON_PRIMARY:
        fill = !enabled ? gfx_rgba(0x2D, 0x7D, 0xD2, 0x60)
             : pressed  ? gfx_rgb(0x25, 0x6C, 0xB8)
             : hover    ? COLOR_ACCENT_HOVER : COLOR_ACCENT;
        break;
    case BUTTON_DANGER:
        fill = !enabled ? gfx_rgba(0xC8, 0x3C, 0x3C, 0x50)
             : pressed  ? gfx_rgb(0xA8, 0x30, 0x30)
             : hover    ? gfx_rgb(0xD8, 0x48, 0x48) : gfx_rgb(0xC8, 0x3C, 0x3C);
        break;
    default:
        fill = pressed ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x30)
             : hover   ? gfx_rgba(0xFF, 0xFF, 0xFF, 0x26) : gfx_rgba(0xFF, 0xFF, 0xFF, 0x14);
        break;
    }
    gfx_fill_round_rect(s, r, 7, fill);
    if (style == BUTTON_NORMAL)
        gfx_draw_round_rect(s, r, 7, 1, gfx_rgba(0x80, 0x80, 0x80, 0x50));
    if (!enabled)
        text = COLOR_DISABLED;
    gfx_draw_text_in(s, fonts.normal, r, label, GFX_ALIGN_CENTER, text);
    if (show_focus(id, value))
        draw_focus_ring(s, r, 7);
    control_add(r, id, value, CONTROL_BUTTON, enabled);
}

void ui_field(struct gfx_surface *s, struct gfx_rect r, int id, const struct text_field *f,
              const char *placeholder, bool enabled)
{
    bool focused = enabled && control_focused(id, 0);
    gfx_fill_round_rect(s, r, 7, COLOR_FIELD);
    if (focused)
        gfx_draw_round_rect(s, r, 7, 2, COLOR_ACCENT);
    else
        gfx_draw_round_rect(s, r, 7, 1, control_hovered(id, 0) && enabled
                                            ? gfx_rgba(0xA0, 0xA0, 0xA0, 0x80)
                                            : COLOR_FIELD_BORDER);
    int32_t tx = r.x + 10;
    struct gfx_rect inner = gfx_rect_make(tx, r.y, r.w - 20, r.h);
    int32_t caret = tx;
    if (f->length == 0) {
        if (placeholder != NULL)
            gfx_draw_text_in(s, fonts.normal, inner, placeholder, GFX_ALIGN_LEFT, COLOR_TEXT_3);
    } else if (f->secret) {
        /* One dot per character; never the password itself. */
        float cy = (float)r.y + (float)r.h / 2.0f;
        for (size_t i = 0; i < f->length && tx + (int32_t)i * 10 + 8 < r.x + r.w - 8; i++)
            gfx_fill_circle(s, (float)tx + 4.0f + (float)i * 10.0f, cy, 3.2f, COLOR_TEXT);
        caret = tx + (int32_t)f->length * 10;
    } else {
        /* Show the end of a long text, where the typing is. */
        size_t start = 0;
        while (start < f->length &&
               gfx_text_width_n(fonts.normal, f->text + start, f->length - start) > inner.w - 4)
            start++;
        gfx_draw_text_in(s, fonts.normal, inner, f->text + start, GFX_ALIGN_LEFT, COLOR_TEXT);
        caret = tx + gfx_text_width_n(fonts.normal, f->text + start, f->length - start);
    }
    if (focused && caret < r.x + r.w - 6)
        gfx_draw_vline(s, caret + 1, r.y + 8, r.h - 16, COLOR_TEXT);
    control_add(r, id, 0, CONTROL_FIELD, enabled);
}

bool field_key(struct text_field *f, const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return false;
    if (e->key == KEY_BACKSPACE) {
        if (f->length > 0)
            f->text[--f->length] = '\0';
        return true;
    }
    /* Plain ASCII only: account names and passwords are typed into the
     * shell, and one byte per character keeps Backspace right. */
    if (e->codepoint >= 0x20 && e->codepoint < 0x7F && !(e->modifiers & (MOD_CTRL | MOD_ALT))) {
        if (f->length + 1 < sizeof f->text) {
            f->text[f->length++] = (char)e->codepoint;
            f->text[f->length] = '\0';
        }
        return true;
    }
    return false;
}

void field_clear(struct text_field *f)
{
    volatile char *v = f->text;
    for (size_t i = 0; i < sizeof f->text; i++)
        v[i] = 0;
    f->length = 0;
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
    }
}
