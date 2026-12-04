/*
 * dialog.c - the Terminal's Preferences, a dialog inside the window.
 *
 *     .-----------------------------------------------------------.
 *     |  Preferences                                              |
 *     |  Colours                                                  |
 *     |  [Pantheon] [Campbell] [One Half Dark] [Solarized Dark]   |  previews
 *     |  Text size                              [ 14 ] [ 16 ]      |
 *     |  Cursor                       [Block] [Bar] [Underline]   |
 *     |  Cursor blinks                                     (on)   |
 *     |  Scrollback (lines)      [1000] [2000] [5000] [10000]     |
 *     |  Bell flashes the window                           (on)   |
 *     |  Bell plays a sound                                (off)  |
 *     |  Copy text when it is selected                     (off)  |
 *     |  Right-click                    [Menu] [Copy & Paste]     |
 *     |                                                [ Close ]  |
 *     '-----------------------------------------------------------'
 *
 * Every change takes effect at once - in every tab - and is saved to
 * terminal.conf (app_apply_prefs in main.c); there is nothing to "apply".
 * Like the menu it lives inside the window, over the dimmed text, and
 * takes all input while open: Esc or Enter (or Close) closes it.
 *
 * The layout is made fresh for each frame as a list of controls, and the
 * pointer is tested against the same list - what is drawn is what is hit.
 */
#include "app.h"

#define BOX_W      560
#define ROW_H      38
#define MARGIN     22
#define CARD_W     118
#define CARD_H     62
#define MAX_CONTROLS 32

enum kind {
    CTRL_SCHEME, CTRL_FONT, CTRL_CURSOR, CTRL_BLINK, CTRL_SCROLLBACK, CTRL_FLASH, CTRL_SOUND,
    CTRL_COPY_SELECT, CTRL_RIGHT_CLICK, CTRL_CLOSE,
};

struct control {
    struct gfx_rect rect;
    enum kind kind;
    int       value;
    const char *label;              /* choices: the text in the pill        */
    bool      on;                   /* chosen / switched on                 */
    bool      off;                  /* can't be used                        */
};

static struct {
    bool           open;
    struct control controls[MAX_CONTROLS];
    int            count;
    int            hot, pressed;    /* control index, -1                    */
    struct gfx_rect box;
    /* The row labels, drawn at the left. */
    struct { int32_t y; const char *text; bool off; } labels[12];
    int            label_count;
} dlg;

bool dialog_is_open(void)
{
    return dlg.open;
}

void dialog_open(void)
{
    dlg.open = true;
    dlg.hot = dlg.pressed = -1;
    app.dirty_all = true;
}

void dialog_close(void)
{
    if (dlg.open) {
        dlg.open = false;
        app.dirty_all = true;
    }
}

/* ----------------------------------------------------------- layout -- */

static void add(struct gfx_rect r, enum kind kind, int value, const char *label, bool on,
                bool off)
{
    if (dlg.count < MAX_CONTROLS)
        dlg.controls[dlg.count++] = (struct control){ r, kind, value, label, on, off };
}

static void label(int32_t y, const char *text, bool off)
{
    if (dlg.label_count < (int)(sizeof dlg.labels / sizeof dlg.labels[0])) {
        dlg.labels[dlg.label_count].y = y;
        dlg.labels[dlg.label_count].text = text;
        dlg.labels[dlg.label_count].off = off;
        dlg.label_count++;
    }
}

/* A row of choices, right-aligned, each as wide as its label needs. */
static void choices(int32_t y, enum kind kind, const char *const *labels, const int *values,
                    int n, int current)
{
    int32_t right = dlg.box.x + dlg.box.w - MARGIN;
    const struct gfx_font *f = look_font(LOOK_FONT_BOLD);
    int32_t widths[8], total = 0;
    for (int i = 0; i < n && i < 8; i++) {
        widths[i] = gfx_text_width(f, labels[i]) + 24;
        if (widths[i] < 48)
            widths[i] = 48;
        total += widths[i] + 4;
    }
    int32_t x = right - total + 4;
    for (int i = 0; i < n && i < 8; i++) {
        add(gfx_rect_make(x, y + (ROW_H - 30) / 2, widths[i], 30), kind, values[i], labels[i],
            values[i] == current, false);
        x += widths[i] + 4;
    }
}

static void switch_row(int32_t y, enum kind kind, bool on, bool off)
{
    int32_t right = dlg.box.x + dlg.box.w - MARGIN;
    add(gfx_rect_make(right - 40, y + (ROW_H - 22) / 2, 40, 22), kind, 0, NULL, on, off);
}

static void layout(const struct gfx_surface *s)
{
    dlg.count = 0;
    dlg.label_count = 0;
    const struct prefs *p = &app.prefs;
    int32_t h = 64 + 24 + CARD_H + 30 + 8 * ROW_H + 20 + LOOK_BUTTON_H + MARGIN;
    int32_t w = BOX_W < s->width - 16 ? BOX_W : s->width - 16;
    if (h > s->height - 16)
        h = s->height - 16;
    dlg.box = gfx_rect_make((s->width - w) / 2, (s->height - h) / 2, w, h);
    int32_t y = dlg.box.y + 64;

    /* The schemes, as small previews. */
    label(y - 6, "Colours", false);
    y += 24;
    int32_t gap = (w - 2 * MARGIN - SCHEME_COUNT * CARD_W) / (SCHEME_COUNT - 1);
    if (gap < 4)
        gap = 4;
    int current = scheme_index(p->scheme);
    for (int i = 0; i < SCHEME_COUNT; i++)
        add(gfx_rect_make(dlg.box.x + MARGIN + i * (CARD_W + gap), y, CARD_W, CARD_H),
            CTRL_SCHEME, i, schemes[i].name, i == current, false);
    y += CARD_H + 30;

    static const char *const sizes[] = { "14", "16" };
    static const int size_values[] = { PREFS_FONT_SMALL, PREFS_FONT_LARGE };
    label(y, "Text size", false);
    choices(y, CTRL_FONT, sizes, size_values, 2, p->font_size);
    y += ROW_H;

    static const char *const shapes[] = { "Block", "Bar", "Underline" };
    static const int shape_values[] = { CURSOR_BLOCK, CURSOR_BAR, CURSOR_UNDERLINE };
    label(y, "Cursor", false);
    choices(y, CTRL_CURSOR, shapes, shape_values, 3, (int)p->cursor);
    y += ROW_H;

    label(y, "Cursor blinks", false);
    switch_row(y, CTRL_BLINK, p->cursor_blink, false);
    y += ROW_H;

    static const char *const lengths[] = { "1000", "2000", "5000", "10000" };
    static const int length_values[] = { 0, 1, 2, 3 };
    int length_index = 0;
    for (int i = 0; i < PREFS_SCROLLBACK_CHOICES; i++)
        if (prefs_scrollback_choices[i] == p->scrollback)
            length_index = i;
    label(y, "Scrollback (lines per tab)", false);
    choices(y, CTRL_SCROLLBACK, lengths, length_values, 4, length_index);
    y += ROW_H;

    label(y, "Bell flashes the window", false);
    switch_row(y, CTRL_FLASH, p->bell_flash, false);
    y += ROW_H;

    label(y, app.has_audio ? "Bell plays a sound" : "Bell plays a sound (no sound device)",
          !app.has_audio);
    switch_row(y, CTRL_SOUND, p->bell_sound && app.has_audio, !app.has_audio);
    y += ROW_H;

    label(y, "Copy text as soon as it is selected", false);
    switch_row(y, CTRL_COPY_SELECT, p->copy_on_select, false);
    y += ROW_H;

    static const char *const clicks[] = { "Menu", "Copy & Paste" };
    static const int click_values[] = { RIGHT_CLICK_MENU, RIGHT_CLICK_COPY_PASTE };
    label(y, "Right-click", false);
    choices(y, CTRL_RIGHT_CLICK, clicks, click_values, 2, (int)p->right_click);

    int32_t bw = look_button_width("Close");
    add(gfx_rect_make(dlg.box.x + w - MARGIN - bw, dlg.box.y + h - MARGIN - LOOK_BUTTON_H, bw,
                      LOOK_BUTTON_H), CTRL_CLOSE, 0, "Close", false, false);
}

/* ---------------------------------------------------------- drawing -- */

/* A scheme's preview: its background, a prompt and some coloured text. */
static void draw_card(struct gfx_surface *s, const struct control *c, unsigned flags)
{
    const struct scheme *sc = &schemes[c->value];
    struct gfx_rect r = c->rect;
    gfx_fill_round_rect(s, r, LOOK_RADIUS, 0xFF000000u | sc->background);
    if (c->on)
        gfx_draw_round_rect(s, r, LOOK_RADIUS, 2, LOOK_ACCENT);
    else if (flags & LOOK_HOT)
        gfx_draw_round_rect(s, r, LOOK_RADIUS, 1, LOOK_TEXT_3);
    else
        gfx_draw_round_rect(s, r, LOOK_RADIUS, 1, LOOK_CARD_BORDER);
    const struct gfx_font *mono = gfx_font_get(GFX_FONT_MONO, 14);
    int32_t x = r.x + 10, y = r.y + 8;
    x = gfx_draw_text(s, mono, x, y, "you", 0xFF000000u | sc->colors[10]);
    x = gfx_draw_text(s, mono, x, y, "> ", 0xFF000000u | sc->colors[10]);
    gfx_draw_text(s, mono, x, y, "ls", 0xFF000000u | sc->foreground);
    y += mono->line_height + 2;
    x = gfx_draw_text(s, mono, r.x + 10, y, "docs ", 0xFF000000u | sc->colors[12]);
    gfx_draw_text(s, mono, x, y, "a.txt", 0xFF000000u | sc->foreground);
    /* The bright colours (9-15), as little bars. */
    for (int i = 0; i < 7; i++)
        gfx_fill_rect(s, gfx_rect_make(r.x + 10 + i * 14, r.y + r.h - 12, 11, 5),
                      0xFF000000u | sc->colors[9 + i]);
    gfx_draw_text_in(s, look_font(c->on ? LOOK_FONT_BOLD : LOOK_FONT_SMALL),
                     gfx_rect_make(r.x - 6, r.y + r.h + 4, r.w + 12, 20), c->label,
                     GFX_ALIGN_CENTER, c->on ? LOOK_TEXT : LOOK_TEXT_2);
}

void dialog_draw(struct gfx_surface *s)
{
    if (!dlg.open)
        return;
    gfx_reset_clip(s);
    layout(s);
    look_dim(s, gfx_surface_rect(s));
    look_dialog(s, dlg.box, "Preferences");
    gfx_set_clip(s, dlg.box);
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    for (int i = 0; i < dlg.label_count; i++)
        gfx_draw_text_in(s, f, gfx_rect_make(dlg.box.x + MARGIN, dlg.labels[i].y, 260, ROW_H),
                         dlg.labels[i].text, GFX_ALIGN_LEFT,
                         dlg.labels[i].off ? LOOK_DISABLED : LOOK_TEXT);
    for (int i = 0; i < dlg.count; i++) {
        const struct control *c = &dlg.controls[i];
        unsigned flags = (i == dlg.hot ? LOOK_HOT : 0) | (i == dlg.pressed ? LOOK_DOWN : 0) |
                         (c->off ? LOOK_OFF : 0);
        switch (c->kind) {
        case CTRL_SCHEME:
            draw_card(s, c, flags);
            break;
        case CTRL_BLINK:
        case CTRL_FLASH:
        case CTRL_SOUND:
        case CTRL_COPY_SELECT:
            look_switch(s, c->rect.x + c->rect.w, c->rect.y + c->rect.h / 2, c->on, flags);
            break;
        case CTRL_CLOSE:
            look_button(s, c->rect, c->label, LOOK_BUTTON_PRIMARY, flags);
            break;
        default:
            look_tab(s, c->rect, c->label, flags | (c->on ? LOOK_ON : 0));
            break;
        }
    }
    gfx_reset_clip(s);
}

/* ------------------------------------------------------------- input -- */

static int control_at(int32_t x, int32_t y)
{
    for (int i = 0; i < dlg.count; i++)
        if (gfx_rect_contains(dlg.controls[i].rect, x, y))
            return i;
    return -1;
}

static void use(const struct control *c)
{
    if (c->off)
        return;
    struct prefs p = app.prefs;
    switch (c->kind) {
    case CTRL_SCHEME:
        strlcpy(p.scheme, schemes[c->value].id, sizeof p.scheme);
        break;
    case CTRL_FONT:
        p.font_size = c->value;
        break;
    case CTRL_CURSOR:
        p.cursor = (enum cursor_shape)c->value;
        break;
    case CTRL_BLINK:
        p.cursor_blink = !p.cursor_blink;
        break;
    case CTRL_SCROLLBACK:
        p.scrollback = prefs_scrollback_choices[c->value];
        break;
    case CTRL_FLASH:
        p.bell_flash = !p.bell_flash;
        break;
    case CTRL_SOUND:
        p.bell_sound = !p.bell_sound;
        break;
    case CTRL_COPY_SELECT:
        p.copy_on_select = !p.copy_on_select;
        break;
    case CTRL_RIGHT_CLICK:
        p.right_click = (enum right_click)c->value;
        break;
    case CTRL_CLOSE:
        dialog_close();
        return;
    }
    app_apply_prefs(&p);
    app.dirty_all = true;
}

void dialog_pointer(const struct input_event *e, int32_t x, int32_t y)
{
    layout(wm_window_surface(app.window));
    int i = control_at(x, y);
    if (i != dlg.hot) {
        dlg.hot = i;
        app.dirty_all = true;
    }
    uint32_t down = e->changed & e->buttons;
    uint32_t up = e->changed & ~e->buttons;
    if (down & BUTTON_LEFT) {
        dlg.pressed = i;
        app.dirty_all = true;
    }
    if (up & BUTTON_LEFT) {
        int pressed = dlg.pressed;
        dlg.pressed = -1;
        app.dirty_all = true;
        if (pressed >= 0 && pressed == i)
            use(&dlg.controls[i]);
    }
}

void dialog_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (e->key == KEY_ESCAPE || e->key == KEY_ENTER || e->key == KEY_KP_ENTER)
        dialog_close();
}
