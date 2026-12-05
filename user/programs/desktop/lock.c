/*
 * lock.c - the lock screen (Super+L, or Lock in the power pop-over).
 *
 *   +---------------------------------------------------------+
 *   |                                                         |
 *   |                        15:42                            |
 *   |                   Friday, 4 December                    |
 *   |                                                         |
 *   |                         (R)                             |
 *   |                         root                            |
 *   |                [ Password             -> ]              |
 *   |                                                         |
 *   +---------------------------------------------------------+
 *
 * The darkened wallpaper covers everything - the windows, the panel - so
 * nothing on the screen shows while you are away, and every key and
 * click goes here until the right password is typed. The programs keep
 * running underneath.
 *
 * The desktop doesn't know the password: it asks the kernel
 * (login_unlock, SYS_LOGIN's LOGIN_UNLOCK), which only answers the
 * session's own desktop, only about the user logged in, and makes a
 * wrong guess wait as long as one at the login screen.
 *
 * THE WAIT AFTER WRONG PASSWORDS (S10, debt K57)
 * Each wrong password makes the name wait longer before the next try is
 * even looked at: 1, 2, 4, 8, 16, then 30 s, kept by the kernel
 * (src/security/throttle.c) for every way in. A try during the wait is
 * refused at once (-EAGAIN), so the screen asks the kernel how long is
 * left (login_wait, SYS_LOGIN's LOGIN_WAIT - only the login screen and
 * this desktop may ask) and counts down under the field: "Wrong password
 * - try again in 8 s". The arrow is greyed and Enter does nothing until
 * then; typing is allowed, so the next try can be ready. The kernel stays
 * the judge: the countdown only saves a pointless try.
 */
#include "desktop.h"
#include "lib/time.h"
#include "security.h"

#define FIELD_W     300
#define FIELD_H     36
#define AVATAR_R    44.0f
#define CLOCK_SCALE 3

static struct {
    bool            on;
    struct text_box password;
    char            message[64];        /* "Wrong password" and the like   */
    bool            checking;
    uint32_t        minute;             /* what the clock shows             */
    uint64_t        wait_until;         /* uptime: the next try is looked at */
    uint64_t        shown_seconds;      /* the countdown on the screen      */
} lk;

bool lock_active(void)
{
    return lk.on;
}

static const char *user_name(void)
{
    static struct account_entry me;
    if (me.name[0] == '\0' && identity(&me) < 0)
        strlcpy(me.name, "Kovalen", sizeof me.name);
    return me.name;
}

static void now(struct date_time *dt)
{
    int64_t seconds = 0;
    unix_time(&seconds);
    time_from_unix(seconds, dt);
}

static int32_t centre_y(void)
{
    return desktop.height / 2;
}

/* Milliseconds left in the wait after wrong passwords (0: none). */
static uint64_t waiting_ms(void)
{
    uint64_t now = uptime_ms();
    return lk.wait_until > now ? lk.wait_until - now : 0;
}

static uint64_t seconds_left(void)
{
    return (waiting_ms() + 999) / 1000;
}

/* Ask the kernel how long the user must wait now. An error (a desktop
 * the session didn't start may not ask) counts as no wait: the kernel
 * still refuses a try that comes too early. */
static void learn_wait(void)
{
    int64_t ms = login_wait(user_name());
    lk.wait_until = ms > 0 ? uptime_ms() + (uint64_t)ms : 0;
    lk.shown_seconds = seconds_left();
}

static struct gfx_rect field_rect(void)
{
    return gfx_rect_make((desktop.width - FIELD_W) / 2, centre_y() + 90, FIELD_W, FIELD_H);
}

/* The arrow button at the end of the field. */
static struct gfx_rect go_rect(void)
{
    struct gfx_rect f = field_rect();
    return gfx_rect_make(f.x + f.w - FIELD_H, f.y, FIELD_H, FIELD_H);
}

/* The clock, big: drawn with the largest font into a small picture of
 * its own, then scaled up smoothly. */
static void draw_clock(struct gfx_surface *s, const struct date_time *dt)
{
    enum { CW = 96, CH = 36 };
    static uint32_t pixels[CW * CH];
    struct gfx_surface c;
    gfx_surface_init(&c, pixels, CW, CH, CW);
    gfx_fill_rect(&c, gfx_surface_rect(&c), 0);         /* transparent */
    char text[8];
    snprintf(text, sizeof text, "%02u:%02u", dt->hour, dt->minute);
    gfx_draw_text_in(&c, desktop.font_huge, gfx_surface_rect(&c), text, GFX_ALIGN_CENTER,
                     FLAT_TEXT);
    int32_t w = CW * CLOCK_SCALE, h = CH * CLOCK_SCALE;
    gfx_blit_scaled(s, gfx_rect_make((desktop.width - w) / 2, centre_y() - 230, w, h), &c,
                    gfx_surface_rect(&c), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
}

void lock_draw(struct gfx_surface *s)
{
    gfx_blit(s, s->clip.x, s->clip.y, &desktop.wallpaper, s->clip);
    gfx_fill_rect(s, s->clip, gfx_rgba(0, 0, 0, 0x90));

    struct date_time dt;
    now(&dt);
    draw_clock(s, &dt);
    static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday",
                                        "Thursday", "Friday", "Saturday" };
    static const char *const months[] = { "January", "February", "March", "April", "May",
                                          "June", "July", "August", "September", "October",
                                          "November", "December" };
    char date[48];
    snprintf(date, sizeof date, "%s, %u %s", days[dt.weekday % 7], dt.day,
             months[(dt.month + 11) % 12]);
    gfx_draw_text_in(s, desktop.font_large, gfx_rect_make(0, centre_y() - 118, desktop.width, 28),
                     date, GFX_ALIGN_CENTER, FLAT_TEXT_DIM);

    /* You: a round picture with your initial, and your name. */
    float cx = (float)desktop.width / 2.0f, cy = (float)centre_y() + 8.0f;
    gfx_fill_circle(s, cx, cy, AVATAR_R, ACCENT);
    gfx_draw_circle(s, cx, cy, AVATAR_R, 2.0f, gfx_rgba(255, 255, 255, 0x60));
    char initial[2] = { user_name()[0], 0 };
    if (initial[0] >= 'a' && initial[0] <= 'z')
        initial[0] = (char)(initial[0] - 'a' + 'A');
    gfx_draw_text_in(s, desktop.font_huge,
                     gfx_rect_make((int32_t)cx - 40, (int32_t)cy - 20, 80, 40), initial,
                     GFX_ALIGN_CENTER, FLAT_TEXT);
    gfx_draw_text_in(s, desktop.font_large, gfx_rect_make(0, centre_y() + 56, desktop.width, 28),
                     user_name(), GFX_ALIGN_CENTER, FLAT_TEXT);

    /* The password field: dots, never the letters. */
    struct gfx_rect f = field_rect();
    gfx_fill_round_rect(s, f, FIELD_H / 2, gfx_rgba(255, 255, 255, 0x22));
    gfx_draw_round_rect(s, f, FIELD_H / 2, 1, gfx_rgba(255, 255, 255, 0x50));
    struct gfx_rect text = gfx_rect_make(f.x + 18, f.y, f.w - 18 - FIELD_H, f.h);
    if (lk.checking) {
        gfx_draw_text_in(s, desktop.font, text, "Checking...", GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
    } else if (lk.password.length == 0) {
        gfx_draw_text_in(s, desktop.font, text, "Password", GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
        gfx_draw_vline(s, text.x, f.y + 10, f.h - 20, FLAT_TEXT);
    } else {
        size_t n = lk.password.length;
        int32_t max = (text.w - 6) / 12;
        if ((int32_t)n > max)
            n = (size_t)max;
        for (size_t i = 0; i < n; i++)
            gfx_fill_circle(s, (float)text.x + 5.0f + (float)i * 12.0f,
                            (float)f.y + (float)f.h / 2.0f, 4.0f, FLAT_TEXT);
        gfx_draw_vline(s, text.x + (int32_t)n * 12 + 2, f.y + 10, f.h - 20, FLAT_TEXT);
    }
    /* The arrow: unlock (grey while the wait runs). */
    uint64_t wait = seconds_left();
    struct gfx_rect g = go_rect();
    float gx = (float)g.x + (float)g.w / 2.0f, gy = (float)g.y + (float)g.h / 2.0f;
    gfx_fill_circle(s, gx, gy, 13.0f, lk.password.length > 0 && wait == 0
                                      ? ACCENT : gfx_rgba(255, 255, 255, 0x20));
    gfx_draw_line_smooth(s, gx - 6.0f, gy, gx + 5.0f, gy, 1.9f, FLAT_TEXT);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy - 4.0f, 1.9f, FLAT_TEXT);
    gfx_draw_line_smooth(s, gx + 5.0f, gy, gx + 1.0f, gy + 4.0f, 1.9f, FLAT_TEXT);

    /* Under the field: what happened, and how long the wait still is. */
    char line[96];
    const char *hint = lk.message[0] != '\0' ? lk.message : "Locked - type your password";
    bool alarm = lk.message[0] != '\0';
    if (wait > 0) {
        if (lk.message[0] != '\0')
            snprintf(line, sizeof line, "%s - try again in %lu s", lk.message,
                     (unsigned long)wait);
        else
            snprintf(line, sizeof line, "Too many wrong passwords. Try again in %lu s.",
                     (unsigned long)wait);
        hint = line;
        alarm = true;
    }
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(0, f.y + f.h + 14, desktop.width, 20), hint,
                     GFX_ALIGN_CENTER, alarm ? gfx_rgb(0xFF, 0x8A, 0x80) : FLAT_TEXT_DIM);
}

void lock_screen(void)
{
    if (lk.on)
        return;
    popup_close();
    lk.on = true;
    lk.checking = false;
    lk.message[0] = '\0';
    text_box_clear(&lk.password);
    struct date_time dt;
    now(&dt);
    lk.minute = dt.hour * 60u + dt.minute;
    learn_wait();                       /* a wait may still run from before */
    damage_all();
}

static void forget_password(void)
{
    volatile char *p = lk.password.text;
    for (size_t i = 0; i < sizeof lk.password.text; i++)
        p[i] = 0;
    text_box_clear(&lk.password);
}

/* The field and the line under it. */
static void damage_field(void)
{
    damage(gfx_rect_make(0, field_rect().y, desktop.width, FIELD_H + 40));
}

static void try_unlock(void)
{
    if (lk.password.length == 0 || waiting_ms() > 0)
        return;                         /* the countdown says why */
    /* A wrong password keeps the kernel busy for a while: show that. */
    lk.checking = true;
    lk.message[0] = '\0';
    damage_field();
    compose_frame();                    /* now: the check below takes a while */
    int r = login_unlock(lk.password.text);
    forget_password();
    lk.checking = false;
    if (r == 0) {
        lk.on = false;
        damage_all();
        return;
    }
    /* Wrong (or tried during a wait the screen didn't know of): the
     * kernel says how long the next try must wait. */
    learn_wait();
    if (r == -EACCES)
        strlcpy(lk.message, "Wrong password", sizeof lk.message);
    else if (r == -EAGAIN)
        lk.message[0] = '\0';           /* the countdown says it all */
    else
        strlcpy(lk.message, "Can't check the password", sizeof lk.message);
    damage_field();
}

bool lock_key(const struct input_event *e)
{
    if (!lk.on)
        return false;
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    switch (e->key) {
    case KEY_ENTER: case KEY_KP_ENTER:
        try_unlock();
        return true;
    case KEY_ESCAPE:
        forget_password();
        break;
    default:
        /* No copying a password out (Ctrl+C/X): only typing and editing. */
        if ((e->modifiers & MOD_CTRL) && (e->key == KEY_C || e->key == KEY_X))
            return true;
        if (!text_box_key(&lk.password, e))
            return true;
        break;
    }
    if (lk.password.length > 0 && waiting_ms() == 0)
        lk.message[0] = '\0';
    damage_field();
    return true;
}

bool lock_pointer(const struct input_event *e)
{
    if (!lk.on)
        return false;
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (up && gfx_rect_contains(go_rect(), e->x, e->y))
        try_unlock();
    return true;
}

/* The clock moves on while locked, and the countdown with it. Returns
 * when it next needs to be called (ms; UINT64_MAX: only for the clock,
 * which the panel's own tick already wakes us for each minute). */
uint64_t lock_tick(void)
{
    if (!lk.on)
        return UINT64_MAX;
    struct date_time dt;
    now(&dt);
    uint32_t minute = dt.hour * 60u + dt.minute;
    if (minute != lk.minute) {
        lk.minute = minute;
        damage(gfx_rect_make(0, centre_y() - 240, desktop.width, 160));
    }
    uint64_t left = waiting_ms();
    uint64_t shown = (left + 999) / 1000;
    if (shown != lk.shown_seconds) {
        lk.shown_seconds = shown;
        damage_field();
    }
    /* Wake when the number of seconds shown changes. */
    return left > 0 ? (left - 1) % 1000 + 1 : UINT64_MAX;
}
