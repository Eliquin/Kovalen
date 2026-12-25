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
#include "kui/kui.h"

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

#define MENU_ROW       28               /* kui's menu row (KUI_S_MENU_ROW)  */
#define MENU_SEPARATOR 9
#define MENU_PAD       4
#define MENU_TOOL      36               /* a tool button's square           */
#define MENU_TOOLBAR   45               /* the tool row, its line included  */
#define MENU_LEAD      38               /* the label's place after a leading
                                           column (icons, checks, dots)     */
#define MENU_PLAIN     14               /* ... and in a menu without one    */
#define MENU_GAP       2                /* between a menu and its submenu   */
#define MENU_POOL      (MENU_LEVELS * MENU_MAX + 64)

/*
 * A menu is a layer of its own, over the pop-up that opened it (the
 * Start menu's power arrow, a launcher tile, the open-apps list) or over
 * nothing: the pop-up stays on screen under it. The menu takes the
 * pointer and the keyboard; Esc or a click outside closes only the menu.
 * Choosing an item closes both, then does it.
 *
 * The right-click menus' redesign (the owner's, 25 December 2026): each
 * menu is as wide as its longest line (snug), items may carry a line
 * icon (a kui mark, so it follows the theme and high contrast) or an
 * app's picture, a shortcut and a submenu, and a menu may start with a
 * row of tool buttons (Cut, Copy, ...). Up to MENU_LEVELS open at once:
 * pointing at a submenu's item opens it beside the menu (flipped to the
 * left at the screen's edge); Right and Left do the same by keyboard, Up
 * from the first item reaches the tool row. The items are copied into
 * menu_pool at open, so a caller may build them on its stack.
 */
struct menu_level {
    struct gfx_rect rect;
    const struct menu_item *items;      /* in menu_pool                    */
    int     count;
    int     hover;                      /* the item pointed at or keyed to */
    int     parent;                     /* the item of the level above that
                                           opened this one                 */
    int32_t label_x;                    /* the labels' place in the row    */
};
static struct {
    bool              open;
    struct menu_level level[MENU_LEVELS];
    int               depth;            /* levels open: 1 .. MENU_LEVELS   */
    struct menu_tool  tools[MENU_TOOLS];
    int               tool_count;
    int               tool_hover;       /* the tool pointed at, or -1      */
    bool              on_tools;         /* the keys are on the tool row    */
    void            (*chosen)(int index, void *context);
    void             *context;
} menu;
static struct menu_item menu_pool[MENU_POOL];
static int menu_pool_used;

static bool menu_classic(void)
{
    return desktop.layout != LAYOUT_PANTHEON;
}

static int32_t menu_toolbar(int level)
{
    return level == 0 && menu.tool_count > 0 ? MENU_TOOLBAR : 0;
}

static bool menu_usable(const struct menu_item *it)
{
    return it->label != NULL && !it->disabled;
}

/* Copy `n` items (and their submenus, MENU_LEVELS deep at most) into the
 * pool; NULL when it is full. A submenu too deep, or that doesn't fit,
 * is dropped and its item disabled: the menu still opens, honestly. */
static const struct menu_item *menu_copy(const struct menu_item *src, int n, int depth)
{
    if (n > MENU_MAX)
        n = MENU_MAX;
    if (n <= 0 || menu_pool_used + n > MENU_POOL)
        return NULL;
    struct menu_item *dst = &menu_pool[menu_pool_used];
    menu_pool_used += n;
    memcpy(dst, src, (size_t)n * sizeof *dst);
    for (int i = 0; i < n; i++) {
        if (dst[i].sub == NULL || dst[i].sub_count <= 0)
            continue;
        const struct menu_item *sub = depth + 1 < MENU_LEVELS
                                    ? menu_copy(dst[i].sub, dst[i].sub_count, depth + 1) : NULL;
        if (sub == NULL) {
            program_log(LOG_PROBLEM, "desktop: the submenu of \"%s\" doesn't fit (%d levels, %d items at "
                      "most): left out", dst[i].label ? dst[i].label : "", MENU_LEVELS,
                      MENU_POOL);
            dst[i].disabled = true;
            dst[i].sub_count = 0;
        } else if (dst[i].sub_count > MENU_MAX) {
            dst[i].sub_count = MENU_MAX;
        }
        dst[i].sub = sub;
    }
    return dst;
}

static int32_t menu_item_y(int level, int index)
{
    const struct menu_level *L = &menu.level[level];
    int32_t y = L->rect.y + MENU_PAD + menu_toolbar(level);
    for (int i = 0; i < index; i++)
        y += L->items[i].label == NULL ? MENU_SEPARATOR : MENU_ROW;
    return y;
}

static const struct gfx_font *menu_font(const struct menu_item *it)
{
    return it->bold ? desktop.font_bold : desktop.font;
}

/* Lay out level `level` from its items at (x, y): snug, then kept on the
 * screen. `beside` is the rectangle it opens from (a submenu: it goes to
 * its right, or its left if there is no room), or NULL. */
static void menu_place(int level, int32_t x, int32_t y, bool above, const struct gfx_rect *beside)
{
    struct menu_level *L = &menu.level[level];
    bool lead = false, keys = false, sub = false;
    int32_t label_w = 0, keys_w = 0, height = 2 * MENU_PAD + menu_toolbar(level);
    for (int i = 0; i < L->count; i++) {
        const struct menu_item *it = &L->items[i];
        if (it->label == NULL) {
            height += MENU_SEPARATOR;
            continue;
        }
        height += MENU_ROW;
        lead |= it->mark != 0 || it->icon != NULL || it->checked || it->chosen;
        sub |= it->sub != NULL;
        int32_t w = gfx_text_width(menu_font(it), it->label);
        if (w > label_w)
            label_w = w;
        if (it->keys != NULL) {
            keys = true;
            w = gfx_text_width(desktop.font, it->keys);
            if (w > keys_w)
                keys_w = w;
        }
    }
    /* The classic look always has its icon column; the flat one only
     * when something is in it. */
    L->label_x = menu_classic() ? 34 : lead ? MENU_LEAD : MENU_PLAIN;
    int32_t width = L->label_x + label_w + (keys ? 28 + keys_w : 0) + (sub ? 22 : 0) + 14;
    if (level == 0 && menu.tool_count > 0 && width < menu.tool_count * MENU_TOOL + 16)
        width = menu.tool_count * MENU_TOOL + 16;
    if (width < 96)
        width = 96;
    if (beside != NULL) {
        x = beside->x + beside->w + MENU_GAP;
        if (x + width > desktop.width)
            x = beside->x - width - MENU_GAP;
    } else if (above) {
        y -= height;
    }
    if (x + width > desktop.width)
        x = desktop.width - width;
    if (y + height > desktop.height)
        y = desktop.height - height;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    L->rect = gfx_rect_make(x, y, width, height);
}

static void menu_damage(void)
{
    for (int l = 0; l < menu.depth; l++) {
        struct gfx_rect r = menu.level[l].rect;
        damage(gfx_rect_make(r.x - 14, r.y - 14, r.w + 28, r.h + 28));
    }
}

/* The tool row's buttons, across the top of level 0. */
static struct gfx_rect menu_tool_rect(int i)
{
    struct gfx_rect r = menu.level[0].rect;
    return gfx_rect_make(r.x + 8 + i * MENU_TOOL, r.y + MENU_PAD + 2, MENU_TOOL, MENU_TOOL);
}

/* The tooltip under a tool: its name, inside the menu's width. */
static struct gfx_rect menu_tip_rect(int i)
{
    struct gfx_rect t = menu_tool_rect(i), m = menu.level[0].rect;
    int32_t w = gfx_text_width(desktop.font, menu.tools[i].name ? menu.tools[i].name : "") + 16;
    int32_t x = t.x + t.w / 2 - w / 2;
    if (x + w > m.x + m.w - 4)
        x = m.x + m.w - 4 - w;
    if (x < m.x + 4)
        x = m.x + 4;
    return gfx_rect_make(x, t.y + t.h + 6, w, 24);
}

static void menu_draw_level(struct gfx_surface *s, int level)
{
    const struct menu_level *L = &menu.level[level];
    struct gfx_rect r = L->rect;
    bool classic = menu_classic();
    uint32_t text = classic ? TEXT_DARK : FLAT_TEXT;
    uint32_t dim = classic ? gfx_rgb(0xA0, 0xA0, 0xA0) : look.disabled;
    uint32_t quiet = classic ? gfx_rgb(0x6D, 0x6D, 0x6D) : FLAT_TEXT_DIM;
    if (classic) {
        draw_popup_shadow(s, r, 0);
        gfx_fill_rect(s, r, gfx_rgb(0xF0, 0xF0, 0xF0));
        gfx_draw_rect(s, r, 1, gfx_rgb(0x97, 0x97, 0x97));
        int32_t top = r.y + 2 + menu_toolbar(level);
        /* The classic icon column on the left, set off by a line. */
        gfx_draw_vline(s, r.x + 28, top, r.y + r.h - 2 - top, gfx_rgb(0xE2, 0xE3, 0xE3));
        gfx_draw_vline(s, r.x + 29, top, r.y + r.h - 2 - top, gfx_rgb(0xFF, 0xFF, 0xFF));
    } else {
        /* Flat, like the panel's other flyouts, in the person's theme. */
        draw_popup_shadow(s, r, 8);
        draw_flyout(s, r, 8);
    }
    if (level == 0 && menu.tool_count > 0) {
        for (int i = 0; i < menu.tool_count; i++) {
            struct gfx_rect t = menu_tool_rect(i);
            bool hot = i == menu.tool_hover && !menu.tools[i].disabled;
            if (hot && classic)
                draw_selection(s, t);
            else if (hot)
                draw_flat_hover(s, t, 6, false);
            kui_mark_draw(s, t, (enum kui_mark)menu.tools[i].mark,
                          menu.tools[i].disabled ? dim : text, 100);
        }
        int32_t y = r.y + MENU_PAD + MENU_TOOLBAR - 2;
        gfx_draw_hline(s, r.x + 1, y, r.w - 2,
                       classic ? gfx_rgb(0xE0, 0xE0, 0xE0) : shell_line(0x40));
    }
    for (int i = 0; i < L->count; i++) {
        const struct menu_item *it = &L->items[i];
        int32_t y = menu_item_y(level, i);
        if (it->label == NULL) {
            if (classic) {
                gfx_draw_hline(s, r.x + 30, y + 4, r.w - 33, gfx_rgb(0xE0, 0xE0, 0xE0));
                gfx_draw_hline(s, r.x + 30, y + 5, r.w - 33, gfx_rgb(0xFF, 0xFF, 0xFF));
            } else {
                gfx_draw_hline(s, r.x + 10, y + 4, r.w - 20, shell_line(0x40));
            }
            continue;
        }
        struct gfx_rect row = gfx_rect_make(r.x + MENU_PAD, y, r.w - 2 * MENU_PAD, MENU_ROW);
        bool open_sub = level + 1 < menu.depth && menu.level[level + 1].parent == i;
        if ((i == L->hover || open_sub) && menu_usable(it) && !(level == 0 && menu.on_tools)) {
            if (classic)
                draw_selection(s, row);
            else
                draw_flat_hover(s, row, 5, false);
        }
        uint32_t ink = it->disabled && !it->bold ? dim : text;
        struct gfx_rect lead = gfx_rect_make(r.x + (classic ? 4 : 8), y, 22, MENU_ROW);
        if (it->checked) {
            kui_mark_draw(s, lead, KUI_MARK_CHECK, ink, 100);
        } else if (it->chosen) {
            gfx_fill_circle(s, (float)lead.x + 11.0f, (float)y + MENU_ROW / 2.0f, 3.0f, ink);
        } else if (it->icon != NULL) {
            const struct app_icon *pic = icon_get(it->icon);
            if (pic != NULL)
                gfx_blend(s, lead.x + 3, y + (MENU_ROW - 16) / 2, &pic->small,
                          gfx_surface_rect(&pic->small), it->disabled ? 120 : 255);
        } else if (it->mark != 0) {
            kui_mark_draw(s, lead, (enum kui_mark)it->mark, ink, 100);
        }
        int32_t right = r.x + r.w - 12 - (it->sub != NULL || L->count == 0 ? 0 : 0);
        gfx_draw_text_in(s, menu_font(it), gfx_rect_make(r.x + L->label_x, y,
                                                         right - (r.x + L->label_x), MENU_ROW),
                         it->label, GFX_ALIGN_LEFT, ink);
        if (it->keys != NULL)
            gfx_draw_text_in(s, desktop.font, gfx_rect_make(r.x, y, r.w - 14, MENU_ROW),
                             it->keys, GFX_ALIGN_RIGHT, it->disabled ? dim : quiet);
        if (it->sub != NULL)
            kui_mark_draw(s, gfx_rect_make(r.x + r.w - 24, y + 9, 10, 10),
                          KUI_MARK_CHEVRON_RIGHT, it->disabled ? dim : quiet, 100);
    }
}

static void menu_draw(struct gfx_surface *s)
{
    for (int l = 0; l < menu.depth; l++)
        menu_draw_level(s, l);
    if (menu.tool_hover >= 0 && menu.tools[menu.tool_hover].name != NULL) {
        struct gfx_rect t = menu_tip_rect(menu.tool_hover);
        bool classic = menu_classic();
        gfx_fill_round_rect(s, t, classic ? 0 : 4,
                            classic ? gfx_rgb(0xFF, 0xFF, 0xE1) : look.flyout_edge);
        if (classic)
            gfx_draw_rect(s, t, 1, gfx_rgb(0x76, 0x76, 0x76));
        gfx_draw_text_in(s, desktop.font, t, menu.tools[menu.tool_hover].name, GFX_ALIGN_CENTER,
                         classic ? TEXT_DARK : FLAT_TEXT);
    }
}

/* Close the levels below `level` (it stays). */
static void menu_trim(int level)
{
    if (menu.depth > level + 1) {
        menu_damage();
        menu.depth = level + 1;
    }
}

/* Open item i's submenu of `level` as the next level; `keyed`: the keys
 * go into it (its first usable item). */
static void menu_open_sub(int level, int i, bool keyed)
{
    const struct menu_item *it = &menu.level[level].items[i];
    if (!menu_usable(it) || it->sub == NULL || level + 1 >= MENU_LEVELS)
        return;
    if (menu.depth > level + 1 && menu.level[level + 1].parent == i) {
        menu_trim(level + 1);
    } else {
        menu_trim(level);
        struct menu_level *S = &menu.level[level + 1];
        S->items = it->sub;
        S->count = it->sub_count;
        S->parent = i;
        S->hover = -1;
        struct gfx_rect from = menu.level[level].rect;
        from.y = menu_item_y(level, i) - MENU_PAD;
        menu_place(level + 1, 0, from.y, false, &from);
        menu.depth = level + 2;
    }
    if (keyed) {
        struct menu_level *S = &menu.level[level + 1];
        S->hover = -1;
        for (int k = 0; k < S->count; k++)
            if (menu_usable(&S->items[k])) {
                S->hover = k;
                break;
            }
    }
    menu_damage();
}

static void menu_choose_value(int value)
{
    void (*chosen)(int, void *) = menu.chosen;
    void *context = menu.context;
    menu_close();
    popup_close();
    if (chosen != NULL && value >= 0)
        chosen(value, context);
}

static void menu_choose(int level, int index)
{
    if (index < 0 || index >= menu.level[level].count)
        return;
    const struct menu_item *it = &menu.level[level].items[index];
    if (!menu_usable(it))
        return;
    if (it->sub != NULL) {
        menu_open_sub(level, index, true);
        return;
    }
    int value = it->id != 0 ? it->id : level == 0 ? index : -1;
    if (value < 0) {
        program_log(LOG_PROBLEM, "desktop: the menu item \"%s\" has no id: nothing done", it->label);
        menu_close();
        return;
    }
    menu_choose_value(value);
}

static void menu_choose_tool(int i)
{
    if (i < 0 || i >= menu.tool_count || menu.tools[i].disabled)
        return;
    menu_choose_value(menu.tools[i].id);
}

/* The level and item (or tool, as -1 - k) under (x, y); false if none. */
static bool menu_hit(int32_t x, int32_t y, int *level, int *item)
{
    for (int l = menu.depth - 1; l >= 0; l--) {
        const struct menu_level *L = &menu.level[l];
        if (!gfx_rect_contains(L->rect, x, y))
            continue;
        *level = l;
        *item = -1;
        if (l == 0)
            for (int k = 0; k < menu.tool_count; k++)
                if (gfx_rect_contains(menu_tool_rect(k), x, y)) {
                    *item = -1 - k;
                    return true;
                }
        for (int i = 0; i < L->count; i++) {
            int32_t top = menu_item_y(l, i);
            int32_t h = L->items[i].label == NULL ? MENU_SEPARATOR : MENU_ROW;
            if (y >= top && y < top + h) {
                *item = menu_usable(&L->items[i]) ? i : -1;
                break;
            }
        }
        if (*item == -1)
            *item = INT32_MIN;          /* in the menu, on nothing usable */
        return true;
    }
    return false;
}

static void menu_pointer(int level, int item, const struct input_event *e)
{
    int tool = item < 0 && item != INT32_MIN ? -1 - item : -1;
    if (tool != menu.tool_hover) {
        menu.tool_hover = tool;
        menu_damage();
    }
    if (tool >= 0) {
        menu.on_tools = false;
        if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT))
            menu_choose_tool(tool);
        return;
    }
    int i = item >= 0 ? item : -1;
    struct menu_level *L = &menu.level[level];
    if (i != L->hover || menu.on_tools) {
        menu.on_tools = false;
        L->hover = i;
        if (i >= 0 && L->items[i].sub != NULL)
            menu_open_sub(level, i, false);     /* pointing at it opens it */
        else if (i >= 0)
            menu_trim(level);                   /* another item: its submenu goes */
        menu_damage();
    }
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (i >= 0 && L->items[i].sub != NULL && pressed)
        menu_open_sub(level, i, false);
    else if (i >= 0 && L->items[i].sub == NULL && released)
        menu_choose(level, i);
}

/* The next usable item of `level` from `from` in direction `step`; -1
 * past the end (no wrapping past the tool row: Up from the first item
 * goes there). */
static int menu_next(int level, int from, int step)
{
    const struct menu_level *L = &menu.level[level];
    for (int i = from + step; i >= 0 && i < L->count; i += step)
        if (menu_usable(&L->items[i]))
            return i;
    return -1;
}

static void menu_tool_step(int step)
{
    int i = menu.tool_hover;
    for (int tries = 0; tries < menu.tool_count; tries++) {
        i = (i + step + menu.tool_count) % menu.tool_count;
        if (!menu.tools[i].disabled)
            break;
    }
    menu.tool_hover = i;
}

static bool menu_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    int level = menu.depth - 1;
    struct menu_level *L = &menu.level[level];
    if (menu.on_tools) {
        switch (e->key) {
        case KEY_LEFT:  menu_tool_step(-1); break;
        case KEY_RIGHT: menu_tool_step(1); break;
        case KEY_DOWN:
        case KEY_TAB:
            menu.on_tools = false;
            menu.tool_hover = -1;
            menu.level[0].hover = menu_next(0, -1, 1);
            break;
        case KEY_ENTER: case KEY_KP_ENTER: case KEY_SPACE:
            menu_choose_tool(menu.tool_hover);
            return true;
        case KEY_ESCAPE:
            menu_close();
            return true;
        default:
            break;
        }
        menu_damage();
        return true;
    }
    switch (e->key) {
    case KEY_DOWN:
    case KEY_UP: {
        int step = e->key == KEY_DOWN ? 1 : -1;
        int next = menu_next(level, L->hover < 0 && step < 0 ? L->count : L->hover, step);
        if (next >= 0) {
            L->hover = next;
            menu_trim(level);
        } else if (step < 0 && level == 0 && menu.tool_count > 0) {
            menu.on_tools = true;               /* Up from the top: the tools */
            menu.tool_hover = -1;
            menu_tool_step(1);
            L->hover = -1;
        } else if (L->hover < 0) {
            L->hover = menu_next(level, step > 0 ? -1 : L->count, step);
        }
        break;
    }
    case KEY_HOME:
        L->hover = menu_next(level, -1, 1);
        break;
    case KEY_END:
        L->hover = menu_next(level, L->count, -1);
        break;
    case KEY_RIGHT:
        if (L->hover >= 0 && L->items[L->hover].sub != NULL)
            menu_open_sub(level, L->hover, true);
        break;
    case KEY_LEFT:
        if (level > 0)
            menu_trim(level - 1);
        break;
    case KEY_ENTER: case KEY_KP_ENTER: case KEY_SPACE:
        menu_choose(level, L->hover);
        return true;
    case KEY_ESCAPE:
        if (level > 0)
            menu_trim(level - 1);               /* one level at a time */
        else
            menu_close();
        return true;
    default:
        break;
    }
    menu_damage();
    return true;
}

void menu_open_tools(int32_t x, int32_t y, bool above, const struct menu_tool *tools,
                     int tool_count, const struct menu_item *items, int count,
                     void (*chosen)(int index, void *context), void *context)
{
    if (menu.open)
        menu_close();
    memset(&menu, 0, sizeof menu);
    menu_pool_used = 0;
    if (tools == NULL || tool_count < 0)
        tool_count = 0;
    if (tool_count > MENU_TOOLS)
        tool_count = MENU_TOOLS;
    memcpy(menu.tools, tools, (size_t)tool_count * sizeof *tools);
    menu.tool_count = tool_count;
    menu.tool_hover = -1;
    menu.chosen = chosen;
    menu.context = context;
    const struct menu_item *copy = menu_copy(items, count, 0);
    if (copy == NULL && tool_count == 0)
        return;                         /* nothing to show */
    menu.level[0].items = copy;
    menu.level[0].count = copy == NULL ? 0 : count > MENU_MAX ? MENU_MAX : count;
    menu.level[0].hover = -1;
    menu.level[0].parent = -1;
    menu.depth = 1;
    menu_place(0, x, y, above, NULL);
    menu.open = true;
    menu_damage();
}

void menu_open(int32_t x, int32_t y, bool above, const struct menu_item *items, int count,
               void (*chosen)(int index, void *context), void *context)
{
    menu_open_tools(x, y, above, NULL, 0, items, count, chosen, context);
}

bool menu_is_open(void)
{
    return menu.open;
}

void menu_close(void)
{
    if (!menu.open)
        return;
    menu_damage();
    if (menu.tool_hover >= 0)
        damage(menu_tip_rect(menu.tool_hover));
    menu.open = false;
    menu.depth = 0;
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
    int level, item;
    if (menu_hit(e->x, e->y, &level, &item)) {
        if (menu.tool_hover >= 0)
            damage(menu_tip_rect(menu.tool_hover));
        menu_pointer(level, item, e);
        return true;
    }
    if (menu.tool_hover >= 0) {
        damage(menu_tip_rect(menu.tool_hover));
        menu.tool_hover = -1;
        menu_damage();
    }
    /* Off every level: the deepest's hover goes (its submenus stay open,
     * so the pointer can travel to one across a gap). */
    struct menu_level *L = &menu.level[menu.depth - 1];
    if (L->hover >= 0 && L->items[L->hover].sub == NULL) {
        L->hover = -1;
        menu_damage();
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

int menu_levels(struct gfx_rect *rects, int max)
{
    if (!menu.open)
        return -1;
    for (int l = 0; l < menu.depth && l < max; l++)
        rects[l] = menu.level[l].rect;
    return menu.depth;
}

bool menu_press(int level, int item)
{
    if (!menu.open || level < 0 || level >= menu.depth)
        return false;
    if (item < 0) {
        int k = -1 - item;
        if (level != 0 || k >= menu.tool_count || menu.tools[k].disabled)
            return false;
        menu_choose_tool(k);
        return true;
    }
    if (item >= menu.level[level].count || !menu_usable(&menu.level[level].items[item]))
        return false;
    menu.level[level].hover = item;
    menu_choose(level, item);
    return true;
}
