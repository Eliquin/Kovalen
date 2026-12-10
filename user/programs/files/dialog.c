/*
 * dialog.c - modal boxes drawn inside the explorer's own window:
 * messages ("3 files couldn't be copied: ..."), questions ("Delete these
 * 12 files?") and name entry (New folder, Rename).
 *
 * WHY INSIDE THE WINDOW
 * A program on the desktop could open a second window for these, but
 * standalone (from the console) a program gets exactly one window - the
 * whole screen. Drawing the box over our own (dimmed) contents works the
 * same in both places, can't get lost behind another window, and needs
 * no memory to be allocated at the moment an "out of memory" message
 * has to be shown: all the state is the static `box` below.
 *
 * While a box is open it takes all keyboard and mouse input (that is
 * what "modal" means): Enter picks the first button, Esc the last, Tab
 * moves between the buttons.
 *
 * The look is the Settings app's "sheet": a dark rounded box over the
 * dimmed window, the title in semibold, the default button in the
 * accent colour - or red, for what can't be undone ("Delete").
 */
#include "files.h"

#define BOX_W        440
#define TITLE_H      44
#define PAD          22
#define BUTTON_W     96
#define BUTTON_H     30
#define BUTTON_GAP   8
#define FOOTER_H     (BUTTON_H + 2 * 16)
#define FIELD_H      30
#define MAX_BUTTONS  2

enum box_type { BOX_NONE, BOX_MESSAGE, BOX_ASK, BOX_INPUT };

static struct {
    enum box_type     type;
    unsigned          serial;           /* bumped by every open          */
    char              title[64];
    char              text[DIALOG_TEXT_MAX];
    char              buttons[MAX_BUTTONS][24];
    int               button_count;
    int               focus;            /* the button Enter picks        */
    int               hover, pressed;   /* -1: none                      */
    struct look_edit  field;            /* BOX_INPUT, on field_text      */
    char              field_text[FIELD_MAX];
    int32_t           field_scroll;
    char              error[200];       /* under the field               */
    bool              danger;           /* the first button is red       */
    dialog_done       done;
    struct gfx_rect   rect;             /* where it was drawn last       */
} box;

static void open_box(enum box_type type, const char *title, const char *text,
                     const char *first, const char *second, dialog_done done)
{
    unsigned serial = box.serial + 1;
    memset(&box, 0, sizeof box);
    box.serial = serial;
    box.type = type;
    strlcpy(box.title, title, sizeof box.title);
    strlcpy(box.text, text, sizeof box.text);
    strlcpy(box.buttons[0], first, sizeof box.buttons[0]);
    box.button_count = 1;
    if (second != NULL) {
        strlcpy(box.buttons[1], second, sizeof box.buttons[1]);
        box.button_count = 2;
    }
    box.hover = box.pressed = -1;
    box.done = done;
    invalidate(DIRTY_ALL);
}

void dialog_message(const char *title, const char *text)
{
    open_box(BOX_MESSAGE, title, text, "OK", NULL, NULL);
}

void dialog_ask(const char *title, const char *text, const char *yes, const char *no,
                dialog_done done)
{
    open_box(BOX_ASK, title, text, yes, no, done);
}

void dialog_ask_danger(const char *title, const char *text, const char *yes, const char *no,
                       dialog_done done)
{
    open_box(BOX_ASK, title, text, yes, no, done);
    box.danger = true;
}

void dialog_input(const char *title, const char *prompt, const char *initial,
                  size_t select_to, dialog_done done)
{
    open_box(BOX_INPUT, title, prompt, "OK", "Cancel", done);
    look_edit_init(&box.field, box.field_text, sizeof box.field_text, 0, initial);
    look_edit_select(&box.field, 0, select_to);
}

bool dialog_open(void)
{
    return box.type != BOX_NONE;
}

void dialog_set_error(const char *text)
{
    strlcpy(box.error, text != NULL ? text : "", sizeof box.error);
    invalidate(DIRTY_ALL);
}

static void close_box(void)
{
    box.type = BOX_NONE;
    invalidate(DIRTY_ALL);
}

/* The user picked button `b`. */
static void choose(int b)
{
    unsigned serial = box.serial;
    dialog_done done = box.done;
    bool close = true;
    if (done != NULL) {
        /* A copy of the text: `done` may open another box over this one. */
        char text[FIELD_MAX];
        strlcpy(text, box.field.text, sizeof text);
        close = done(b, text);
    }
    /* If `done` opened a new box, that one stays. */
    if (close && box.serial == serial)
        close_box();
}

/* ------------------------------------------------------------ layout -- */

struct box_layout {
    struct gfx_rect rect, title, text, field, error, buttons[MAX_BUTTONS];
};

static void compute(const struct gfx_surface *s, struct box_layout *l)
{
    int32_t w = BOX_W;
    if (w > s->width - 16)
        w = s->width - 16;
    if (w < 120)
        w = 120;
    int32_t text_w = w - 2 * PAD;
    int32_t text_h = gfx_text_wrapped_height(fonts.normal, box.text, text_w);
    /* Very long texts (a long list of failures) are cut to the window. */
    int32_t max_text = s->height - TITLE_H - FOOTER_H - PAD - 60;
    if (max_text < fonts.normal->line_height)
        max_text = fonts.normal->line_height;
    if (text_h > max_text)
        text_h = max_text;
    int32_t h = TITLE_H + 6 + text_h + PAD + FOOTER_H;
    if (box.type == BOX_INPUT)
        h += FIELD_H + 6 + fonts.small->line_height + 4;
    l->rect = gfx_rect_make((s->width - w) / 2, (s->height - h) / 2, w, h);
    if (l->rect.y < 0)
        l->rect.y = 0;
    struct gfx_rect r = l->rect;
    l->title = gfx_rect_make(r.x, r.y, r.w, TITLE_H);
    l->text = gfx_rect_make(r.x + PAD, r.y + TITLE_H + 6, text_w, text_h);
    int32_t y = l->text.y + text_h + PAD / 2;
    l->field = gfx_rect_make(r.x + PAD, y, text_w, FIELD_H);
    l->error = gfx_rect_make(r.x + PAD, y + FIELD_H + 4, text_w, fonts.small->line_height);
    /* The first button (OK, Yes) on the right, as in elementary OS. */
    for (int i = 0; i < box.button_count; i++)
        l->buttons[i] = gfx_rect_make(r.x + r.w - PAD - BUTTON_W - i * (BUTTON_W + BUTTON_GAP),
                                      r.y + r.h - FOOTER_H + 12, BUTTON_W, BUTTON_H);
}

/* ----------------------------------------------------------- drawing -- */

void dialog_draw(struct gfx_surface *s)
{
    if (box.type == BOX_NONE)
        return;
    struct box_layout l;
    compute(s, &l);
    box.rect = l.rect;
    gfx_reset_clip(s);
    /* Dim everything behind: the box is the only thing that answers. */
    gfx_fill_rect(s, gfx_surface_rect(s), gfx_rgba(0, 0, 0, 0x80));
    gfx_draw_shadow(s, l.rect, 12, 18, gfx_rgba(0, 0, 0, 0x90));
    gfx_fill_round_rect(s, l.rect, 12, gfx_rgb(0x30, 0x30, 0x32));
    gfx_draw_round_rect(s, l.rect, 12, 1, gfx_rgba(0x60, 0x60, 0x60, 0xA0));

    gfx_draw_text_in(s, fonts.medium, gfx_rect_make(l.title.x + PAD, l.title.y + 10,
                                                    l.title.w - 2 * PAD, l.title.h - 10),
                     box.title, GFX_ALIGN_LEFT, COLOR_TEXT);
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, gfx_rect_intersect(saved, l.text));
    gfx_draw_text_wrapped(s, fonts.normal, l.text, box.text, GFX_ALIGN_LEFT, COLOR_GREY_TEXT);
    s->clip = saved;

    if (box.type == BOX_INPUT) {
        field_draw(s, l.field, &box.field, &box.field_scroll, true);
        if (box.error[0] != '\0')
            gfx_draw_text_fit(s, fonts.small, l.error.x, l.error.y, box.error, l.error.w,
                              COLOR_ERROR);
    }
    for (int i = 0; i < box.button_count; i++) {
        bool hover = box.hover == i, pressed = box.pressed == i && box.hover == i;
        if (i == 0 && box.danger)
            draw_danger_button(s, l.buttons[i], box.buttons[i], hover, pressed);
        else
            draw_button(s, l.buttons[i], box.buttons[i], hover, pressed,
                        i == 0 && !box.danger, true);
        if (i == box.focus && box.focus != 0)
            gfx_draw_round_rect(s, gfx_rect_inset(l.buttons[i], 3), 9, 2,
                                gfx_rgba(0x2D, 0x7D, 0xD2, 0xD0));
    }
}

/* ------------------------------------------------------------- input -- */

void dialog_key(const struct input_event *e)
{
    if (e->type != INPUT_EVENT_KEY || e->action == KEY_ACTION_RELEASE)
        return;
    switch (e->key) {
    case KEY_ENTER:
    case KEY_KP_ENTER:
        /* In a text box Enter means OK; otherwise the focused button. */
        choose(box.type == BOX_INPUT ? 0 : box.focus);
        return;
    case KEY_ESCAPE:
        choose(box.button_count - 1);
        return;
    case KEY_TAB:
        if (box.type != BOX_INPUT) {
            box.focus = (box.focus + 1) % box.button_count;
            invalidate(DIRTY_ALL);
        }
        return;
    case KEY_LEFT:
    case KEY_RIGHT:
        if (box.type != BOX_INPUT) {
            box.focus = e->key == KEY_RIGHT ? 0 : box.button_count - 1;
            invalidate(DIRTY_ALL);
            return;
        }
        break;
    default:
        break;
    }
    if (box.type == BOX_INPUT && look_edit_key(&box.field, e)) {
        box.error[0] = '\0';
        invalidate(DIRTY_ALL);
    } else if (box.type == BOX_ASK && e->codepoint != 0 && !(e->modifiers & MOD_CTRL)) {
        /* Y / N, like Windows' underlined access keys. */
        char c = (char)(e->codepoint | 0x20);
        for (int i = 0; i < box.button_count; i++)
            if ((box.buttons[i][0] | 0x20) == c) {
                choose(i);
                return;
            }
    }
}

void dialog_pointer(const struct input_event *e)
{
    struct gfx_surface *s = wm_window_surface(ui.window);
    struct box_layout l;
    compute(s, &l);
    int hit = -1;
    for (int i = 0; i < box.button_count; i++)
        if (gfx_rect_contains(l.buttons[i], e->x, e->y))
            hit = i;
    if (hit != box.hover) {
        box.hover = hit;
        invalidate(DIRTY_ALL);
    }
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (down) {
        box.pressed = hit;
        if (box.type == BOX_INPUT && gfx_rect_contains(l.field, e->x, e->y)) {
            field_click(&box.field, box.field_scroll, field_inner(l.field), e->x, (e->modifiers & MOD_SHIFT) != 0);
            box.pressed = -2;           /* selecting text */
        }
        invalidate(DIRTY_ALL);
    } else if (up) {
        int pressed = box.pressed;
        box.pressed = -1;
        invalidate(DIRTY_ALL);
        if (pressed >= 0 && pressed == hit)
            choose(hit);
    } else if (box.pressed == -2 && (e->buttons & BUTTON_LEFT)) {
        field_click(&box.field, box.field_scroll, field_inner(l.field), e->x, true);       /* drag-select */
        invalidate(DIRTY_ALL);
    }
}
