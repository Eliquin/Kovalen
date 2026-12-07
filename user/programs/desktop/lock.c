/*
 * lock.c - the lock screen (Super+L, Lock in the power pop-over, or the
 * idle timer).
 *
 * TWO STAGES, like the lock screen of Windows 11:
 *
 *   THE CURTAIN                         THE SIGN-IN
 *   +-----------------------------+     +-----------------------------+
 *   |            15:42            |     |  (the wallpaper, blurred    |
 *   |      Friday, 4 December     |     |   and darkened)             |
 *   |                             |     |            (R)              |
 *   |   (the wallpaper, sharp)    |     |            root             |
 *   |                             |     |    [ Password         -> ]  |
 *   +-----------------------------+     +-----------------------------+
 *
 * Locking shows the curtain: the wallpaper as it is, a big clock and the
 * date. A click or any key lifts it - it slides up and the sign-in is
 * underneath. A letter typed on the curtain is the first letter of the
 * password (Enter, Space and Escape only lift it). After SIGN_IN_IDLE_MS
 * without a key or a click, or Escape in an empty field, the curtain comes
 * down again and anything typed is forgotten.
 *
 * Either way the lock screen covers everything - the windows, the panel -
 * so nothing on the screen shows while you are away, and every key and
 * click goes here until the right password is typed. The programs keep
 * running underneath.
 *
 * The blurred wallpaper is made once per lock: shrunk to a sixteenth,
 * box-blurred three times (close to a Gaussian) and stretched back
 * smoothly - a few milliseconds, not a blur of two million pixels.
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

#define FIELD_W          300
#define FIELD_H          36
#define AVATAR_R         48.0f
#define CLOCK_SCALE      3
#define SLIDE_MS         320        /* the curtain going up or down        */
#define SIGN_IN_IDLE_MS  30000      /* untouched sign-in: the curtain again */
#define FRAME_MS         15

enum stage { CURTAIN, SIGN_IN };

static struct {
    bool            on;
    enum stage      stage;
    uint64_t        slide_start;        /* uptime; 0: not moving            */
    uint64_t        last_input;         /* uptime of the last key or click  */
    struct gfx_surface blurred;         /* the wallpaper, blurred, darkened */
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

/* ------------------------------------------------- the blurred picture -- */

/* One pass of a box blur, radius r, along the rows (dx = 1) or the
 * columns, in place. The pixels are opaque, so each channel is averaged
 * on its own. */
static void box_pass(struct gfx_surface *s, int32_t r, bool rows)
{
    int32_t lines = rows ? s->height : s->width;
    int32_t len = rows ? s->width : s->height;
    int32_t step = rows ? 1 : s->stride;
    static uint32_t line[512];
    if (len > 512)
        return;
    for (int32_t l = 0; l < lines; l++) {
        uint32_t *p = rows ? s->pixels + l * s->stride : s->pixels + l;
        for (int32_t i = 0; i < len; i++)
            line[i] = p[i * step];
        uint32_t sum[3] = { 0, 0, 0 };
        int32_t n = 2 * r + 1;
        for (int32_t k = -r; k <= r; k++) {
            uint32_t c = line[k < 0 ? 0 : k >= len ? len - 1 : k];
            sum[0] += (c >> 16) & 0xFF; sum[1] += (c >> 8) & 0xFF; sum[2] += c & 0xFF;
        }
        for (int32_t i = 0; i < len; i++) {
            p[i * step] = 0xFF000000u | (sum[0] / n) << 16 | (sum[1] / n) << 8 | sum[2] / n;
            uint32_t out = line[i - r < 0 ? 0 : i - r];
            uint32_t in = line[i + r + 1 >= len ? len - 1 : i + r + 1];
            sum[0] += ((in >> 16) & 0xFF) - ((out >> 16) & 0xFF);
            sum[1] += ((in >> 8) & 0xFF) - ((out >> 8) & 0xFF);
            sum[2] += (in & 0xFF) - (out & 0xFF);
        }
    }
}

/* Make lk.blurred from the wallpaper. Without memory for it the sign-in
 * is drawn on the darkened sharp wallpaper, as before. */
static void make_blurred(void)
{
    struct gfx_surface *wp = &desktop.wallpaper;
    if (lk.blurred.pixels == NULL || lk.blurred.width != wp->width ||
        lk.blurred.height != wp->height) {
        gfx_surface_free(&lk.blurred);
        if (gfx_surface_alloc(&lk.blurred, wp->width, wp->height) < 0) {
            memset(&lk.blurred, 0, sizeof lk.blurred);
            return;
        }
    }
    struct gfx_surface quarter, tiny;
    int32_t qw = (wp->width + 3) / 4, qh = (wp->height + 3) / 4;
    int32_t tw = (wp->width + 15) / 16, th = (wp->height + 15) / 16;
    if (gfx_surface_alloc(&quarter, qw, qh) < 0) {
        gfx_surface_free(&lk.blurred);
        memset(&lk.blurred, 0, sizeof lk.blurred);
        return;
    }
    if (gfx_surface_alloc(&tiny, tw, th) < 0) {
        gfx_surface_free(&quarter);
        gfx_surface_free(&lk.blurred);
        memset(&lk.blurred, 0, sizeof lk.blurred);
        return;
    }
    /* Two steps down, so every pixel of the wallpaper counts. */
    gfx_blit_scaled(&quarter, gfx_surface_rect(&quarter), wp, gfx_surface_rect(wp),
                    GFX_SCALE_SMOOTH);
    gfx_blit_scaled(&tiny, gfx_surface_rect(&tiny), &quarter, gfx_surface_rect(&quarter),
                    GFX_SCALE_SMOOTH);
    for (int i = 0; i < 3; i++) {
        box_pass(&tiny, 2, true);
        box_pass(&tiny, 2, false);
    }
    gfx_blit_scaled(&lk.blurred, gfx_surface_rect(&lk.blurred), &tiny, gfx_surface_rect(&tiny),
                    GFX_SCALE_SMOOTH);
    gfx_fill_rect(&lk.blurred, gfx_surface_rect(&lk.blurred), gfx_rgba(0, 0, 0, 0x58));
    gfx_surface_free(&tiny);
    gfx_surface_free(&quarter);
}

/* ------------------------------------------------------------ layout -- */

static struct gfx_rect field_rect(void)
{
    return gfx_rect_make((desktop.width - FIELD_W) / 2, centre_y() + 40, FIELD_W, FIELD_H);
}

/* The arrow button at the end of the field. */
static struct gfx_rect go_rect(void)
{
    struct gfx_rect f = field_rect();
    return gfx_rect_make(f.x + f.w - FIELD_H, f.y, FIELD_H, FIELD_H);
}

/* Where the curtain's clock sits: high up, as on Windows - above the
 * Kovalen name and picture the wallpapers carry from about a quarter of
 * the height down. */
static int32_t clock_top(void)
{
    return desktop.height / 22;
}

/* How far up the curtain is, in pixels: 0 down, desktop.height gone. */
static int32_t curtain_lift(void)
{
    uint64_t t = lk.slide_start == 0 ? SLIDE_MS : desktop.now - lk.slide_start;
    if (t > SLIDE_MS)
        t = SLIDE_MS;
    /* Ease out (cubic): quick at first, settling at the end. */
    float x = 1.0f - (float)t / (float)SLIDE_MS;
    float eased = 1.0f - x * x * x;
    if (lk.stage == CURTAIN)
        eased = 1.0f - eased;           /* coming down */
    return (int32_t)(eased * (float)desktop.height);
}

/* ------------------------------------------------------------ drawing -- */

/* The clock, big: drawn with the largest font into a small picture of
 * its own (with a soft shadow, for light wallpapers), then scaled up
 * smoothly. */
static void draw_clock(struct gfx_surface *s, const struct date_time *dt, int32_t top)
{
    enum { CW = 160, CH = 36 };         /* room for "12:05 PM" */
    static uint32_t pixels[CW * CH];
    struct gfx_surface c;
    gfx_surface_init(&c, pixels, CW, CH, CW);
    gfx_fill_rect(&c, gfx_surface_rect(&c), 0);         /* transparent */
    char text[16];
    desktop_clock_time(dt, text, sizeof text, false);
    const struct gfx_font *f = gfx_font_get(GFX_FONT_SANS_BOLD, 28);
    gfx_draw_text_in(&c, f, gfx_rect_make(0, 1, CW, CH), text, GFX_ALIGN_CENTER,
                     gfx_rgba(0, 0, 0, 0x50));
    gfx_draw_text_in(&c, f, gfx_surface_rect(&c), text, GFX_ALIGN_CENTER, FLAT_TEXT);
    int32_t w = CW * CLOCK_SCALE, h = CH * CLOCK_SCALE;
    gfx_blit_scaled(s, gfx_rect_make((desktop.width - w) / 2, top, w, h), &c,
                    gfx_surface_rect(&c), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
}

/* The curtain, moved up by `lift` pixels. */
static void draw_curtain(struct gfx_surface *s, int32_t lift)
{
    gfx_blit(s, 0, -lift, &desktop.wallpaper, gfx_surface_rect(&desktop.wallpaper));
    gfx_fill_rect(s, gfx_rect_make(0, -lift, desktop.width, desktop.height),
                  gfx_rgba(0, 0, 0, 0x18));
    struct date_time dt;
    now(&dt);
    int32_t top = clock_top() - lift;
    draw_clock(s, &dt, top);
    static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday",
                                        "Thursday", "Friday", "Saturday" };
    static const char *const months[] = { "January", "February", "March", "April", "May",
                                          "June", "July", "August", "September", "October",
                                          "November", "December" };
    char date[48];
    snprintf(date, sizeof date, "%s, %u %s", days[dt.weekday % 7], dt.day,
             months[(dt.month + 11) % 12]);
    struct gfx_rect d = gfx_rect_make(0, top + 36 * CLOCK_SCALE + 4, desktop.width, 28);
    gfx_draw_text_in(s, desktop.font_large, gfx_rect_make(d.x + 1, d.y + 1, d.w, d.h), date,
                     GFX_ALIGN_CENTER, gfx_rgba(0, 0, 0, 0x60));
    gfx_draw_text_in(s, desktop.font_large, d, date, GFX_ALIGN_CENTER, FLAT_TEXT);
}

static void draw_sign_in(struct gfx_surface *s)
{
    if (lk.blurred.pixels != NULL) {
        gfx_blit(s, s->clip.x, s->clip.y, &lk.blurred, s->clip);
    } else {
        gfx_blit(s, s->clip.x, s->clip.y, &desktop.wallpaper, s->clip);
        gfx_fill_rect(s, s->clip, gfx_rgba(0, 0, 0, 0x90));
    }

    /* You: a round picture with your initial, and your name. */
    float cx = (float)desktop.width / 2.0f, cy = (float)centre_y() - 72.0f;
    gfx_fill_circle(s, cx, cy, AVATAR_R, ACCENT);
    gfx_draw_circle(s, cx, cy, AVATAR_R, 2.0f, gfx_rgba(255, 255, 255, 0x60));
    char initial[2] = { user_name()[0], 0 };
    if (initial[0] >= 'a' && initial[0] <= 'z')
        initial[0] = (char)(initial[0] - 'a' + 'A');
    gfx_draw_text_in(s, desktop.font_huge,
                     gfx_rect_make((int32_t)cx - 40, (int32_t)cy - 20, 80, 40), initial,
                     GFX_ALIGN_CENTER, FLAT_TEXT);
    gfx_draw_text_in(s, desktop.font_large, gfx_rect_make(0, centre_y() - 8, desktop.width, 28),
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

void lock_draw(struct gfx_surface *s)
{
    int32_t lift = curtain_lift();
    if (lift == 0) {
        draw_curtain(s, 0);             /* covers it all: no sign-in under it */
        return;
    }
    draw_sign_in(s);
    if (lift < desktop.height)
        draw_curtain(s, lift);
}

/* ------------------------------------------------------------ stages -- */

static void forget_password(void)
{
    volatile char *p = lk.password.text;
    for (size_t i = 0; i < sizeof lk.password.text; i++)
        p[i] = 0;
    text_box_clear(&lk.password);
}

static void go_to(enum stage stage)
{
    if (lk.stage == stage)
        return;
    lk.stage = stage;
    lk.slide_start = desktop.now != 0 ? desktop.now : 1;
    lk.last_input = desktop.now;
    if (stage == CURTAIN) {
        forget_password();
        if (waiting_ms() == 0)
            lk.message[0] = '\0';
    }
    damage_all();
}

void lock_screen(void)
{
    if (lk.on)
        return;
    popup_close();
    lk.on = true;
    lk.stage = CURTAIN;
    lk.slide_start = 0;
    lk.checking = false;
    lk.message[0] = '\0';
    text_box_clear(&lk.password);
    make_blurred();
    struct date_time dt;
    now(&dt);
    lk.minute = dt.hour * 60u + dt.minute;
    learn_wait();                       /* a wait may still run from before */
    damage_all();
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
    lk.last_input = uptime_ms();
    if (r == 0) {
        lk.on = false;
        lk.stage = CURTAIN;
        lk.slide_start = 0;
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
    lk.last_input = desktop.now;
    if (lk.stage == CURTAIN) {
        go_to(SIGN_IN);
        /* A letter is the password's first; these only lift the curtain. */
        switch (e->key) {
        case KEY_ENTER: case KEY_KP_ENTER: case KEY_ESCAPE: case KEY_SPACE:
            return true;
        default:
            break;
        }
        if (e->modifiers & (MOD_CTRL | MOD_ALT))
            return true;
        text_box_key(&lk.password, e);
        return true;
    }
    switch (e->key) {
    case KEY_ENTER: case KEY_KP_ENTER:
        try_unlock();
        return true;
    case KEY_ESCAPE:
        if (lk.password.length == 0 && !lk.checking) {
            go_to(CURTAIN);
            return true;
        }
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
    bool down = (e->changed & e->buttons) != 0;
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (down || up)
        lk.last_input = desktop.now;
    if (lk.stage == CURTAIN) {
        if (down)
            go_to(SIGN_IN);
        return true;
    }
    /* Not while the curtain still moves: the click that lifted it
     * mustn't also press the arrow. */
    if (up && curtain_lift() >= desktop.height && gfx_rect_contains(go_rect(), e->x, e->y))
        try_unlock();
    return true;
}

/* The clock moves on while locked, the curtain slides, and the countdown
 * runs. Returns when it next needs to be called (ms; UINT64_MAX: only for
 * the clock, which the panel's own tick already wakes us for each minute). */
uint64_t lock_tick(void)
{
    if (!lk.on)
        return UINT64_MAX;
    uint64_t next = UINT64_MAX;
    if (lk.slide_start != 0) {
        damage_all();
        if (desktop.now - lk.slide_start >= SLIDE_MS)
            lk.slide_start = 0;         /* this frame is the last */
        else
            next = FRAME_MS;
    }
    if (lk.stage == SIGN_IN && !lk.checking) {
        uint64_t idle = desktop.now - lk.last_input;
        if (idle >= SIGN_IN_IDLE_MS) {
            go_to(CURTAIN);
            next = FRAME_MS;
        } else if (SIGN_IN_IDLE_MS - idle < next) {
            next = SIGN_IN_IDLE_MS - idle;
        }
    }
    struct date_time dt;
    now(&dt);
    uint32_t minute = dt.hour * 60u + dt.minute;
    if (minute != lk.minute) {
        lk.minute = minute;
        if (lk.stage == CURTAIN)
            damage(gfx_rect_make(0, clock_top() - 8, desktop.width, 36 * CLOCK_SCALE + 48));
    }
    uint64_t left = waiting_ms();
    uint64_t shown = (left + 999) / 1000;
    if (shown != lk.shown_seconds) {
        lk.shown_seconds = shown;
        if (lk.stage == SIGN_IN)
            damage_field();
    }
    /* Wake when the number of seconds shown changes. */
    if (left > 0 && (left - 1) % 1000 + 1 < next)
        next = (left - 1) % 1000 + 1;
    return next;
}
