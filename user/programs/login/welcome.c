/*
 * welcome.c - the login screen's first stage (owner, 25 December 2026):
 * the desktop picture - blurred, with the lock screen's face on it (the
 * day, the clock, the calendar: face.c; owner, 31 December 2026, which
 * replaced the sharp picture of 25 December) - a small "Log in" button
 * centred low, and in the
 * bottom-right corner a row of four items, as Windows 11's sign-in screen
 * has one, drawn with Kovalen's own icons (look/glyphs.c, the panel's):
 *
 *   KEYBOARD       the layout in use, by its short name ("US"). Its menu
 *                  lists the layouts the kernel knows (keyboard_layouts.h)
 *                  and switches through SYS_INPUT_CONFIG - whose rule is
 *                  the kernel's, not this screen's (main.c says it).
 *   NETWORK        the panel's icon for the link: wired, Wi-Fi bars, none.
 *                  Its menu only says how the network is: joining a Wi-Fi
 *                  network needs someone logged in (the kernel's rule).
 *   ACCESSIBILITY  a person in a ring (new: the panel has no such icon).
 *                  High contrast and the text size, for this login screen.
 *   POWER          the panel's power symbol: Restart, Shut down.
 *
 * Nothing else is drawn on this stage. Every item is a real control: it
 * has a name (login_item_name), the keys reach it (Tab, main.c), and the
 * whole stage reads as kui's meaning text (login_welcome_meaning), so a
 * screen reader or a test learns what is there without the pixels.
 *
 * All of it is a function of `struct login_welcome` alone - no system
 * calls, no state here - so main.c draws the live screen with it and the
 * host test (tests/host/login_test.c) and `login --selftest` draw fixed
 * views of it and compare the pictures with golden hashes.
 */
#ifdef KUI_HOST                 /* the host test (tests/host/login_test.c) */
#  include <stdio.h>
#  include <string.h>
#else
#  include "kovalen.h"
#endif
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "look/glyphs.h"
#include "keyboard_layouts.h"
#include "login.h"

/* The row (owner, 25 December 2026: the items about 25 % larger than
 * first drawn - 40 to 50 pixels - and the spacing with them). */
#define MARGIN      25          /* the row's distance from the corner (at 100 %) */
#define ITEM_H      50
#define ITEM_W      50
#define ITEM_GAP    5
#define GLYPH_SCALE 1.25f       /* the panel's glyphs, this much larger */
#define MENU_GAP    8           /* between the row and an open menu */
#define MENU_PAD    8
#define MENU_HEAD   30
#define MENU_ROW    34
#define MARK_X      18          /* a row's check mark or box, from its left */
#define TEXT_X      36          /* a row's words, from its left */

static const char *const menu_titles[] = {
    [LOGIN_MENU_KEYBOARD] = "Keyboard layout", [LOGIN_MENU_NETWORK] = "Network",
    [LOGIN_MENU_ACCESS] = "Accessibility",     [LOGIN_MENU_POWER] = "Power",
};

static int32_t px(const struct login_welcome *v, int32_t n)
{
    return login_px(v->text_size, n);
}

static void fonts(const struct login_welcome *v, struct login_fonts *f)
{
    login_fonts_get(f, v->text_size);
}

/* "us" -> "US": the short name the row shows. */
static void layout_short(const struct login_welcome *v, char *out, size_t size)
{
    size_t i = 0;
    for (; v->layout[i] != '\0' && i + 1 < size && i < LOGIN_LAYOUT_MAX; i++) {
        char c = v->layout[i];
        out[i] = c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
    }
    out[i] = '\0';
    if (i == 0)
        strlcpy(out, "?", size);
}

static const char *layout_description(const char *name)
{
    for (int i = 0; i < KEYBOARD_LAYOUT_COUNT; i++)
        if (strcmp(name, keyboard_layouts[i].name) == 0)
            return keyboard_layouts[i].description;
    return "unknown layout";
}

/* ------------------------------------------------------------ layout -- */

struct gfx_rect login_welcome_button(int32_t width, int32_t height, uint32_t text_size)
{
    /* Centred, low: on the waves of Glass Waves, well under its logo (a
     * quarter of the way down), and above the corner row. */
    int32_t w = login_px(text_size, LOGIN_BUTTON_W), h = login_px(text_size, LOGIN_BUTTON_H);
    int32_t centre = height - height / 5;
    /* ...and always clear above the row (a short screen, large text). */
    int32_t row_top = height - login_px(text_size, MARGIN) - login_px(text_size, ITEM_H);
    int32_t highest = row_top - login_px(text_size, 16) - (h + 1) / 2;
    if (centre > highest)
        centre = highest;
    return gfx_rect_make((width - w) / 2, centre - h / 2, w, h);
}

struct gfx_rect login_item_rect(const struct login_welcome *v, int item)
{
    if (item == LOGIN_ITEM_LOG_IN)
        return login_welcome_button(v->width, v->height, v->text_size);
    if (item < LOGIN_ITEM_KEYBOARD || item >= LOGIN_ITEMS)
        return gfx_rect_make(0, 0, 0, 0);
    struct login_fonts f;
    fonts(v, &f);
    char name[LOGIN_LAYOUT_MAX];
    layout_short(v, name, sizeof name);
    int32_t h = px(v, ITEM_H), y = v->height - px(v, MARGIN) - h;
    int32_t x = v->width - px(v, MARGIN);
    /* From the corner leftwards: power, accessibility, network, keyboard. */
    for (int i = LOGIN_ITEMS - 1; i >= LOGIN_ITEM_KEYBOARD; i--) {
        int32_t w = px(v, ITEM_W);
        if (i == LOGIN_ITEM_KEYBOARD) {
            int32_t tw = gfx_text_width(f.bold, name) + px(v, 20);
            if (tw > w)
                w = tw;
        }
        x -= w;
        if (i == item)
            return gfx_rect_make(x, y, w, h);
        x -= px(v, ITEM_GAP);
    }
    return gfx_rect_make(0, 0, 0, 0);
}

int login_item_at(const struct login_welcome *v, int32_t x, int32_t y)
{
    for (int i = 0; i < LOGIN_ITEMS; i++)
        if (gfx_rect_contains(login_item_rect(v, i), x, y))
            return i;
    return -1;
}

void login_network_words(const struct login_welcome *v, char *state, size_t state_size,
                         char *detail, size_t detail_size)
{
    detail[0] = '\0';
    switch (v->net.kind) {
    case LOGIN_NET_NONE:
        strlcpy(state, "No network adapter", state_size);
        break;
    case LOGIN_NET_UNPLUGGED:
        strlcpy(state, "Not connected", state_size);
        strlcpy(detail, "No network cable", detail_size);
        break;
    case LOGIN_NET_LINK_UP:
        strlcpy(state, "Connecting (wired)", state_size);
        strlcpy(detail, "Waiting for an address", detail_size);
        break;
    case LOGIN_NET_ONLINE: {
        strlcpy(state, "Connected (wired)", state_size);
        uint32_t a = v->net.ipv4;
        if (v->net.speed_mbps > 0)
            snprintf(detail, detail_size, "Address %u.%u.%u.%u, %u Mb/s", (a >> 24) & 255u,
                     (a >> 16) & 255u, (a >> 8) & 255u, a & 255u, v->net.speed_mbps);
        else
            snprintf(detail, detail_size, "Address %u.%u.%u.%u", (a >> 24) & 255u,
                     (a >> 16) & 255u, (a >> 8) & 255u, a & 255u);
        break;
    }
    case LOGIN_NET_WIFI: {
        /* A network's name is anyone's to choose, its bytes hostile:
         * shown and quoted only after gfx_text_safe (no bidi or invisible
         * characters, no bad UTF-8: K777). Each character can grow to 3
         * bytes (U+FFFD for one bad byte). */
        char ssid[sizeof v->net.ssid * 3], message[sizeof v->net.wifi_message * 3];
        gfx_text_safe(v->net.ssid, sizeof v->net.ssid, ssid, sizeof ssid);
        gfx_text_safe(v->net.wifi_message, sizeof v->net.wifi_message, message, sizeof message);
        if (v->net.wifi_connected && !v->net.wifi_busy) {
            snprintf(state, state_size, "Connected to %s (Wi-Fi)", ssid);
            snprintf(detail, detail_size, "Signal %u%%", v->net.quality > 100 ? 100u
                                                                           : v->net.quality);
        } else if (v->net.wifi_busy) {
            snprintf(state, state_size, "Connecting to %s (Wi-Fi)",
                     ssid[0] != '\0' ? ssid : "a network");
            strlcpy(detail, message, detail_size);
        } else {
            strlcpy(state, "Wi-Fi: not connected", state_size);
            strlcpy(detail, message, detail_size);
        }
        break;
    }
    }
}

void login_item_name(const struct login_welcome *v, int item, char *out, size_t size)
{
    char a[LOGIN_WORDS_MAX], b[LOGIN_WORDS_MAX], all[LOGIN_WORDS_MAX + 16];
    switch (item) {
    case LOGIN_ITEM_LOG_IN:
        strlcpy(out, LOGIN_BUTTON_TEXT, size);
        return;
    case LOGIN_ITEM_KEYBOARD:
        layout_short(v, a, sizeof a);
        snprintf(out, size, "Keyboard layout: %s, %s", a, layout_description(v->layout));
        return;
    case LOGIN_ITEM_NETWORK:
        login_network_words(v, a, sizeof a, b, sizeof b);
        /* Through gfx_text_safe once more: it never cuts a character in
         * two when `out` is short (snprintf would). */
        snprintf(all, sizeof all, "Network: %s", a);
        gfx_text_safe(all, sizeof all, out, size);
        return;
    case LOGIN_ITEM_ACCESS:
        strlcpy(out, "Accessibility", size);
        return;
    case LOGIN_ITEM_POWER:
        strlcpy(out, "Power", size);
        return;
    }
    out[0] = '\0';
}

/* ------------------------------------------------------------- menus -- */

int login_menu_rows(const struct login_welcome *v)
{
    switch (v->menu) {
    case LOGIN_MENU_KEYBOARD: return KEYBOARD_LAYOUT_COUNT;
    case LOGIN_MENU_ACCESS:   return LOGIN_ACCESS_ROWS;
    case LOGIN_MENU_POWER:    return LOGIN_POWER_ROWS;
    default:                  return 0;
    }
}

static int menu_item(const struct login_welcome *v)
{
    return v->menu == LOGIN_MENU_KEYBOARD ? LOGIN_ITEM_KEYBOARD
         : v->menu == LOGIN_MENU_NETWORK  ? LOGIN_ITEM_NETWORK
         : v->menu == LOGIN_MENU_ACCESS   ? LOGIN_ITEM_ACCESS
         : v->menu == LOGIN_MENU_POWER    ? LOGIN_ITEM_POWER : -1;
}

static int32_t menu_width(const struct login_welcome *v)
{
    switch (v->menu) {
    case LOGIN_MENU_KEYBOARD: return px(v, 300);
    case LOGIN_MENU_NETWORK:  return px(v, 300);
    case LOGIN_MENU_ACCESS:   return px(v, 240);
    default:                  return px(v, 220);
    }
}

/* The network menu's three lines; the message's two. */
static int32_t lines_height(const struct login_welcome *v, const struct login_fonts *f)
{
    int32_t h = 0;
    if (v->menu == LOGIN_MENU_NETWORK)
        h += f->body->line_height + 4 + 2 * (f->small->line_height + 4);
    if (v->message[0] != '\0')
        h += 2 * f->small->line_height + px(v, MENU_PAD);
    return h;
}

/* A menu row's height: MENU_ROW, or less when the menu would not fit
 * above its item (seven keyboard layouts at 640 x 480 with 150 % text,
 * K1449) - never below the words' line and a little room. */
static int32_t menu_row(const struct login_welcome *v, const struct login_fonts *f)
{
    int32_t row = px(v, MENU_ROW);
    int rows = login_menu_rows(v), item = menu_item(v);
    if (rows <= 0 || item < 0)
        return row;
    struct gfx_rect anchor = login_item_rect(v, item);
    int32_t room = anchor.y - px(v, MENU_GAP) - 2 * px(v, MENU_PAD) - px(v, MENU_HEAD) -
                   lines_height(v, f);
    int32_t fit = room / rows, least = f->body->line_height + 4;
    if (fit < row)
        row = fit > least ? fit : least;
    return row;
}

struct gfx_rect login_menu_rect(const struct login_welcome *v)
{
    int item = menu_item(v);
    if (item < 0)
        return gfx_rect_make(0, 0, 0, 0);
    struct login_fonts f;
    fonts(v, &f);
    struct gfx_rect anchor = login_item_rect(v, item);
    int32_t w = menu_width(v);
    int32_t h = 2 * px(v, MENU_PAD) + px(v, MENU_HEAD) + login_menu_rows(v) * menu_row(v, &f) +
                lines_height(v, &f);
    int32_t x = anchor.x + anchor.w - w, y = anchor.y - px(v, MENU_GAP) - h;
    if (x < px(v, MARGIN))
        x = px(v, MARGIN);
    if (y < 0)
        y = 0;
    return gfx_rect_make(x, y, w, h);
}

struct gfx_rect login_menu_row_rect(const struct login_welcome *v, int row)
{
    if (row < 0 || row >= login_menu_rows(v))
        return gfx_rect_make(0, 0, 0, 0);
    struct gfx_rect m = login_menu_rect(v);
    struct login_fonts f;
    fonts(v, &f);
    int32_t pad = px(v, MENU_PAD), h = menu_row(v, &f);
    return gfx_rect_make(m.x + pad, m.y + pad + px(v, MENU_HEAD) + row * h, m.w - 2 * pad, h);
}

int login_menu_row_at(const struct login_welcome *v, int32_t x, int32_t y)
{
    if (v->menu == LOGIN_MENU_NONE || !gfx_rect_contains(login_menu_rect(v), x, y))
        return -2;
    for (int i = 0; i < login_menu_rows(v); i++)
        if (gfx_rect_contains(login_menu_row_rect(v, i), x, y))
            return i;
    return -1;
}

void login_menu_row_text(const struct login_welcome *v, int row, char *out, size_t size)
{
    static const char *const access[] = { "High contrast", "Text size 100%", "Text size 125%",
                                          "Text size 150%" };
    static const char *const power[] = { "Restart", "Shut down" };
    out[0] = '\0';
    if (row < 0 || row >= login_menu_rows(v))
        return;
    if (v->menu == LOGIN_MENU_KEYBOARD) {
        char name[LOGIN_LAYOUT_MAX];
        size_t i = 0;
        for (; keyboard_layouts[row].name[i] != '\0' && i + 1 < sizeof name; i++) {
            char c = keyboard_layouts[row].name[i];
            name[i] = c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c;
        }
        name[i] = '\0';
        snprintf(out, size, "%s, %s", name, keyboard_layouts[row].description);
    } else if (v->menu == LOGIN_MENU_ACCESS) {
        strlcpy(out, access[row], size);
    } else if (v->menu == LOGIN_MENU_POWER) {
        strlcpy(out, power[row], size);
    }
}

bool login_menu_row_checked(const struct login_welcome *v, int row)
{
    if (row < 0 || row >= login_menu_rows(v))
        return false;
    if (v->menu == LOGIN_MENU_KEYBOARD)
        return strcmp(v->layout, keyboard_layouts[row].name) == 0;
    if (v->menu == LOGIN_MENU_ACCESS) {
        switch (row) {
        case LOGIN_ACCESS_HIGH_CONTRAST: return v->high_contrast;
        case LOGIN_ACCESS_TEXT_100:      return login_text_size(v->text_size) == 100;
        case LOGIN_ACCESS_TEXT_125:      return login_text_size(v->text_size) == 125;
        case LOGIN_ACCESS_TEXT_150:      return login_text_size(v->text_size) == 150;
        }
    }
    return false;
}

/* ----------------------------------------------------------- drawing -- */

static void draw_glyph(struct gfx_surface *s, const struct login_welcome *v,
                       const struct login_palette *p, int item, struct gfx_rect r)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float k = GLYPH_SCALE * (float)login_text_size(v->text_size) / 100.0f;
    switch (item) {
    case LOGIN_ITEM_KEYBOARD: {
        /* Its short name, as Windows 11 shows it: bold, 20 at 100 % (the
         * 16 of the button's words, 25 % larger, as the glyphs). */
        char name[LOGIN_LAYOUT_MAX];
        layout_short(v, name, sizeof name);
        const struct gfx_font *font = gfx_font_get(GFX_FONT_SANS_BOLD, px(v, 20));
        gfx_draw_text_in(s, font, r, name, GFX_ALIGN_CENTER, p->text);
        break;
    }
    case LOGIN_ITEM_NETWORK:
        if (v->net.kind == LOGIN_NET_WIFI)
            glyph_wifi(s, cx + k, cy + k, k, glyph_wifi_lit(v->net.wifi_connected, v->net.quality),
                       v->net.wifi_busy, v->net.wifi_failed, p->text, p->glyph_dim, p->cross);
        else
            glyph_wired(s, cx, cy + 0.5f * k, k,
                        v->net.kind == LOGIN_NET_ONLINE ? GLYPH_WIRED_ONLINE
                        : v->net.kind == LOGIN_NET_LINK_UP ? GLYPH_WIRED_LINK_UP
                                                           : GLYPH_WIRED_UNPLUGGED,
                        p->text, p->glyph_dim, p->cross);
        break;
    case LOGIN_ITEM_ACCESS:
        glyph_person(s, cx, cy, k, p->text);
        break;
    case LOGIN_ITEM_POWER:
        glyph_power(s, cx, cy + k, k, p->text);
        break;
    }
}

/* A row's mark: a box (high contrast), a round button (a text size), a
 * tick (the layout in use); the power rows have none. */
static void draw_mark(struct gfx_surface *s, const struct login_welcome *v, int row,
                      struct gfx_rect r, uint32_t color)
{
    bool on = login_menu_row_checked(v, row);
    float cx = (float)(r.x + px(v, MARK_X)), cy = (float)r.y + (float)r.h / 2.0f;
    if (v->menu == LOGIN_MENU_ACCESS && row == LOGIN_ACCESS_HIGH_CONTRAST) {
        struct gfx_rect box = gfx_rect_make((int32_t)cx - 7, (int32_t)cy - 7, 14, 14);
        gfx_draw_round_rect(s, box, 3, 1, color);
        if (on) {
            gfx_draw_line_smooth(s, cx - 4.0f, cy, cx - 1.0f, cy + 3.0f, 1.8f, color);
            gfx_draw_line_smooth(s, cx - 1.0f, cy + 3.0f, cx + 4.5f, cy - 3.5f, 1.8f, color);
        }
    } else if (v->menu == LOGIN_MENU_ACCESS) {
        gfx_draw_circle(s, cx, cy, 6.5f, 1.2f, color);
        if (on)
            gfx_fill_circle(s, cx, cy, 3.5f, color);
    } else if (v->menu == LOGIN_MENU_KEYBOARD && on) {
        gfx_draw_line_smooth(s, cx - 5.0f, cy, cx - 1.5f, cy + 3.5f, 1.8f, color);
        gfx_draw_line_smooth(s, cx - 1.5f, cy + 3.5f, cx + 5.5f, cy - 4.0f, 1.8f, color);
    }
}

static void draw_menu(struct gfx_surface *s, const struct login_welcome *v,
                      const struct login_palette *p, const struct login_fonts *f)
{
    struct gfx_rect m = login_menu_rect(v);
    if (gfx_rect_empty(m))
        return;
    int32_t pad = px(v, MENU_PAD);
    gfx_fill_round_rect(s, m, 8, p->flyout);
    gfx_draw_round_rect(s, m, 8, p->high_contrast ? 2 : 1, p->flyout_edge);
    gfx_draw_text_in(s, f->bold, gfx_rect_make(m.x + pad + 6, m.y + pad, m.w - 2 * pad - 6,
                                               px(v, MENU_HEAD)),
                     menu_titles[v->menu], GFX_ALIGN_LEFT, p->text);
    char text[128];
    for (int i = 0; i < login_menu_rows(v); i++) {
        struct gfx_rect r = login_menu_row_rect(v, i);
        bool hot = i == v->menu_hover || i == v->menu_focus;
        if (hot)
            gfx_fill_round_rect(s, r, 4, p->item_hot);
        if (i == v->menu_focus && v->ring)
            gfx_draw_round_rect(s, r, 4, 2, p->ring);
        uint32_t ink = hot ? p->item_hot_text : p->text;
        draw_mark(s, v, i, r, ink);
        login_menu_row_text(v, i, text, sizeof text);
        gfx_draw_text_in(s, f->body, gfx_rect_make(r.x + px(v, TEXT_X), r.y,
                                                   r.w - px(v, TEXT_X) - 4, r.h),
                         text, GFX_ALIGN_LEFT, ink);
    }
    int32_t y = m.y + pad + px(v, MENU_HEAD) + login_menu_rows(v) * menu_row(v, f);
    int32_t x = m.x + pad + 6, w = m.w - 2 * pad - 12;
    if (v->menu == LOGIN_MENU_NETWORK) {
        char state[LOGIN_WORDS_MAX], detail[LOGIN_WORDS_MAX];
        login_network_words(v, state, sizeof state, detail, sizeof detail);
        gfx_draw_text_in(s, f->body, gfx_rect_make(x, y, w, f->body->line_height), state,
                         GFX_ALIGN_LEFT, p->text);
        y += f->body->line_height + 4;
        gfx_draw_text_in(s, f->small, gfx_rect_make(x, y, w, f->small->line_height), detail,
                         GFX_ALIGN_LEFT, p->text_dim);
        y += f->small->line_height + 4;
        gfx_draw_text_in(s, f->small, gfx_rect_make(x, y, w, f->small->line_height),
                         "Networks can be changed after logging in", GFX_ALIGN_LEFT,
                         p->text_dim);
        y += f->small->line_height + 4;
    }
    if (v->message[0] != '\0')
        gfx_draw_text_wrapped(s, f->small, gfx_rect_make(x, y + pad / 2, w,
                                                         2 * f->small->line_height),
                              v->message, GFX_ALIGN_LEFT,
                              v->message_is_error ? p->alarm : p->text_dim);
}

/* The face for this view (face.c): the system's look - nobody's choices
 * are known here - in the screen's contrast and text size. */
void login_welcome_face(const struct login_welcome *v, struct login_face_look *l,
                        struct login_face *f)
{
    login_face_look_default(l, v->high_contrast, v->text_size);
    login_face_layout(l, v->time_known ? &v->time : NULL, v->width, v->height, f);
}

void login_draw_welcome(struct gfx_surface *s, const struct login_backdrop *b,
                        const struct login_welcome *v)
{
    struct login_palette p;
    struct login_fonts f;
    login_palette_get(&p, v->high_contrast);
    fonts(v, &f);
    /* The blurred picture, as the lock screen's curtain (owner, 31
     * December 2026: both screens blurred), and the face on it. */
    login_draw_ground(s, b, &p, true);
    struct login_face_look look;
    struct login_face face;
    login_welcome_face(v, &look, &face);
    if (v->time_known)
        login_draw_face(s, &face, &look, &v->time);
    login_draw_button(s, &p, f.bold, login_item_rect(v, LOGIN_ITEM_LOG_IN), LOGIN_BUTTON_TEXT,
                      v->hover == LOGIN_ITEM_LOG_IN,
                      v->ring && v->focus == LOGIN_ITEM_LOG_IN && v->menu == LOGIN_MENU_NONE);
    for (int i = LOGIN_ITEM_KEYBOARD; i < LOGIN_ITEMS; i++) {
        struct gfx_rect r = login_item_rect(v, i);
        bool open = menu_item(v) == i;
        /* No face at rest, as the panel's icons: a pill under the pointer
         * or while its menu is open. */
        if (v->hover == i || open)
            gfx_fill_round_rect(s, r, 6, p.pill_hot);
        if (p.high_contrast && (v->hover == i || open))
            gfx_draw_round_rect(s, r, 6, 1, p.edge);
        if (v->ring && v->focus == i && v->menu == LOGIN_MENU_NONE)
            login_draw_ring(s, &p, r);
        draw_glyph(s, v, &p, i, r);
    }
    draw_menu(s, v, &p, &f);
}

/* ------------------------------------------------------ meaning tree -- */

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

/* A name quoted as meaning.c quotes it: \" \\ and control bytes as \xNN,
 * at most 200 bytes, then "..." after the quote. */
static void add_name(struct out *o, const char *name)
{
    add(o, " name=\"");
    size_t i = 0;
    /* At most 200 bytes, finishing the character the 200th byte is in
     * (names are gfx_text_safe'd UTF-8: never cut one in two). */
    for (; name[i] != '\0' && (i < 200 || ((unsigned char)name[i] & 0xC0) == 0x80); i++) {
        unsigned char c = (unsigned char)name[i];
        char one[8];
        if (c == '"' || c == '\\') {
            one[0] = '\\';
            one[1] = (char)c;
            one[2] = '\0';
        } else if (c < 0x20 || c == 0x7F) {
            snprintf(one, sizeof one, "\\x%02X", c);
        } else {
            one[0] = (char)c;
            one[1] = '\0';
        }
        add(o, one);
    }
    add(o, "\"");
    if (name[i] != '\0')
        add(o, "...");
}

static void add_at(struct out *o, struct gfx_rect r)
{
    char at[64];
    snprintf(at, sizeof at, " at=%d,%d,%d,%d", (int)r.x, (int)r.y, (int)r.w, (int)r.h);
    add(o, at);
}

static void add_state(struct out *o, bool focused, bool hot, bool checked)
{
    if (!focused && !hot && !checked)
        return;
    add(o, " state=");
    bool first = true;
    const char *names[] = { "focused", "hot", "checked" };
    bool on[] = { focused, hot, checked };
    for (int i = 0; i < 3; i++) {
        if (!on[i])
            continue;
        if (!first)
            add(o, ",");
        add(o, names[i]);
        first = false;
    }
}

size_t login_welcome_meaning(const struct login_welcome *v, char *out, size_t size)
{
    struct out o = { out, size, 0 };
    int rows = login_menu_rows(v);
    struct login_face_look look;
    struct login_face face;
    login_welcome_face(v, &look, &face);
    int elements = 1 + LOGIN_ITEMS + (v->time_known ? login_face_elements(&face) : 0);
    if (v->menu != LOGIN_MENU_NONE)
        elements += 1 + rows + (v->menu == LOGIN_MENU_NETWORK ? 2 : 0) +
                    (v->message[0] != '\0' ? 1 : 0);
    char line[160];
    snprintf(line, sizeof line, "kui-meaning 1 elements=%d width=%d height=%d scale=100%s\n",
             elements, (int)v->width, (int)v->height, v->high_contrast ? " contrast=high" : "");
    add(&o, line);
    add(&o, "group");
    add_name(&o, "Log in to Kovalen");
    add_at(&o, gfx_rect_make(0, 0, v->width, v->height));
    add(&o, "\n");
    if (v->time_known) {
        char lines[1024];
        if (login_face_meaning(&face, &look, &v->time, "  ", lines, sizeof lines) < sizeof lines)
            add(&o, lines);
    }
    char name[160];
    for (int i = 0; i < LOGIN_ITEMS; i++) {
        add(&o, "  button");
        login_item_name(v, i, name, sizeof name);
        add_name(&o, name);
        add_state(&o, v->focus == i && v->menu == LOGIN_MENU_NONE, v->hover == i, false);
        add(&o, " actions=press,focus");
        add_at(&o, login_item_rect(v, i));
        add(&o, "\n");
    }
    if (v->menu != LOGIN_MENU_NONE) {
        add(&o, "  group");
        add_name(&o, menu_titles[v->menu]);
        add_at(&o, login_menu_rect(v));
        add(&o, "\n");
        for (int i = 0; i < rows; i++) {
            const char *role = v->menu == LOGIN_MENU_POWER ? "command"
                             : v->menu == LOGIN_MENU_ACCESS && i == LOGIN_ACCESS_HIGH_CONTRAST
                                 ? "checkbox" : "radio";
            add(&o, "    ");
            add(&o, role);
            login_menu_row_text(v, i, name, sizeof name);
            add_name(&o, name);
            add_state(&o, v->menu_focus == i, v->menu_hover == i, login_menu_row_checked(v, i));
            add(&o, " actions=press,focus");
            add_at(&o, login_menu_row_rect(v, i));
            add(&o, "\n");
        }
        if (v->menu == LOGIN_MENU_NETWORK) {
            char state[LOGIN_WORDS_MAX], detail[LOGIN_WORDS_MAX];
            login_network_words(v, state, sizeof state, detail, sizeof detail);
            add(&o, "    text");
            add_name(&o, state);
            add(&o, "\n    text");
            add_name(&o, detail);
            add(&o, "\n");
        }
        if (v->message[0] != '\0') {
            add(&o, "    text");
            add_name(&o, v->message);
            add(&o, "\n");
        }
    }
    if (size > 0)
        out[o.length < size ? o.length : size - 1] = '\0';
    return o.length;
}

void login_welcome_golden_view(struct login_welcome *v, int32_t width, int32_t height)
{
    memset(v, 0, sizeof *v);
    v->width = width;
    v->height = height;
    v->text_size = 100;
    v->focus = LOGIN_ITEM_LOG_IN;
    v->hover = v->menu_focus = v->menu_hover = -1;
    v->menu = LOGIN_MENU_NONE;
    strlcpy(v->layout, "us", sizeof v->layout);
    v->net.kind = LOGIN_NET_ONLINE;
    v->net.ipv4 = (10u << 24) | (0u << 16) | (2u << 8) | 15u;
    v->net.speed_mbps = 1000;
    v->time_known = true;
    login_face_golden_time(&v->time);
}

/* THE IN-MEMORY LINE (K1412 L4): the sign-in's bottom-left line when the
 * accounts are kept in memory, with the kernel's reason (LOGIN_INFO's
 * LOGIN_FLAG_DISK_*, from the system disk rule's refusals this boot) -
 * before, the refusals were only in the kernel log, and a person whose
 * accounts vanished at shutdown was never told why. The strongest reason
 * first: a twin or a swapped stick is something to act on. */
const char *login_memory_line(uint32_t flags)
{
    if (!(flags & LOGIN_FLAG_IN_MEMORY))
        return NULL;
    if (flags & LOGIN_FLAG_DISK_TWINS)
        return "Accounts are in memory only: two disks look like the one Kovalen started "
               "from. Remove the other stick and restart.";
    if (flags & LOGIN_FLAG_DISK_SWAPPED)
        return "Accounts are in memory only: this is not the system disk this boot "
               "started with. Put that one back, or restart.";
    if (flags & LOGIN_FLAG_DISK_UNKNOWN)
        return "Accounts are in memory only: Kovalen can't tell which disk it started "
               "from, so none holds them.";
    if (flags & LOGIN_FLAG_DISK_OUTSIDE)
        return "Accounts are in memory only: after a CD or DVD start, only a disk inside "
               "the computer may hold them.";
    if (flags & LOGIN_FLAG_DISK_ELSEWHERE)
        return "Accounts are in memory only: the FAT32 volumes here are not on the disk "
               "Kovalen started from.";
    return "No FAT32 disk: accounts and files are kept in memory until shutdown.";
}
