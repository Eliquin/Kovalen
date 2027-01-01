/*
 * securedraw.c - what the secure screen (secure.c, `login --secure`)
 * draws, from a plain view of its state: the curtain, the sign-in after
 * Ctrl+Alt+Del, the Lock / Sign out / Cancel menu and the "Signing
 * out..." line. secure.c keeps the state and talks to the kernel; this
 * file only draws, so `login --selftest` and the host check
 * (tests/host/login_test.c) draw the same pictures and compare them with
 * their golden numbers.
 *
 * THE LOOK (K1424, the rest of K580): the sign-in and the menu take their
 * colours from the login palette (login_palette_get), like the login
 * screen's own sign-in - so with the locked person's high contrast on
 * (LOGIN_SECURE_LOOK, which the curtain already follows) they are drawn
 * in High contrast black too: a black ground and no picture, white text,
 * a cyan accent with black on it, solid faces and the yellow ring. In the
 * normal look the pictures are exactly what secure.c drew before.
 *
 * NO VERSION (K1443; owner's direction, 1 January 2027): the secure
 * screen shows no version or commit anywhere - a locked machine doesn't
 * tell a passer-by what it runs. The login screen's corner (main.c) and
 * Settings > About still do. `login --selftest` checks the corner of
 * every stage is bare.
 */
#ifdef KUI_HOST                 /* the host test (tests/host/login_test.c) */
#include <stdio.h>
#include <string.h>
#else
#include "kovalen.h"
#endif
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "login.h"

#define AVATAR_R        48.0f
#define DOT_STEP        12

/* The fonts: looked up once (K1441: kept while the program runs). */
static const struct gfx_font *font, *font_hint, *font_large, *font_huge;

static void fonts(void)
{
    if (font != NULL)
        return;
    font = gfx_font_get(GFX_FONT_SANS, 13);
    font_hint = gfx_font_get(GFX_FONT_SANS, 16);    /* the line under the field */
    font_large = gfx_font_get(GFX_FONT_SANS, 20);
    font_huge = gfx_font_get(GFX_FONT_SANS, 28);
}

/* ------------------------------------------------------------ layout -- */

static int32_t centre_y(const struct login_secure_view *v)
{
    return v->height / 2;
}

struct gfx_rect login_secure_field_rect(const struct login_secure_view *v)
{
    return gfx_rect_make((v->width - LOGIN_SECURE_FIELD_W) / 2 + v->shake, centre_y(v) + 40,
                         LOGIN_SECURE_FIELD_W, LOGIN_SECURE_FIELD_H);
}

struct gfx_rect login_secure_go_rect(const struct login_secure_view *v)
{
    struct gfx_rect f = login_secure_field_rect(v);
    return gfx_rect_make(f.x + f.w - LOGIN_SECURE_FIELD_H, f.y, LOGIN_SECURE_FIELD_H,
                         LOGIN_SECURE_FIELD_H);
}

struct gfx_rect login_secure_item_rect(const struct login_secure_view *v, int i)
{
    int32_t top = centre_y(v) - (LOGIN_SECURE_ITEMS * (LOGIN_SECURE_MENU_H +
                                                       LOGIN_SECURE_MENU_GAP)) / 2 + 30;
    return gfx_rect_make((v->width - LOGIN_SECURE_MENU_W) / 2,
                         top + i * (LOGIN_SECURE_MENU_H + LOGIN_SECURE_MENU_GAP),
                         LOGIN_SECURE_MENU_W, LOGIN_SECURE_MENU_H);
}

int login_secure_item_at(const struct login_secure_view *v, int32_t x, int32_t y)
{
    for (int i = 0; i < LOGIN_SECURE_ITEMS; i++)
        if (gfx_rect_contains(login_secure_item_rect(v, i), x, y))
            return i;
    return -1;
}

/* The box the sign-in's moving parts cover: the field (with room for its
 * shake), the line under it and the randomness line under that. A
 * change of the typed dots, the wait, the caps warning or the message
 * redraws and sends only this (K1441). */
struct gfx_rect login_secure_sign_in_damage(const struct login_secure_view *v)
{
    fonts();
    struct login_secure_view still = *v;
    still.shake = 0;
    struct gfx_rect f = login_secure_field_rect(&still);
    int32_t hint = font_hint != NULL ? font_hint->line_height : 20;
    int32_t body = font != NULL ? font->line_height : 16;
    /* The randomness line: its text and bar (login_draw_randomness). */
    int32_t bottom = f.y + f.h + 14 + hint + 18 + body + 8 + 4 + 2;
    struct gfx_rect r = gfx_rect_make(0, f.y - 2, v->width, bottom - (f.y - 2));
    return gfx_rect_intersect(r, gfx_rect_make(0, 0, v->width, v->height));
}

/* The menu's changing part: its items and the line under them. */
struct gfx_rect login_secure_menu_damage(const struct login_secure_view *v)
{
    struct gfx_rect first = login_secure_item_rect(v, 0);
    struct gfx_rect last = login_secure_item_rect(v, LOGIN_SECURE_ITEMS - 1);
    struct gfx_rect r = gfx_rect_make(0, first.y - 2, v->width,
                                      last.y + last.h + 18 + 20 + 2 - (first.y - 2));
    return gfx_rect_intersect(r, gfx_rect_make(0, 0, v->width, v->height));
}

/* ------------------------------------------------------------ drawing -- */

static void draw_avatar(struct gfx_surface *s, const struct login_palette *p, int32_t cy,
                        const char *name)
{
    float cx = (float)s->width / 2.0f;
    gfx_fill_circle(s, cx, (float)cy, AVATAR_R, p->accent);
    gfx_draw_circle(s, cx, (float)cy, AVATAR_R, 2.0f, p->avatar_edge);
    char initial[2] = { name[0] != '\0' ? name[0] : '?', 0 };
    if (initial[0] >= 'a' && initial[0] <= 'z')
        initial[0] = (char)(initial[0] - 'a' + 'A');
    else if ((unsigned char)initial[0] >= 0x80)
        initial[0] = '?';               /* a name's first byte of UTF-8 */
    gfx_draw_text_in(s, font_huge, gfx_rect_make((int32_t)cx - 40, cy - 20, 80, 40), initial,
                     GFX_ALIGN_CENTER, p->on_accent);
}

static void draw_sign_in(struct gfx_surface *s, const struct login_backdrop *b,
                         const struct login_palette *p, const struct login_secure_view *v)
{
    login_draw_ground(s, b, p, true);
    draw_avatar(s, p, centre_y(v) - 72, v->name);
    gfx_draw_text_in(s, font_large, gfx_rect_make(0, centre_y(v) - 8, s->width, 28), v->name,
                     GFX_ALIGN_CENTER, p->text);

    struct gfx_rect f = login_secure_field_rect(v);
    gfx_fill_round_rect(s, f, LOGIN_SECURE_FIELD_H / 2, p->field);
    gfx_draw_round_rect(s, f, LOGIN_SECURE_FIELD_H / 2, p->high_contrast ? 2 : 1,
                        p->field_edge);
    struct gfx_rect text = gfx_rect_make(f.x + 18, f.y, f.w - 18 - LOGIN_SECURE_FIELD_H, f.h);
    if (v->checking) {
        gfx_draw_text_in(s, font, text, "Checking...", GFX_ALIGN_LEFT, p->text_dim);
    } else if (v->typed == 0) {
        gfx_draw_text_in(s, font, text, "Password", GFX_ALIGN_LEFT, p->text_dim);
        gfx_draw_vline(s, text.x, f.y + 10, f.h - 20, p->text);
    } else {
        /* Dots - and not even one per character beyond what fits. */
        size_t n = v->typed;
        int32_t max = (text.w - 6) / DOT_STEP;
        if ((int32_t)n > max)
            n = (size_t)max;
        for (size_t i = 0; i < n; i++)
            gfx_fill_circle(s, (float)text.x + 5.0f + (float)i * DOT_STEP,
                            (float)f.y + (float)f.h / 2.0f, 4.0f, p->text);
        gfx_draw_vline(s, text.x + (int32_t)n * DOT_STEP + 2, f.y + 10, f.h - 20, p->text);
    }
    bool can_go = v->typed > 0 && v->wait_s == 0;
    struct gfx_rect g = login_secure_go_rect(v);
    float gx = (float)g.x + (float)g.w / 2.0f, gy = (float)g.y + (float)g.h / 2.0f;
    gfx_fill_circle(s, gx, gy, 13.0f, can_go ? p->accent : p->off);
    uint32_t arrow = can_go ? p->on_accent : p->high_contrast ? p->window : p->text;
    gfx_draw_line_smooth(s, gx - 6.0f, gy, gx + 5.0f, gy, 1.9f, arrow);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy - 4.0f, 1.9f, arrow);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy + 4.0f, 1.9f, arrow);

    char line[96];
    const char *hint = v->message[0] != '\0' ? v->message : "Locked - type your password";
    bool alarm = v->message[0] != '\0';
    if (v->caps_lock && !v->checking) {
        /* First: it is why a right password fails (as at login, main.c). */
        if (v->message[0] != '\0')
            snprintf(line, sizeof line, "Caps Lock is on. %s", v->message);
        else
            strlcpy(line, "Caps Lock is on", sizeof line);
        hint = line;
        alarm = true;
    } else if (v->wait_s > 0) {
        if (v->message[0] != '\0')
            snprintf(line, sizeof line, "%s - try again in %lu s", v->message,
                     (unsigned long)v->wait_s);
        else
            snprintf(line, sizeof line, "Too many wrong passwords. Try again in %lu s.",
                     (unsigned long)v->wait_s);
        hint = line;
        alarm = true;
    }
    gfx_draw_text_in(s, font_hint, gfx_rect_make(0, f.y + f.h + 14, s->width,
                                                 font_hint->line_height),
                     hint, GFX_ALIGN_CENTER, alarm ? p->alarm : p->text_dim);
    /* While the random generator is not ready (randomness.c). */
    login_draw_randomness(s, s->width / 2, f.y + f.h + 14 + font_hint->line_height + 18,
                          LOGIN_SECURE_FIELD_W, font, &v->randomness, p);
}

static const char *const item_names[LOGIN_SECURE_ITEMS] = { "Lock", "Sign out", "Cancel" };

static void draw_menu(struct gfx_surface *s, const struct login_backdrop *b,
                      const struct login_palette *p, const struct login_secure_view *v)
{
    login_draw_ground(s, b, p, true);
    struct gfx_rect first = login_secure_item_rect(v, 0);
    draw_avatar(s, p, first.y - 110, v->name);
    gfx_draw_text_in(s, font_large, gfx_rect_make(0, first.y - 50, s->width, 28), v->name,
                     GFX_ALIGN_CENTER, p->text);
    for (int i = 0; i < LOGIN_SECURE_ITEMS; i++) {
        struct gfx_rect r = login_secure_item_rect(v, i);
        bool selected = i == v->selected, hot = selected || i == v->hover;
        uint32_t text = p->text;
        if (p->high_contrast) {
            /* Solid faces: the chosen one in the accent with black on
             * it and the yellow ring; the others black with a white
             * edge, the pointed-at one in the hover colour. */
            gfx_fill_round_rect(s, r, 6, selected ? p->accent : hot ? p->face_hot : p->face);
            gfx_draw_round_rect(s, r, 6, 2, selected ? p->ring : p->edge);
            if (selected)
                text = p->on_accent;
        } else {
            gfx_fill_round_rect(s, r, 6, selected ? gfx_rgba(255, 255, 255, 0x40)
                                         : hot ? p->pill_hot
                                               : gfx_rgba(255, 255, 255, 0x14));
            if (selected)
                gfx_draw_round_rect(s, r, 6, 1, p->ring);
        }
        gfx_draw_text_in(s, font_large, r, item_names[i], GFX_ALIGN_CENTER, text);
    }
    struct gfx_rect last = login_secure_item_rect(v, LOGIN_SECURE_ITEMS - 1);
    gfx_draw_text_in(s, font, gfx_rect_make(0, last.y + last.h + 18, s->width, 20),
                     v->message[0] != '\0' ? v->message : "Up and Down to choose, Enter to go",
                     GFX_ALIGN_CENTER, v->message[0] != '\0' ? p->alarm : p->text_dim);
}

void login_draw_secure(struct gfx_surface *s, const struct login_backdrop *b,
                       const struct login_secure_view *v, const struct login_curtain *curtain,
                       const struct login_face *face)
{
    fonts();
    struct login_palette p;
    login_palette_get(&p, v->high_contrast);
    switch (v->stage) {
    case LOGIN_SECURE_DRAW_CURTAIN:
        if (curtain != NULL && face != NULL)
            login_draw_curtain(s, b, curtain, face);
        else
            login_draw_ground(s, b, &p, true);
        break;
    case LOGIN_SECURE_DRAW_SIGN_IN:
        draw_sign_in(s, b, &p, v);
        break;
    case LOGIN_SECURE_DRAW_MENU:
        draw_menu(s, b, &p, v);
        break;
    case LOGIN_SECURE_DRAW_LEAVING:
    default:
        login_draw_ground(s, b, &p, true);
        gfx_draw_text_in(s, font_large, gfx_rect_make(0, centre_y(v) - 14, s->width, 28),
                         v->status, GFX_ALIGN_CENTER, p.text);
        break;
    }
}

/* The view secure.c's golden pictures are drawn from: Anna's sign-in with
 * three characters typed, or the menu on Sign out under the pointer. */
void login_secure_golden_view(struct login_secure_view *v, int32_t width, int32_t height,
                              int stage)
{
    memset(v, 0, sizeof *v);
    v->width = width;
    v->height = height;
    v->stage = stage;
    strlcpy(v->name, "anna", sizeof v->name);
    v->typed = 3;
    v->selected = 0;
    v->hover = 1;
    v->randomness.known = true;
    v->randomness.ready = true;
    v->randomness.bits = v->randomness.goal = 256;
    strlcpy(v->status, "Signing out...", sizeof v->status);
}
