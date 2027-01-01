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
 * TWO STAGES (owner, 25 December 2026):
 *
 *   FIRST      the desktop picture blurred, with the face - the day, the
 *              clock (hours and minutes), the date and the calendar - as
 *              on the lock screen's curtain (owner, 31 December 2026:
 *              face.c, backdrop.c), a small "Log in" button centred low,
 *              and in the bottom-right corner a row of four items, as on
 *              Windows 11's sign-in screen: the keyboard layout, the
 *              network, accessibility and power, each opening a small menu
 *              (welcome.c draws all of it from `view`). Nothing else: the
 *              power buttons, the version, the hints and the randomness
 *              line are the sign-in's. Log in has the keys at first, so
 *              Enter or Space go to the sign-in; Tab and Shift+Tab (or Left
 *              and Right) move through Log in and the four items, Enter or
 *              Space opens an item's menu, Up and Down move in it, Enter
 *              chooses, Esc closes. Every other key is dropped: no field
 *              exists yet, so a password typed here blind goes nowhere and
 *              is never shown. Any key shows the focus ring (a click hides
 *              it, as kui does).
 *   SIGN-IN    the same blurred picture as the lock screen's sign-in
 *              (backdrop.c makes it once, before the first frame), and
 *              the steps below. The first stage's clock is drawn again
 *              when a minute turns (only its box: minute_tick).
 *              Esc in an empty name field, or LOGIN_IDLE_MS (the lock
 *              screen's 30 s) without a key, a click or a mouse movement,
 *              goes back to the first stage, and everything typed is wiped.
 *
 * THE CORNER'S MENUS, and whose rules they follow:
 *   Keyboard   the layouts the kernel knows; choosing one asks the kernel
 *              (SYS_INPUT_CONFIG's SET_LAYOUT). With nobody logged in the
 *              kernel lets root and the session's own login screen switch
 *              it (K770: this program when sessionk started it); a copy
 *              started otherwise is refused and shows the kernel's words
 *              (INPUT_EXPLAIN_SET_LAYOUT). Once someone logs in the kernel
 *              puts the layout back and the desktop sets theirs.
 *   Network    how the network is (NET_STATUS, NET_WIFI_STATUS: anyone may
 *              read them), with the panel's icons. Read-only: joining a
 *              Wi-Fi network needs root or the person logged in.
 *   Access.    high contrast (kui's "High contrast black") and the text
 *              size (100, 125, 150 %) for THIS screen, both stages, until
 *              someone logs in. Nobody's settings are read or written:
 *              there is nobody yet, and `nobody` may write no settings.
 *              Once logged in, the person's own settings apply.
 *   Power      Restart, Shut down: the same do_power() as the sign-in's
 *              buttons, through initk's gate (root or the program at the
 *              screen). Kovalen has no sleep yet, so there is none here.
 *
 * THE SIGN-IN'S LOOK (owner, December 2026): the lock screen's sign-in
 * (secure.c) - a round picture, a line of text and ONE field with an
 * arrow button, no card. The field asks in steps:
 *
 *   NAME       "User name". Enter or the arrow: the password step. The
 *              name is not checked here: whether it exists is never
 *              shown, before or after the password. Esc: clear the
 *              field, or (empty) back to the first stage.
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
 * `login --selftest` checks the randomness line's rules and its picture,
 * the first stage's golden images, and drives this screen itself without
 * a window (login_screen_headless): its two stages, their keys and clicks,
 * the corner's Tab order, menus and meaning tree, and the time-out.
 */
#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "security.h"
#include "keyboard_layouts.h"
#include "login.h"

#define FIELD_MAX       128
/* Lengths at the chosen text size (100 %: as before). */
#define PX(n)           login_px(view.text_size, (n))
#define FIELD_W         PX(300)
#define FIELD_H         PX(36)
#define AVATAR_R        48.0f
#define BUTTON_H        PX(LOGIN_BUTTON_H)
#define POWER_W         PX(LOGIN_BUTTON_W)
#define DOT_STEP        12      /* a password dot every 12 pixels */
#define LOGIN_AVATAR    "/res/login-k.png"
#define SHAKE_FRAME_MS  40      /* one step of the shake (shake_offset) */
#define RANDOMNESS_POLL_MS 250  /* the randomness line's bar, while shown */
#define NETWORK_POLL_MS 1000    /* the corner's network item (the panel's pace) */

enum step { STEP_NAME, STEP_PASSWORD, STEP_NEW, STEP_AGAIN };
enum target { T_NONE, T_GO, T_RESTART, T_SHUT_DOWN };

static struct wm_window *window;
static struct gfx_surface *headless;    /* the self-test's picture: no window */
static struct login_backdrop backdrop;  /* sharp and blurred: made once     */
static enum login_stage stage = LOGIN_STAGE_FIRST;
static struct login_welcome view;       /* FIRST: everything it shows; both
                                           stages: the text size, contrast */
static struct login_palette pal;        /* from view.high_contrast          */
static struct login_fonts fonts;        /* at view.text_size                */
static uint64_t last_input;             /* SIGN-IN: the last key or click   */
static uint64_t net_generation, wifi_generation;    /* as last read      */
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
    return headless != NULL ? headless : wm_window_surface(window);
}

static int32_t centre_y(void)
{
    return surface()->height / 2;
}

/* The same place as the lock screen's field (secure.c). */
static struct gfx_rect field_rect(void)
{
    return gfx_rect_make((surface()->width - FIELD_W) / 2 + shake_offset(), centre_y() + PX(40),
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

/* The sign-in's targets (the first stage's are welcome.c's items). */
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

/* The desktop picture from `path` (or DEFAULT_WALLPAPER, or none: the
 * gradient), covering the screen (backdrop.c). Also the lock screen's
 * (secure.c). */
bool login_backdrop_load(struct login_backdrop *b, const char *path, int32_t width,
                         int32_t height)
{
    struct gfx_surface image;
    bool have = gfx_image_load(path, &image, NULL) == 0 ||
                gfx_image_load(DEFAULT_WALLPAPER, &image, NULL) == 0;
    bool made = login_backdrop_set(b, have ? &image : NULL, width, height);
    if (have)
        gfx_surface_free(&image);
    return made;
}

/* The backdrop for this screen's size, blurred at once: both stages
 * show the blurred picture (owner, 31 December 2026). The blur is made
 * once per size, before the first frame; what it costs is said once in
 * the log (the first frame waits for it). */
static void paint_background(void)
{
    struct gfx_surface *s = surface();
    if (headless != NULL)
        login_backdrop_set(&backdrop, NULL, s->width, s->height);
    else
        login_backdrop_load(&backdrop, DEFAULT_WALLPAPER, s->width, s->height);
    uint64_t start = uptime_ms();
    bool blurred = login_backdrop_blur(&backdrop);
    static bool told;
    if (headless == NULL && !told && backdrop.have_sharp) {
        told = true;
        if (blurred)
            printf("login: the blurred picture (%dx%d) took %llu ms\n", (int)s->width,
                   (int)s->height, (unsigned long long)(uptime_ms() - start));
        else
            printf("login: no memory for the blurred picture: the sharp one is shaded\n");
    }
}

/* THE FACE'S CLOCK (face.c): the time the first stage shows. The self-
 * test's screen shows the golden moment, so its pictures don't follow the
 * clock. Returns what changed: 0 nothing, 1 the minute, 2 the day (or
 * whether the time is known). */
static int read_time(void)
{
    struct date_time t;
    bool known = true;
    if (headless != NULL) {
        login_face_golden_time(&t);
    } else {
        int64_t seconds = 0;
        known = unix_time(&seconds) == 0 && seconds > 0;
        if (known)
            time_from_unix(seconds, &t);
    }
    int changed = 0;
    if (known != view.time_known || (known && (t.year != view.time.year ||
                                               t.month != view.time.month ||
                                               t.day != view.time.day)))
        changed = 2;
    else if (known && (t.hour != view.time.hour || t.minute != view.time.minute))
        changed = 1;
    view.time_known = known;
    if (known)
        view.time = t;
    return changed;
}

/* When to look at the clock again: just after the next minute begins. */
static uint64_t next_minute_at(void)
{
    return uptime_ms() + login_face_tick_ms(view.time_known ? view.time.second : 0);
}

static void present(void)
{
    if (window != NULL)
        wm_window_present(window, NULL, 0);
}

/* The round picture: the name's first letter, or '?' before a name. */
static void draw_avatar(struct gfx_surface *s, int32_t cy)
{
    float cx = (float)s->width / 2.0f;
    if (step == STEP_NAME && have_k_picture) {
        int32_t d = (int32_t)(2.0f * AVATAR_R);
        gfx_blit_scaled(s, gfx_rect_make((int32_t)cx - d / 2, cy - d / 2, d, d), &k_picture,
                        gfx_surface_rect(&k_picture), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
        gfx_draw_circle(s, cx, (float)cy, AVATAR_R, 2.0f, pal.avatar_edge);
        return;
    }
    gfx_fill_circle(s, cx, (float)cy, AVATAR_R, pal.accent);
    gfx_draw_circle(s, cx, (float)cy, AVATAR_R, 2.0f, pal.avatar_edge);
    char initial[2] = { step != STEP_NAME && name[0] != '\0' ? name[0] : '?', 0 };
    if (initial[0] >= 'a' && initial[0] <= 'z')
        initial[0] = (char)(initial[0] - 'a' + 'A');
    else if ((unsigned char)initial[0] >= 0x80)
        initial[0] = '?';               /* a name's first byte of UTF-8 */
    gfx_draw_text_in(s, fonts.huge, gfx_rect_make((int32_t)cx - 40, cy - 20, 80, 40), initial,
                     GFX_ALIGN_CENTER, pal.on_accent);
}

/* The field: the name as text (its end, if too long), a password as dots -
 * and not one dot per character beyond what fits. */
static void draw_field(struct gfx_surface *s, bool can_go)
{
    struct gfx_rect f = field_rect();
    gfx_fill_round_rect(s, f, FIELD_H / 2, pal.field);
    gfx_draw_round_rect(s, f, FIELD_H / 2, pal.high_contrast ? 2 : 1, pal.field_edge);
    struct gfx_rect text = gfx_rect_make(f.x + 18, f.y, f.w - 18 - FIELD_H, f.h);
    const char *typed = field();
    size_t length = strlen(typed);
    static const char *const placeholders[] = { "User name", "Password", "New password",
                                                "The same again" };
    if (busy) {
        gfx_draw_text_in(s, fonts.body, text, "Checking...", GFX_ALIGN_LEFT, pal.text_dim);
    } else if (length == 0) {
        gfx_draw_text_in(s, fonts.body, text, placeholders[step], GFX_ALIGN_LEFT, pal.text_dim);
        gfx_draw_vline(s, text.x, f.y + 10, f.h - 20, pal.text);
    } else if (step == STEP_NAME) {
        const char *start = typed;
        while (*start && gfx_text_width(fonts.body, start) > text.w - 4)
            start++;
        while ((*start & 0xC0) == 0x80)
            start++;
        int32_t top = f.y + (f.h - fonts.body->line_height) / 2;
        int32_t end_x = gfx_draw_text(s, fonts.body, text.x, top, start, pal.text);
        gfx_draw_vline(s, end_x + 1, f.y + 10, f.h - 20, pal.text);
    } else {
        size_t n = 0;                   /* characters, not UTF-8 bytes */
        for (size_t i = 0; i < length; i++)
            n += ((unsigned char)typed[i] & 0xC0) != 0x80;
        size_t max = (size_t)((text.w - 6) / DOT_STEP);
        if (n > max)
            n = max;
        for (size_t i = 0; i < n; i++)
            gfx_fill_circle(s, (float)text.x + 5.0f + (float)i * DOT_STEP,
                            (float)f.y + (float)f.h / 2.0f, 4.0f, pal.text);
        gfx_draw_vline(s, text.x + (int32_t)n * DOT_STEP + 2, f.y + 10, f.h - 20, pal.text);
    }
    struct gfx_rect g = go_rect();
    float gx = (float)g.x + (float)g.w / 2.0f, gy = (float)g.y + (float)g.h / 2.0f;
    uint32_t fill = can_go ? (hover == T_GO ? pal.accent_hot : pal.accent) : pal.off;
    gfx_fill_circle(s, gx, gy, 13.0f, fill);
    uint32_t arrow = can_go ? pal.on_accent : pal.high_contrast ? pal.window : pal.text;
    gfx_draw_line_smooth(s, gx - 6.0f, gy, gx + 5.0f, gy, 1.9f, arrow);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy - 4.0f, 1.9f, arrow);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy + 4.0f, 1.9f, arrow);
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
            LOGIN_PASSWORD_RULE_SHORT,
            "Type the new password again (Esc: start over)",
        };
        text = hints[step];
    }
    struct gfx_rect f = field_rect();
    struct gfx_rect m = gfx_rect_make((s->width - FIELD_W) / 2 - 120, f.y + f.h + 14,
                                      FIELD_W + 240, 2 * fonts.body->line_height);
    gfx_draw_text_wrapped(s, fonts.body, m, text, GFX_ALIGN_CENTER, alarm ? pal.alarm : pal.text_dim);
    /* Below the hint's two lines: the randomness line, while not ready. */
    login_draw_randomness(s, s->width / 2, m.y + m.h + 18, FIELD_W, fonts.small, &randomness,
                          &pal);
}

static void draw(void)
{
    struct gfx_surface *s = surface();
    if (stage == LOGIN_STAGE_FIRST) {
        /* THE FIRST STAGE: all of it is welcome.c's, from `view`. */
        view.width = s->width;
        view.height = s->height;
        login_draw_welcome(s, &backdrop, &view);
        present();
        return;
    }
    login_draw_ground(s, &backdrop, &pal, true);

    draw_avatar(s, centre_y() - PX(72));
    char title[96];
    if (step == STEP_NAME)
        strlcpy(title, "Log in to Kovalen", sizeof title);
    else if (step == STEP_PASSWORD)
        strlcpy(title, name, sizeof title);
    else
        snprintf(title, sizeof title, "New password for %s", name);
    gfx_draw_text_in(s, fonts.large, gfx_rect_make(0, centre_y() - PX(8), s->width, PX(28)), title,
                     GFX_ALIGN_CENTER, pal.text);
    draw_field(s, !busy && field()[0] != '\0' && (step != STEP_PASSWORD || waiting_ms() == 0));
    draw_hint(s);

    /* Accounts in memory: said with the kernel's reason (K1412), wrapped
     * to half the width, ending where the power buttons end (two lines at
     * 100 % text, at most four at 150 %: tests/host/login_test.c). */
    const char *memory = login_memory_line(info.flags);
    if (memory != NULL) {
        int32_t h = gfx_text_wrapped_height(fonts.small, memory, s->width / 2);
        if (h > 4 * fonts.small->line_height)
            h = 4 * fonts.small->line_height;
        gfx_draw_text_wrapped(s, fonts.small, gfx_rect_make(16, s->height - 16 - h,
                                                            s->width / 2, h),
                              memory, GFX_ALIGN_LEFT, pal.text);
    }

    /* Which build this is, above the power buttons (version.c). */
    login_draw_version(s, s->width - 16, power_rect(0).y - 12);
    login_draw_button(s, &pal, fonts.bold, power_rect(0), "Restart", hover == T_RESTART, false);
    login_draw_button(s, &pal, fonts.bold, power_rect(1), "Shut down", hover == T_SHUT_DOWN,
                      false);
    present();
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

/* Into the sign-in, at its first step, every field empty. The blur was
 * made before the first frame (paint_background); asking again costs
 * nothing, and makes it if there was no memory then. */
static void enter_sign_in(void)
{
    wipe(name);
    go_to(STEP_NAME);
    say("", false);
    shake_start = 0;
    wait_until = 0;
    hover = T_NONE;
    view.menu = LOGIN_MENU_NONE;
    login_backdrop_blur(&backdrop);
    stage = LOGIN_STAGE_SIGN_IN;
    last_input = uptime_ms();
}

/* Back to the first stage (Esc, or the time-out): everything typed is
 * wiped, the name too. */
static void leave_sign_in(void)
{
    wipe(name);
    go_to(STEP_NAME);
    say("", false);
    shake_start = 0;
    wait_until = 0;
    hover = T_NONE;
    view.focus = LOGIN_ITEM_LOG_IN;
    view.hover = -1;
    view.ring = false;
    view.menu = LOGIN_MENU_NONE;
    view.message[0] = '\0';
    stage = LOGIN_STAGE_FIRST;
    read_time();                        /* the face shows now, not then */
}

/* LOGIN_IDLE_MS after the last key or click in the sign-in (not while
 * the kernel checks a password): back to the first stage. True if so. */
static bool idle_back(uint64_t now)
{
    if (stage != LOGIN_STAGE_SIGN_IN || busy || now - last_input < LOGIN_IDLE_MS)
        return false;
    leave_sign_in();
    return true;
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
        say("Choose another one: " PASSWORD_RULE_TEXT ", no control characters, and not "
            "the built-in one.", true);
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
        /* K1481: the rule the kernel and accountk apply (characters, not
         * bytes; not a common password), refused here before anything is
         * sent, naming it. */
        if (!login_new_password_ok(password)) {
            wipe(password);
            say("Choose another one: " PASSWORD_RULE_TEXT ", and not the built-in one.",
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
    case STEP_NAME:     leave_sign_in(); break;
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

/* ------------------------------------------------- the first stage -- */

/* The colours and fonts for view.high_contrast and view.text_size. */
static void apply_look(void)
{
    login_palette_get(&pal, view.high_contrast);
    login_fonts_get(&fonts, view.text_size);
}

/* The layout in use, as the kernel says (anyone may ask). */
static void read_layout(void)
{
    struct input_state state;
    if (input_state(&state) < 0) {
        strlcpy(view.layout, "?", sizeof view.layout);
        return;
    }
    state.layout[INPUT_LAYOUT_NAME_MAX - 1] = '\0';
    strlcpy(view.layout, state.layout, sizeof view.layout);
}

/* The network as the panel shows it (desktop/netstatus.c's rule: Wi-Fi
 * bars when Wi-Fi is the link in use, or the only adapter; else the
 * wired icon). NET_STATUS and NET_WIFI_STATUS are anyone's to read. True
 * when anything shown changed. */
static bool read_network(void)
{
    struct net_status ns;
    struct net_wifi_status ws;
    memset(&ns, 0, sizeof ns);
    memset(&ws, 0, sizeof ws);
    bool have_ns = net_status(&ns) == 0;
    bool have_ws = wifi_status(&ws) == 0;
    if (have_ns && have_ws && ns.generation == net_generation &&
        ws.generation == wifi_generation && net_generation != 0)
        return false;
    net_generation = have_ns ? ns.generation : 0;
    wifi_generation = have_ws ? ws.generation : 0;
    bool wifi_present = have_ws && ws.state != NET_WIFI_NO_DEVICE;
    bool wifi_shown = wifi_present &&
        ((ns.flags & NET_STATUS_WIFI_PRIMARY) ||
         (ns.state != NET_STATE_ONLINE && ns.state != NET_STATE_LINK_UP && ns.adapters <= 1));
    memset(&view.net, 0, sizeof view.net);
    if (wifi_shown) {
        bool connected = ws.state == NET_WIFI_CONNECTED;
        view.net.kind = LOGIN_NET_WIFI;
        view.net.wifi_connected = connected;
        view.net.wifi_busy = ws.state == NET_WIFI_CONNECTING || ws.state == NET_WIFI_HANDSHAKE ||
                             ws.state == NET_WIFI_STARTING ||
                             (connected && !(ws.flags & NET_WIFI_FLAG_ONLINE));
        view.net.wifi_failed = ws.state == NET_WIFI_UNAVAILABLE ||
                               (ws.flags & NET_WIFI_FLAG_FAILED);
        view.net.quality = ws.quality;
        ws.ssid[sizeof ws.ssid - 1] = '\0';
        ws.message[sizeof ws.message - 1] = '\0';
        strlcpy(view.net.ssid, ws.ssid, sizeof view.net.ssid);
        strlcpy(view.net.wifi_message, ws.message, sizeof view.net.wifi_message);
    } else if (!have_ns || ns.state == NET_STATE_NO_ADAPTER) {
        view.net.kind = LOGIN_NET_NONE;
    } else {
        view.net.kind = ns.state == NET_STATE_ONLINE ? LOGIN_NET_ONLINE
                      : ns.state == NET_STATE_LINK_UP ? LOGIN_NET_LINK_UP : LOGIN_NET_UNPLUGGED;
    }
    view.net.ipv4 = ns.ipv4;
    view.net.speed_mbps = ns.speed_mbps;
    return true;
}

static int menu_of(int item)
{
    switch (item) {
    case LOGIN_ITEM_KEYBOARD: return LOGIN_MENU_KEYBOARD;
    case LOGIN_ITEM_NETWORK:  return LOGIN_MENU_NETWORK;
    case LOGIN_ITEM_ACCESS:   return LOGIN_MENU_ACCESS;
    case LOGIN_ITEM_POWER:    return LOGIN_MENU_POWER;
    }
    return LOGIN_MENU_NONE;
}

static void close_menu(void)
{
    view.menu = LOGIN_MENU_NONE;
    view.menu_focus = view.menu_hover = -1;
    view.message[0] = '\0';
}

/* Open an item's menu, the keys on its chosen row (or the first). */
static void open_menu(int item)
{
    if (item == LOGIN_ITEM_KEYBOARD)
        read_layout();
    else if (item == LOGIN_ITEM_NETWORK)
        read_network();
    view.menu = menu_of(item);
    view.menu_hover = -1;
    view.message[0] = '\0';
    int rows = login_menu_rows(&view);
    view.menu_focus = rows > 0 ? 0 : -1;
    for (int i = 0; i < rows; i++)
        if (login_menu_row_checked(&view, i)) {
            view.menu_focus = i;
            break;
        }
}

static void menu_say(const char *text, bool error)
{
    strlcpy(view.message, text, sizeof view.message);
    view.message_is_error = error;
}

/* A row chosen, by Enter, Space or a click. */
static void choose_row(int row)
{
    if (row < 0 || row >= login_menu_rows(&view))
        return;
    switch (view.menu) {
    case LOGIN_MENU_KEYBOARD: {
        /* The kernel's rule decides (SYS_INPUT_CONFIG, abi/input.h): with
         * nobody logged in, root and the session's login screen - this
         * program, when sessionk started it (K770) - may switch the
         * layout. Its words are shown when it refuses (a copy started by
         * hand, the secure screen up), never worked around. */
        int err = input_set_layout(keyboard_layouts[row].name);
        if (err == 0) {
            read_layout();
            close_menu();
            return;
        }
        struct input_explain why;
        const char *rule = input_refusal(INPUT_EXPLAIN_SET_LAYOUT, err, &why);
        char text[LOGIN_MESSAGE_MAX];
        snprintf(text, sizeof text, "Can't switch the layout: %s",
                 rule != NULL ? rule : error_name(err));
        menu_say(text, true);
        return;
    }
    case LOGIN_MENU_ACCESS:
        /* This login screen's own look, until someone logs in: there is
         * nobody yet whose settings could be changed or saved. */
        if (row == LOGIN_ACCESS_HIGH_CONTRAST)
            view.high_contrast = !view.high_contrast;
        else
            view.text_size = row == LOGIN_ACCESS_TEXT_150 ? 150
                           : row == LOGIN_ACCESS_TEXT_125 ? 125 : 100;
        apply_look();
        return;
    case LOGIN_MENU_POWER:
        do_power(row == LOGIN_POWER_RESTART ? POWER_RESTART : POWER_OFF);
        menu_say(message, message_is_error);
        say("", false);
        return;
    }
}

/* The item under the keys or the pointer used: Log in, or a menu (the
 * open one closes again). */
static void activate(int item)
{
    view.focus = item;
    if (item == LOGIN_ITEM_LOG_IN) {
        enter_sign_in();
        return;
    }
    if (view.menu == menu_of(item))
        close_menu();
    else
        open_menu(item);
}

/* The key whose press opened the sign-in from the first stage, while it
 * is held (0: none); key() drops its repeats. */
static uint16_t held_from_first;

static void first_key(const struct input_event *e)
{
    bool shift = (e->modifiers & (MOD_LEFT_SHIFT | MOD_RIGHT_SHIFT)) != 0;
    bool press = e->action == KEY_ACTION_PRESS;
    int rows = login_menu_rows(&view);
    view.ring = true;                   /* a key: show where the keys go */
    if (view.menu != LOGIN_MENU_NONE) {
        switch (e->key) {
        case KEY_ESCAPE:
            close_menu();
            break;
        case KEY_UP:
            if (rows > 0)
                view.menu_focus = (view.menu_focus + rows - 1) % rows;
            break;
        case KEY_DOWN:
            if (rows > 0)
                view.menu_focus = (view.menu_focus + 1) % rows;
            break;
        case KEY_TAB:
            if (rows > 0)
                view.menu_focus = (view.menu_focus + (shift ? rows - 1 : 1)) % rows;
            break;
        case KEY_ENTER: case KEY_KP_ENTER: case KEY_SPACE:
            if (!press)
                break;
            if (rows > 0 && view.menu_focus >= 0)
                choose_row(view.menu_focus);
            else
                close_menu();
            break;
        default:
            break;
        }
    } else {
        switch (e->key) {
        case KEY_TAB:
            view.focus = (view.focus + (shift ? LOGIN_ITEMS - 1 : 1)) % LOGIN_ITEMS;
            break;
        case KEY_RIGHT:
            view.focus = (view.focus + 1) % LOGIN_ITEMS;
            break;
        case KEY_LEFT:
            view.focus = (view.focus + LOGIN_ITEMS - 1) % LOGIN_ITEMS;
            break;
        case KEY_ENTER: case KEY_KP_ENTER: case KEY_SPACE:
            if (press) {
                activate(view.focus);
                /* Held, that key repeats into the sign-in now open: its
                 * repeats are dropped until it is let go (key()). */
                if (stage == LOGIN_STAGE_SIGN_IN)
                    held_from_first = e->key;
            }
            break;
        default:
            break;                      /* dropped: no field takes it */
        }
    }
    draw();
}

static void first_pointer(const struct input_event *e)
{
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    int item = login_item_at(&view, e->x, e->y);
    int row = login_menu_row_at(&view, e->x, e->y);
    bool redraw = false;
    if (item != view.hover) {
        view.hover = item;
        redraw = true;
    }
    int menu_hover = row >= 0 ? row : -1;
    if (menu_hover != view.menu_hover) {
        view.menu_hover = menu_hover;
        redraw = true;
    }
    if (down) {
        view.ring = false;              /* the ring is for the keys */
        redraw = true;
        if (view.menu != LOGIN_MENU_NONE && row != -2) {
            if (row >= 0) {             /* a row; elsewhere in the menu: nothing */
                view.menu_focus = row;
                choose_row(row);
            }
        } else if (item >= 0) {
            activate(item);
        } else {
            close_menu();               /* a click on the picture */
        }
    }
    if (redraw)
        draw();
}

static void key(const struct input_event *e)
{
    /* The Enter or Space that opened the sign-in, still held: its repeats
     * would type spaces into the name or say "Type your user name."; they
     * go nowhere until its release. */
    if (held_from_first != 0 && e->key == held_from_first) {
        if (e->action == KEY_ACTION_RELEASE)
            held_from_first = 0;
        if (e->action != KEY_ACTION_PRESS)
            return;
        held_from_first = 0;            /* pressed again: a new press */
    }
    bool caps = (e->modifiers & MOD_CAPS_LOCK) != 0;
    if (caps != caps_lock) {
        caps_lock = caps;
        if (e->action == KEY_ACTION_RELEASE || busy)
            draw();                     /* the warning comes or goes */
    }
    if (e->action == KEY_ACTION_RELEASE || busy)
        return;
    if (stage == LOGIN_STAGE_FIRST) {
        first_key(e);                   /* no field: nothing typed is kept */
        return;
    }
    last_input = uptime_ms();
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
    default: {
        /* kui's rules, AltGr characters included (keys.c, R2-1). */
        uint32_t text[LOGIN_KEY_TEXT_MAX];
        size_t n = login_key_text(e, text);
        if (n == 0)
            return;
        for (size_t i = 0; i < n; i++) {
            /* Names are lower case: type "Alice", get "alice". */
            uint32_t c = text[i];
            if (step == STEP_NAME && c >= 'A' && c <= 'Z')
                c += 32;
            type_into(field(), c);
        }
        if (step != STEP_PASSWORD || waiting_ms() == 0)
            say("", false);
        break;
    }
    }
    draw();
}

static void pointer(const struct input_event *e)
{
    if (stage == LOGIN_STAGE_FIRST) {
        first_pointer(e);
        return;
    }
    /* Any pointer use keeps the sign-in up (unlike the lock screen,
     * where only keys and clicks do): moving the mouse is what the
     * randomness line asks for, and must not drop the person back. */
    last_input = uptime_ms();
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

/* What the screen needs before its first frame, window or not. */
static void prepare(void)
{
    memset(&view, 0, sizeof view);
    view.text_size = 100;
    view.focus = LOGIN_ITEM_LOG_IN;
    view.hover = view.menu_focus = view.menu_hover = -1;
    view.menu = LOGIN_MENU_NONE;
    net_generation = wifi_generation = 0;
    apply_look();
    read_layout();
    read_network();
    have_k_picture = gfx_image_load(LOGIN_AVATAR, &k_picture, NULL) == 0;
    login_randomness_read(&randomness);
    stage = LOGIN_STAGE_FIRST;
    read_time();
    paint_background();
    draw();
}

/* A new minute in the first stage: only the clock is drawn again (its box
 * holds every time: face.c), clipped, and only it is sent to the screen;
 * a new day draws everything (the day word, the date, the calendar). */
static void minute_tick(void)
{
    int changed = read_time();
    if (stage != LOGIN_STAGE_FIRST || changed == 0)
        return;
    if (changed == 2 || window == NULL) {
        draw();
        return;
    }
    struct login_face_look look;
    struct login_face face;
    login_welcome_face(&view, &look, &face);
    struct gfx_surface *s = surface();
    struct gfx_rect area = gfx_rect_intersect(face.clock_area, gfx_surface_rect(s));
    if (!face.shown || area.w <= 0 || area.h <= 0) {
        draw();
        return;
    }
    gfx_set_clip(s, area);
    login_draw_welcome(s, &backdrop, &view);
    gfx_reset_clip(s);
    wm_window_present(window, &area, 1);
}

/* ------------------------------------------------- the self-test's way -- */

/* login --selftest (selftest.c) drives this screen through the same key,
 * pointer and time-out code a window would, drawing into `s` and
 * presenting nothing. Its backdrop is the gradient alone (no picture), so
 * the first stage's golden image doesn't follow the wallpaper file. */
void login_screen_headless(struct gfx_surface *s)
{
    headless = s;
    window = NULL;
    login_info(&info);                  /* (not the login screen: flags 0) */
    prepare();
}

void login_screen_key(const struct input_event *e)
{
    key(e);
}

void login_screen_pointer(const struct input_event *e)
{
    pointer(e);
}

void login_screen_idle(uint64_t now)
{
    if (idle_back(now))
        draw();
}

enum login_stage login_screen_stage(void)
{
    return stage;
}

const struct login_welcome *login_screen_view(void)
{
    return &view;
}

const char *login_screen_said(void)
{
    return message;
}

size_t login_screen_typed(void)
{
    return strlen(name) + strlen(password) + strlen(old_password) + strlen(again);
}

uint64_t login_screen_last_input(void)
{
    return last_input;
}

void login_screen_end(void)
{
    wipe_password();
    wipe(name);
    login_backdrop_free(&backdrop);
    if (have_k_picture)
        gfx_surface_free(&k_picture);
    have_k_picture = false;
    headless = NULL;
}

/* -------------------------------------------------------------- main -- */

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
    prepare();
    uint64_t next_look = uptime_ms() + RANDOMNESS_POLL_MS;
    uint64_t next_net = uptime_ms() + NETWORK_POLL_MS;
    uint64_t next_minute = next_minute_at();
    for (;;) {
        struct wm_event e;
        /* While the field shakes, a frame every step; while a wait runs,
         * wake up to count it down; while the randomness line is shown,
         * look at the generator again every RANDOMNESS_POLL_MS; in the
         * sign-in, wake for its time-out. */
        bool shaking = shake_start != 0, counting = waiting_ms() > 0;
        bool looking = login_randomness_shown(&randomness);
        uint64_t timeout = shaking ? SHAKE_FRAME_MS : counting ? 250 : TIMEOUT_FOREVER;
        uint64_t now = uptime_ms();
        if (stage == LOGIN_STAGE_FIRST) {
            /* The corner's network item follows the link (the panel's pace). */
            uint64_t until = next_net > now ? next_net - now : 0;
            if (until < timeout)
                timeout = until;
            /* The face's clock: at the next minute (face.c). */
            until = next_minute > now ? next_minute - now : 0;
            if (until < timeout)
                timeout = until;
        }
        if (looking) {
            uint64_t until = next_look > now ? next_look - now : 0;
            if (until < timeout)
                timeout = until;
        }
        if (stage == LOGIN_STAGE_SIGN_IN && !busy) {
            uint64_t idle_at = last_input + LOGIN_IDLE_MS;
            uint64_t until = idle_at > now ? idle_at - now : 0;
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
            if (stage == LOGIN_STAGE_SIGN_IN &&
                (before.bits != randomness.bits || before.ready != randomness.ready ||
                 before.known != randomness.known))
                draw();                 /* the line is the sign-in's alone */
        }
        if (idle_back(uptime_ms()))
            draw();
        if (uptime_ms() >= next_minute) {
            minute_tick();
            next_minute = next_minute_at();
        }
        if (stage == LOGIN_STAGE_FIRST && uptime_ms() >= next_net) {
            next_net = uptime_ms() + NETWORK_POLL_MS;
            if (read_network())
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
