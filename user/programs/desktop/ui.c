/*
 * ui.c - small drawing pieces and controls the rest of the desktop uses:
 * glass, buttons, selections, glowing text, text boxes, pop-ups and
 * pop-up menus.
 *
 * The colours follow Windows 7's "Aero" look (they are the ones ByteShell,
 * a Windows shell, uses for its Windows 7 layout): dark see-through glass
 * that is lighter at the top, a thin white highlight just inside the
 * edge, a darker outline outside it.
 */
#include "desktop.h"

/* ------------------------------------------------------------- glass -- */

/*
 * A rounded rectangle filled with a vertical gradient. Nothing in gfx
 * does both at once, so: the straight middle rows are plain gradient
 * rows; each row in the rounded top and bottom is a rounded rectangle
 * clipped to that one row (in its row's colour) - the corners stay
 * smooth.
 */
void fill_round_gradient(struct gfx_surface *s, struct gfx_rect r, int32_t radius,
                         uint32_t top, uint32_t bottom)
{
    if (gfx_rect_empty(r))
        return;
    if (radius * 2 > r.h)
        radius = r.h / 2;
    struct gfx_rect saved = s->clip;
    int32_t y0 = saved.y > r.y ? saved.y : r.y;
    int32_t y1 = saved.y + saved.h < r.y + r.h ? saved.y + saved.h : r.y + r.h;
    for (int32_t y = y0; y < y1; y++) {
        uint32_t t = r.h > 1 ? (uint32_t)((y - r.y) * 255 / (r.h - 1)) : 0;
        uint32_t color = gfx_mix(top, bottom, t);
        bool in_corner = y < r.y + radius || y >= r.y + r.h - radius;
        if (in_corner && radius > 0) {
            gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_make(r.x, y, r.w, 1)));
            gfx_fill_round_rect(s, r, radius, color);
            s->clip = saved;
        } else {
            gfx_fill_rect(s, gfx_rect_make(r.x, y, r.w, 1), color);
        }
    }
}

void draw_dark_glass(struct gfx_surface *s, struct gfx_rect r, int32_t radius)
{
    fill_round_gradient(s, r, radius, gfx_rgba(0x32, 0x40, 0x50, 0xDC),
                        gfx_rgba(0x14, 0x1C, 0x28, 0xF0));
    /* The highlight just inside, then the dark edge outside it. */
    gfx_draw_round_rect(s, gfx_rect_inset(r, -1), radius > 0 ? radius - 1 : 0, 1,
                        gfx_rgba(255, 255, 255, 0x40));
    gfx_draw_round_rect(s, r, radius, 1, gfx_rgba(0, 0, 0, 0xA0));
}

void draw_glass_hover(struct gfx_surface *s, struct gfx_rect r, bool pressed)
{
    fill_round_gradient(s, r, 3, gfx_rgba(255, 255, 255, pressed ? 0x30 : 0x48),
                        gfx_rgba(255, 255, 255, pressed ? 0x50 : 0x14));
    gfx_draw_round_rect(s, r, 3, 1, gfx_rgba(255, 255, 255, pressed ? 0x60 : 0x78));
}

void draw_selection(struct gfx_surface *s, struct gfx_rect r)
{
    fill_round_gradient(s, r, 3, gfx_rgb(0xFA, 0xFC, 0xFF), gfx_rgb(0xDC, 0xEB, 0xFC));
    gfx_draw_round_rect(s, r, 3, 1, gfx_rgb(0x7D, 0xA2, 0xCE));
}

void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *label, bool hover,
                 bool pressed, bool is_default)
{
    uint32_t border, top, bottom;
    if (pressed) {
        border = gfx_rgb(0x2C, 0x62, 0x8B);
        top = gfx_rgb(0xE5, 0xF4, 0xFC);
        bottom = gfx_rgb(0x98, 0xD1, 0xEF);
    } else if (hover) {
        border = gfx_rgb(0x3C, 0x7F, 0xB1);
        top = gfx_rgb(0xEA, 0xF6, 0xFD);
        bottom = gfx_rgb(0xBE, 0xE6, 0xFD);
    } else {
        border = is_default ? gfx_rgb(0x3C, 0x7F, 0xB1) : gfx_rgb(0x70, 0x70, 0x70);
        top = gfx_rgb(0xF4, 0xF4, 0xF4);
        bottom = gfx_rgb(0xD5, 0xD5, 0xD5);
    }
    fill_round_gradient(s, r, 3, top, bottom);
    gfx_draw_round_rect(s, r, 3, 1, border);
    if (is_default && !pressed)
        gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 2, 1, gfx_rgba(0x48, 0xC4, 0xFF, 0x90));
    else
        gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 2, 1, gfx_rgba(255, 255, 255, 0xA0));
    gfx_draw_text_in(s, desktop.font, r, label, GFX_ALIGN_CENTER, TEXT_DARK);
}

void draw_text_glow(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                    const char *text, enum gfx_align align, uint32_t color)
{
    /* Thirteen text passes are not cheap: skip all of them when this
     * repaint doesn't touch the text (or its 2-pixel halo) at all - most
     * repaints of a window are its contents, not its title. */
    if (gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, 2), s->clip)))   /* grows by 2 */
        return;
    /* The halo: the text in faint white, nudged around its position. */
    static const int8_t around[][2] = {
        { -1, -1 }, { 0, -1 }, { 1, -1 }, { -1, 0 }, { 1, 0 }, { -1, 1 }, { 0, 1 }, { 1, 1 },
        { -2, 0 }, { 2, 0 }, { 0, -2 }, { 0, 2 },
    };
    for (size_t i = 0; i < sizeof around / sizeof around[0]; i++) {
        struct gfx_rect shifted = r;
        shifted.x += around[i][0];
        shifted.y += around[i][1];
        gfx_draw_text_in(s, font, shifted, text, align, gfx_rgba(255, 255, 255, i < 8 ? 0x58 : 0x28));
    }
    gfx_draw_text_in(s, font, r, text, align, color);
}

void draw_popup_shadow(struct gfx_surface *s, struct gfx_rect r, int32_t radius)
{
    struct gfx_rect shadow = r;
    shadow.y += 2;
    gfx_draw_shadow(s, shadow, radius, 10, gfx_rgba(0, 0, 0, 0x70));
}

/* --------------------------------------------------------- text boxes -- */

void text_box_clear(struct text_box *t)
{
    memset(t, 0, sizeof *t);
}

/* The byte offset of the character before/after `at`. */
static size_t previous_char(const struct text_box *t, size_t at)
{
    if (at == 0)
        return 0;
    at--;
    while (at > 0 && ((uint8_t)t->text[at] & 0xC0) == 0x80)
        at--;
    return at;
}

static size_t next_char(const struct text_box *t, size_t at)
{
    if (at >= t->length)
        return t->length;
    at++;
    while (at < t->length && ((uint8_t)t->text[at] & 0xC0) == 0x80)
        at++;
    return at;
}

bool text_box_key(struct text_box *t, const struct input_event *e)
{
    if (e->type != INPUT_EVENT_KEY || e->action == KEY_ACTION_RELEASE)
        return false;
    size_t old_cursor = t->cursor, old_length = t->length;
    switch (e->key) {
    case KEY_LEFT:      t->cursor = previous_char(t, t->cursor); break;
    case KEY_RIGHT:     t->cursor = next_char(t, t->cursor); break;
    case KEY_HOME:      t->cursor = 0; break;
    case KEY_END:       t->cursor = t->length; break;
    case KEY_BACKSPACE:
    case KEY_DELETE: {
        size_t from = e->key == KEY_BACKSPACE ? previous_char(t, t->cursor) : t->cursor;
        size_t to = e->key == KEY_BACKSPACE ? t->cursor : next_char(t, t->cursor);
        if (to > from) {
            memmove(t->text + from, t->text + to, t->length - to + 1);
            t->length -= to - from;
            t->cursor = from;
        }
        break;
    }
    default:
        /* A character to type (not with Ctrl or Alt: those are shortcuts). */
        if (e->codepoint >= 0x20 && e->codepoint != 0x7F &&
            !(e->modifiers & (MOD_CTRL | MOD_LEFT_ALT))) {
            char bytes[8];
            size_t n = 0;
            if (e->accent != 0)
                n += gfx_utf8_encode(e->accent, bytes);
            n += gfx_utf8_encode(e->codepoint, bytes + n);
            if (t->length + n < TEXT_MAX) {
                memmove(t->text + t->cursor + n, t->text + t->cursor,
                        t->length - t->cursor + 1);
                memcpy(t->text + t->cursor, bytes, n);
                t->length += n;
                t->cursor += n;
            }
        }
        break;
    }
    return t->cursor != old_cursor || t->length != old_length;
}

void text_box_draw(struct gfx_surface *s, struct gfx_rect r, const struct text_box *t,
                   const char *placeholder, bool focused)
{
    gfx_fill_rect(s, r, gfx_rgb(255, 255, 255));
    gfx_draw_rect(s, r, 1, focused ? gfx_rgb(0x3D, 0x7B, 0xAD) : gfx_rgb(0xAB, 0xAD, 0xB3));
    struct gfx_rect inner = gfx_rect_inset(r, -1);
    inner.x += 4;
    inner.w -= 8;
    const struct gfx_font *font = desktop.font;
    int32_t y = r.y + (r.h - font->line_height) / 2;
    if (t->length == 0) {
        if (placeholder != NULL)
            gfx_draw_text_fit(s, font, inner.x, y, placeholder, inner.w, TEXT_GREY);
    }
    /* If the text is longer than the box, scroll so the cursor shows. */
    int32_t cursor_x = gfx_text_width_n(font, t->text, t->cursor);
    int32_t scroll = cursor_x > inner.w - 2 ? cursor_x - (inner.w - 2) : 0;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, inner));
    if (t->length > 0)
        gfx_draw_text_n(s, font, inner.x - scroll, y, t->text, t->length, TEXT_DARK);
    if (focused)
        gfx_draw_vline(s, inner.x - scroll + cursor_x, y + 1, font->line_height - 2, TEXT_DARK);
    s->clip = saved;
}

bool text_contains(const char *text, const char *word)
{
    size_t n = strlen(word);
    if (n == 0)
        return true;
    for (; *text != '\0'; text++) {
        size_t i = 0;
        while (i < n && text[i] != '\0') {
            char a = text[i], b = word[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b)
                break;
            i++;
        }
        if (i == n)
            return true;
    }
    return false;
}

/* ------------------------------------------------------------ pop-ups -- */

struct popup popup;

/* A pop-up's rectangle plus its shadow: what drawing or removing it
 * changes on screen. One place, so opening, closing and resizing always
 * agree (opening used to damage only the rectangle, leaving the shadow
 * undrawn until something else happened to repaint that area). */
static struct gfx_rect popup_extent(struct gfx_rect r)
{
    return gfx_rect_make(r.x - 14, r.y - 14, r.w + 28, r.h + 28);
}

void popup_open(const struct popup *p)
{
    popup_close();
    popup = *p;
    damage(popup_extent(popup.rect));
}

void popup_close(void)
{
    if (popup.kind == POPUP_NONE)
        return;
    struct popup old = popup;
    memset(&popup, 0, sizeof popup);
    damage(popup_extent(old.rect));
    if (old.closed != NULL)
        old.closed();
}

void popup_resize(struct gfx_rect rect)
{
    damage(popup_extent(popup.rect));
    popup.rect = rect;
    damage(popup_extent(rect));
}

/* --------------------------------------------------------- pop-up menus -- */

#define MENU_MAX       12
#define MENU_ROW       24
#define MENU_SEPARATOR 7
#define MENU_PAD       3

static struct {
    struct menu_item items[MENU_MAX];
    int              count;
    int              hover;             /* item under the pointer, or -1   */
    void           (*chosen)(int index, void *context);
    void            *context;
} menu;

static int32_t menu_item_y(int index)
{
    int32_t y = popup.rect.y + MENU_PAD;
    for (int i = 0; i < index; i++)
        y += menu.items[i].label == NULL ? MENU_SEPARATOR : MENU_ROW;
    return y;
}

static int menu_item_at(int32_t x, int32_t y)
{
    if (!gfx_rect_contains(popup.rect, x, y))
        return -1;
    for (int i = 0; i < menu.count; i++) {
        int32_t top = menu_item_y(i);
        int32_t h = menu.items[i].label == NULL ? MENU_SEPARATOR : MENU_ROW;
        if (y >= top && y < top + h)
            return menu.items[i].label == NULL || menu.items[i].disabled ? -1 : i;
    }
    return -1;
}

static void menu_draw(struct gfx_surface *s)
{
    struct gfx_rect r = popup.rect;
    draw_popup_shadow(s, r, 0);
    gfx_fill_rect(s, r, gfx_rgb(0xF0, 0xF0, 0xF0));
    gfx_draw_rect(s, r, 1, gfx_rgb(0x97, 0x97, 0x97));
    /* The classic icon column on the left, set off by a line. */
    gfx_draw_vline(s, r.x + 28, r.y + 2, r.h - 4, gfx_rgb(0xE2, 0xE3, 0xE3));
    gfx_draw_vline(s, r.x + 29, r.y + 2, r.h - 4, gfx_rgb(0xFF, 0xFF, 0xFF));
    for (int i = 0; i < menu.count; i++) {
        int32_t y = menu_item_y(i);
        if (menu.items[i].label == NULL) {
            gfx_draw_hline(s, r.x + 30, y + 3, r.w - 33, gfx_rgb(0xE0, 0xE0, 0xE0));
            gfx_draw_hline(s, r.x + 30, y + 4, r.w - 33, gfx_rgb(0xFF, 0xFF, 0xFF));
            continue;
        }
        struct gfx_rect row = gfx_rect_make(r.x + MENU_PAD, y, r.w - 2 * MENU_PAD, MENU_ROW);
        if (i == menu.hover)
            draw_selection(s, row);
        struct gfx_rect text = gfx_rect_make(r.x + 34, y, r.w - 44, MENU_ROW);
        gfx_draw_text_in(s, menu.items[i].bold ? desktop.font_bold : desktop.font, text,
                         menu.items[i].label, GFX_ALIGN_LEFT,
                         menu.items[i].disabled ? gfx_rgb(0xA0, 0xA0, 0xA0) : TEXT_DARK);
    }
}

static void menu_choose(int index)
{
    void (*chosen)(int, void *) = menu.chosen;
    void *context = menu.context;
    popup_close();
    if (chosen != NULL && index >= 0)
        chosen(index, context);
}

static bool menu_pointer(const struct input_event *e)
{
    int hit = menu_item_at(e->x, e->y);
    if (hit != menu.hover) {
        menu.hover = hit;
        damage(popup.rect);
    }
    if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT) && hit >= 0)
        menu_choose(hit);
    return true;
}

static bool menu_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    int step = e->key == KEY_DOWN ? 1 : e->key == KEY_UP ? -1 : 0;
    if (step != 0) {
        int i = menu.hover;
        for (int tries = 0; tries < menu.count; tries++) {
            i = i < 0 ? (step > 0 ? 0 : menu.count - 1) : (i + step + menu.count) % menu.count;
            if (menu.items[i].label != NULL && !menu.items[i].disabled)
                break;
        }
        menu.hover = i;
        damage(popup.rect);
    } else if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        menu_choose(menu.hover);
    } else if (e->key == KEY_ESCAPE) {
        popup_close();
    }
    return true;
}

void menu_open(int32_t x, int32_t y, bool above, const struct menu_item *items, int count,
               void (*chosen)(int index, void *context), void *context)
{
    if (count > MENU_MAX)
        count = MENU_MAX;
    memset(&menu, 0, sizeof menu);
    menu.count = count;
    menu.hover = -1;
    menu.chosen = chosen;
    menu.context = context;
    int32_t width = 160, height = 2 * MENU_PAD;
    for (int i = 0; i < count; i++) {
        menu.items[i] = items[i];
        if (items[i].label == NULL) {
            height += MENU_SEPARATOR;
        } else {
            height += MENU_ROW;
            int32_t w = gfx_text_width(items[i].bold ? desktop.font_bold : desktop.font,
                                       items[i].label) + 34 + 24;
            if (w > width)
                width = w;
        }
    }
    if (above)
        y -= height;
    /* Keep it on the screen. */
    if (x + width > desktop.width)
        x = desktop.width - width;
    if (y + height > desktop.height)
        y = desktop.height - height;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    struct popup p = {
        .kind = POPUP_MENU,
        .rect = gfx_rect_make(x, y, width, height),
        .draw = menu_draw,
        .pointer = menu_pointer,
        .key = menu_key,
    };
    popup_open(&p);
}
