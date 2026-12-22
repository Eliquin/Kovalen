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
 * THE LOOK (owner, December 2026): the lock screen's sign-in (secure.c)
 * on the login wallpaper - a round picture, a line of text and ONE field
 * with an arrow button, no card. The field asks in steps:
 *
 *   NAME       "User name". Enter or the arrow: the password step. The
 *              name is not checked here: whether it exists is never
 *              shown, before or after the password.
 *   PASSWORD   the name above the field. Enter or the arrow: the kernel
 *              is asked. Esc: clear the field, or (empty) back to NAME.
 *              Refused: the message, and the field shakes a few pixels
 *              left and right for 0.4 s (owner, December 2026).
 *   NEW, AGAIN root's first login only (below): the new password twice.
 *
 * Nothing is filled in: the screen does not show the last name used,
 * so nobody at the machine learns an account name from it. Before a name
 * the round picture is the Kovalen K (/res/login-k.png, made by
 * tools/make_login_wallpaper.py --avatar); then the name's first letter,
 * as on the lock screen. While Caps Lock is on, a password step says so
 * (every key's event carries the lock's state).
 *
 * WHAT A GUESSER LEARNS (S10; PLAN.md threat model): nothing about which
 * names exist. accountk does the same work for an unknown name as for a
 * real one, keeps the same growing wait for every name typed (1, 2, 4 ...
 * 30 s, src/security/throttle.c's rules in accountk), and the kernel
 * answers both with -EACCES; this screen shows both the same way: "Can't
 * log in. Check the user name and password." A try during the wait is
 * refused at once; the screen asks the kernel how long (LOGIN_WAIT) and
 * counts down. After a wrong try the screen stays at PASSWORD with the
 * same name, which tells nothing either.
 *
 * ROOT'S FIRST LOGIN (S10): while root still has its built-in password,
 * the kernel answers a right "root" / "toor" with LOGIN_CHANGE_REQUIRED
 * instead of logging in. The screen then asks for a new password twice
 * and hands old and new to the kernel (LOGIN_CHANGE), which sets it and
 * logs in. The kernel - not this screen - refuses root's session until
 * that is done, so a broken or replaced login screen can't skip it.
 *
 * THE RANDOMNESS LINE (randomness.c): only while the kernel's random
 * generator is not ready (a processor without a generator Kovalen counts
 * on), a quiet line under the hint asks the person to move the mouse and
 * type freely, with a thin bar to 256 bits that fills live (the screen
 * looks again every RANDOMNESS_POLL_MS while it is shown). With RDSEED it
 * is ready before this screen starts, and the line never appears.
 *
 * `login --secure` is the secure screen (secure.c): the kernel starts it
 * over the desktop for Ctrl+Alt+Del and while the session is locked.
 * `login --selftest` checks the randomness line's rules and its picture.
 */
#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "security.h"
#include "login.h"

#define FIELD_MAX       128
#define FIELD_W         300
#define FIELD_H         36
#define AVATAR_R        48.0f
#define BUTTON_H        34
#define POWER_W         112
#define DOT_STEP        12      /* a password dot every 12 pixels */
#define LOGIN_AVATAR    "/res/login-k.png"
#define SHAKE_FRAME_MS  40      /* one step of the shake (shake_offset) */
#define RANDOMNESS_POLL_MS 250  /* the randomness line's bar, while shown */

/* The lock screen's colours (secure.c). */
#define TEXT            gfx_rgb(0xFF, 0xFF, 0xFF)
#define TEXT_DIM        gfx_rgb(0xC5, 0xC5, 0xC5)
#define ALARM           gfx_rgb(0xFF, 0x8A, 0x80)
#define ACCENT          gfx_rgb(0x2D, 0x7D, 0xD2)

enum step { STEP_NAME, STEP_PASSWORD, STEP_NEW, STEP_AGAIN };
enum target { T_NONE, T_GO, T_RESTART, T_SHUT_DOWN };

static struct wm_window *window;
static struct gfx_surface background;   /* wallpaper, darkened: drawn once */
static bool have_background;
static const struct gfx_font *font_body, *font_small, *font_large, *font_huge, *font_bold;
static struct gfx_surface k_picture;    /* the K in its circle             */
static bool have_k_picture;
static bool caps_lock;                  /* as the last key event said      */

static enum step step = STEP_NAME;
static char name[FIELD_MAX];
static char password[FIELD_MAX];        /* PASSWORD; NEW: the new one       */
static char old_password[FIELD_MAX];    /* NEW, AGAIN: the built-in one     */
static char again[FIELD_MAX];           /* AGAIN                            */
static uint64_t wait_until;             /* uptime: this name may be tried  */
static enum target hover = T_NONE;
static char message[160];
static bool message_is_error;
static bool busy;
static struct login_info info;
static uint64_t shake_start;            /* uptime of a refusal; 0: still */
static struct login_randomness randomness;  /* the generator, as last read */

static uint64_t waiting_ms(void);

/* THE SHAKE after a refusal: the field's sideways offset now, in pixels,
 * from a short table that swings and dies down (10 steps of 40 ms); 0 once
 * it is over. Only the field and its arrow move, not the text under it. */
static const int8_t shake_steps[] = { -9, 9, -7, 7, -5, 5, -3, 3, -1, 0 };

static int32_t shake_offset(void)
{
    if (shake_start == 0)
        return 0;
    uint64_t frame = (uptime_ms() - shake_start) / SHAKE_FRAME_MS;
    if (frame >= sizeof shake_steps) {
        shake_start = 0;
        return 0;
    }
    return shake_steps[frame];
}

/* ------------------------------------------------------------ layout -- */

static struct gfx_surface *surface(void)
{
    return wm_window_surface(window);
}

static int32_t centre_y(void)
{
    return surface()->height / 2;
}

/* The same place as the lock screen's field (secure.c). */
static struct gfx_rect field_rect(void)
{
    return gfx_rect_make((surface()->width - FIELD_W) / 2 + shake_offset(), centre_y() + 40,
                         FIELD_W, FIELD_H);
}

static struct gfx_rect go_rect(void)
{
    struct gfx_rect f = field_rect();
    return gfx_rect_make(f.x + f.w - FIELD_H, f.y, FIELD_H, FIELD_H);
}

static struct gfx_rect power_rect(int i)
{
    struct gfx_surface *s = surface();
    return gfx_rect_make(s->width - (POWER_W + 16) * (2 - i), s->height - BUTTON_H - 16,
                         POWER_W, BUTTON_H);
}

static enum target target_at(int32_t x, int32_t y)
{
    if (gfx_rect_contains(go_rect(), x, y)) return T_GO;
    if (gfx_rect_contains(power_rect(0), x, y)) return T_RESTART;
    if (gfx_rect_contains(power_rect(1), x, y)) return T_SHUT_DOWN;
    return T_NONE;
}

/* The field the keys go to in this step. */
static char *field(void)
{
    switch (step) {
    case STEP_NAME:     return name;
    case STEP_PASSWORD: return password;
    case STEP_NEW:      return password;
    case STEP_AGAIN:    return again;
    }
    return name;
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

static void draw_button(struct gfx_surface *s, struct gfx_rect r, const char *text, bool hot)
{
    gfx_fill_round_rect(s, r, 6, hot ? gfx_rgba(255, 255, 255, 70) : gfx_rgba(255, 255, 255, 40));
    gfx_draw_round_rect(s, r, 6, 1, gfx_rgba(255, 255, 255, 110));
    gfx_draw_text_in(s, font_bold, r, text, GFX_ALIGN_CENTER, TEXT);
}

/* The round picture: the name's first letter, or '?' before a name. */
static void draw_avatar(struct gfx_surface *s, int32_t cy)
{
    float cx = (float)s->width / 2.0f;
    if (step == STEP_NAME && have_k_picture) {
        int32_t d = (int32_t)(2.0f * AVATAR_R);
        gfx_blit_scaled(s, gfx_rect_make((int32_t)cx - d / 2, cy - d / 2, d, d), &k_picture,
                        gfx_surface_rect(&k_picture), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
        gfx_draw_circle(s, cx, (float)cy, AVATAR_R, 2.0f, gfx_rgba(255, 255, 255, 0x60));
        return;
    }
    gfx_fill_circle(s, cx, (float)cy, AVATAR_R, ACCENT);
    gfx_draw_circle(s, cx, (float)cy, AVATAR_R, 2.0f, gfx_rgba(255, 255, 255, 0x60));
    char initial[2] = { step != STEP_NAME && name[0] != '\0' ? name[0] : '?', 0 };
    if (initial[0] >= 'a' && initial[0] <= 'z')
        initial[0] = (char)(initial[0] - 'a' + 'A');
    else if ((unsigned char)initial[0] >= 0x80)
        initial[0] = '?';               /* a name's first byte of UTF-8 */
    gfx_draw_text_in(s, font_huge, gfx_rect_make((int32_t)cx - 40, cy - 20, 80, 40), initial,
                     GFX_ALIGN_CENTER, TEXT);
}

/* The field: the name as text (its end, if too long), a password as dots -
 * and not one dot per character beyond what fits. */
static void draw_field(struct gfx_surface *s, bool can_go)
{
    struct gfx_rect f = field_rect();
    gfx_fill_round_rect(s, f, FIELD_H / 2, gfx_rgba(255, 255, 255, 0x22));
    gfx_draw_round_rect(s, f, FIELD_H / 2, 1, gfx_rgba(255, 255, 255, 0x50));
    struct gfx_rect text = gfx_rect_make(f.x + 18, f.y, f.w - 18 - FIELD_H, f.h);
    const char *typed = field();
    size_t length = strlen(typed);
    static const char *const placeholders[] = { "User name", "Password", "New password",
                                                "The same again" };
    if (busy) {
        gfx_draw_text_in(s, font_body, text, "Checking...", GFX_ALIGN_LEFT, TEXT_DIM);
    } else if (length == 0) {
        gfx_draw_text_in(s, font_body, text, placeholders[step], GFX_ALIGN_LEFT, TEXT_DIM);
        gfx_draw_vline(s, text.x, f.y + 10, f.h - 20, TEXT);
    } else if (step == STEP_NAME) {
        const char *start = typed;
        while (*start && gfx_text_width(font_body, start) > text.w - 4)
            start++;
        while ((*start & 0xC0) == 0x80)
            start++;
        int32_t top = f.y + (f.h - font_body->line_height) / 2;
        int32_t end_x = gfx_draw_text(s, font_body, text.x, top, start, TEXT);
        gfx_draw_vline(s, end_x + 1, f.y + 10, f.h - 20, TEXT);
    } else {
        size_t n = 0;                   /* characters, not UTF-8 bytes */
        for (size_t i = 0; i < length; i++)
            n += ((unsigned char)typed[i] & 0xC0) != 0x80;
        size_t max = (size_t)((text.w - 6) / DOT_STEP);
        if (n > max)
            n = max;
        for (size_t i = 0; i < n; i++)
            gfx_fill_circle(s, (float)text.x + 5.0f + (float)i * DOT_STEP,
                            (float)f.y + (float)f.h / 2.0f, 4.0f, TEXT);
        gfx_draw_vline(s, text.x + (int32_t)n * DOT_STEP + 2, f.y + 10, f.h - 20, TEXT);
    }
    struct gfx_rect g = go_rect();
    float gx = (float)g.x + (float)g.w / 2.0f, gy = (float)g.y + (float)g.h / 2.0f;
    uint32_t fill = can_go ? (hover == T_GO ? gfx_rgb(0x3A, 0x8C, 0xE0) : ACCENT)
                           : gfx_rgba(255, 255, 255, 0x20);
    gfx_fill_circle(s, gx, gy, 13.0f, fill);
    gfx_draw_line_smooth(s, gx - 6.0f, gy, gx + 5.0f, gy, 1.9f, TEXT);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy - 4.0f, 1.9f, TEXT);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy + 4.0f, 1.9f, TEXT);
}

#define ACCOUNTS_LOCKED (LOGIN_FLAG_ACCOUNTS_DAMAGED | LOGIN_FLAG_ACCOUNTS_UNREADABLE)

/* Why nobody can log in while the accounts file is damaged or unreadable
 * (the kernel's LOGIN_INFO says which; proc/accounts.h, FAIL CLOSED). */
static const char *accounts_locked_text(void)
{
    return info.flags & LOGIN_FLAG_ACCOUNTS_DAMAGED
        ? "The accounts file is damaged: recover with the recovery key (log in as root "
          "with it) or the rescue console."
        : "The accounts file can't be read: recover with the recovery key (log in as root "
          "with it) or the rescue console.";
}

/* The line under the field: a message, a wait, a first-boot hint, or
 * what Enter and Esc do here. */
static void draw_hint(struct gfx_surface *s)
{
    char line[200];
    const char *text = message;
    bool alarm = message_is_error;
    uint64_t left = (waiting_ms() + 999) / 1000;
    if (caps_lock && step != STEP_NAME && !busy) {
        /* Before anything else: it is why a right password fails. */
        if (message[0] != '\0')
            snprintf(line, sizeof line, "Caps Lock is on. %s", message);
        else
            strlcpy(line, "Caps Lock is on", sizeof line);
        text = line;
        alarm = true;
    } else if (left > 0 && step == STEP_PASSWORD) {
        if (message[0] != '\0')
            snprintf(line, sizeof line, "%s Try again in %lu s.", message, (unsigned long)left);
        else
            snprintf(line, sizeof line, "Too many tries. Try again in %lu s.",
                     (unsigned long)left);
        text = line;
        alarm = true;
    } else if (text[0] == '\0' && step != STEP_NEW && (info.flags & ACCOUNTS_LOCKED)) {
        /* FAIL CLOSED (G8): before any other hint - it is why every
         * password is refused. */
        text = accounts_locked_text();
        alarm = true;
    } else if (text[0] == '\0' && step == STEP_NAME && (info.flags & LOGIN_FLAG_MUST_CHANGE)) {
        text = "First time? Log in as root with the password toor; you will choose a new one.";
    } else if (text[0] == '\0' && step == STEP_NAME && (info.flags & LOGIN_FLAG_DEFAULT_ROOT)) {
        text = "root still has its built-in password (test boot).";
    } else if (text[0] == '\0' && step == STEP_NAME && (info.flags & LOGIN_FLAG_RECOVERY_KEY)) {
        text = "root's password is still the recovery key: after logging in, choose a new one "
               "(passwd, or Settings > Users).";
    } else if (text[0] == '\0') {
        static const char *const hints[] = {
            "Type your user name, then Enter",
            "Esc: another user",
            "At least 4 characters, and not the built-in password",
            "Type the new password again (Esc: start over)",
        };
        text = hints[step];
    }
    struct gfx_rect f = field_rect();
    struct gfx_rect m = gfx_rect_make((s->width - FIELD_W) / 2 - 120, f.y + f.h + 14,
                                      FIELD_W + 240, 2 * font_body->line_height);
    gfx_draw_text_wrapped(s, font_body, m, text, GFX_ALIGN_CENTER, alarm ? ALARM : TEXT_DIM);
    /* Below the hint's two lines: the randomness line, while not ready. */
    login_draw_randomness(s, s->width / 2, m.y + m.h + 18, FIELD_W, font_small, &randomness);
}

static void draw(void)
{
    struct gfx_surface *s = surface();
    if (have_background)
        gfx_blit(s, 0, 0, &background, gfx_surface_rect(&background));
    else
        gfx_clear(s, gfx_rgb(0x12, 0x3C, 0x6E));

    draw_avatar(s, centre_y() - 72);
    char title[96];
    if (step == STEP_NAME)
        strlcpy(title, "Log in to Kovalen", sizeof title);
    else if (step == STEP_PASSWORD)
        strlcpy(title, name, sizeof title);
    else
        snprintf(title, sizeof title, "New password for %s", name);
    gfx_draw_text_in(s, font_large, gfx_rect_make(0, centre_y() - 8, s->width, 28), title,
                     GFX_ALIGN_CENTER, TEXT);
    draw_field(s, !busy && field()[0] != '\0' && (step != STEP_PASSWORD || waiting_ms() == 0));
    draw_hint(s);

    if (info.flags & LOGIN_FLAG_IN_MEMORY)
        gfx_draw_text_in(s, font_small, gfx_rect_make(16, s->height - 16 - BUTTON_H,
                                                       s->width / 2, BUTTON_H),
                         "No FAT32 disk: accounts and files are kept in memory until shutdown.",
                         GFX_ALIGN_LEFT, gfx_rgb(235, 240, 248));

    /* Which build this is, above the power buttons (version.c). */
    login_draw_version(s, s->width - 16, power_rect(0).y - 12);
    draw_button(s, power_rect(0), "Restart", hover == T_RESTART);
    draw_button(s, power_rect(1), "Shut down", hover == T_SHUT_DOWN);
    wm_window_present(window, NULL, 0);
}

/* ------------------------------------------------------------ input -- */

static void say(const char *text, bool error)
{
    strlcpy(message, text, sizeof message);
    message_is_error = error;
}

static void wipe(char *buffer)
{
    volatile char *p = buffer;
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

/* Ask the kernel how long `name` must wait now. The same for every name
 * typed, whether or not it is an account (accountk's throttle). */
static void learn_wait(void)
{
    int64_t ms = login_wait(name);
    wait_until = ms > 0 ? uptime_ms() + (uint64_t)ms : 0;
}

static void go_to(enum step to)
{
    if (to == STEP_NAME || to == STEP_PASSWORD)
        wipe_password();
    step = to;
}

/* The one message for a refused name or password: the same words for
 * both, so the screen tells nobody which one was wrong. */
#define CANNOT_LOG_IN "Can't log in. Check the user name and password."

/* K470: the random generator isn't ready (accountk needs fresh bytes for
 * the waits' key or a new password's salt): nothing was checked or
 * changed, and the randomness line below says how far it is. */
#define NOT_YET "Not yet: the computer's random generator isn't ready. Move the mouse " \
                "and type a little, then try again."

static void done(const char *welcome)
{
    wipe_password();
    say(welcome, false);
    draw();
    wm_window_close(window);
    exit(0);
}

/* AGAIN: the new password twice, then the kernel. */
static void try_change(void)
{
    if (strcmp(password, again) != 0) {
        wipe(password);
        wipe(again);
        step = STEP_NEW;
        say("The two passwords don't match. Type the new one again.", true);
        return;
    }
    busy = true;
    say("", false);
    draw();
    int err = login_change(name, old_password, password);
    busy = false;
    if (err == 0)
        done("Password changed. Welcome!");
    wipe(password);
    wipe(again);
    if (err == -EINVAL) {
        step = STEP_NEW;
        say("Choose another one: at least 4 characters, no control characters, and not the "
            "built-in password.", true);
        return;
    }
    if (err == -ENOTREADY) {
        /* K470: no salt for the new password yet; nothing changed. The
         * old one is still right: the new one again, in a moment. */
        step = STEP_NEW;
        say(NOT_YET, true);
        return;
    }
    /* The old password stopped being right (or a wait): start over. */
    go_to(STEP_PASSWORD);
    learn_wait();
    say(err == -EAGAIN || err == -EACCES ? CANNOT_LOG_IN : error_name(err), true);
    if (err == -EAGAIN || err == -EACCES)
        shake_start = uptime_ms();
}

static void try_login(void)
{
    if (waiting_ms() > 0)
        return;                         /* the line under the field counts down */
    busy = true;
    say("", false);
    draw();                             /* a check takes a moment */
    int err = login_try(name, password);
    busy = false;
    if (err == LOGIN_CHANGE_REQUIRED) {
        /* Right, but root's built-in password: choose a new one first. */
        strlcpy(old_password, password, sizeof old_password);
        wipe(password);
        step = STEP_NEW;
        say("This is the built-in password. Choose your own before you go on.", false);
        return;
    }
    wipe(password);
    if (err == 0)
        done("Welcome!");
    learn_wait();
    login_info(&info);                  /* (the accounts may have locked meanwhile) */
    if (err == -EACCES && (info.flags & ACCOUNTS_LOCKED)) {
        say(accounts_locked_text(), true);
        shake_start = uptime_ms();
    } else if (err == -EACCES || err == -EAGAIN) {
        say(CANNOT_LOG_IN, true);
        shake_start = uptime_ms();
    }
    else if (err == -ENOTREADY)         /* nothing was checked */
        say(NOT_YET, true);
    else if (err == -ENOKEY)            /* only after a right password */
        say("Your account has no key to the encrypted homes yet. Ask root to set your "
            "password again ('passwd NAME').", true);
    else
        say(error_name(err), true);
}

/* Enter, or the arrow. */
static void go(void)
{
    if (busy)
        return;
    switch (step) {
    case STEP_NAME:
        if (name[0] == '\0') {
            say("Type your user name.", true);
            return;
        }
        say("", false);
        go_to(STEP_PASSWORD);
        learn_wait();
        return;
    case STEP_PASSWORD:
        if (password[0] == '\0')
            return;
        try_login();
        return;
    case STEP_NEW:
        if (strlen(password) < LOGIN_NEW_PASSWORD_MIN || strcmp(password, "toor") == 0) {
            wipe(password);
            say("Choose another one: at least 4 characters, and not the built-in password.",
                true);
            return;
        }
        say("", false);
        step = STEP_AGAIN;
        return;
    case STEP_AGAIN:
        if (again[0] == '\0')
            return;
        try_change();
        return;
    }
}

/* Esc: clear the field; an empty one goes a step back. */
static void back(void)
{
    char *f = field();
    say("", false);
    if (f[0] != '\0') {
        wipe(f);
        return;
    }
    switch (step) {
    case STEP_NAME:     break;
    case STEP_PASSWORD: go_to(STEP_NAME); break;
    case STEP_NEW:
    case STEP_AGAIN:    go_to(STEP_PASSWORD); learn_wait(); break;
    }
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

/* Add the UTF-8 of `codepoint` to `buffer`, if it fits. */
static void type_into(char *buffer, uint32_t codepoint)
{
    char bytes[4];
    size_t n = gfx_utf8_encode(codepoint, bytes);
    size_t length = strlen(buffer);
    if (length + n >= FIELD_MAX)
        return;
    memcpy(buffer + length, bytes, n);
    buffer[length + n] = '\0';
}

/* Remove the last character (all its UTF-8 bytes). */
static void erase_last(char *buffer)
{
    size_t length = strlen(buffer);
    while (length > 0) {
        length--;
        if ((buffer[length] & 0xC0) != 0x80)
            break;
    }
    buffer[length] = '\0';
}

static void key(const struct input_event *e)
{
    bool caps = (e->modifiers & MOD_CAPS_LOCK) != 0;
    if (caps != caps_lock) {
        caps_lock = caps;
        if (e->action == KEY_ACTION_RELEASE || busy)
            draw();                     /* the warning comes or goes */
    }
    if (e->action == KEY_ACTION_RELEASE || busy)
        return;
    switch (e->key) {
    case KEY_ENTER: case KEY_KP_ENTER:
        go();
        break;
    case KEY_ESCAPE:
        back();
        break;
    case KEY_BACKSPACE:
        erase_last(field());
        break;
    default:
        if (e->codepoint < 0x20 || e->codepoint == 0x7F || (e->modifiers & (MOD_CTRL | MOD_ALT)))
            return;
        /* Names are lower case: type "Alice", get "alice". */
        uint32_t c = e->codepoint;
        if (step == STEP_NAME && c >= 'A' && c <= 'Z')
            c += 32;
        type_into(field(), c);
        if (step != STEP_PASSWORD || waiting_ms() == 0)
            say("", false);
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
        case T_GO:        go(); break;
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
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
        return login_selftest();
    if (argc >= 2) {
        printf("usage: login [--secure | --selftest]\n");
        return 2;
    }
    login_info(&info);
    /* info.last_name is not used: no name is filled in (see the top). */
    int err;
    window = wm_window_open("Log in", 800, 600, 0, "user", &err);
    if (window == NULL) {
        printf("login: can't open the screen: %s\n", error_name(err));
        return 1;
    }
    font_small = gfx_font_get(GFX_FONT_SANS, 13);
    font_body = gfx_font_get(GFX_FONT_SANS, 16);
    font_large = gfx_font_get(GFX_FONT_SANS, 20);
    font_huge = gfx_font_get(GFX_FONT_SANS, 28);
    font_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 16);
    have_k_picture = gfx_image_load(LOGIN_AVATAR, &k_picture, NULL) == 0;
    login_randomness_read(&randomness);
    paint_background();
    draw();
    uint64_t next_look = uptime_ms() + RANDOMNESS_POLL_MS;
    for (;;) {
        struct wm_event e;
        /* While the field shakes, a frame every step; while a wait runs,
         * wake up to count it down; while the randomness line is shown,
         * look at the generator again every RANDOMNESS_POLL_MS. */
        bool shaking = shake_start != 0, counting = waiting_ms() > 0;
        bool looking = login_randomness_shown(&randomness);
        uint64_t timeout = shaking ? SHAKE_FRAME_MS : counting ? 250 : TIMEOUT_FOREVER;
        if (looking) {
            uint64_t now = uptime_ms();
            uint64_t until = next_look > now ? next_look - now : 0;
            if (until < timeout)
                timeout = until;
        }
        int r = wm_wait_event(&e, timeout);
        if (r < 0)
            break;
        if (looking && uptime_ms() >= next_look) {
            struct login_randomness before = randomness;
            login_randomness_read(&randomness);
            next_look = uptime_ms() + RANDOMNESS_POLL_MS;
            if (before.bits != randomness.bits || before.ready != randomness.ready ||
                before.known != randomness.known)
                draw();
        }
        if (r == 0) {
            if (shaking || counting)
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
