/*
 * rootprompt.c - root's password on the secure screen: the picture
 * (audit 15 r3 F1, owner 31 December 2026: "Secure screen prompt", K1400).
 *
 * WHY HERE
 * A root dialog drawn by the desktop can be imitated pixel for pixel by
 * any full-screen program, and the password typed into the fake. So the
 * kernel shows root requests on its secure screen, the one Ctrl+Alt+Del
 * and the lock screen use (`login --secure`, started by the kernel as
 * `nobody`; secure.c): while it runs, no program's frame reaches the
 * screen and no key or click reaches a program. The person learns one
 * rule: root's password is only ever asked for on this screen, never in
 * a window.
 *
 * WHAT IT SHOWS (a card on the blurred desktop picture, in the person's
 * theme - dark, light, or High contrast black on plain black - and text
 * size, as the root dialog read them):
 *   - "Root's password is needed" and that this is the secure screen;
 *   - who asks, as the KERNEL names the program (never its own words): a
 *     system program by its name, marked "System program"; any other by
 *     its whole path, marked "Not a system program"; the title it gave,
 *     in brackets, as its words; an agent's program marked with the
 *     agent's name;
 *   - what for, as the kernel read the request: each line whole (a long
 *     one wraps, nothing is cut);
 *   - root's password field, LOCKED until the person presses
 *     Ctrl+Alt+Del on this screen (owner, 31 December 2026: "Require
 *     Ctrl Alt Del"; the kernel sees the key, no program can, so a
 *     program's copy of this card can never open its field - the press
 *     brings up the real secure screen), and the line under it (press
 *     Ctrl+Alt+Del, a wrong password, the wait after wrong tries, Caps
 *     Lock);
 *   - Cancel and the job's own word ("Install", "Run" ...).
 * Keyboard only works fully: Tab and Shift+Tab move between the field,
 * Cancel and the job's button (the focus ring shows where), Enter submits
 * or presses, Esc cancels.
 *
 * Everything is a function of `struct login_root_view` alone - no system
 * calls - so secure.c draws the live screen with it, and `login
 * --selftest` and tests/host/login_test.c draw fixed views and compare
 * them with golden hashes (LOGIN_GOLDEN_ROOT_*).
 */
#ifdef KUI_HOST                 /* the host test (tests/host/login_test.c) */
#  include <stdio.h>
#  include <string.h>
#else
#  include "kovalen.h"
#endif
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "kui/theme.h"
#include "login.h"

#define CARD_W      600         /* at 100 %                                */
#define CARD_PAD    28
#define CARD_RADIUS 8
#define GAP         10
#define FIELD_H     36
#define BUTTON_W    120
#define BUTTON_H    34
#define DOT_STEP    12

static int32_t px(const struct login_root_view *v, int32_t n)
{
    return login_px(v->text_size, n);
}

static uint32_t color(const struct login_root_view *v, enum kui_color_token t)
{
    return v->theme->color[t];
}

/* "settings (Settings)": the kernel's name, then the title the program
 * gave in brackets (its words). */
void login_root_who(const struct login_root_view *v, char *out, size_t size)
{
    if (v->title != NULL && v->title[0] != '\0' && strcmp(v->title, v->program) != 0)
        snprintf(out, size, "%s (%s)", v->program, v->title);
    else
        snprintf(out, size, "%s", v->program);
}

/* The mark under the name. */
static const char *mark_text(const struct login_root_view *v)
{
    return v->system ? "System program: part of Kovalen"
                     : "Not a system program: check the path before you allow it";
}

void login_root_layout(const struct login_root_view *v, struct login_root_layout *l)
{
    struct login_fonts f;
    login_fonts_get(&f, v->text_size);
    memset(l, 0, sizeof *l);
    int32_t w = px(v, CARD_W);
    if (w > v->width - 40)
        w = v->width - 40;
    if (w < 200)
        w = 200;
    int32_t pad = px(v, CARD_PAD), inner = w - 2 * pad, gap = px(v, GAP);
    char who[512];
    login_root_who(v, who, sizeof who);
    /* Heights, top to bottom (the card is then centred). */
    int32_t title_h = f.huge->line_height;
    int32_t note_h = gfx_text_wrapped_height(f.small, LOGIN_ROOT_NOTE, inner);
    int32_t label_h = f.small->line_height;
    int32_t box_pad = px(v, 10);
    /* The asker's path and title (its own words, partly) in a box of
     * their own, below the kernel's marks (second review N3): wrapped on a
     * space or '/', they can't form a line that reads as a mark. */
    int32_t who_h = gfx_text_wrapped_height(f.bold, who, inner - 2 * box_pad);
    int32_t mark_h = gfx_text_wrapped_height(f.small, mark_text(v), inner);
    int32_t agent_h = v->agent != NULL && v->agent[0] != '\0' ? f.small->line_height : 0;
    int32_t what_h = gfx_text_wrapped_height(f.body, v->what, inner - 2 * box_pad);
    int32_t field_h = px(v, FIELD_H), line_h = f.small->line_height;
    int32_t button_h = px(v, BUTTON_H);
    /* A new account's two fields (K1401), above root's. */
    int32_t new_h = v->new_account ? 2 * (label_h + field_h) + gap + gap * 2 : 0;
    int32_t h = pad + title_h + gap / 2 + note_h + gap * 2 + label_h + who_h + 2 * box_pad +
                gap / 2 + mark_h +
                agent_h + gap * 2 + label_h + what_h + 2 * box_pad + gap * 2 + new_h + label_h +
                field_h + gap / 2 + line_h + gap * 2 + button_h + pad;
    int32_t x = (v->width - w) / 2;
    int32_t bw = px(v, BUTTON_W);
    if (h > v->height - 20) {
        /* Doesn't fit (K1400 review F8): the short card. The kernel keeps
         * jobs to LOGIN_SECURE_ROOT_WHAT_ROWS rows, so this is a very
         * small screen or very wide text - never a field below the edge,
         * typed into blind. */
        l->too_long = true;
        int32_t message_h = gfx_text_wrapped_height(f.body, LOGIN_ROOT_TOO_LONG, inner);
        h = pad + title_h + gap / 2 + note_h + gap * 2 + message_h + gap * 2 + button_h + pad;
        int32_t y = (v->height - h) / 2;
        if (y < 10)
            y = 10;
        l->card = gfx_rect_make(x, y, w, h);
        int32_t cx = x + pad, cy = y + pad;
        l->title = gfx_rect_make(cx, cy, inner, title_h);
        cy += title_h + gap / 2;
        l->note = gfx_rect_make(cx, cy, inner, note_h);
        cy += note_h + gap * 2;
        l->what = gfx_rect_make(cx, cy, inner, message_h);
        cy += message_h + gap * 2;
        l->cancel = gfx_rect_make(x + w - pad - bw, cy, bw, button_h);
        return;
    }
    int32_t y = (v->height - h) / 2;
    if (y < 10)
        y = 10;
    l->card = gfx_rect_make(x, y, w, h);
    int32_t cx = x + pad, cy = y + pad;
    l->title = gfx_rect_make(cx, cy, inner, title_h);
    cy += title_h + gap / 2;
    l->note = gfx_rect_make(cx, cy, inner, note_h);
    cy += note_h + gap * 2;
    l->who_label = gfx_rect_make(cx, cy, inner, label_h);
    cy += label_h;
    l->mark = gfx_rect_make(cx, cy, inner, mark_h);
    cy += mark_h;
    l->agent = gfx_rect_make(cx, cy, inner, agent_h);
    cy += agent_h + gap / 2;
    l->who_box = gfx_rect_make(cx, cy, inner, who_h + 2 * box_pad);
    l->who = gfx_rect_make(cx + box_pad, cy + box_pad, inner - 2 * box_pad, who_h);
    cy += who_h + 2 * box_pad + gap * 2;
    l->what_label = gfx_rect_make(cx, cy, inner, label_h);
    cy += label_h;
    l->what_box = gfx_rect_make(cx, cy, inner, what_h + 2 * box_pad);
    l->what = gfx_rect_make(cx + box_pad, cy + box_pad, inner - 2 * box_pad, what_h);
    cy += what_h + 2 * box_pad + gap * 2;
    if (v->new_account) {
        l->new_label = gfx_rect_make(cx, cy, inner, label_h);
        cy += label_h;
        l->new_field = gfx_rect_make(cx, cy, inner, field_h);
        cy += field_h + gap;
        l->again_label = gfx_rect_make(cx, cy, inner, label_h);
        cy += label_h;
        l->again_field = gfx_rect_make(cx, cy, inner, field_h);
        cy += field_h + gap * 2;
    }
    l->field_label = gfx_rect_make(cx, cy, inner, label_h);
    cy += label_h;
    l->field = gfx_rect_make(cx, cy, inner, field_h);
    cy += field_h + gap / 2;
    l->line = gfx_rect_make(cx, cy, inner, line_h);
    cy += line_h + gap * 2;
    l->ok = gfx_rect_make(x + w - pad - bw, cy, bw, button_h);
    l->cancel = gfx_rect_make(l->ok.x - gap - bw, cy, bw, button_h);
}

int login_root_hit(const struct login_root_view *v, int32_t x, int32_t y)
{
    struct login_root_layout l;
    login_root_layout(v, &l);
    if (gfx_rect_contains(l.field, x, y))
        return LOGIN_ROOT_FIELD;
    if (gfx_rect_contains(l.new_field, x, y))
        return LOGIN_ROOT_NEW;
    if (gfx_rect_contains(l.again_field, x, y))
        return LOGIN_ROOT_AGAIN;
    if (gfx_rect_contains(l.cancel, x, y))
        return LOGIN_ROOT_CANCEL;
    if (gfx_rect_contains(l.ok, x, y))
        return LOGIN_ROOT_OK;
    return -1;
}

/* The line under the field: what went wrong, the wait, Caps Lock - or a
 * quiet hint. *alarm: drawn in the warning colour. */
void login_root_line(const struct login_root_view *v, char *out, size_t size, bool *alarm)
{
    *alarm = true;
    if (v->checking) {
        snprintf(out, size, "Checking...");
        *alarm = false;
    } else if (!v->attended && v->message[0] == '\0' && v->wait_s == 0 &&
               !(v->closes_s > 0 && v->closes_s <= 30)) {
        snprintf(out, size, "%s, or Esc to cancel", LOGIN_ROOT_PRESS);
        *alarm = false;
    } else if (v->caps_lock) {
        if (v->message[0] != '\0')
            snprintf(out, size, "Caps Lock is on. %s", v->message);
        else
            snprintf(out, size, "Caps Lock is on");
    } else if (v->wait_s > 0) {
        if (v->message[0] != '\0')
            snprintf(out, size, "%s - try again in %u s", v->message, (unsigned)v->wait_s);
        else
            snprintf(out, size, "Too many wrong passwords. Try again in %u s.",
                     (unsigned)v->wait_s);
    } else if (v->message[0] != '\0') {
        snprintf(out, size, "%s", v->message);
    } else if (v->closes_s > 0 && v->closes_s <= 30) {
        snprintf(out, size, "Not answered in %u s, this is cancelled", (unsigned)v->closes_s);
    } else {
        snprintf(out, size, "Enter to allow, Esc to cancel");
        *alarm = false;
    }
}

static void draw_ring(struct gfx_surface *s, const struct login_root_view *v, struct gfx_rect r)
{
    int32_t g = px(v, 3);
    gfx_draw_round_rect(s, gfx_rect_make(r.x - g, r.y - g, r.w + 2 * g, r.h + 2 * g),
                        px(v, 6) + g, 2, color(v, KUI_C_FOCUS_RING));
}

static void draw_button(struct gfx_surface *s, const struct login_root_view *v,
                        const struct gfx_font *font, struct gfx_rect r, const char *text,
                        bool primary, bool hot, bool focused)
{
    uint32_t face = primary ? color(v, hot ? KUI_C_ACCENT_HOVER : KUI_C_ACCENT)
                            : color(v, hot ? KUI_C_BUTTON_HOVER : KUI_C_BUTTON);
    gfx_fill_round_rect(s, r, px(v, 6), face);
    gfx_draw_round_rect(s, r, px(v, 6), v->high_contrast ? 2 : 1, color(v, KUI_C_CARD_BORDER));
    gfx_draw_text_in(s, font, r, text, GFX_ALIGN_CENTER,
                     color(v, primary ? KUI_C_ON_ACCENT : KUI_C_TEXT));
    if (focused && v->ring)
        draw_ring(s, v, r);
}

/* A password field: locked until Ctrl+Alt+Del (F1), then dots. */
static void draw_field(struct gfx_surface *s, const struct login_root_view *v,
                       const struct login_fonts *f, struct gfx_rect r, int which, size_t typed,
                       const char *placeholder)
{
    uint32_t text = color(v, KUI_C_TEXT);
    bool focus = v->attended && v->focus == which;
    gfx_fill_round_rect(s, r, px(v, 6), color(v, focus ? KUI_C_BOX_FOCUSED : KUI_C_FIELD));
    gfx_draw_round_rect(s, r, px(v, 6), v->high_contrast || focus ? 2 : 1,
                        color(v, focus ? KUI_C_ACCENT : KUI_C_FIELD_BORDER));
    struct gfx_rect inside = gfx_rect_make(r.x + px(v, 12), r.y, r.w - px(v, 24), r.h);
    if (!v->attended) {
        /* Locked until Ctrl+Alt+Del (F1): no caret, the key to press. */
        gfx_draw_text_in(s, f->body, inside, "Locked: press Ctrl+Alt+Del", GFX_ALIGN_LEFT,
                         color(v, KUI_C_TEXT_3));
    } else if (typed == 0) {
        gfx_draw_text_in(s, f->body, inside, placeholder, GFX_ALIGN_LEFT,
                         color(v, KUI_C_TEXT_3));
        if (focus)
            gfx_draw_vline(s, inside.x, r.y + px(v, 9), r.h - 2 * px(v, 9), text);
    } else {
        /* Dots - and not even one per character beyond what fits. */
        int32_t step = px(v, DOT_STEP);
        size_t n = typed, max = (size_t)((inside.w - step) / step);
        if (n > max)
            n = max;
        float cy = (float)r.y + (float)r.h / 2.0f;
        for (size_t i = 0; i < n; i++)
            gfx_fill_circle(s, (float)inside.x + (float)step / 2.0f + (float)i * (float)step, cy,
                            (float)px(v, 4), text);
        if (focus)
            gfx_draw_vline(s, inside.x + (int32_t)n * step + px(v, 2), r.y + px(v, 9),
                           r.h - 2 * px(v, 9), text);
    }
    if (focus && v->ring)
        draw_ring(s, v, r);
}

int login_root_next_focus(const struct login_root_view *v, int focus, bool back)
{
    static const int plain[] = { LOGIN_ROOT_FIELD, LOGIN_ROOT_CANCEL, LOGIN_ROOT_OK };
    static const int create[] = { LOGIN_ROOT_NEW, LOGIN_ROOT_AGAIN, LOGIN_ROOT_FIELD,
                                  LOGIN_ROOT_CANCEL, LOGIN_ROOT_OK };
    const int *order = v->new_account ? create : plain;
    int n = v->new_account ? 5 : 3, at = 0;
    for (int i = 0; i < n; i++)
        if (order[i] == focus)
            at = i;
    return order[(at + (back ? n - 1 : 1)) % n];
}

void login_draw_root(struct gfx_surface *s, const struct login_backdrop *b,
                     const struct login_root_view *v)
{
    struct login_fonts f;
    login_fonts_get(&f, v->text_size);
    struct login_root_layout l;
    login_root_layout(v, &l);
    /* The ground: the blurred picture (as the lock screen's sign-in), or
     * plain black in high contrast - nothing behind the text. */
    if (v->high_contrast)
        gfx_clear(s, color(v, KUI_C_WINDOW));
    else
        login_draw_backdrop(s, b, true);

    uint32_t text = color(v, KUI_C_TEXT), dim = color(v, KUI_C_TEXT_2);
    if (!v->high_contrast)
        gfx_fill_round_rect(s, gfx_rect_make(l.card.x + 2, l.card.y + 6, l.card.w, l.card.h),
                            px(v, CARD_RADIUS), color(v, KUI_C_DIALOG_SHADOW));
    gfx_fill_round_rect(s, l.card, px(v, CARD_RADIUS), color(v, KUI_C_DIALOG));
    gfx_draw_round_rect(s, l.card, px(v, CARD_RADIUS), v->high_contrast ? 2 : 1,
                        color(v, KUI_C_DIALOG_BORDER));

    gfx_draw_text_in(s, f.huge, l.title, "Root's password is needed", GFX_ALIGN_LEFT, text);
    gfx_draw_text_wrapped(s, f.small, l.note, LOGIN_ROOT_NOTE, GFX_ALIGN_LEFT, dim);
    if (l.too_long) {
        gfx_draw_text_wrapped(s, f.body, l.what, LOGIN_ROOT_TOO_LONG, GFX_ALIGN_LEFT,
                              color(v, KUI_C_WARNING));
        draw_button(s, v, f.body, l.cancel, "Cancel", true, v->hover == LOGIN_ROOT_CANCEL,
                    true);
        return;
    }

    gfx_draw_text_in(s, f.small, l.who_label, "Asked by", GFX_ALIGN_LEFT,
                     color(v, KUI_C_TEXT_3));
    char who[512];
    login_root_who(v, who, sizeof who);
    gfx_draw_text_wrapped(s, f.small, l.mark, mark_text(v), GFX_ALIGN_LEFT,
                          color(v, v->system ? KUI_C_GOOD : KUI_C_WARNING));
    if (l.agent.h > 0) {
        char line[96];
        snprintf(line, sizeof line, "An agent's program: %s", v->agent);
        gfx_draw_text_in(s, f.small, l.agent, line, GFX_ALIGN_LEFT, color(v, KUI_C_AGENT));
    }
    gfx_draw_round_rect(s, l.who_box, px(v, 6), v->high_contrast ? 2 : 1,
                        color(v, KUI_C_FIELD_BORDER));
    gfx_draw_text_wrapped(s, f.bold, l.who, who, GFX_ALIGN_LEFT, text);

    gfx_draw_text_in(s, f.small, l.what_label, "To do as root", GFX_ALIGN_LEFT,
                     color(v, KUI_C_TEXT_3));
    gfx_fill_round_rect(s, l.what_box, px(v, 6), color(v, KUI_C_TRACK));
    if (v->high_contrast)
        gfx_draw_round_rect(s, l.what_box, px(v, 6), 1, color(v, KUI_C_CARD_BORDER));
    gfx_draw_text_wrapped(s, f.body, l.what, v->what, GFX_ALIGN_LEFT, text);

    if (v->new_account) {
        gfx_draw_text_in(s, f.small, l.new_label, "The new account's password", GFX_ALIGN_LEFT,
                         color(v, KUI_C_TEXT_3));
        draw_field(s, v, &f, l.new_field, LOGIN_ROOT_NEW, v->typed_new, "New password");
        gfx_draw_text_in(s, f.small, l.again_label, "The same again", GFX_ALIGN_LEFT,
                         color(v, KUI_C_TEXT_3));
        draw_field(s, v, &f, l.again_field, LOGIN_ROOT_AGAIN, v->typed_again,
                   "The same again");
    }
    gfx_draw_text_in(s, f.small, l.field_label, "Root's password", GFX_ALIGN_LEFT,
                     color(v, KUI_C_TEXT_3));
    draw_field(s, v, &f, l.field, LOGIN_ROOT_FIELD, v->typed, "Password");
    char line[160];
    bool alarm;
    login_root_line(v, line, sizeof line, &alarm);
    gfx_draw_text_in(s, f.small, l.line, line, GFX_ALIGN_LEFT,
                     alarm ? color(v, KUI_C_DANGER) : color(v, KUI_C_TEXT_3));

    draw_button(s, v, f.body, l.cancel, "Cancel", false, v->hover == LOGIN_ROOT_CANCEL,
                v->focus == LOGIN_ROOT_CANCEL);
    draw_button(s, v, f.body, l.ok, v->action, true, v->hover == LOGIN_ROOT_OK,
                v->focus == LOGIN_ROOT_OK);
}

/* ------------------------------------------------- the meaning text -- */

struct out {
    char  *buffer;
    size_t size, length;
};

static void add(struct out *o, const char *text)
{
    size_t n = strlen(text);
    if (o->length < o->size) {
        size_t room = o->size - o->length;
        memcpy(o->buffer + o->length, text, n < room ? n : room);
    }
    o->length += n;
}

/* Quoted as kui's meaning text quotes: \" \\ and control bytes as \xNN. */
static void add_quoted(struct out *o, const char *key, const char *text)
{
    add(o, " ");
    add(o, key);
    add(o, "=\"");
    for (size_t i = 0; text[i] != '\0' && i < 2600; i++) {
        unsigned char c = (unsigned char)text[i];
        char one[8];
        if (c == '"' || c == '\\') {
            one[0] = '\\';
            one[1] = (char)c;
            one[2] = '\0';
        } else if (c < 0x20 || c == 0x7F) {
            snprintf(one, sizeof one, "\\x%02x", c);
        } else {
            one[0] = (char)c;
            one[1] = '\0';
        }
        add(o, one);
    }
    add(o, "\"");
}

static void add_at(struct out *o, struct gfx_rect r)
{
    char at[64];
    snprintf(at, sizeof at, " at=%d,%d,%d,%d", (int)r.x, (int)r.y, (int)r.w, (int)r.h);
    add(o, at);
}

size_t login_root_meaning(const struct login_root_view *v, char *out, size_t size)
{
    struct out o = { out, size, 0 };
    struct login_root_layout l;
    login_root_layout(v, &l);
    char line[160];
    snprintf(line, sizeof line, "kui-meaning 1 elements=%d width=%d height=%d scale=100%s\n",
             l.too_long ? 3 : v->new_account ? 8 : 6, (int)v->width, (int)v->height,
             v->high_contrast ? " contrast=high" : "");
    add(&o, line);
    add(&o, "dialog");
    add_quoted(&o, "name", "Root's password is needed (the secure screen)");
    add_at(&o, l.card);
    if (l.too_long) {
        add(&o, "\n  text");
        add_quoted(&o, "name", "Problem");
        add_quoted(&o, "value", LOGIN_ROOT_TOO_LONG);
        add_at(&o, l.what);
        add(&o, "\n  button");
        add_quoted(&o, "name", "Cancel");
        add(&o, " state=focused actions=press");
        add_at(&o, l.cancel);
        add(&o, "\n");
        if (size > 0)
            out[o.length < size ? o.length : size - 1] = '\0';
        return o.length;
    }
    add(&o, "\n  text");
    char who[512];
    login_root_who(v, who, sizeof who);
    add_quoted(&o, "name", "Asked by");
    add_quoted(&o, "value", who);
    add(&o, v->system ? " system=yes" : " system=no");
    if (v->agent != NULL && v->agent[0] != '\0')
        add_quoted(&o, "agent", v->agent);
    add_at(&o, l.who);
    add(&o, "\n  text");
    add_quoted(&o, "name", "To do as root");
    add_quoted(&o, "value", v->what);
    add_at(&o, l.what);
    if (v->new_account) {
        /* K1401: the new account's password, twice, on this screen. */
        static const char *const names[2] = { "The new account's password", "The same again" };
        const size_t typed[2] = { v->typed_new, v->typed_again };
        const int which[2] = { LOGIN_ROOT_NEW, LOGIN_ROOT_AGAIN };
        const struct gfx_rect at[2] = { l.new_field, l.again_field };
        for (int i = 0; i < 2; i++) {
            add(&o, "\n  password");
            add_quoted(&o, "name", names[i]);
            snprintf(line, sizeof line, " typed=%u", (unsigned)typed[i]);
            add(&o, line);
            if (!v->attended)
                add(&o, " state=locked");
            else if (v->focus == which[i])
                add(&o, " state=focused");
            if (v->attended)
                add(&o, " actions=type,submit");
            add_at(&o, at[i]);
        }
    }
    add(&o, "\n  password");
    add_quoted(&o, "name", "Root's password");
    snprintf(line, sizeof line, " typed=%u", (unsigned)v->typed);
    add(&o, line);
    if (!v->attended)
        add(&o, " state=locked");       /* until Ctrl+Alt+Del: no action */
    else if (v->focus == LOGIN_ROOT_FIELD)
        add(&o, " state=focused");
    if (!v->attended)
        add_quoted(&o, "hint", LOGIN_ROOT_PRESS);
    else
        add(&o, " actions=type,submit");
    add_at(&o, l.field);
    bool alarm;
    login_root_line(v, line, sizeof line, &alarm);
    add(&o, "\n  text");
    add_quoted(&o, "name", alarm ? "Problem" : "Hint");
    add_quoted(&o, "value", line);
    add_at(&o, l.line);
    add(&o, "\n  button");
    add_quoted(&o, "name", "Cancel");
    if (v->focus == LOGIN_ROOT_CANCEL)
        add(&o, " state=focused");
    add(&o, " actions=press");
    add_at(&o, l.cancel);
    add(&o, "\n  button");
    add_quoted(&o, "name", v->action);
    if (v->focus == LOGIN_ROOT_OK)
        add(&o, " state=focused");
    add(&o, " actions=press");
    add_at(&o, l.ok);
    add(&o, "\n");
    if (size > 0)
        out[o.length < size ? o.length : size - 1] = '\0';
    return o.length;
}

/* ------------------------------------------------------- arming -- */

void login_root_arm_start(struct login_root_arm *a, uint64_t now)
{
    if (a->armed_at == 0)
        a->armed_at = now + LOGIN_ROOT_ARM_MS;
}

bool login_root_arm_key(struct login_root_arm *a, uint64_t now, uint16_t key, uint16_t action)
{
    bool known = key < LOGIN_ROOT_ARM_KEYS;
    uint8_t bit = (uint8_t)(1u << (key % 8));
    if (action == 0) {                  /* a release: never typed, ends a hold */
        if (known)
            a->down[key / 8] &= (uint8_t)~bit;
        return false;
    }
    if (action == 2)                    /* a repeat: only of a press that counted */
        return known && (a->down[key / 8] & bit) != 0;
    /* A press: only once armed. A key held from before arrives as
     * repeats, never as a press, so it can't count until pressed anew. */
    if (a->armed_at == 0 || now < a->armed_at)
        return false;
    if (known)
        a->down[key / 8] |= bit;
    return true;
}

bool login_root_arm_button(struct login_root_arm *a, uint64_t now, bool down, bool up)
{
    bool armed = a->armed_at != 0 && now >= a->armed_at;
    if (down)
        a->button = armed;              /* a press counts only once armed */
    if (!up)
        return false;
    /* A release: a click only if its press counted - a button already
     * held when the card armed counts once let go and pressed anew, as
     * a key does (audit 16, R2-8). */
    bool counts = armed && a->button;
    a->button = false;
    return counts;
}

/* -------------------------------------------------- the golden view -- */

void login_root_golden_view(struct login_root_view *v, const struct kui_theme *theme,
                            bool high_contrast, int32_t width, int32_t height)
{
    memset(v, 0, sizeof *v);
    v->width = width;
    v->height = height;
    v->text_size = 100;
    v->high_contrast = high_contrast;
    v->theme = theme;
    v->program = "settings";
    v->title = "Settings";
    v->system = true;
    v->agent = "";
    v->what = "Remove the app \"paint\" (its data is kept)";
    v->action = "Remove";
    v->attended = true;
    v->typed = 5;
    v->focus = LOGIN_ROOT_FIELD;
    v->hover = -1;
    v->ring = true;
}
