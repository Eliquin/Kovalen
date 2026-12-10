/*
 * login - the login screen.
 *
 * The session (src/session/session.c) starts it after the boot and after
 * every logout, as the account `nobody`: it can read the wallpaper and
 * its fonts, and touch nothing else. It asks for a name and a password
 * and hands them to the kernel (SYS_LOGIN, LOGIN_TRY) - which accepts
 * them only from THIS process, the one the session is waiting for. When
 * they are right it simply exits, and the session starts the desktop as
 * that person. The password never leaves this process except into that
 * one system call, and is wiped from memory right after.
 *
 *   Tab / Shift+Tab   next / previous field
 *   Enter             log in (in the name field: go to the password)
 *   Esc               clear the password
 *
 * A wrong password makes that name wait (1, 2, 4 ... 30 s), imposed by the
 * kernel (S10, src/security/throttle.c): a try during the wait is refused
 * at once. The screen asks the kernel how long (LOGIN_WAIT) and counts
 * down: "Try again in 8 s".
 *
 * ROOT'S FIRST LOGIN (S10): while root still has its built-in password,
 * the kernel answers a right "root" / "toor" with LOGIN_CHANGE_REQUIRED
 * instead of logging in. The screen then asks for a new password twice
 * and hands old and new to the kernel (LOGIN_CHANGE), which sets it and
 * logs in. The kernel - not this screen - refuses root's session until
 * that is done, so a broken or replaced login screen can't skip it.
 *
 * `login --secure` is the secure screen (secure.c): the kernel starts it
 * over the desktop for Ctrl+Alt+Del and while the session is locked.
 */
#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "security.h"
#include "login.h"

#define FIELD_MAX       128
#define CARD_W          380
#define CARD_H          332
#define FIELD_H         36
#define BUTTON_H        34
#define POWER_W         112

#define COLOR_TEXT      gfx_rgb(28, 31, 38)
#define COLOR_DIM       gfx_rgb(96, 104, 118)
#define COLOR_ERROR     gfx_rgb(196, 43, 28)
#define COLOR_ACCENT    gfx_rgb(38, 110, 200)
#define COLOR_FIELD     gfx_rgb(255, 255, 255)
#define COLOR_BORDER    gfx_rgb(190, 198, 210)

/* In CHANGE mode (root's forced change) the two fields are the new
 * password and the same again; the name and old password are kept. */
enum mode { MODE_LOGIN, MODE_CHANGE };
enum focus { FOCUS_NAME, FOCUS_PASSWORD };
enum target { T_NONE, T_NAME, T_PASSWORD, T_LOGIN, T_RESTART, T_SHUT_DOWN };

static struct wm_window *window;
static struct gfx_surface background;   /* wallpaper, darkened: drawn once */
static bool have_background;
static const struct gfx_font *font_title, *font_body, *font_small, *font_bold;
static struct gfx_surface user_icon;
static bool have_icon;

static char name[FIELD_MAX];
static char password[FIELD_MAX];
static enum mode mode = MODE_LOGIN;
static char old_password[FIELD_MAX];    /* MODE_CHANGE: what was typed     */
static char again[FIELD_MAX];           /* MODE_CHANGE: the second field   */
static uint64_t wait_until;             /* uptime: this name may be tried  */
static enum focus focus = FOCUS_NAME;
static enum target hover = T_NONE;
static char message[160];
static bool message_is_error;
static bool busy;
static struct login_info info;

static uint64_t waiting_ms(void);

/* ------------------------------------------------------------ layout -- */

static struct gfx_surface *surface(void)
{
    return wm_window_surface(window);
}

static struct gfx_rect card_rect(void)
{
    struct gfx_surface *s = surface();
    return gfx_rect_make((s->width - CARD_W) / 2, (s->height - CARD_H) / 2 - 20, CARD_W,
                         CARD_H);
}

static struct gfx_rect name_rect(void)
{
    struct gfx_rect c = card_rect();
    return gfx_rect_make(c.x + 32, c.y + 152, c.w - 64, FIELD_H);
}

static struct gfx_rect password_rect(void)
{
    struct gfx_rect r = name_rect();
    r.y += FIELD_H + 32;
    return r;
}

static struct gfx_rect login_rect(void)
{
    struct gfx_rect r = password_rect();
    return gfx_rect_make(r.x, r.y + FIELD_H + 18, r.w, BUTTON_H);
}

static struct gfx_rect power_rect(int i)
{
    struct gfx_surface *s = surface();
    return gfx_rect_make(s->width - (POWER_W + 16) * (2 - i), s->height - BUTTON_H - 16,
                         POWER_W, BUTTON_H);
}

static enum target target_at(int32_t x, int32_t y)
{
    if (gfx_rect_contains(name_rect(), x, y)) return T_NAME;
    if (gfx_rect_contains(password_rect(), x, y)) return T_PASSWORD;
    if (gfx_rect_contains(login_rect(), x, y)) return T_LOGIN;
    if (gfx_rect_contains(power_rect(0), x, y)) return T_RESTART;
    if (gfx_rect_contains(power_rect(1), x, y)) return T_SHUT_DOWN;
    return T_NONE;
}

/* ---------------------------------------------------------- drawing -- */

/* A wallpaper covering a `width` x `height` picture, darkened by
 * `shade` (alpha). Also used by the secure screen (secure.c). */
bool login_load_wallpaper(struct gfx_surface *out, const char *path, int32_t width,
                          int32_t height, uint8_t shade)
{
    if (gfx_surface_alloc(out, width, height) < 0)
        return false;
    struct gfx_rect all = gfx_surface_rect(out);
    gfx_fill_gradient(out, all, gfx_rgb(0x1B, 0x5A, 0x9C), gfx_rgb(0x0A, 0x24, 0x48),
                      GFX_VERTICAL);
    struct gfx_surface image;
    if (gfx_image_load(path, &image, NULL) == 0 ||
        gfx_image_load(DEFAULT_WALLPAPER, &image, NULL) == 0) {
        /* Cover the screen, cropped to its shape. */
        struct gfx_rect src = gfx_surface_rect(&image);
        int64_t lhs = (int64_t)image.width * height;
        int64_t rhs = (int64_t)image.height * width;
        if (lhs > rhs) {
            int32_t w = (int32_t)(rhs / height);
            src = gfx_rect_make((image.width - w) / 2, 0, w, image.height);
        } else if (lhs < rhs) {
            int32_t h = (int32_t)(lhs / width);
            src = gfx_rect_make(0, (image.height - h) / 2, image.width, h);
        }
        if (src.w > 0 && src.h > 0)
            gfx_blit_scaled(out, all, &image, src, GFX_SCALE_SMOOTH);
        gfx_surface_free(&image);
    }
    if (shade != 0)
        gfx_fill_rect(out, all, gfx_rgba(0, 0, 0, shade));
    return true;
}

static void paint_background(void)
{
    struct gfx_surface *s = surface();
    if (have_background)
        gfx_surface_free(&background);
    have_background = login_load_wallpaper(&background, LOGIN_WALLPAPER, s->width, s->height,
                                           90);
}

static void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *text, bool primary,
                        bool hot)
{
    uint32_t fill = primary ? (hot ? gfx_rgb(52, 128, 220) : COLOR_ACCENT)
                            : (hot ? gfx_rgba(255, 255, 255, 70) : gfx_rgba(255, 255, 255, 40));
    gfx_fill_round_rect(s, r, 6, fill);
    if (!primary)
        gfx_draw_round_rect(s, r, 6, 1, gfx_rgba(255, 255, 255, 110));
    gfx_draw_text_in(s, font_bold, r, text, GFX_ALIGN_CENTER, gfx_rgb(255, 255, 255));
}

static void draw_field(struct gfx_surface *s, struct gfx_rect r, const char *label,
                       const char *text, bool secret, bool focused)
{
    gfx_draw_text_in(s, font_small, gfx_rect_make(r.x + 2, r.y - 21, r.w, 18), label,
                     GFX_ALIGN_LEFT, COLOR_DIM);
    gfx_fill_round_rect(s, r, 5, COLOR_FIELD);
    gfx_draw_round_rect(s, r, 5, focused ? 2 : 1, focused ? COLOR_ACCENT : COLOR_BORDER);
    char shown[FIELD_MAX * 3 + 1];
    if (secret) {
        /* A dot per character (the bullet, U+2022, if the font has it). */
        bool bullet = gfx_font_has(font_body, 0x2022);
        size_t n = 0, count = strlen(text);
        for (size_t i = 0; i < count && n + 3 < sizeof shown; i++) {
            if (bullet) {
                n += gfx_utf8_encode(0x2022, shown + n);
            } else {
                shown[n++] = '*';
            }
        }
        shown[n] = '\0';
    } else {
        strlcpy(shown, text, sizeof shown);
    }
    int32_t top = r.y + (r.h - font_body->line_height) / 2;
    int32_t room = r.w - 24;
    /* Too long to fit: show the end (where the typing is). */
    const char *start = shown;
    while (*start && gfx_text_width(font_body, start) > room)
        start++;
    while ((*start & 0xC0) == 0x80)
        start++;
    int32_t end_x = gfx_draw_text(s, font_body, r.x + 12, top, start, COLOR_TEXT);
    if (focused && !busy)
        gfx_fill_rect(s, gfx_rect_make(end_x + 1, r.y + 9, 2, r.h - 18), COLOR_TEXT);
}

static void draw(void)
{
    struct gfx_surface *s = surface();
    if (have_background)
        gfx_blit(s, 0, 0, &background, gfx_surface_rect(&background));
    else
        gfx_clear(s, gfx_rgb(0x12, 0x3C, 0x6E));

    struct gfx_rect c = card_rect();
    gfx_draw_shadow(s, c, 12, 24, gfx_rgba(0, 0, 0, 120));
    gfx_fill_round_rect(s, c, 12, gfx_rgba(246, 248, 251, 245));

    /* The picture and the title. */
    int32_t icon = 56;
    struct gfx_rect pic = gfx_rect_make(c.x + (c.w - icon) / 2, c.y + 22, icon, icon);
    gfx_fill_circle(s, pic.x + icon / 2.0f, pic.y + icon / 2.0f, icon / 2.0f + 4,
                    gfx_rgb(222, 230, 242));
    if (have_icon)
        gfx_blit_scaled(s, pic, &user_icon, gfx_surface_rect(&user_icon),
                        GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    char title[64], button[48];
    uint64_t left = waiting_ms();
    if (mode == MODE_CHANGE) {
        snprintf(title, sizeof title, "New password for %s", name);
        draw_field(s, name_rect(), "New password (at least 4 characters)", password, true,
                   focus == FOCUS_NAME);
        draw_field(s, password_rect(), "The same again", again, true, focus == FOCUS_PASSWORD);
    } else {
        strlcpy(title, "Welcome to Kovalen", sizeof title);
        draw_field(s, name_rect(), "User name", name, false, focus == FOCUS_NAME);
        draw_field(s, password_rect(), "Password", password, true, focus == FOCUS_PASSWORD);
    }
    gfx_draw_text_in(s, font_title, gfx_rect_make(c.x, c.y + 88, c.w, 32), title,
                     GFX_ALIGN_CENTER, COLOR_TEXT);
    if (busy)
        strlcpy(button, "Checking...", sizeof button);
    else if (left > 0)
        snprintf(button, sizeof button, "Try again in %lu s", (unsigned long)((left + 999) / 1000));
    else
        strlcpy(button, mode == MODE_CHANGE ? "Change and log in" : "Log in", sizeof button);
    draw_button(s, login_rect(), button, true, hover == T_LOGIN && left == 0);

    /* The message under the card, or a hint. */
    const char *text = message;
    uint32_t color = message_is_error ? gfx_rgb(255, 170, 160) : gfx_rgb(235, 240, 248);
    char hint[160];
    if (text[0] == '\0' && mode == MODE_LOGIN && (info.flags & LOGIN_FLAG_MUST_CHANGE)) {
        strlcpy(hint, "First time? Log in as root with the password toor; you will "
                      "choose a new one.", sizeof hint);
        text = hint;
    } else if (text[0] == '\0' && mode == MODE_LOGIN && (info.flags & LOGIN_FLAG_DEFAULT_ROOT)) {
        strlcpy(hint, "root still has its built-in password (test boot).", sizeof hint);
        text = hint;
    } else if (text[0] == '\0' && mode == MODE_LOGIN && (info.flags & LOGIN_FLAG_RECOVERY_KEY)) {
        strlcpy(hint, "root's password is still the recovery key: after logging in, choose "
                      "a new one (passwd, or Settings > Users).", sizeof hint);
        text = hint;
    }
    if (text[0] == '\0' && left > 0) {
        snprintf(hint, sizeof hint, "Too many wrong passwords. Try again in %lu s.",
                 (unsigned long)((left + 999) / 1000));
        text = hint;
        color = gfx_rgb(255, 170, 160);
    }
    if (text[0] != '\0') {
        struct gfx_rect m = gfx_rect_make(c.x - 60, c.y + c.h + 18, c.w + 120, 60);
        gfx_draw_text_wrapped(s, font_body, m, text, GFX_ALIGN_CENTER, color);
    }
    if (info.flags & LOGIN_FLAG_IN_MEMORY)
        gfx_draw_text_in(s, font_small, gfx_rect_make(16, s->height - 16 - BUTTON_H,
                                                       s->width / 2, BUTTON_H),
                         "No FAT32 disk: accounts and files are kept in memory until shutdown.",
                         GFX_ALIGN_LEFT, gfx_rgb(235, 240, 248));

    /* Which build this is, above the power buttons (version.c). */
    login_draw_version(s, s->width - 16, power_rect(0).y - 12);
    draw_button(s, power_rect(0), "Restart", false, hover == T_RESTART);
    draw_button(s, power_rect(1), "Shut down", false, hover == T_SHUT_DOWN);
    wm_window_present(window, NULL, 0);
}

/* ------------------------------------------------------------ input -- */

static void say(const char *text, bool error)
{
    strlcpy(message, text, sizeof message);
    message_is_error = error;
}

static void wipe(char *field)
{
    volatile char *p = field;
    for (size_t i = 0; i < FIELD_MAX; i++)
        p[i] = 0;
}

static void wipe_password(void)
{
    wipe(password);
    wipe(again);
    wipe(old_password);
}

/* Milliseconds left in the wait after wrong passwords (0: none). */
static uint64_t waiting_ms(void)
{
    uint64_t now = uptime_ms();
    return wait_until > now ? wait_until - now : 0;
}

/* Ask the kernel how long `name` must wait now. */
static void learn_wait(void)
{
    int64_t ms = login_wait(name);
    wait_until = ms > 0 ? uptime_ms() + (uint64_t)ms : 0;
}

static void back_to_login(void)
{
    mode = MODE_LOGIN;
    wipe_password();
    focus = FOCUS_PASSWORD;
}

/* MODE_CHANGE: the new password, twice. */
static void try_change(void)
{
    if (password[0] == '\0' || strcmp(password, again) != 0) {
        wipe(again);
        focus = password[0] == '\0' ? FOCUS_NAME : FOCUS_PASSWORD;
        say(password[0] == '\0' ? "Type a new password." : "The two passwords don't match. "
            "Type the new one again.", true);
        return;
    }
    if (strlen(password) < LOGIN_NEW_PASSWORD_MIN || strcmp(password, "toor") == 0) {
        wipe(password);
        wipe(again);
        focus = FOCUS_NAME;
        say("Choose another one: at least 4 characters, and not the built-in password.", true);
        return;
    }
    busy = true;
    say("", false);
    draw();
    int err = login_change(name, old_password, password);
    busy = false;
    if (err == 0) {
        wipe_password();
        say("Password changed. Welcome!", false);
        draw();
        wm_window_close(window);
        exit(0);
    }
    wipe(password);
    wipe(again);
    focus = FOCUS_NAME;
    if (err == -EINVAL) {
        say("Choose another one: at least 4 characters, no control characters, and not "
            "the built-in password.", true);
    } else {
        /* The old password stopped being right (or a wait): start over. */
        back_to_login();
        learn_wait();
        say(err == -EAGAIN ? "" : error_name(err), true);
    }
}

static void try_login(void)
{
    if (waiting_ms() > 0)
        return;                         /* the button says how long */
    if (mode == MODE_CHANGE) {
        try_change();
        return;
    }
    if (name[0] == '\0') {
        focus = FOCUS_NAME;
        say("Type your user name.", true);
        return;
    }
    if (password[0] == '\0') {
        focus = FOCUS_PASSWORD;
        say("Type your password.", true);
        return;
    }
    busy = true;
    say("", false);
    draw();
    int err = login_try(name, password);
    busy = false;
    if (err == LOGIN_CHANGE_REQUIRED) {
        /* Right, but root's built-in password: choose a new one first. */
        strlcpy(old_password, password, sizeof old_password);
        wipe(password);
        mode = MODE_CHANGE;
        focus = FOCUS_NAME;
        say("This is the built-in password. Choose your own before you go on.", false);
        return;
    }
    wipe_password();
    if (err == 0) {
        say("Welcome!", false);
        draw();
        wm_window_close(window);
        exit(0);
    }
    focus = FOCUS_PASSWORD;
    learn_wait();
    if (err == -EACCES)
        say("The user name or password is not right.", true);
    else if (err == -ENOKEY)
        say("Your account has no key to the encrypted homes yet. Ask root to set your "
            "password again ('passwd NAME').", true);
    else if (err == -EAGAIN)
        say("", true);                  /* the wait says it all */
    else
        say(error_name(err), true);
}

static void do_power(unsigned action)
{
    wipe_password();
    /* initk (process 1) answers at once and then stops the services in
     * order, which takes a moment; this screen is stopped with the rest. */
    int err = power(action);
    if (err == 0) {
        say(action == POWER_RESTART ? "Restarting..." : "Shutting down...", false);
        return;
    }
    char text[96];
    snprintf(text, sizeof text, "Can't %s: %s", action == POWER_RESTART ? "restart" : "shut down",
             error_name(err));
    say(text, true);
}

/* Add the UTF-8 of `codepoint` to `field`, if it fits. */
static void type_into(char *field, uint32_t codepoint)
{
    char bytes[4];
    size_t n = gfx_utf8_encode(codepoint, bytes);
    size_t length = strlen(field);
    if (length + n >= FIELD_MAX)
        return;
    memcpy(field + length, bytes, n);
    field[length + n] = '\0';
}

/* Remove the last character (all its UTF-8 bytes). */
static void erase_last(char *field)
{
    size_t length = strlen(field);
    while (length > 0) {
        length--;
        if ((field[length] & 0xC0) != 0x80)
            break;
    }
    field[length] = '\0';
}

static void key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE || busy)
        return;
    char *field = mode == MODE_CHANGE ? (focus == FOCUS_NAME ? password : again)
                                      : (focus == FOCUS_NAME ? name : password);
    switch (e->key) {
    case KEY_TAB:
        focus = focus == FOCUS_NAME ? FOCUS_PASSWORD : FOCUS_NAME;
        break;
    case KEY_ENTER:
        if (mode == MODE_LOGIN && focus == FOCUS_NAME && password[0] == '\0')
            focus = FOCUS_PASSWORD;
        else if (mode == MODE_CHANGE && focus == FOCUS_NAME && again[0] == '\0')
            focus = FOCUS_PASSWORD;
        else
            try_login();
        break;
    case KEY_BACKSPACE:
        erase_last(field);
        break;
    case KEY_ESCAPE:
        if (mode == MODE_CHANGE)
            say("", false);
        back_to_login();
        break;
    default:
        if (e->codepoint >= 0x20 && e->codepoint != 0x7F &&
            !(e->modifiers & (MOD_CTRL | MOD_ALT))) {
            /* Names are lower case: type "Alice", get "alice". */
            uint32_t c = e->codepoint;
            if (field == name && c >= 'A' && c <= 'Z')
                c += 32;
            type_into(field, c);
            if (field == name) {
                say("", false);
                wait_until = 0;         /* another name: its own wait */
            }
        }
        break;
    }
    draw();
}

static void pointer(const struct input_event *e)
{
    enum target t = target_at(e->x, e->y);
    bool redraw = t != hover;
    hover = t;
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT) && !busy) {
        redraw = true;
        switch (t) {
        case T_NAME:      focus = FOCUS_NAME; break;
        case T_PASSWORD:  focus = FOCUS_PASSWORD; break;
        case T_LOGIN:     try_login(); break;
        case T_RESTART:   do_power(POWER_RESTART); break;
        case T_SHUT_DOWN: do_power(POWER_OFF); break;
        default: break;
        }
    }
    if (redraw)
        draw();
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--secure") == 0)
        return secure_main();
    login_info(&info);
    if (info.last_name[0] != '\0') {
        strlcpy(name, info.last_name, sizeof name);
        focus = FOCUS_PASSWORD;
    }
    int err;
    window = wm_window_open("Log in", 800, 600, 0, "user", &err);
    if (window == NULL) {
        printf("login: can't open the screen: %s\n", error_name(err));
        return 1;
    }
    font_title = gfx_font_get(GFX_FONT_SANS, 22);
    font_body = gfx_font_get(GFX_FONT_SANS, 15);
    font_small = gfx_font_get(GFX_FONT_SANS, 13);
    font_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 15);
    have_icon = gfx_image_load("/res/user.bmp", &user_icon, NULL) == 0;
    paint_background();
    draw();
    for (;;) {
        struct wm_event e;
        /* While a wait runs, wake up to count it down. */
        bool counting = waiting_ms() > 0;
        int r = wm_wait_event(&e, counting ? 250 : TIMEOUT_FOREVER);
        if (r < 0)
            break;
        if (r == 0) {
            if (counting)
                draw();
            continue;
        }
        switch (e.type) {
        case WM_EVENT_KEY:
            key(&e.input);
            break;
        case WM_EVENT_POINTER:
            pointer(&e.input);
            break;
        case WM_EVENT_RESIZE:
            paint_background();
            draw();
            break;
        case WM_EVENT_GONE:
        case WM_EVENT_CLOSE:
            wipe_password();
            return 2;
        default:
            break;
        }
    }
    wipe_password();
    return 2;
}
