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
 *                            wallpaper, a big clock, the date and
 *                            "Press Ctrl+Alt+Del to unlock". Only
 *                            Ctrl+Alt+Del (WM_EVENT_ATTENTION, which no
 *                            program can fake) lifts it to THE SIGN-IN:
 *                            the blurred wallpaper, the name and a
 *                            password field. The kernel checks the
 *                            password (LOGIN_UNLOCK, only this process
 *                            may) and ends the lock; then this exits.
 *
 * The lock lives in the kernel, not here: if this program crashes, the
 * kernel keeps the desktop covered and starts it again (three crashes in
 * a minute end the session instead).
 *
 * After SIGN_IN_IDLE_MS without a key, or Esc in an empty field, the
 * curtain comes down again and what was typed is forgotten. Wrong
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
#include "login.h"

#define FIELD_MAX       128
#define FIELD_W         300
#define FIELD_H         36
#define AVATAR_R        48.0f
#define CLOCK_SCALE     3       /* the fallback clock: Sans Bold 28 scaled up */
#define CLOCK_DISPLAY_MIN 100   /* a clock font this big is drawn as it is  */
#define MENU_W          260
#define MENU_H          40
#define MENU_GAP        10
#define SIGN_IN_IDLE_MS 30000
#define TICK_MS         1000
#define SHAKE_FRAME_MS  40      /* the field's shake after a wrong password */

#define TEXT            gfx_rgb(0xFF, 0xFF, 0xFF)
#define TEXT_DIM        gfx_rgb(0xC5, 0xC5, 0xC5)
#define ALARM           gfx_rgb(0xFF, 0x8A, 0x80)
#define ACCENT          gfx_rgb(0x2D, 0x7D, 0xD2)

enum stage { MENU, CURTAIN, SIGN_IN, LEAVING };
enum item { ITEM_LOCK, ITEM_SIGN_OUT, ITEM_CANCEL, ITEMS };

static const char *const item_names[ITEMS] = { "Lock", "Sign out", "Cancel" };

static struct {
    struct wm_window  *window;
    struct gfx_surface sharp;           /* the wallpaper, as it is          */
    struct gfx_surface blurred;         /* the same, blurred and darkened   */
    bool               have_sharp, have_blurred;
    const struct gfx_font *font, *font_hint, *font_large, *font_huge, *font_clock;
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
    uint32_t           minute;
    uint64_t           shake_start;     /* uptime of a wrong password; 0: still */
    bool               caps_lock;       /* as the last key event said         */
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

static void forget_password(void)
{
    volatile char *p = sc.password;
    for (size_t i = 0; i < sizeof sc.password; i++)
        p[i] = 0;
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

static void now(struct date_time *dt)
{
    int64_t seconds = 0;
    unix_time(&seconds);
    time_from_unix(seconds, dt);
}

/* One pass of a box blur, radius r, along the rows or the columns. */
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

/* The two backgrounds. Without memory: a plain gradient is drawn. */
static void make_backgrounds(void)
{
    struct gfx_surface *s = surface();
    if (sc.have_sharp)
        gfx_surface_free(&sc.sharp);
    if (sc.have_blurred)
        gfx_surface_free(&sc.blurred);
    sc.have_blurred = false;
    sc.have_sharp = login_load_wallpaper(&sc.sharp, DEFAULT_WALLPAPER, s->width, s->height, 0);
    if (!sc.have_sharp)
        return;
    int32_t tw = (s->width + 15) / 16, th = (s->height + 15) / 16;
    struct gfx_surface tiny;
    if (gfx_surface_alloc(&tiny, tw, th) < 0)
        return;
    if (gfx_surface_alloc(&sc.blurred, s->width, s->height) < 0) {
        gfx_surface_free(&tiny);
        return;
    }
    gfx_blit_scaled(&tiny, gfx_surface_rect(&tiny), &sc.sharp, gfx_surface_rect(&sc.sharp),
                    GFX_SCALE_SMOOTH);
    for (int i = 0; i < 3; i++) {
        box_pass(&tiny, 2, true);
        box_pass(&tiny, 2, false);
    }
    gfx_blit_scaled(&sc.blurred, gfx_surface_rect(&sc.blurred), &tiny, gfx_surface_rect(&tiny),
                    GFX_SCALE_SMOOTH);
    gfx_fill_rect(&sc.blurred, gfx_surface_rect(&sc.blurred), gfx_rgba(0, 0, 0, 0x70));
    gfx_surface_free(&tiny);
    sc.have_blurred = true;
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
    if (blurred && sc.have_blurred) {
        gfx_blit(s, 0, 0, &sc.blurred, gfx_surface_rect(&sc.blurred));
    } else if (sc.have_sharp) {
        gfx_blit(s, 0, 0, &sc.sharp, gfx_surface_rect(&sc.sharp));
        gfx_fill_rect(s, gfx_surface_rect(s), gfx_rgba(0, 0, 0, blurred ? 0x90 : 0x18));
    } else {
        gfx_fill_gradient(s, gfx_surface_rect(s), gfx_rgb(0x1B, 0x5A, 0x9C),
                          gfx_rgb(0x0A, 0x24, 0x48), GFX_VERTICAL);
    }
}

static void draw_shadowed(struct gfx_surface *s, const struct gfx_font *f, struct gfx_rect r,
                          const char *text, uint32_t color)
{
    gfx_draw_text_in(s, f, gfx_rect_make(r.x + 1, r.y + 1, r.w, r.h), text, GFX_ALIGN_CENTER,
                     gfx_rgba(0, 0, 0, 0x60));
    gfx_draw_text_in(s, f, r, text, GFX_ALIGN_CENTER, color);
}

static void draw_curtain(struct gfx_surface *s)
{
    draw_background(s, false);
    struct date_time dt;
    now(&dt);
    char text[16];
    snprintf(text, sizeof text, "%02u:%02u", dt.hour, dt.minute);
    int32_t top = s->height / 22, h;
    if (sc.font_clock->size >= CLOCK_DISPLAY_MIN) {
        /* The clock font (Inter Display Regular, 120 px: the owner's
         * choice, December 2026), drawn at its own size with a soft
         * shadow: sharp, unlike the old small font scaled up 3 times. */
        /* Placed by the digits, not the line: the font's line box has
         * room for accents above and descenders below that the digits
         * never use, which would push the date down onto the wallpaper's
         * logo on a short screen. */
        const struct gfx_glyph *zero = gfx_font_glyph(sc.font_clock, '0');
        int32_t above = zero->top, digits = zero->height;
        draw_shadowed(s, sc.font_clock, gfx_rect_make(0, top - above, s->width,
                                                      sc.font_clock->line_height),
                      text, TEXT);
        h = digits + 8;
    } else {
        /* No clock font in the font file: the largest text font, drawn
         * small, then scaled up smoothly (blurry, but readable). */
        enum { CW = 160, CH = 36 };
        static uint32_t pixels[CW * CH];
        struct gfx_surface c;
        gfx_surface_init(&c, pixels, CW, CH, CW);
        gfx_fill_rect(&c, gfx_surface_rect(&c), 0);
        gfx_draw_text_in(&c, sc.font_clock, gfx_rect_make(0, 1, CW, CH), text,
                         GFX_ALIGN_CENTER, gfx_rgba(0, 0, 0, 0x50));
        gfx_draw_text_in(&c, sc.font_clock, gfx_surface_rect(&c), text, GFX_ALIGN_CENTER, TEXT);
        int32_t w = CW * CLOCK_SCALE;
        h = CH * CLOCK_SCALE;
        gfx_blit_scaled(s, gfx_rect_make((s->width - w) / 2, top, w, h), &c,
                        gfx_surface_rect(&c), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    }
    static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday",
                                        "Thursday", "Friday", "Saturday" };
    static const char *const months[] = { "January", "February", "March", "April", "May",
                                          "June", "July", "August", "September", "October",
                                          "November", "December" };
    char date[48];
    snprintf(date, sizeof date, "%s, %u %s", days[dt.weekday % 7], dt.day,
             months[(dt.month + 11) % 12]);
    draw_shadowed(s, sc.font_large, gfx_rect_make(0, top + h + 4, s->width, 28), date, TEXT);
    draw_shadowed(s, sc.font_large, gfx_rect_make(0, s->height - 80, s->width, 28),
                  "Press Ctrl+Alt+Del to unlock", TEXT);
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
                          FIELD_W, sc.font, &randomness);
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

static void draw(void)
{
    struct gfx_surface *s = surface();
    switch (sc.stage) {
    case CURTAIN: draw_curtain(s); break;
    case SIGN_IN: draw_sign_in(s); break;
    case MENU:    draw_menu(s); break;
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

static void key(const struct input_event *e)
{
    bool caps = (e->modifiers & MOD_CAPS_LOCK) != 0;
    if (caps != sc.caps_lock) {
        sc.caps_lock = caps;
        if (sc.stage == SIGN_IN && (e->action == KEY_ACTION_RELEASE || sc.checking))
            draw();                     /* the warning comes or goes */
    }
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
        default:
            if (e->codepoint >= 0x20 && e->codepoint != 0x7F &&
                !(e->modifiers & (MOD_CTRL | MOD_ALT)))
                type_into(sc.password, e->codepoint);
            else
                return;
            if (waiting_ms() == 0)
                sc.message[0] = '\0';
            break;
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
    }
}

/* Ctrl+Alt+Del, from the keyboard (the kernel only sends it here). */
static void attention(void)
{
    if (sc.stage == CURTAIN) {
        go_to(SIGN_IN);
        learn_wait();
        draw();
    }
}

/* Once a second: the clock, the countdown, the idle curtain - and the
 * kernel's state (the desktop's idle timer may have locked the session
 * while the menu was up). */
static void tick(void)
{
    struct login_info info;
    memset(&info, 0, sizeof info);
    int64_t mode = login_secure_info(&info);
    if (mode < 0)
        leave(1);                       /* not the secure screen any more */
    if (mode == LOGIN_SECURE_LOCKED && sc.stage == MENU) {
        sc.message[0] = '\0';
        go_to(CURTAIN);
    }
    if (sc.stage == SIGN_IN && !sc.checking &&
        uptime_ms() - sc.last_input >= SIGN_IN_IDLE_MS)
        go_to(CURTAIN);
    draw();
}

int secure_main(void)
{
    struct login_info info;
    memset(&info, 0, sizeof info);
    int64_t mode = login_secure_info(&info);
    if (mode < 0) {
        printf("login --secure: only the kernel starts the secure screen (%s)\n",
               error_name((int)mode));
        return 1;
    }
    strlcpy(sc.name, info.last_name, sizeof sc.name);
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
    sc.font_clock = gfx_font_get(GFX_FONT_DISPLAY, 120);
    sc.hover = -1;
    make_backgrounds();
    go_to(mode == LOGIN_SECURE_LOCKED ? CURTAIN : MENU);
    if (sc.stage == CURTAIN)
        learn_wait();
    draw();
    uint64_t next_tick = uptime_ms() + TICK_MS;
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
            next_tick = uptime_ms() + TICK_MS;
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
