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

void draw_chevron(struct gfx_surface *s, float cx, float cy, bool up, uint32_t color)
{
    float d = up ? -2.0f : 2.0f;
    gfx_draw_line_smooth(s, cx - 4.0f, cy - d, cx, cy + d, 1.5f, color);
    gfx_draw_line_smooth(s, cx, cy + d, cx + 4.0f, cy - d, 1.5f, color);
}

/* The Pantheon look (as ByteShell's dark theme): a near-black flyout,
 * hardly see-through, with a faint grey edge. */
void draw_flyout(struct gfx_surface *s, struct gfx_rect r, int32_t radius)
{
    gfx_fill_round_rect(s, r, radius, look.flyout);
    gfx_draw_round_rect(s, r, radius, 1, look.flyout_edge);
}

/* The faint white pill under the pointer on the panel and in flyouts. */
void draw_flat_hover(struct gfx_surface *s, struct gfx_rect r, int32_t radius, bool pressed)
{
    gfx_fill_round_rect(s, r, radius,
                        shell_state_face(shell_state_of(true, pressed), pressed ? 0x3A : 0x26));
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

/*
 * THE GLOW CACHE
 * The halo is twelve faint copies of the text, nudged around it: twelve
 * full text passes, every time a title bar is repainted. But a title
 * rarely changes, so the halo is drawn ONCE into a small transparent
 * surface and afterwards composited with a single blend. Premultiplied
 * "over" is associative, so blending the pre-drawn halo gives the same
 * pixels as drawing its passes straight onto the frame.
 *
 * A few entries (one per title on screen, roughly) are kept, the least
 * recently used one is replaced. A halo that is too big to keep, or a
 * failed allocation, just falls back to drawing the passes directly - the
 * cache can make painting faster, never wrong.
 */
#define GLOW_SPREAD        2                     /* halo reach, pixels    */
#define GLOW_CACHE_SLOTS   8
#define GLOW_TEXT_MAX      (WM_TITLE_MAX + 24)   /* a title + "(Not Responding)" */
#define GLOW_MAX_PIXELS    (2048 * 48)           /* 384 KiB per entry, at most */

/* The halo: the text in faint white, nudged around its position. */
static const int8_t glow_offsets[][2] = {
    { -1, -1 }, { 0, -1 }, { 1, -1 }, { -1, 0 }, { 1, 0 }, { -1, 1 }, { 0, 1 }, { 1, 1 },
    { -2, 0 }, { 2, 0 }, { 0, -2 }, { 0, 2 },
};

struct glow_entry {
    const struct gfx_font *font;        /* NULL: slot unused            */
    int32_t                w, h;        /* the text rectangle's size    */
    enum gfx_align         align;
    uint64_t               last_used;
    char                   text[GLOW_TEXT_MAX];
    struct gfx_surface     halo;        /* (w + 4) x (h + 4)            */
};

static struct glow_entry glow_cache[GLOW_CACHE_SLOTS];
static uint64_t          glow_clock;

/* Draw the halo passes for text in r onto s. */
static void draw_halo(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                      const char *text, enum gfx_align align)
{
    for (size_t i = 0; i < sizeof glow_offsets / sizeof glow_offsets[0]; i++) {
        struct gfx_rect shifted = r;
        shifted.x += glow_offsets[i][0];
        shifted.y += glow_offsets[i][1];
        gfx_draw_text_in(s, font, shifted, text, align,
                         gfx_rgba(255, 255, 255, i < 8 ? 0x58 : 0x28));
    }
}

/* The cached halo for this text, made if needed; NULL if it can't be. */
static const struct gfx_surface *cached_halo(const struct gfx_font *font, struct gfx_rect r,
                                             const char *text, enum gfx_align align)
{
    size_t length = strlen(text);
    int64_t pixels = (int64_t)(r.w + 2 * GLOW_SPREAD) * (r.h + 2 * GLOW_SPREAD);
    if (length >= GLOW_TEXT_MAX || pixels > GLOW_MAX_PIXELS)
        return NULL;

    struct glow_entry *victim = &glow_cache[0];
    for (size_t i = 0; i < GLOW_CACHE_SLOTS; i++) {
        struct glow_entry *e = &glow_cache[i];
        if (e->font == font && e->w == r.w && e->h == r.h && e->align == align &&
            strcmp(e->text, text) == 0) {
            e->last_used = ++glow_clock;
            return &e->halo;
        }
        if (e->font == NULL || (victim->font != NULL && e->last_used < victim->last_used))
            victim = e;
    }

    /* Not there: replace the least recently used entry. */
    if (victim->font != NULL)
        gfx_surface_free(&victim->halo);
    victim->font = NULL;
    if (gfx_surface_alloc(&victim->halo, r.w + 2 * GLOW_SPREAD, r.h + 2 * GLOW_SPREAD) != 0)
        return NULL;
    draw_halo(&victim->halo, font,
              gfx_rect_make(GLOW_SPREAD, GLOW_SPREAD, r.w, r.h), text, align);
    victim->font = font;
    victim->w = r.w;
    victim->h = r.h;
    victim->align = align;
    memcpy(victim->text, text, length + 1);
    victim->last_used = ++glow_clock;
    return &victim->halo;
}

void draw_text_glow(struct gfx_surface *s, const struct gfx_font *font, struct gfx_rect r,
                    const char *text, enum gfx_align align, uint32_t color)
{
    /* Skip everything when this repaint doesn't touch the text or its
     * halo at all - most repaints of a window are its contents, not its
     * title. (A positive inset GROWS the rectangle.) */
    if (gfx_rect_empty(gfx_rect_intersect(gfx_rect_inset(r, GLOW_SPREAD), s->clip)))
        return;
    const struct gfx_surface *halo = cached_halo(font, r, text, align);
    if (halo != NULL)
        gfx_blend(s, r.x - GLOW_SPREAD, r.y - GLOW_SPREAD, halo, gfx_surface_rect(halo), 255);
    else
        draw_halo(s, font, r, text, align);
    gfx_draw_text_in(s, font, r, text, align, color);
}

void draw_popup_shadow(struct gfx_surface *s, struct gfx_rect r, int32_t radius)
{
    struct gfx_rect shadow = r;
    shadow.y += 2;
    /* The theme's flyout shadow, a little lighter (dark: 0x80 -> 0x70). */
    uint32_t a = (look.flyout_shadow >> 24) * 7 / 8;
    gfx_draw_shadow(s, shadow, radius, 10, (look.flyout_shadow & 0x00FFFFFFu) | (a << 24));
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

/* Ctrl+V: insert the clipboard's text at the cursor - its first line
 * only (the box holds one), without control characters, and as much as
 * fits, cut at a character boundary. */
static void text_box_paste(struct text_box *t)
{
    size_t length;
    char *clip = clipboard_get_text(&length, NULL);
    if (clip == NULL)
        return;
    size_t room = TEXT_MAX - 1 - t->length, n = 0;
    while (n < length && clip[n] != '\n' && clip[n] != '\r')
        n++;
    /* Whole characters only: a UTF-8 character that doesn't fit entirely
     * is left out, never split. */
    char insert[TEXT_MAX];
    size_t m = 0;
    for (size_t i = 0; i < n;) {
        uint8_t c = (uint8_t)clip[i];
        size_t size = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        if (i + size > n)
            break;                          /* a character cut short */
        if (size == 1 && (c < 0x20 || c == 0x7F)) {
            if (c == '\t' && m < room)
                insert[m++] = ' ';
            i++;
            continue;
        }
        if (m + size > room)
            break;
        memcpy(insert + m, clip + i, size);
        m += size;
        i += size;
    }
    free(clip);
    memmove(t->text + t->cursor + m, t->text + t->cursor, t->length - t->cursor + 1);
    memcpy(t->text + t->cursor, insert, m);
    t->length += m;
    t->cursor += m;
}

bool text_box_key(struct text_box *t, const struct input_event *e)
{
    if (e->type != INPUT_EVENT_KEY || e->action == KEY_ACTION_RELEASE)
        return false;
    size_t old_cursor = t->cursor, old_length = t->length;
    bool ctrl = (e->modifiers & MOD_CTRL) && !(e->modifiers & MOD_LEFT_ALT);
    if (ctrl && e->key == KEY_V) {
        text_box_paste(t);
        return t->cursor != old_cursor || t->length != old_length;
    }
    if (ctrl && (e->key == KEY_C || e->key == KEY_X)) {
        if (t->length > 0 && clipboard_put_text(t->text, t->length) == 0 && e->key == KEY_X)
            text_box_clear(t);
        return t->length != old_length;
    }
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
    menu_close();
    popup_close();
    popup = *p;
    damage(popup_extent(popup.rect));
}

void popup_close(void)
{
    menu_close();                       /* a menu over it goes with it    */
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

/*
 * A menu is a layer of its own, over the pop-up that opened it (the
 * Start menu's power arrow, a launcher tile, the open-apps list) or over
 * nothing: the pop-up stays on screen under it. The menu takes the
 * pointer and the keyboard; Esc or a click outside closes only the menu.
 * Choosing an item closes both, then does it.
 */
static struct {
    bool             open;
    struct gfx_rect  rect;
    struct menu_item items[MENU_MAX];
    int              count;
    int              hover;             /* item under the pointer, or -1   */
    void           (*chosen)(int index, void *context);
    void            *context;
} menu;

static int32_t menu_item_y(int index)
{
    int32_t y = menu.rect.y + MENU_PAD;
    for (int i = 0; i < index; i++)
        y += menu.items[i].label == NULL ? MENU_SEPARATOR : MENU_ROW;
    return y;
}

static int menu_item_at(int32_t x, int32_t y)
{
    if (!gfx_rect_contains(menu.rect, x, y))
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
    struct gfx_rect r = menu.rect;
    if (desktop.layout == LAYOUT_PANTHEON) {
        /* Flat and dark, like the panel's other flyouts. */
        draw_popup_shadow(s, r, 8);
        draw_flyout(s, r, 8);
        for (int i = 0; i < menu.count; i++) {
            int32_t y = menu_item_y(i);
            if (menu.items[i].label == NULL) {
                gfx_draw_hline(s, r.x + 10, y + 3, r.w - 20, gfx_rgba(0x80, 0x80, 0x80, 0x60));
                continue;
            }
            struct gfx_rect row = gfx_rect_make(r.x + MENU_PAD + 1, y, r.w - 2 * MENU_PAD - 2,
                                                MENU_ROW);
            if (i == menu.hover)
                draw_flat_hover(s, row, 5, false);
            gfx_draw_text_in(s, menu.items[i].bold ? desktop.font_bold : desktop.font,
                             gfx_rect_make(r.x + 14, y, r.w - 24, MENU_ROW), menu.items[i].label,
                             GFX_ALIGN_LEFT,
                             menu.items[i].disabled && !menu.items[i].bold ? gfx_rgb(0x80, 0x80, 0x80)
                                                                           : FLAT_TEXT);
        }
        return;
    }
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
    menu_close();
    popup_close();
    if (chosen != NULL && index >= 0)
        chosen(index, context);
}

static bool menu_pointer(const struct input_event *e)
{
    int hit = menu_item_at(e->x, e->y);
    if (hit != menu.hover) {
        menu.hover = hit;
        damage(menu.rect);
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
        damage(menu.rect);
    } else if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        menu_choose(menu.hover);
    } else if (e->key == KEY_ESCAPE) {
        menu_close();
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
    menu.rect = gfx_rect_make(x, y, width, height);
    menu.open = true;
    damage(gfx_rect_make(x - 14, y - 14, width + 28, height + 28));
}

bool menu_is_open(void)
{
    return menu.open;
}

void menu_close(void)
{
    if (!menu.open)
        return;
    menu.open = false;
    struct gfx_rect r = menu.rect;
    damage(gfx_rect_make(r.x - 14, r.y - 14, r.w + 28, r.h + 28));
}

void menu_layer_draw(struct gfx_surface *s)
{
    if (menu.open)
        menu_draw(s);
}

bool menu_layer_pointer(const struct input_event *e)
{
    if (!menu.open)
        return false;
    if (gfx_rect_contains(menu.rect, e->x, e->y)) {
        menu_pointer(e);
        return true;
    }
    if (menu.hover >= 0) {
        menu.hover = -1;
        damage(menu.rect);
    }
    /* A press outside closes the menu and is used up: the pop-up under it
     * (or the window) doesn't also take it. */
    if ((e->changed & e->buttons) != 0)
        menu_close();
    return true;
}

bool menu_layer_key(const struct input_event *e)
{
    if (!menu.open)
        return false;
    menu_key(e);
    return true;
}
