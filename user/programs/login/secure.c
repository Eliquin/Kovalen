/*
 * secure.c - the secure screen: `login --secure` (docs/SERVICES.md
 * section 14, boot hardening item 9).
 *
 * The kernel starts this program, as `nobody`, over the desktop - never
 * the desktop itself, so a desktop that misbehaves (or a program that
 * took it over) can neither draw a fake one nor read what is typed here.
 * It opens the screen and the input with DISPLAY_OPEN_SECURE and
 * INPUT_OPEN_SECURE, which only this process may do: while it runs the
 * desktop's frames are dropped and it gets no keys or clicks.
 *
 * It asks the kernel why it was started (LOGIN_SECURE_INFO):
 *
 *   LOGIN_SECURE_ATTENTION   Ctrl+Alt+Del was pressed on the desktop:
 *                            Lock / Sign out / Cancel.
 *   LOGIN_SECURE_LOCKED      the session is locked. THE CURTAIN: the
 *                            blurred wallpaper and the face (face.c,
 *                            owner 31 December 2026: the day in big
 *                            capitals, the clock - hours and minutes -
 *                            with the date, the month's calendar) and
 *                            "Press Ctrl+Alt+Del to unlock", in the
 *                            locked person's week start, date order,
 *                            12/24-hour clock and high contrast (K580),
 *                            which the desktop gave the kernel
 *                            (LOGIN_LOCK_LOOK) and this program, as
 *                            nobody, may only read (LOGIN_SECURE_LOOK):
 *                            nothing else about the person. Only
 *                            Ctrl+Alt+Del (WM_EVENT_ATTENTION, which no
 *                            program can fake) lifts it to THE SIGN-IN:
 *                            the blurred wallpaper, the name and a
 *                            password field. The kernel checks the
 *                            password (LOGIN_UNLOCK, only this process
 *                            may) and ends the lock; then this exits.
 *   LOGIN_SECURE_ROOT        a root dialog's request (K1400; audit 15 r3
 *                            F1, owner 31 December 2026): THE ROOT
 *                            PROMPT (rootprompt.c) - who asks and for
 *                            what, as the kernel read them
 *                            (LOGIN_SECURE_ROOT_INFO), and root's
 *                            password, which the kernel checks
 *                            (LOGIN_SECURE_ROOT_ANSWER). Right: this
 *                            exits and the dialog's job starts. Cancel,
 *                            Esc: refused. Wrong: said here, try again.
 *                            If the request ends on its own (time-out,
 *                            the asking program gone) the kernel ends
 *                            this screen; a lock turns it into the
 *                            curtain. Root's password field is locked
 *                            until the person presses Ctrl+Alt+Del here
 *                            (owner, 31 December 2026: the kernel sees
 *                            the key and says so in the request's flags;
 *                            a program's copy never can). No key or
 *                            click counts for
 *                            LOGIN_ROOT_ARM_MS after it shows, nor a key
 *                            held from before (it may come up while the
 *                            person types elsewhere); the answer names
 *                            the request it is for; a card too tall for
 *                            the screen offers Cancel only (K1400
 *                            review F4, F5, F8).
 *
 * The lock lives in the kernel, not here: if this program crashes, the
 * kernel keeps the desktop covered and starts it again (three crashes in
 * a minute end the session instead).
 *
 * After LOGIN_IDLE_MS without a key or a click, or Esc in an empty field,
 * the curtain comes down again and what was typed is forgotten. The
 * blurred wallpaper of the curtain and the sign-in is made once, at the
 * start, in backdrop.c, which the login screen shares (its first stage
 * looks exactly like the curtain, its sign-in like the sign-in). The
 * curtain is drawn again only when a minute turns - the clock's box alone
 * (face.c's clock_area), clipped and sent alone - or the day, the look or
 * the stage changes; the kernel's state is still read once a second. Wrong
 * passwords make the next try wait, as at the login screen (the kernel
 * says how long: LOGIN_WAIT).
 */
#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"
#include "lib/time.h"
#include "security.h"
#include "kui/theme.h"
#include "login.h"

#define FIELD_MAX       128
#define FIELD_W         300
#define FIELD_H         36
#define AVATAR_R        48.0f
#define MENU_W          260
#define MENU_H          40
#define MENU_GAP        10
#define TICK_MS         1000
#define SHAKE_FRAME_MS  40      /* the field's shake after a wrong password */

#define TEXT            gfx_rgb(0xFF, 0xFF, 0xFF)
#define TEXT_DIM        gfx_rgb(0xC5, 0xC5, 0xC5)
#define ALARM           gfx_rgb(0xFF, 0x8A, 0x80)
#define ACCENT          gfx_rgb(0x2D, 0x7D, 0xD2)

enum stage { MENU, CURTAIN, SIGN_IN, LEAVING, ROOT };
enum item { ITEM_LOCK, ITEM_SIGN_OUT, ITEM_CANCEL, ITEMS };

static const char *const item_names[ITEMS] = { "Lock", "Sign out", "Cancel" };

static struct {
    struct wm_window  *window;
    struct login_backdrop backdrop;     /* sharp and blurred (backdrop.c)   */
    const struct gfx_font *font, *font_hint, *font_large, *font_huge;
    /* THE CURTAIN (face.c): the locked person's look, the time shown and
     * where everything is; `drawn` is the stage last drawn, so a stage
     * change draws everything. */
    struct login_curtain curtain;
    struct login_face  face;
    enum stage         drawn;
    bool               drawn_once;
    enum stage         stage;
    int                selected;        /* MENU: the item under the keys    */
    int                hover;           /* MENU: the item under the pointer */
    char               name[32];        /* who is logged in                 */
    char               password[FIELD_MAX];
    char               message[64];
    char               status[64];      /* LEAVING: "Signing out..."        */
    bool               checking;
    uint64_t           wait_until;      /* uptime: the next try is looked at */
    uint64_t           last_input;
    uint64_t           shake_start;     /* uptime of a wrong password; 0: still */
    bool               caps_lock;       /* as the last key event said         */
    /* ROOT (K1400): the request as the kernel read it, the card's theme,
     * and where the keys are. */
    struct login_secure_root root;
    struct kui_theme   root_theme;
    int                root_focus, root_hover;
    bool               root_ring;
    struct login_root_arm root_arm;     /* no key counts before it is armed */
    /* A request that creates an account (K1401): its password, twice,
     * typed here and sent only to the kernel. */
    char               fresh[LOGIN_ROOT_NEW_PASSWORD_MAX + 1];
    char               again[LOGIN_ROOT_NEW_PASSWORD_MAX + 1];
} sc;

/* A wrong password shakes the field a few pixels left and right, dying
 * down over 0.4 s - as the login screen does (main.c). */
static const int8_t shake_steps[] = { -9, 9, -7, 7, -5, 5, -3, 3, -1, 0 };

static int32_t shake_offset(void)
{
    if (sc.shake_start == 0)
        return 0;
    uint64_t frame = (uptime_ms() - sc.shake_start) / SHAKE_FRAME_MS;
    if (frame >= sizeof shake_steps) {
        sc.shake_start = 0;
        return 0;
    }
    return shake_steps[frame];
}

/* ----------------------------------------------------------- helpers -- */

static struct gfx_surface *surface(void)
{
    return wm_window_surface(sc.window);
}

/* Characters, not bytes (LOGIN_NEW_PASSWORD_MIN counts characters). */
static size_t utf8_characters(const char *text)
{
    size_t n = 0;
    for (; *text != '\0'; text++)
        if (((unsigned char)*text & 0xC0) != 0x80)
            n++;
    return n;
}

static void wipe_field(char *field, size_t size)
{
    volatile char *p = field;
    for (size_t i = 0; i < size; i++)
        p[i] = 0;
}

static void forget_password(void)
{
    wipe_field(sc.password, sizeof sc.password);
    wipe_field(sc.fresh, sizeof sc.fresh);
    wipe_field(sc.again, sizeof sc.again);
}

static uint64_t waiting_ms(void)
{
    uint64_t now = uptime_ms();
    return sc.wait_until > now ? sc.wait_until - now : 0;
}

static void learn_wait(void)
{
    int64_t ms = login_wait(sc.name);
    sc.wait_until = ms > 0 ? uptime_ms() + (uint64_t)ms : 0;
}

/* The curtain's look and time, read again: 0 nothing changed, 1 the
 * minute, 2 the day, the look or whether the time is known (everything
 * moves). The look is the locked person's, from the kernel; one it
 * refuses to give, or doesn't know, is the default one (24-hour, weeks
 * from Monday, day first) - never a guess about the person. */
static int curtain_refresh(void)
{
    struct login_curtain *c = &sc.curtain;
    struct login_face_look look;
    struct login_lock_look given;
    memset(&given, 0, sizeof given);
    login_face_look_from_lock(login_secure_look(&given) == 0 ? &given : NULL, &look);
    struct date_time t;
    memset(&t, 0, sizeof t);
    int64_t seconds = 0;
    bool known = unix_time(&seconds) == 0 && seconds > 0;
    if (known)
        time_from_unix(seconds, &t);
    struct gfx_surface *s = surface();
    int changed = 0;
    if (memcmp(&look, &c->look, sizeof look) != 0 || known != c->time_known ||
        s->width != c->width || s->height != c->height ||
        (known && (t.year != c->time.year || t.month != c->time.month || t.day != c->time.day)))
        changed = 2;
    else if (known && (t.hour != c->time.hour || t.minute != c->time.minute))
        changed = 1;
    c->look = look;
    c->time_known = known;
    c->time = t;
    c->width = s->width;
    c->height = s->height;
    login_face_layout(&c->look, known ? &c->time : NULL, c->width, c->height, &sc.face);
    return changed;
}

/* The two backgrounds, blurred at once: the sign-in comes straight after
 * Ctrl+Alt+Del. Without memory: a plain gradient is drawn. */
static void make_backgrounds(void)
{
    struct gfx_surface *s = surface();
    if (login_backdrop_load(&sc.backdrop, DEFAULT_WALLPAPER, s->width, s->height))
        login_backdrop_blur(&sc.backdrop);
}

/* ------------------------------------------------------------ layout -- */

static int32_t centre_y(void)
{
    return surface()->height / 2;
}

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

static struct gfx_rect item_rect(int i)
{
    int32_t top = centre_y() - (ITEMS * (MENU_H + MENU_GAP)) / 2 + 30;
    return gfx_rect_make((surface()->width - MENU_W) / 2, top + i * (MENU_H + MENU_GAP), MENU_W,
                         MENU_H);
}

static int item_at(int32_t x, int32_t y)
{
    for (int i = 0; i < ITEMS; i++)
        if (gfx_rect_contains(item_rect(i), x, y))
            return i;
    return -1;
}

/* ------------------------------------------------------------ drawing -- */

static void draw_background(struct gfx_surface *s, bool blurred)
{
    login_draw_backdrop(s, &sc.backdrop, blurred);
}

static void draw_curtain(struct gfx_surface *s)
{
    login_draw_curtain(s, &sc.backdrop, &sc.curtain, &sc.face);
    login_draw_version(s, s->width - 18, s->height - 14);
}

static void draw_avatar(struct gfx_surface *s, int32_t cy)
{
    float cx = (float)s->width / 2.0f;
    gfx_fill_circle(s, cx, (float)cy, AVATAR_R, ACCENT);
    gfx_draw_circle(s, cx, (float)cy, AVATAR_R, 2.0f, gfx_rgba(255, 255, 255, 0x60));
    char initial[2] = { sc.name[0] != '\0' ? sc.name[0] : '?', 0 };
    if (initial[0] >= 'a' && initial[0] <= 'z')
        initial[0] = (char)(initial[0] - 'a' + 'A');
    gfx_draw_text_in(s, sc.font_huge, gfx_rect_make((int32_t)cx - 40, cy - 20, 80, 40), initial,
                     GFX_ALIGN_CENTER, TEXT);
}

static void draw_sign_in(struct gfx_surface *s)
{
    draw_background(s, true);
    draw_avatar(s, centre_y() - 72);
    gfx_draw_text_in(s, sc.font_large, gfx_rect_make(0, centre_y() - 8, s->width, 28), sc.name,
                     GFX_ALIGN_CENTER, TEXT);

    struct gfx_rect f = field_rect();
    gfx_fill_round_rect(s, f, FIELD_H / 2, gfx_rgba(255, 255, 255, 0x22));
    gfx_draw_round_rect(s, f, FIELD_H / 2, 1, gfx_rgba(255, 255, 255, 0x50));
    struct gfx_rect text = gfx_rect_make(f.x + 18, f.y, f.w - 18 - FIELD_H, f.h);
    size_t length = strlen(sc.password);
    if (sc.checking) {
        gfx_draw_text_in(s, sc.font, text, "Checking...", GFX_ALIGN_LEFT, TEXT_DIM);
    } else if (length == 0) {
        gfx_draw_text_in(s, sc.font, text, "Password", GFX_ALIGN_LEFT, TEXT_DIM);
        gfx_draw_vline(s, text.x, f.y + 10, f.h - 20, TEXT);
    } else {
        /* Dots - and not even one per character beyond what fits. */
        size_t n = length;
        int32_t max = (text.w - 6) / 12;
        if ((int32_t)n > max)
            n = (size_t)max;
        for (size_t i = 0; i < n; i++)
            gfx_fill_circle(s, (float)text.x + 5.0f + (float)i * 12.0f,
                            (float)f.y + (float)f.h / 2.0f, 4.0f, TEXT);
        gfx_draw_vline(s, text.x + (int32_t)n * 12 + 2, f.y + 10, f.h - 20, TEXT);
    }
    uint64_t wait = (waiting_ms() + 999) / 1000;
    struct gfx_rect g = go_rect();
    float gx = (float)g.x + (float)g.w / 2.0f, gy = (float)g.y + (float)g.h / 2.0f;
    gfx_fill_circle(s, gx, gy, 13.0f,
                    length > 0 && wait == 0 ? ACCENT : gfx_rgba(255, 255, 255, 0x20));
    gfx_draw_line_smooth(s, gx - 6.0f, gy, gx + 5.0f, gy, 1.9f, TEXT);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy - 4.0f, 1.9f, TEXT);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy + 4.0f, 1.9f, TEXT);

    char line[96];
    const char *hint = sc.message[0] != '\0' ? sc.message : "Locked - type your password";
    bool alarm = sc.message[0] != '\0';
    if (sc.caps_lock && !sc.checking) {
        /* First: it is why a right password fails (as at login, main.c). */
        if (sc.message[0] != '\0')
            snprintf(line, sizeof line, "Caps Lock is on. %s", sc.message);
        else
            strlcpy(line, "Caps Lock is on", sizeof line);
        hint = line;
        alarm = true;
    } else if (wait > 0) {
        if (sc.message[0] != '\0')
            snprintf(line, sizeof line, "%s - try again in %lu s", sc.message,
                     (unsigned long)wait);
        else
            snprintf(line, sizeof line, "Too many wrong passwords. Try again in %lu s.",
                     (unsigned long)wait);
        hint = line;
        alarm = true;
    }
    gfx_draw_text_in(s, sc.font_hint, gfx_rect_make(0, f.y + f.h + 14, s->width,
                                                     sc.font_hint->line_height),
                     hint, GFX_ALIGN_CENTER, alarm ? ALARM : TEXT_DIM);
    /* While the random generator is not ready (randomness.c; looked at
     * again on every key and once a second with the clock). */
    struct login_randomness randomness;
    login_randomness_read(&randomness);
    login_draw_randomness(s, s->width / 2, f.y + f.h + 14 + sc.font_hint->line_height + 18,
                          FIELD_W, sc.font, &randomness, NULL);
    login_draw_version(s, s->width - 18, s->height - 14);
}

static void draw_menu(struct gfx_surface *s)
{
    draw_background(s, true);
    struct gfx_rect first = item_rect(0);
    draw_avatar(s, first.y - 110);
    gfx_draw_text_in(s, sc.font_large, gfx_rect_make(0, first.y - 50, s->width, 28), sc.name,
                     GFX_ALIGN_CENTER, TEXT);
    for (int i = 0; i < ITEMS; i++) {
        struct gfx_rect r = item_rect(i);
        bool hot = i == sc.selected || i == sc.hover;
        gfx_fill_round_rect(s, r, 6, i == sc.selected ? gfx_rgba(255, 255, 255, 0x40)
                                     : hot ? gfx_rgba(255, 255, 255, 0x28)
                                           : gfx_rgba(255, 255, 255, 0x14));
        if (i == sc.selected)
            gfx_draw_round_rect(s, r, 6, 1, gfx_rgba(255, 255, 255, 0x90));
        gfx_draw_text_in(s, sc.font_large, r, item_names[i], GFX_ALIGN_CENTER, TEXT);
    }
    struct gfx_rect last = item_rect(ITEMS - 1);
    gfx_draw_text_in(s, sc.font, gfx_rect_make(0, last.y + last.h + 18, s->width, 20),
                     sc.message[0] != '\0' ? sc.message : "Up and Down to choose, Enter to go",
                     GFX_ALIGN_CENTER, sc.message[0] != '\0' ? ALARM : TEXT_DIM);
}

/* THE ROOT PROMPT's view of what is on now (rootprompt.c draws it). */
static void root_view(struct login_root_view *v)
{
    struct gfx_surface *s = surface();
    memset(v, 0, sizeof *v);
    v->width = s->width;
    v->height = s->height;
    v->text_size = login_text_size(sc.root.text_size);
    v->high_contrast = (sc.root.look & LOGIN_ROOT_LOOK_HIGH_CONTRAST) != 0;
    v->theme = &sc.root_theme;
    v->program = sc.root.program;
    v->title = sc.root.title;
    v->system = (sc.root.flags & LOGIN_SECURE_ROOT_SYSTEM) != 0;
    v->agent = (sc.root.flags & LOGIN_SECURE_ROOT_AGENT) != 0 ? sc.root.agent : "";
    v->what = sc.root.what;
    v->action = sc.root.action[0] != '\0' ? sc.root.action : "Allow";
    v->typed = strlen(sc.password);
    v->focus = sc.root_focus;
    v->hover = sc.root_hover;
    v->ring = sc.root_ring;
    v->attended = (sc.root.flags & LOGIN_SECURE_ROOT_ATTENDED) != 0;
    v->new_account = (sc.root.flags & LOGIN_SECURE_ROOT_NEW_ACCOUNT) != 0;
    v->typed_new = strlen(sc.fresh);
    v->typed_again = strlen(sc.again);
    v->checking = sc.checking;
    v->caps_lock = sc.caps_lock && !sc.checking;
    v->wait_s = (uint32_t)((waiting_ms() + 999) / 1000);
    v->closes_s = sc.root.seconds_left;
    strlcpy(v->message, sc.message, sizeof v->message);
}

static void draw_root(struct gfx_surface *s)
{
    struct login_root_view v;
    root_view(&v);
    login_draw_root(s, &sc.backdrop, &v);
    /* Armed LOGIN_ROOT_ARM_MS after the person could first see it
     * (K1400 review F5). */
    login_root_arm_start(&sc.root_arm, uptime_ms());
}

/* The card doesn't fit this screen (K1400 review F8): only Cancel. */
static bool root_too_long(void)
{
    struct login_root_view v;
    root_view(&v);
    struct login_root_layout l;
    login_root_layout(&v, &l);
    return l.too_long;
}

/* The card's theme, as the person has it (the dialog read their settings
 * and the kernel passed them on: only looks). High contrast wins; light
 * is the light theme file; else the dark one compiled in. */
static void root_theme(void)
{
    if (sc.root.look & LOGIN_ROOT_LOOK_HIGH_CONTRAST) {
        sc.root_theme = *kui_theme_builtin_high_contrast();
        return;
    }
    sc.root_theme = *kui_theme_builtin();
    if (!(sc.root.look & LOGIN_ROOT_LOOK_LIGHT))
        return;
    static char text[16384];
    int h = file_open(LOGIN_LIGHT_THEME, FILE_READ);
    if (h < 0)
        return;                         /* the dark one, rather than nothing */
    long n = file_read(h, text, sizeof text);
    handle_close(h);
    struct kui_theme_error err;
    struct kui_theme light;
    if (n > 0 && (size_t)n < sizeof text &&
        kui_theme_parse(text, (size_t)n, kui_theme_builtin(), &light, &err) == 0)
        sc.root_theme = light;
}

/* Read the request again (the seconds left; a request gone ends us). */
static bool root_refresh(void)
{
    struct login_secure_root fresh;
    if (login_secure_root_info(&fresh) < 0)
        return false;
    /* Only the request this screen showed first (K1400 review F4; the
     * kernel binds it too): another one means ours is over. */
    if (sc.root.request != 0 && fresh.request != sc.root.request)
        return false;
    sc.root = fresh;
    return true;
}

static void draw(void)
{
    struct gfx_surface *s = surface();
    if (sc.stage == CURTAIN)
        curtain_refresh();
    sc.drawn = sc.stage;
    sc.drawn_once = true;
    switch (sc.stage) {
    case CURTAIN: draw_curtain(s); break;
    case SIGN_IN: draw_sign_in(s); break;
    case MENU:    draw_menu(s); break;
    case ROOT:    draw_root(s); break;
    case LEAVING:
        draw_background(s, true);
        gfx_draw_text_in(s, sc.font_large, gfx_rect_make(0, centre_y() - 14, s->width, 28),
                         sc.status, GFX_ALIGN_CENTER, TEXT);
        break;
    }
    wm_window_present(sc.window, NULL, 0);
}

/* ----------------------------------------------------------- actions -- */

static void go_to(enum stage stage)
{
    if (stage != SIGN_IN)
        forget_password();
    if (stage == CURTAIN && waiting_ms() == 0)
        sc.message[0] = '\0';
    sc.stage = stage;
    sc.last_input = uptime_ms();
}

static void leave(int code)
{
    forget_password();
    wm_window_close(sc.window);
    exit(code);
}

static void try_unlock(void)
{
    if (sc.password[0] == '\0' || waiting_ms() > 0 || sc.checking)
        return;
    sc.checking = true;
    sc.message[0] = '\0';
    draw();                             /* a wrong password takes a while */
    int r = login_unlock(sc.password);
    forget_password();
    sc.checking = false;
    sc.last_input = uptime_ms();
    if (r == 0)
        leave(0);                       /* the kernel uncovers the desktop */
    learn_wait();
    if (r == -EACCES) {
        strlcpy(sc.message, "Wrong password", sizeof sc.message);
        sc.shake_start = uptime_ms();
    }
    else if (r == -EAGAIN)
        sc.message[0] = '\0';
    else
        snprintf(sc.message, sizeof sc.message, "Can't check the password: %s", error_name(r));
}

/* The person's answer to a root request: root's password (the kernel
 * checks it; this program never decides), or NULL - refused. */
static void root_answer(bool allow)
{
    if (sc.checking)
        return;
    if (!allow) {
        forget_password();
        (void)login_secure_root_answer(NULL, sc.root.request);
        leave(0);
    }
    if (root_too_long())
        return;                         /* nothing to allow: Cancel only */
    if (!(sc.root.flags & LOGIN_SECURE_ROOT_ATTENDED)) {
        /* The field is locked until Ctrl+Alt+Del (the kernel refuses a
         * password before it too: -ENOTREADY). */
        strlcpy(sc.message, LOGIN_ROOT_PRESS, sizeof sc.message);
        return;
    }
    bool create = (sc.root.flags & LOGIN_SECURE_ROOT_NEW_ACCOUNT) != 0;
    if (create) {
        /* The new account's password first (K1401): the same rules the
         * dialog had - and the kernel checks them again. */
        if (utf8_characters(sc.fresh) < LOGIN_NEW_PASSWORD_MIN) {
            strlcpy(sc.message, "Give the new account a password of at least 4 characters",
                    sizeof sc.message);
            sc.root_focus = LOGIN_ROOT_NEW;
            return;
        }
        if (strcmp(sc.fresh, sc.again) != 0) {
            strlcpy(sc.message, "The two new passwords are not the same", sizeof sc.message);
            wipe_field(sc.again, sizeof sc.again);
            sc.root_focus = LOGIN_ROOT_AGAIN;
            return;
        }
    }
    if (sc.password[0] == '\0') {
        strlcpy(sc.message, "Type root's password, or press Esc to cancel.",
                sizeof sc.message);
        sc.root_focus = LOGIN_ROOT_FIELD;
        return;
    }
    if (waiting_ms() > 0)
        return;
    sc.checking = true;
    sc.message[0] = '\0';
    draw();                             /* a wrong password takes a while */
    static struct login_root_new_password fresh;
    int64_t r;
    if (create) {
        strlcpy(fresh.password, sc.fresh, sizeof fresh.password);
        strlcpy(fresh.again, sc.again, sizeof fresh.again);
        r = login_secure_root_answer_new(&fresh, sc.password, sc.root.request);
        wipe_field((char *)&fresh, sizeof fresh);
    } else {
        r = login_secure_root_answer(sc.password, sc.root.request);
    }
    wipe_field(sc.password, sizeof sc.password);    /* the new ones stay for a retry */
    if (r == 0)
        forget_password();
    sc.checking = false;
    sc.last_input = uptime_ms();
    if (r == 0)
        leave(0);                       /* the dialog's job starts now */
    sc.root_focus = LOGIN_ROOT_FIELD;
    switch (r) {
    case -EACCES:
        strlcpy(sc.message, "That is not root's password", sizeof sc.message);
        sc.shake_start = uptime_ms();
        break;
    case -EAGAIN:
        sc.message[0] = '\0';
        break;
    case -ENOKEY:
        strlcpy(sc.message, "Root has only its built-in password: nothing was done",
                sizeof sc.message);
        break;
    case -EHOSTDOWN: case -ETIMEDOUT:
        strlcpy(sc.message, "The accounts service isn't answering: try again",
                sizeof sc.message);
        break;
    case -EINVAL:                       /* the kernel's check of the new ones */
        strlcpy(sc.message, "The two new passwords are not the same", sizeof sc.message);
        wipe_field(sc.again, sizeof sc.again);
        sc.root_focus = LOGIN_ROOT_AGAIN;
        break;
    case -ERANGE:                       /* short, or the accounts' rule */
        strlcpy(sc.message, "That password can't be used: at least 4 characters, and not "
                "root's built-in one", sizeof sc.message);
        sc.root_focus = LOGIN_ROOT_NEW;
        break;
    case -ENOTREADY:                    /* Ctrl+Alt+Del not seen by the kernel */
        strlcpy(sc.message, LOGIN_ROOT_PRESS, sizeof sc.message);
        (void)root_refresh();
        break;
    case -ENOENT: case -EPERM:
        leave(1);                       /* the request is over */
        break;
    default:
        snprintf(sc.message, sizeof sc.message, "Can't check the password: %s",
                 error_name((int)r));
        break;
    }
    int64_t ms = login_wait("root");
    sc.wait_until = ms > 0 ? uptime_ms() + (uint64_t)ms : 0;
}

static void root_press(int focus)
{
    if (focus == LOGIN_ROOT_CANCEL)
        root_answer(false);
    else
        root_answer(true);              /* the field's Enter, or the job's button */
}

static void choose(int item)
{
    switch (item) {
    case ITEM_LOCK: {
        int r = login_lock();
        if (r < 0) {
            snprintf(sc.message, sizeof sc.message, "Can't lock: %s", error_name(r));
            return;
        }
        sc.message[0] = '\0';
        go_to(CURTAIN);
        learn_wait();
        return;
    }
    case ITEM_SIGN_OUT: {
        strlcpy(sc.status, "Signing out...", sizeof sc.status);
        sc.stage = LEAVING;
        draw();
        int r = logout();
        if (r == 0)
            leave(0);                   /* the session stops us anyway */
        snprintf(sc.message, sizeof sc.message, "Can't sign out: %s", error_name(r));
        sc.stage = MENU;
        return;
    }
    default:
        leave(0);
    }
}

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

/* The root prompt's field the keys type into, or NULL (a button). */
static char *root_field(size_t *size)
{
    switch (sc.root_focus) {
    case LOGIN_ROOT_NEW:   *size = sizeof sc.fresh;    return sc.fresh;
    case LOGIN_ROOT_AGAIN: *size = sizeof sc.again;    return sc.again;
    case LOGIN_ROOT_FIELD: *size = sizeof sc.password; return sc.password;
    default:               *size = 0;                  return NULL;
    }
}

static void type_into_root(uint32_t codepoint)
{
    size_t size;
    char *field = root_field(&size);
    if (field == NULL) {                /* typing goes to root's field */
        sc.root_focus = LOGIN_ROOT_FIELD;
        field = root_field(&size);
    }
    char bytes[4];
    size_t n = gfx_utf8_encode(codepoint, bytes);
    size_t length = strlen(field);
    if (length + n >= size || length + n >= FIELD_MAX)
        return;                         /* the new ones: at most 71 bytes */
    memcpy(field + length, bytes, n);
    field[length + n] = '\0';
}

static void key(const struct input_event *e)
{
    bool caps = (e->modifiers & MOD_CAPS_LOCK) != 0;
    if (caps != sc.caps_lock) {
        sc.caps_lock = caps;
        if (sc.stage == SIGN_IN && (e->action == KEY_ACTION_RELEASE || sc.checking))
            draw();                     /* the warning comes or goes */
    }
    /* The root prompt counts no key before it is armed, nor a key held
     * from before (K1400 review F5). */
    if (sc.stage == ROOT && !login_root_arm_key(&sc.root_arm, uptime_ms(), e->key, e->action))
        return;
    if (e->action == KEY_ACTION_RELEASE || sc.checking)
        return;
    sc.last_input = uptime_ms();
    switch (sc.stage) {
    case CURTAIN:
        return;                         /* only Ctrl+Alt+Del lifts it */
    case MENU:
        switch (e->key) {
        case KEY_UP:
            sc.selected = (sc.selected + ITEMS - 1) % ITEMS;
            break;
        case KEY_DOWN: case KEY_TAB:
            sc.selected = (sc.selected + 1) % ITEMS;
            break;
        case KEY_ENTER: case KEY_KP_ENTER: case KEY_SPACE:
            choose(sc.selected);
            break;
        case KEY_ESCAPE:
            choose(ITEM_CANCEL);
            break;
        default:
            return;
        }
        break;
    case SIGN_IN:
        switch (e->key) {
        case KEY_ENTER: case KEY_KP_ENTER:
            try_unlock();
            break;
        case KEY_ESCAPE:
            if (sc.password[0] == '\0')
                go_to(CURTAIN);
            else
                forget_password();
            break;
        case KEY_BACKSPACE:
            erase_last(sc.password);
            break;
        default: {
            /* kui's rules, AltGr characters included (keys.c, R2-1): the
             * password is the one typed in Settings. */
            uint32_t text[LOGIN_KEY_TEXT_MAX];
            size_t n = login_key_text(e, text);
            if (n == 0)
                return;
            for (size_t i = 0; i < n; i++)
                type_into(sc.password, text[i]);
            if (waiting_ms() == 0)
                sc.message[0] = '\0';
            break;
        }
        }
        break;
    case ROOT:
        if (root_too_long()) {
            /* Only Cancel is on the card. */
            if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER || e->key == KEY_SPACE ||
                e->key == KEY_ESCAPE)
                root_answer(false);
            return;
        }
        switch (e->key) {
        case KEY_TAB: {
            sc.root_ring = true;
            struct login_root_view v;
            root_view(&v);
            sc.root_focus = login_root_next_focus(&v, sc.root_focus,
                                                  (e->modifiers & MOD_SHIFT) != 0);
            break;
        }
        case KEY_ENTER: case KEY_KP_ENTER:
            /* The new account's fields: on to the next one (K1401). */
            if (sc.root_focus == LOGIN_ROOT_NEW)
                sc.root_focus = LOGIN_ROOT_AGAIN;
            else if (sc.root_focus == LOGIN_ROOT_AGAIN)
                sc.root_focus = LOGIN_ROOT_FIELD;
            else
                root_press(sc.root_focus);
            break;
        case KEY_SPACE: {
            size_t size;
            if (root_field(&size) == NULL) {
                root_press(sc.root_focus);
                break;
            }
            if (!(sc.root.flags & LOGIN_SECURE_ROOT_ATTENDED))
                return;                 /* locked until Ctrl+Alt+Del */
            /* What Space types: ' ', or a pending dead accent by itself
             * (keys.c); nothing with Ctrl or left Alt. */
            uint32_t text[LOGIN_KEY_TEXT_MAX];
            size_t n = login_key_text(e, text);
            for (size_t i = 0; i < n; i++)
                type_into_root(text[i]);
            break;
        }
        case KEY_ESCAPE:
            root_answer(false);
            break;
        case KEY_BACKSPACE: {
            size_t size;
            char *field = root_field(&size);
            if (field == NULL) {
                sc.root_focus = LOGIN_ROOT_FIELD;
                field = sc.password;
            }
            erase_last(field);
            break;
        }
        default: {
            /* kui's rules, AltGr characters included (keys.c, R2-1). */
            uint32_t text[LOGIN_KEY_TEXT_MAX];
            size_t n = login_key_text(e, text);
            if (n == 0)
                return;
            if (!(sc.root.flags & LOGIN_SECURE_ROOT_ATTENDED)) {
                /* Locked (owner, 31 December 2026): typed text goes
                 * nowhere; the card says why. */
                strlcpy(sc.message, LOGIN_ROOT_PRESS, sizeof sc.message);
                break;
            }
            for (size_t i = 0; i < n; i++)
                type_into_root(text[i]);            /* the focused field */
            if (waiting_ms() == 0)
                sc.message[0] = '\0';
            break;
        }
        }
        break;
    case LEAVING:
        return;
    }
    draw();
}

static void pointer(const struct input_event *e)
{
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (down || up)
        sc.last_input = uptime_ms();
    if (sc.stage == MENU) {
        int at = item_at(e->x, e->y);
        bool redraw = at != sc.hover;
        sc.hover = at;
        if (up && at >= 0) {
            sc.selected = at;
            choose(at);
            redraw = true;
        }
        if (redraw)
            draw();
    } else if (sc.stage == SIGN_IN && up && gfx_rect_contains(go_rect(), e->x, e->y)) {
        try_unlock();
        draw();
    } else if (sc.stage == ROOT) {
        struct login_root_view v;
        root_view(&v);
        int at = login_root_hit(&v, e->x, e->y);
        if (!login_root_arm_button(&sc.root_arm, uptime_ms(), down, up))
            up = false;                 /* not armed, or pressed before it was */
        int hover = at == LOGIN_ROOT_CANCEL || at == LOGIN_ROOT_OK ? at : -1;
        bool redraw = hover != sc.root_hover;
        sc.root_hover = hover;
        if (up && at >= 0) {
            sc.root_focus = at;
            if (at != LOGIN_ROOT_FIELD)
                root_press(at);
            redraw = true;
        }
        if (redraw)
            draw();
    }
}

/* Ctrl+Alt+Del, from the keyboard (the kernel only sends it here). */
static void attention(void)
{
    if (sc.stage == ROOT) {
        /* The kernel notes the press itself (it decides; this program only
         * shows it). The note can reach us a moment before the kernel's
         * handler has run: asked again briefly. A press too early (before
         * the card was armed) stays locked - pressed again later. */
        for (int tries = 0; tries < 10 && root_refresh() &&
                            !(sc.root.flags & LOGIN_SECURE_ROOT_ATTENDED); tries++)
            sleep_ms(20);
        if (sc.root.flags & LOGIN_SECURE_ROOT_ATTENDED) {
            sc.root_focus = sc.root.flags & LOGIN_SECURE_ROOT_NEW_ACCOUNT ? LOGIN_ROOT_NEW
                                                                         : LOGIN_ROOT_FIELD;
            if (strcmp(sc.message, LOGIN_ROOT_PRESS) == 0)
                sc.message[0] = '\0';
        }
        draw();
        return;
    }
    if (sc.stage == CURTAIN) {
        go_to(SIGN_IN);
        learn_wait();
        draw();
    }
}

/* The curtain at a tick: nothing drawn if nothing it shows changed; a
 * new minute redraws the clock's box alone (clipped, and only it sent to
 * the screen); a new day or look draws everything. */
static void curtain_tick(void)
{
    if (!sc.drawn_once || sc.drawn != CURTAIN) {
        draw();
        return;
    }
    int changed = curtain_refresh();
    if (changed == 0)
        return;
    struct gfx_surface *s = surface();
    struct gfx_rect area = gfx_rect_intersect(sc.face.clock_area, gfx_surface_rect(s));
    if (changed == 2 || !sc.face.shown || area.w <= 0 || area.h <= 0) {
        draw();
        return;
    }
    gfx_set_clip(s, area);
    draw_curtain(s);
    gfx_reset_clip(s);
    wm_window_present(sc.window, &area, 1);
}

/* Once a second: the countdown, the idle curtain - and the kernel's state
 * (the desktop's idle timer may have locked the session while the menu
 * was up). The curtain itself changes only at a minute (curtain_tick). */
static void tick(void)
{
    struct login_info info;
    memset(&info, 0, sizeof info);
    int64_t mode = login_secure_info(&info);
    if (mode < 0)
        leave(1);                       /* not the secure screen any more */
    if (mode == LOGIN_SECURE_LOCKED && (sc.stage == MENU || sc.stage == ROOT)) {
        /* Locked meanwhile: the kernel refused the root request; the
         * person's own password is asked now (what was typed is gone). */
        sc.message[0] = '\0';
        go_to(CURTAIN);
        learn_wait();
    }
    if (sc.stage == ROOT && !sc.checking && !root_refresh())
        leave(1);                       /* the request ended */
    if (sc.stage == SIGN_IN && !sc.checking &&
        uptime_ms() - sc.last_input >= LOGIN_IDLE_MS)
        go_to(CURTAIN);
    if (sc.stage == CURTAIN)
        curtain_tick();
    else
        draw();
}

/* When to tick next: once a second for the kernel's state, sooner on the
 * curtain when its minute turns first (face.c's tick: within about a
 * quarter second of the minute). */
static uint64_t next_tick_at(void)
{
    uint64_t ms = TICK_MS;
    int64_t seconds = 0;
    if (sc.stage == CURTAIN && unix_time(&seconds) == 0 && seconds > 0) {
        struct date_time t;
        time_from_unix(seconds, &t);
        uint64_t minute = login_face_tick_ms(t.second);
        if (minute < ms)
            ms = minute;
    }
    return uptime_ms() + ms;
}

int secure_main(void)
{
    struct login_info info;
    memset(&info, 0, sizeof info);
    /* The kernel notes which program is its secure screen when the start
     * returns to it; this program can be running a moment before that.
     * Asked again for up to a second (only -EPERM: "not the secure
     * screen" - any other program started by hand gets it at the end). */
    int64_t mode = login_secure_info(&info);
    for (int tries = 0; mode == -EPERM && tries < 40; tries++) {
        sleep_ms(25);
        mode = login_secure_info(&info);
    }
    if (mode < 0) {
        printf("login --secure: only the kernel starts the secure screen (%s)\n",
               error_name((int)mode));
        return 1;
    }
    strlcpy(sc.name, info.last_name, sizeof sc.name);
    if (mode == LOGIN_SECURE_ROOT) {
        /* Only the request the kernel holds for this screen; nothing else
         * of ours decides what is shown. */
        if (!root_refresh()) {
            printf("login --secure: the root request is gone\n");
            return 1;
        }
        root_theme();
    }
    wm_set_secure(true);
    int err;
    sc.window = wm_window_open("Secure screen", 800, 600, 0, "lock", &err);
    if (sc.window == NULL) {
        printf("login --secure: can't take the screen: %s\n", error_name(err));
        return 1;
    }
    sc.font = gfx_font_get(GFX_FONT_SANS, 13);
    sc.font_hint = gfx_font_get(GFX_FONT_SANS, 16);    /* the line under the field */
    sc.font_large = gfx_font_get(GFX_FONT_SANS, 20);
    sc.font_huge = gfx_font_get(GFX_FONT_SANS, 28);
    sc.hover = -1;
    make_backgrounds();
    go_to(mode == LOGIN_SECURE_LOCKED ? CURTAIN : mode == LOGIN_SECURE_ROOT ? ROOT : MENU);
    sc.root_hover = -1;
    if (sc.root.flags & LOGIN_SECURE_ROOT_NEW_ACCOUNT)
        sc.root_focus = LOGIN_ROOT_NEW; /* K1401: the new account's first */
    if (sc.stage == CURTAIN)
        learn_wait();
    if (sc.stage == ROOT) {
        int64_t ms = login_wait("root");
        sc.wait_until = ms > 0 ? uptime_ms() + (uint64_t)ms : 0;
    }
    draw();
    uint64_t next_tick = next_tick_at();
    for (;;) {
        uint64_t t = uptime_ms();
        struct wm_event e;
        uint64_t until = next_tick > t ? next_tick - t : 0;
        if (sc.shake_start != 0 && until > SHAKE_FRAME_MS)
            until = SHAKE_FRAME_MS;     /* the shake's next frame */
        int r = wm_wait_event(&e, until);
        if (r < 0)
            break;
        if (r == 0 && sc.shake_start != 0) {
            draw();
            if (uptime_ms() < next_tick)
                continue;
        }
        if (uptime_ms() >= next_tick) {
            tick();
            next_tick = next_tick_at();
        }
        if (r == 0)
            continue;
        switch (e.type) {
        case WM_EVENT_KEY:       key(&e.input); break;
        case WM_EVENT_POINTER:   pointer(&e.input); break;
        case WM_EVENT_ATTENTION: attention(); break;
        case WM_EVENT_RESIZE:    make_backgrounds(); draw(); break;
        case WM_EVENT_GONE:      leave(2); break;
        default: break;
        }
    }
    leave(2);
    return 2;
}
