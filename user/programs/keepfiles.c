/*
 * keepfiles - "Keep your files on this stick?"
 *
 *   keepfiles --login   at root's login (the desktop starts it): shows the
 *                       offer only if the kernel says to (DISK_KEEP_ASK),
 *                       with "Set up", "Not now" and "Don't ask again";
 *                       otherwise exits at once, without a window
 *   keepfiles           from Settings > Storage: the same, with "Cancel"
 *   keepfiles --selftest [--golden-out DIR]
 *                       the reference pictures (TK7): every screen drawn
 *                       headless from made-up facts, hashed (golden.h);
 *                       nothing is asked of the kernel
 *
 * Kovalen keeps nothing between restarts while the homes are in memory.
 * This window offers the cure: an encrypted space (`homes setup`) in a new
 * partition after the boot partitions of the stick Kovalen started from
 * (`disk create`), sized by a slider that starts at all the free space.
 * The kernel does all of it (abi/disk.h, DISK_KEEP_*; session/keepfiles.h)
 * and picks the stick itself: this program names no disk. It asks for
 * root's password (the new one, just chosen), follows the setup, shows the
 * recovery key once, and says what happens next.
 *
 * KEYBOARD
 *   Tab / Shift+Tab   the controls; Enter or Space presses the focused one
 *   Left / Right      the size, when the slider has the focus (Home, End:
 *                     the smallest, all of it)
 *   Esc               "Not now" / "Cancel", "Back" from the password
 * The focus starts on "Set up".
 */
#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "wm/wm.h"
#include "look/look.h"
#include "golden.h"
#include "gfx/system.h"             /* gfx_surface_alloc */

#define WINDOW_W    560
#define WINDOW_H    460
#define PAD         24
#define MIB         2048ull                 /* sectors */
#define FRAME_MS    90
#define POLL_MS     250

enum screen { S_ASK, S_PASSWORD, S_WORKING, S_KEY, S_DONE, S_FAILED, S_CANT };

enum target {
    T_NONE, T_SLIDER, T_NEVER, T_NOT_NOW, T_SET_UP, T_FIELD, T_BACK, T_START, T_WROTE,
    T_CLOSE, T_RETRY, T_ASK_AGAIN, T_COUNT
};

static struct {
    struct wm_window *window;
    bool login;                     /* --login                              */
    bool gone, quit;
    enum screen screen;
    struct disk_keep_info info;
    uint64_t size;                  /* sectors chosen                       */
    char password[132];
    size_t length;
    char error[160];
    struct disk_keep_status status;
    char key[48];
    enum target focus, hover, pressed;
    struct gfx_rect rect[T_COUNT];  /* where each control was drawn         */
    bool shown[T_COUNT];
    uint64_t next_poll;
    int spinner_lead;               /* the reference pictures: fixed (>= 0) */
} app;

static const struct gfx_font *font(enum look_font f)
{
    return look_font(f);
}

static void wipe(void *p, size_t n)
{
    volatile char *v = p;
    for (size_t i = 0; i < n; i++)
        v[i] = 0;
}

static void say(const char *format, const char *word)
{
    program_log(LOG_INFO, format, word);
}

/* "1.9 GB", "512 MB": sizes as people read them. */
static void size_words(uint64_t sectors, char *out, size_t size)
{
    uint64_t mib = sectors / MIB;
    if (mib >= 1024)
        snprintf(out, size, "%llu.%llu GB", (unsigned long long)(mib / 1024),
                 (unsigned long long)(mib % 1024 * 10 / 1024));
    else
        snprintf(out, size, "%llu MB", (unsigned long long)mib);
}

/* ------------------------------------------------------------ the size -- */

static bool has_slider(void)
{
    return app.info.state == DISK_KEEP_FREE && app.info.free_sectors > app.info.min_sectors;
}

static uint64_t step(void)
{
    uint64_t span = app.info.free_sectors - app.info.min_sectors;
    uint64_t s = span / 40 / MIB * MIB;
    return s < 64 * MIB ? 64 * MIB : s;
}

static void set_size(int64_t sectors)
{
    int64_t lo = (int64_t)app.info.min_sectors, hi = (int64_t)app.info.free_sectors;
    if (sectors < lo)
        sectors = lo;
    if (sectors > hi)
        sectors = hi;
    app.size = (uint64_t)sectors / MIB * MIB;
}

static uint32_t size_permille(void)
{
    uint64_t span = app.info.free_sectors - app.info.min_sectors;
    return span == 0 ? 1000 : (uint32_t)((app.size - app.info.min_sectors) * 1000 / span);
}

/* --------------------------------------------------------------- drawing -- */

static void control(struct gfx_surface *s, enum target t, struct gfx_rect r, const char *label,
                    enum look_button_style style)
{
    app.rect[t] = r;
    app.shown[t] = true;
    unsigned flags = (app.hover == t ? LOOK_HOT : 0) | (app.pressed == t ? LOOK_DOWN : 0) |
                     (app.focus == t ? LOOK_FOCUS : 0);
    look_button(s, r, label, style, flags);
    if (app.focus == t)
        look_focus_ring(s, r, LOOK_RADIUS);
}

/* Buttons right-aligned at the bottom, the last one rightmost. */
static void buttons(struct gfx_surface *s, const enum target *ts, const char *const *labels,
                    const enum look_button_style *styles, int count)
{
    int32_t x = s->width - PAD, y = s->height - PAD - LOOK_BUTTON_H;
    for (int i = count - 1; i >= 0; i--) {
        int32_t w = look_button_width(labels[i]);
        if (w < 96)
            w = 96;
        x -= w;
        control(s, ts[i], gfx_rect_make(x, y, w, LOOK_BUTTON_H), labels[i], styles[i]);
        x -= 10;
    }
}

static int32_t title(struct gfx_surface *s, const char *text, enum look_badge badge)
{
    look_badge(s, PAD, PAD, 36, badge);
    gfx_draw_text(s, font(LOOK_FONT_TITLE), PAD + 50, PAD + 4, text, LOOK_TEXT);
    return PAD + 56;
}

static int32_t paragraph(struct gfx_surface *s, int32_t y, const char *text, uint32_t color)
{
    int32_t w = s->width - 2 * PAD;
    int32_t h = gfx_draw_text_wrapped(s, font(LOOK_FONT_NORMAL), gfx_rect_make(PAD, y, w, 400),
                                      text, GFX_ALIGN_LEFT, color);
    return y + h + 12;
}

static void draw_spinner(struct gfx_surface *s, float cx, float cy, float r)
{
    static const float dir[8][2] = {
        { 0.0f, -1.0f }, { 0.7071f, -0.7071f }, { 1.0f, 0.0f }, { 0.7071f, 0.7071f },
        { 0.0f, 1.0f }, { -0.7071f, 0.7071f }, { -1.0f, 0.0f }, { -0.7071f, -0.7071f },
    };
    int lead = app.spinner_lead >= 0 ? app.spinner_lead : (int)(uptime_ms() / 90 % 8);
    float dot = r / 4.0f;
    for (int i = 0; i < 8; i++) {
        int behind = (lead - i + 8) % 8;
        gfx_fill_circle(s, cx + dir[i][0] * (r - dot), cy + dir[i][1] * (r - dot), dot,
                        gfx_rgba(0xFF, 0xFF, 0xFF, 0xF0 - (uint32_t)behind * 0x1A));
    }
}

static void draw_ask(struct gfx_surface *s)
{
    const struct disk_keep_info *k = &app.info;
    bool finish = k->state == DISK_KEEP_EXISTING && (k->flags & DISK_KEEP_UNFINISHED);
    int32_t y = title(s, finish ? "Finish keeping your files?" : "Keep your files on this stick?",
                      LOOK_BADGE_QUESTION);
    char text[400], free[24], chosen[24], existing[24];
    size_words(k->free_sectors, free, sizeof free);
    size_words(app.size, chosen, sizeof chosen);
    size_words(k->existing_sectors, existing, sizeof existing);
    if (finish)
        snprintf(text, sizeof text, "Setting up the encrypted space on this USB stick was cut "
                 "short (the power went off?). Kovalen can finish it now on %s (%s): your "
                 "files, settings and accounts are then kept when you restart.", k->device,
                 existing);
    else if (k->state == DISK_KEEP_EXISTING)
        snprintf(text, sizeof text, "Kovalen can make %s (%s, %s), the partition after its "
                 "own on this USB stick, an encrypted space, so your files, settings and "
                 "accounts are kept when you restart. Everything on %s now is erased.",
                 k->device, existing, k->existing_what, k->device);
    else
        snprintf(text, sizeof text, "Kovalen can make an encrypted space on this USB stick, "
                 "so your files, settings and accounts are kept when you restart. Kovalen's "
                 "own partitions on the stick don't change.");
    y = paragraph(s, y, text, LOOK_TEXT_2);

    if (k->state == DISK_KEEP_FREE) {
        struct gfx_rect card = gfx_rect_make(PAD, y, s->width - 2 * PAD, 104);
        look_card(s, card);
        int32_t x = card.x + 16, w = card.w - 32;
        snprintf(text, sizeof text, "Free space on the stick: %s", free);
        gfx_draw_text(s, font(LOOK_FONT_NORMAL), x, card.y + 12, text, LOOK_TEXT_2);
        snprintf(text, sizeof text, "Size of the space: %s", chosen);
        gfx_draw_text(s, font(LOOK_FONT_BOLD), x, card.y + 34, text, LOOK_TEXT);
        if (has_slider()) {
            struct gfx_rect r = gfx_rect_make(x, card.y + 58, w, 28);
            app.rect[T_SLIDER] = r;
            app.shown[T_SLIDER] = true;
            look_slider(s, r, size_permille(), (app.hover == T_SLIDER ? LOOK_HOT : 0) |
                                                (app.focus == T_SLIDER ? LOOK_FOCUS : 0));
            if (app.focus == T_SLIDER)
                look_focus_ring(s, r, LOOK_RADIUS);
            char lo[24];
            size_words(k->min_sectors, lo, sizeof lo);
            gfx_draw_text(s, font(LOOK_FONT_SMALL), x, card.y + 86, lo, LOOK_TEXT_3);
            gfx_draw_text_in(s, font(LOOK_FONT_SMALL), gfx_rect_make(x, card.y + 86, w, 14),
                             "all of it", GFX_ALIGN_RIGHT, LOOK_TEXT_3);
        }
        y += card.h + 14;
    }
    y = paragraph(s, y, "Root's password opens the space at every start; you get a recovery "
                  "key for when every password is forgotten.", LOOK_TEXT_3);
    if (app.error[0] != '\0')
        paragraph(s, y, app.error, LOOK_DANGER);

    if (app.login) {
        static const enum target ts[] = { T_NEVER, T_NOT_NOW, T_SET_UP };
        static const enum look_button_style st[] = { LOOK_BUTTON_FLAT, LOOK_BUTTON_NORMAL,
                                                     LOOK_BUTTON_PRIMARY };
        const char *labels[] = { "Don't ask again", "Not now", finish ? "Finish" : "Set up" };
        buttons(s, ts, labels, st, 3);
    } else {
        static const enum target ts[] = { T_NOT_NOW, T_SET_UP };
        static const enum look_button_style st[] = { LOOK_BUTTON_NORMAL, LOOK_BUTTON_PRIMARY };
        const char *labels[] = { "Cancel", finish ? "Finish" : "Set up" };
        buttons(s, ts, labels, st, 2);
    }
}

static void draw_password(struct gfx_surface *s)
{
    int32_t y = title(s, "Root's password", LOOK_BADGE_INFO);
    y = paragraph(s, y, "Type root's password - the one you chose at this login - to start. "
                  "It becomes the key that opens your files.", LOOK_TEXT_2);
    char dots[132 * 3 + 1];
    size_t n = 0;
    for (size_t i = 0; i < app.length && n + 3 < sizeof dots; i++) {
        memcpy(dots + n, "\xE2\x80\xA2", 3);        /* a bullet per character */
        n += 3;
    }
    dots[n] = '\0';
    struct gfx_rect r = gfx_rect_make(PAD, y + 4, s->width - 2 * PAD, LOOK_FIELD_H);
    app.rect[T_FIELD] = r;
    app.shown[T_FIELD] = true;
    look_field(s, r, dots, n, n, n, "root's password", app.focus == T_FIELD ? LOOK_FOCUS : 0);
    y += LOOK_FIELD_H + 20;
    if (app.error[0] != '\0')
        y = paragraph(s, y, app.error, LOOK_DANGER);
    paragraph(s, y, "Setting up takes a minute or two. Keep the stick plugged in.", LOOK_TEXT_3);
    static const enum target ts[] = { T_BACK, T_START };
    static const enum look_button_style st[] = { LOOK_BUTTON_NORMAL, LOOK_BUTTON_PRIMARY };
    const char *labels[] = { "Back", "Start" };
    buttons(s, ts, labels, st, 2);
}

static void draw_working(struct gfx_surface *s)
{
    int32_t y = title(s, "Setting up...", LOOK_BADGE_INFO);
    static const char *const steps[] = {
        "Making a partition after Kovalen's own",
        "Making the encrypted space and moving your files into it",
    };
    for (uint32_t i = 0; i < 2; i++) {
        bool done = app.status.step > i + 1, now = app.status.step == i + 1;
        if (now)
            draw_spinner(s, PAD + 9, y + 9, 8.0f);
        else if (done)
            look_check(s, PAD + 9, y + 9, LOOK_GOOD);
        gfx_draw_text(s, font(now ? LOOK_FONT_BOLD : LOOK_FONT_NORMAL), PAD + 28, y, steps[i],
                      done || now ? LOOK_TEXT : LOOK_TEXT_3);
        y += 28;
    }
    y += 8;
    y = paragraph(s, y, app.status.phase, LOOK_TEXT_3);
    paragraph(s, y, "Don't take the stick out or switch the computer off. If it is cut "
              "short anyway, the stick still starts, and Kovalen offers to finish.",
              LOOK_TEXT_2);
}

static void draw_key(struct gfx_surface *s)
{
    int32_t y = title(s, "Write down your recovery key", LOOK_BADGE_WARNING);
    y = paragraph(s, y, "If every password is forgotten, only this key opens your files: log "
                  "in as root with it as the password. Write it down now and keep it away "
                  "from this computer. It is shown only this once.", LOOK_TEXT_2);
    struct gfx_rect card = gfx_rect_make(PAD, y + 4, s->width - 2 * PAD, 56);
    look_card(s, card);
    gfx_draw_text_in(s, gfx_font_get(GFX_FONT_MONO, 18), card, app.key, GFX_ALIGN_CENTER,
                     LOOK_TEXT);
    static const enum target ts[] = { T_WROTE };
    static const enum look_button_style st[] = { LOOK_BUTTON_PRIMARY };
    const char *labels[] = { "I wrote it down" };
    buttons(s, ts, labels, st, 1);
}

static void draw_done(struct gfx_surface *s)
{
    int32_t y = title(s, "Done", LOOK_BADGE_INFO);
    y = paragraph(s, y, app.status.message, LOOK_TEXT);
    y = paragraph(s, y, "From now on, each start asks for a password at the login, which "
                  "opens the encrypted space: root's, or that of anyone who has logged in "
                  "since. Without it, nobody can read the stick.", LOOK_TEXT_2);
    paragraph(s, y, "Start Kovalen as usual: what you change is kept on this space at every "
              "start. The rest of the stick and every other disk stay read-only. "
              "Settings > Storage shows the space.", LOOK_TEXT_3);
    static const enum target ts[] = { T_CLOSE };
    static const enum look_button_style st[] = { LOOK_BUTTON_PRIMARY };
    const char *labels[] = { "Close" };
    buttons(s, ts, labels, st, 1);
}

static void draw_failed(struct gfx_surface *s)
{
    int32_t y = title(s, "It didn't work", LOOK_BADGE_ERROR);
    y = paragraph(s, y, app.status.message, LOOK_TEXT);
    paragraph(s, y, "The stick still starts as before. Settings > Storage can try again.",
              LOOK_TEXT_2);
    static const enum target ts[] = { T_CLOSE, T_RETRY };
    static const enum look_button_style st[] = { LOOK_BUTTON_NORMAL, LOOK_BUTTON_PRIMARY };
    const char *labels[] = { "Close", "Try again" };
    buttons(s, ts, labels, st, 2);
}

static void draw_cant(struct gfx_surface *s)
{
    const struct disk_keep_info *k = &app.info;
    int32_t y = title(s, k->state == DISK_KEEP_DONE ? "Your files are kept"
                                                    : "Keeping files on this stick",
                      LOOK_BADGE_INFO);
    y = paragraph(s, y, k->why[0] ? k->why : "Nothing can be set up here.", LOOK_TEXT_2);
    if (k->flags & DISK_KEEP_DECLINED) {
        paragraph(s, y, "Root's login doesn't offer it (\"Don't ask again\").", LOOK_TEXT_3);
        static const enum target ts[] = { T_ASK_AGAIN, T_CLOSE };
        static const enum look_button_style st[] = { LOOK_BUTTON_NORMAL, LOOK_BUTTON_PRIMARY };
        const char *labels[] = { "Ask at login again", "Close" };
        buttons(s, ts, labels, st, 2);
        return;
    }
    static const enum target ts[] = { T_CLOSE };
    static const enum look_button_style st[] = { LOOK_BUTTON_PRIMARY };
    const char *labels[] = { "Close" };
    buttons(s, ts, labels, st, 1);
}

static void paint(struct gfx_surface *s)
{
    gfx_fill_rect(s, gfx_surface_rect(s), LOOK_WINDOW);
    memset(app.shown, 0, sizeof app.shown);
    switch (app.screen) {
    case S_ASK:      draw_ask(s); break;
    case S_PASSWORD: draw_password(s); break;
    case S_WORKING:  draw_working(s); break;
    case S_KEY:      draw_key(s); break;
    case S_DONE:     draw_done(s); break;
    case S_FAILED:   draw_failed(s); break;
    case S_CANT:     draw_cant(s); break;
    }
}

static void draw(void)
{
    if (app.gone)
        return;
    paint(wm_window_surface(app.window));
    if (wm_window_present(app.window, NULL, 0) == -EPIPE)
        app.gone = true;
}

/* ------------------------------------------------------------- actions -- */

/* The controls of this screen, in Tab order. */
static int controls(enum target *out)
{
    int n = 0;
    switch (app.screen) {
    case S_ASK:
        if (has_slider())
            out[n++] = T_SLIDER;
        if (app.login)
            out[n++] = T_NEVER;
        out[n++] = T_NOT_NOW;
        out[n++] = T_SET_UP;
        break;
    case S_PASSWORD:
        out[n++] = T_FIELD;
        out[n++] = T_BACK;
        out[n++] = T_START;
        break;
    case S_KEY:      out[n++] = T_WROTE; break;
    case S_DONE:     out[n++] = T_CLOSE; break;
    case S_FAILED:   out[n++] = T_CLOSE; out[n++] = T_RETRY; break;
    case S_CANT:
        if (app.info.flags & DISK_KEEP_DECLINED)
            out[n++] = T_ASK_AGAIN;
        out[n++] = T_CLOSE;
        break;
    case S_WORKING:  break;
    }
    return n;
}

static void go(enum screen screen, enum target focus)
{
    app.screen = screen;
    app.focus = focus;
    app.hover = app.pressed = T_NONE;
}

static void load_info(void)
{
    if (disk_keep_info(&app.info, false) < 0)
        memset(&app.info, 0, sizeof app.info);
    if (app.size == 0 || app.size > app.info.free_sectors)
        app.size = app.info.free_sectors;
}

static void start(void)
{
    struct disk_keep_request req;
    memset(&req, 0, sizeof req);
    req.use_existing = app.info.state == DISK_KEEP_EXISTING;
    req.sectors = req.use_existing ? 0 : app.size;
    memcpy(req.password, app.password, app.length);
    int err = disk_keep_start(&req);
    wipe(&req, sizeof req);
    wipe(app.password, sizeof app.password);
    app.length = 0;
    if (err == -EACCES) {
        snprintf(app.error, sizeof app.error, "That is not root's password.");
        say("Keep files: the password was refused%s", "");
        return;
    }
    if (err < 0) {
        snprintf(app.error, sizeof app.error, "Can't start: %s.", error_name(err));
        return;
    }
    app.error[0] = '\0';
    memset(&app.status, 0, sizeof app.status);
    app.status.step = 1;
    go(S_WORKING, T_NONE);
    app.next_poll = uptime_ms() + POLL_MS;
    say("Keep files: the window started the setup%s", "");
}

static void poll_status(void)
{
    struct disk_keep_status st;
    if (disk_keep_status(&st) < 0)
        return;
    app.status = st;
    if (st.state == DISK_KEEP_FINISHED) {
        strlcpy(app.key, st.recovery_key, sizeof app.key);
        wipe(&st, sizeof st);
        wipe(app.status.recovery_key, sizeof app.status.recovery_key);
        go(S_KEY, T_WROTE);
        say("Keep files: the window shows the recovery key%s", "");
    } else if (st.state == DISK_KEEP_FAILED) {
        go(S_FAILED, T_CLOSE);
        say("Keep files: the window says it failed: %s", st.message);
    }
}

static void activate(enum target t)
{
    switch (t) {
    case T_SET_UP:
        app.error[0] = '\0';
        go(S_PASSWORD, T_FIELD);
        break;
    case T_NOT_NOW:
        if (app.login) {
            disk_keep_choose(DISK_KEEP_NOT_NOW);
            say("Keep files: the window closed with \"Not now\"%s", "");
        }
        app.quit = true;
        break;
    case T_NEVER: {
        int err = disk_keep_choose(DISK_KEEP_NEVER);
        if (err < 0) {
            snprintf(app.error, sizeof app.error, "Kovalen can't note that on the stick "
                     "(%s); it asks again at the next start.", error_name(err));
            disk_keep_choose(DISK_KEEP_NOT_NOW);
            break;
        }
        say("Keep files: the window closed with \"Don't ask again\"%s", "");
        app.quit = true;
        break;
    }
    case T_BACK:
        wipe(app.password, sizeof app.password);
        app.length = 0;
        app.error[0] = '\0';
        go(S_ASK, T_SET_UP);
        break;
    case T_START:
    case T_FIELD:
        if (app.length > 0)
            start();
        break;
    case T_WROTE:
        wipe(app.key, sizeof app.key);
        go(S_DONE, T_CLOSE);
        say("Keep files: the window says it is done%s", "");
        break;
    case T_RETRY:
        load_info();
        go(app.info.state == DISK_KEEP_FREE || app.info.state == DISK_KEEP_EXISTING ? S_ASK
                                                                                    : S_CANT,
           T_SET_UP);
        break;
    case T_ASK_AGAIN:
        disk_keep_choose(DISK_KEEP_ASK_AGAIN);
        load_info();
        break;
    case T_CLOSE:
        app.quit = true;
        break;
    default:
        break;
    }
}

static enum target hit(int32_t x, int32_t y)
{
    for (int t = 1; t < T_COUNT; t++)
        if (app.shown[t] && gfx_rect_contains(app.rect[t], x, y))
            return (enum target)t;
    return T_NONE;
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    enum target list[8];
    int n = controls(list);
    if (e->key == KEY_TAB && n > 0) {
        int at = 0;
        for (int i = 0; i < n; i++)
            if (list[i] == app.focus)
                at = i;
        at = (e->modifiers & MOD_SHIFT) ? (at + n - 1) % n : (at + 1) % n;
        app.focus = list[at];
        return;
    }
    if (e->key == KEY_ESCAPE) {
        if (app.screen == S_ASK)
            activate(T_NOT_NOW);
        else if (app.screen == S_PASSWORD)
            activate(T_BACK);
        else if (app.screen == S_DONE || app.screen == S_FAILED || app.screen == S_CANT)
            activate(T_CLOSE);
        return;
    }
    if (app.focus == T_SLIDER) {
        int64_t now = (int64_t)app.size, by = (int64_t)step();
        switch (e->key) {
        case KEY_LEFT:  set_size(now - by); return;
        case KEY_RIGHT: set_size(now + by); return;
        case KEY_HOME:  set_size(0); return;
        case KEY_END:   set_size(INT64_MAX); return;
        default: break;
        }
    }
    if (app.focus == T_FIELD) {
        if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
            activate(T_START);
            return;
        }
        if (e->key == KEY_BACKSPACE) {
            if (app.length > 0)
                app.password[--app.length] = '\0';
            return;
        }
        uint32_t c = e->codepoint;
        if (c >= 0x20 && c < 0x7F && !(e->modifiers & (MOD_CTRL | MOD_LEFT_ALT)) &&
            app.length + 1 < sizeof app.password && app.length < 128) {
            app.password[app.length++] = (char)c;
            app.error[0] = '\0';
        }
        return;
    }
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER || e->key == KEY_SPACE) {
        if (app.focus != T_NONE && app.focus != T_SLIDER)
            activate(app.focus);
        else if (app.screen == S_ASK)
            activate(T_SET_UP);
    }
}

static void on_pointer(const struct input_event *e)
{
    enum target at = hit(e->x, e->y);
    app.hover = at;
    if (app.pressed == T_SLIDER && (e->buttons & BUTTON_LEFT)) {
        uint32_t p = look_slider_value_at(app.rect[T_SLIDER], e->x);
        uint64_t span = app.info.free_sectors - app.info.min_sectors;
        set_size((int64_t)(app.info.min_sectors + span * p / 1000));
        return;
    }
    if (e->changed & BUTTON_LEFT) {
        if (e->buttons & BUTTON_LEFT) {
            app.pressed = at;
            if (at != T_NONE)
                app.focus = at;
            if (at == T_SLIDER) {
                uint32_t p = look_slider_value_at(app.rect[T_SLIDER], e->x);
                uint64_t span = app.info.free_sectors - app.info.min_sectors;
                set_size((int64_t)(app.info.min_sectors + span * p / 1000));
            }
        } else {
            enum target down = app.pressed;
            app.pressed = T_NONE;
            if (down != T_NONE && down == at && at != T_SLIDER && at != T_FIELD)
                activate(at);
        }
    }
}

/* ------------------------------------------------- reference pictures -- */

/* Every screen in a fixed state, drawn headless by the code above from
 * made-up facts (nothing is asked of the kernel) and hashed: the pictures
 * the window must keep when it moves to kui (TK7). A changed hash is
 * printed with the new number; the picture is looked at (--golden-out)
 * before the number here changes. */
#define GOLDEN_KF_ASK       0xebb972bb9bc780abull
#define GOLDEN_KF_SLIDER    0xa0ca9146b3cd66c9ull
#define GOLDEN_KF_EXISTING  0x4dff3d2955f9bb29ull
#define GOLDEN_KF_FINISH    0x7eafd8300fc7f071ull
#define GOLDEN_KF_PASSWORD  0xc263b68b7fff47eaull
#define GOLDEN_KF_WORKING   0xf41bf4760273277bull
#define GOLDEN_KF_KEY       0x24f78f8a86d506b9ull
#define GOLDEN_KF_DONE      0xd9a367cf181cfd9full
#define GOLDEN_KF_FAILED    0x8be7340f713136aaull
#define GOLDEN_KF_CANT      0x1452862a5b239b26ull

/* A 32 GB stick with 28.5 GB free after Kovalen's partitions. */
static void scene_stick(void)
{
    memset(&app, 0, sizeof app);
    app.spinner_lead = 3;
    app.info.state = DISK_KEEP_FREE;
    app.info.flags = DISK_KEEP_ASK;
    strlcpy(app.info.disk, "usb0", sizeof app.info.disk);
    app.info.disk_sectors = 32768ull * MIB;
    app.info.free_start = 1024ull * MIB;
    app.info.free_sectors = 29184ull * MIB;
    app.info.min_sectors = 1024ull * MIB;
    app.size = app.info.free_sectors;
}

static int scene(int n)
{
    scene_stick();
    switch (n) {
    case 0:                             /* root's login offers it */
        app.login = true;
        go(S_ASK, T_SET_UP);
        break;
    case 1:                             /* from Settings, the size chosen */
        go(S_ASK, T_SLIDER);
        set_size((int64_t)(12288ull * MIB));
        app.hover = T_SET_UP;
        break;
    case 2:                             /* a partition is there already */
        app.login = true;
        app.info.state = DISK_KEEP_EXISTING;
        strlcpy(app.info.device, "usb0p3", sizeof app.info.device);
        app.info.existing_sectors = 14848ull * MIB;
        strlcpy(app.info.existing_what, "exFAT \"DATA\"", sizeof app.info.existing_what);
        go(S_ASK, T_SET_UP);
        break;
    case 3:                             /* a setup cut short */
        app.info.state = DISK_KEEP_EXISTING;
        app.info.flags |= DISK_KEEP_UNFINISHED;
        strlcpy(app.info.device, "usb0p3", sizeof app.info.device);
        app.info.existing_sectors = 29184ull * MIB;
        go(S_ASK, T_SET_UP);
        break;
    case 4:                             /* the password, a wrong one before */
        go(S_PASSWORD, T_FIELD);
        strlcpy(app.password, "secret", sizeof app.password);
        app.length = 6;
        snprintf(app.error, sizeof app.error, "That is not root's password.");
        break;
    case 5:                             /* the second step */
        go(S_WORKING, T_NONE);
        app.status.state = DISK_KEEP_WORKING;
        app.status.step = 2;
        strlcpy(app.status.phase, "Copying the files of /home (412 of 1630)",
                sizeof app.status.phase);
        break;
    case 6:
        go(S_KEY, T_WROTE);
        strlcpy(app.key, "K7QF-2MXD-9RTA-HB4C-WL8N-3ZEP", sizeof app.key);
        break;
    case 7:
        go(S_DONE, T_CLOSE);
        strlcpy(app.status.message, "Your files are now kept on usb0p3 (28.5 GB), "
                "encrypted.", sizeof app.status.message);
        break;
    case 8:
        go(S_FAILED, T_CLOSE);
        strlcpy(app.status.message, "The stick refused a write at 2.1 GB (I/O error). "
                "Nothing of Kovalen's own changed.", sizeof app.status.message);
        break;
    case 9:                             /* "Don't ask again" was chosen */
        app.info.state = DISK_KEEP_FREE;
        app.info.flags = DISK_KEEP_DECLINED;
        strlcpy(app.info.why, "Root's login doesn't offer to keep your files on this "
                "stick any more. You can still set it up here.", sizeof app.info.why);
        go(S_CANT, T_CLOSE);
        break;
    default:
        return -EINVAL;
    }
    return 0;
}

static int selftest(void)
{
    static const struct { const char *name; uint64_t expected; } scenes[] = {
        { "ask", GOLDEN_KF_ASK },         { "slider", GOLDEN_KF_SLIDER },
        { "existing", GOLDEN_KF_EXISTING }, { "finish", GOLDEN_KF_FINISH },
        { "password", GOLDEN_KF_PASSWORD }, { "working", GOLDEN_KF_WORKING },
        { "key", GOLDEN_KF_KEY },         { "done", GOLDEN_KF_DONE },
        { "failed", GOLDEN_KF_FAILED },   { "cant", GOLDEN_KF_CANT },
    };
    int checks = 0, failures = 0;
    struct gfx_surface s;
    if (gfx_surface_alloc(&s, WINDOW_W, WINDOW_H) < 0) {
        printf("keepfiles selftest: no memory for the pictures\n");
        return 1;
    }
    for (int i = 0; i < (int)(sizeof scenes / sizeof scenes[0]); i++) {
        checks++;
        if (scene(i) < 0) {
            printf("keepfiles selftest: no scene %s\n", scenes[i].name);
            failures++;
            continue;
        }
        paint(&s);
        if (golden_check("keepfiles", scenes[i].name, &s, scenes[i].expected) < 0)
            failures++;
    }
    gfx_surface_free(&s);
    wipe(app.password, sizeof app.password);
    wipe(app.key, sizeof app.key);
    if (failures == 0) {
        printf("keepfiles selftest: all %d checks passed\n", checks);
        return 0;
    }
    printf("keepfiles selftest: %d of %d checks FAILED\n", failures, checks);
    return 1;
}

/* ------------------------------------------------------------------ main -- */

int main(int argc, char **argv)
{
    app.spinner_lead = -1;
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                printf("usage: keepfiles --selftest [--golden-out DIR]\n");
                return 2;
            }
        return selftest();
    }
    app.login = argc == 2 && strcmp(argv[1], "--login") == 0;
    if (argc > 2 || (argc == 2 && !app.login)) {
        printf("usage: keepfiles [--login | --selftest [--golden-out DIR]]\n");
        return 2;
    }
    struct account_entry me;
    if (identity(&me) < 0 || me.uid != 0) {
        printf("keepfiles: only root can set this up (try it as root, or 'sudo homes "
               "stick')\n");
        return 1;
    }
    if (disk_keep_info(&app.info, app.login) < 0)
        return 1;
    if (app.login && !(app.info.flags & DISK_KEEP_ASK))
        return 0;                       /* nothing to offer now: no window */
    app.size = app.info.free_sectors;

    bool setup = app.info.state == DISK_KEEP_FREE || app.info.state == DISK_KEEP_EXISTING;
    /* A setup that finished after its window was closed: its recovery key
     * still waits in the kernel, handed over once - show it now. */
    struct disk_keep_status done;
    bool key_waits = !(app.info.flags & DISK_KEEP_RUNNING) && disk_keep_status(&done) == 0 &&
                     done.state == DISK_KEEP_FINISHED && done.recovery_key[0] != '\0';
    if (key_waits) {
        app.status = done;
        strlcpy(app.key, done.recovery_key, sizeof app.key);
        wipe(app.status.recovery_key, sizeof app.status.recovery_key);
        go(S_KEY, T_WROTE);
    } else if (app.info.flags & DISK_KEEP_RUNNING) {
        go(S_WORKING, T_NONE);
        app.next_poll = uptime_ms();
    } else if (setup && !(app.info.flags & (DISK_KEEP_READ_ONLY | DISK_KEEP_IN_USE))) {
        go(S_ASK, T_SET_UP);
    } else {
        if (setup && (app.info.flags & DISK_KEEP_IN_USE))
            snprintf(app.info.why, sizeof app.info.why, "%s is in use (mounted). Unmount it "
                     "in Disks first, then come back here.", app.info.device);
        go(S_CANT, T_CLOSE);
    }
    wipe(&done, sizeof done);

    int err = 0;
    app.window = wm_window_open("Keep your files", WINDOW_W, WINDOW_H, 0, "settings", &err);
    if (app.window == NULL) {
        printf("keepfiles: can't open a window: %s\n", error_name(err));
        return 1;
    }
    if (app.screen == S_ASK)
        say("Keep files: the window asks (%s)", app.login ? "at root's login" : "from Settings");
    else if (app.screen == S_KEY)
        say("Keep files: the window shows the recovery key%s", "");
    draw();
    while (!app.gone && !app.quit) {
        uint64_t timeout = TIMEOUT_FOREVER;
        if (app.screen == S_WORKING) {
            uint64_t now = uptime_ms();
            if (now >= app.next_poll) {
                poll_status();
                app.next_poll = now + POLL_MS;
                draw();
                continue;
            }
            timeout = FRAME_MS;
        }
        struct wm_event e;
        int r = wm_wait_event(&e, timeout);
        if (r < 0)
            break;
        if (r == 0) {
            draw();                     /* the spinner */
            continue;
        }
        switch (e.type) {
        case WM_EVENT_KEY:
            on_key(&e.input);
            break;
        case WM_EVENT_POINTER:
            on_pointer(&e.input);
            break;
        case WM_EVENT_CLOSE:
            if (app.screen == S_WORKING)
                break;                  /* it goes on; closing now helps nothing */
            if (app.screen == S_KEY)
                break;                  /* the key is shown only once: say so first */
            if (app.screen == S_ASK && app.login)
                activate(T_NOT_NOW);
            app.quit = true;
            break;
        case WM_EVENT_GONE:
            app.gone = true;
            break;
        default:
            break;
        }
        if (!app.quit)
            draw();
    }
    wipe(app.password, sizeof app.password);
    wipe(app.key, sizeof app.key);
    if (!app.gone)
        wm_window_close(app.window);
    return 0;
}
