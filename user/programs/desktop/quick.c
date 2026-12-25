/*
 * quick.c - the power button's pop-over on the Pantheon panel: a small
 * control centre, after SliTaz's panel menu, drawn flat and dark.
 *
 *   +----------------------------------------+
 *   | (pic) root                        (*)  |   (*) Settings
 *   |       Up 1 h 12 min                    |
 *   |----------------------------------------|
 *   | BRIGHTNESS                             |
 *   | (sun) ===========o-----------    80 %  |
 *   |----------------------------------------|
 *   |  [Settings] [Tasks] [Terminal] [About]  |
 *   |----------------------------------------|
 *   |   [Log off]   [Restart]   [Shut down]  |
 *   +----------------------------------------+
 *
 * BRIGHTNESS
 * The screen's real brightness where the kernel can set it (the Intel
 * GPU's backlight or the firmware's _BCM: POWER_POLICY_BACKLIGHT,
 * src/drivers/backlight.h). Where it can't (-ENODEV), it is done in
 * software: the compositor lays black of some transparency over the whole
 * picture (desktop.dim, compose.c). 20 % is the least, so the screen never
 * goes black. It is kept in the settings (display.brightness in desktop.conf),
 * so `config set desktop display.brightness 70` works too.
 *
 * Drag the slider or click on it; with the keyboard Left/Right (or
 * Down/Up) change it by 5 %, Esc closes.
 */
#include "desktop.h"

#define QUICK_W         316
#define PAD             14
#define HEADER_H        64
#define BRIGHT_H        72
#define TILES_H         82
#define POWER_H         82
#define BRIGHT_MIN      20
#define BRIGHT_MAX      100

static int brightness = BRIGHT_MAX;     /* per cent */

enum target {
    T_NONE, T_SEARCH, T_SLIDER,
    T_TILE0, T_TILE1, T_TILE2, T_TILE3,
    T_LOCK, T_LOG_OFF, T_RESTART, T_SHUT_DOWN,
};

static struct {
    enum target hover, pressed;
    bool        dragging;
} q;

/* The shortcut tiles: programs in the catalog (apps.c), by program name -
 * or the desktop's own About window. */
static const char *const tile_programs[4] = { "settings", "taskmgr", "terminal", NULL };
static const char *const tile_labels[4] = { "Settings", "Tasks", "Terminal", "About" };

/* ----------------------------------------------------------- brightness -- */

static void apply_brightness(int percent)
{
    if (percent < BRIGHT_MIN)
        percent = BRIGHT_MIN;
    if (percent > BRIGHT_MAX)
        percent = BRIGHT_MAX;
    brightness = percent;
    /* The real backlight first; once the kernel says there is none, only
     * software (it does not change while running). */
    static bool no_backlight;
    bool real = false;
    if (!no_backlight) {
        int err = power_policy(POWER_POLICY_BACKLIGHT, (uint32_t)percent);
        real = err == 0;
        if (err == -ENODEV)
            no_backlight = true;
    }
    uint32_t dim = real ? 0 : (uint32_t)(BRIGHT_MAX - percent) * 255 / 100;
    if (dim != desktop.dim) {
        desktop.dim = dim;
        damage_all();
    }
}

void brightness_load(void)
{
    apply_brightness((int)settings_get_int_in(desktop.settings, "display", "brightness",
                                              BRIGHT_MAX, BRIGHT_MIN, BRIGHT_MAX));
}

static void brightness_save(void)
{
    if (desktop.settings == NULL)
        return;
    settings_set_int(desktop.settings, "display", "brightness", brightness);
    settings_save(desktop.settings);
}

/* --------------------------------------------------------------- layout -- */

static int32_t header_y(void) { return popup.rect.y; }
static int32_t bright_y(void) { return header_y() + HEADER_H; }
static int32_t tiles_y(void)  { return bright_y() + BRIGHT_H; }
static int32_t power_y(void)  { return tiles_y() + TILES_H; }

static struct gfx_rect search_rect(void)
{
    return gfx_rect_make(popup.rect.x + popup.rect.w - PAD - 32, header_y() + 16, 32, 32);
}

/* The slider's track, and the area that takes clicks (taller). */
static struct gfx_rect track_rect(void)
{
    return gfx_rect_make(popup.rect.x + PAD + 30, bright_y() + 42, popup.rect.w - 2 * PAD - 30 - 52,
                         6);
}

static struct gfx_rect slider_hit(void)
{
    struct gfx_rect t = track_rect();
    return gfx_rect_make(t.x - 10, t.y - 12, t.w + 20, t.h + 24);
}

static struct gfx_rect tile_rect(int i)
{
    int32_t w = (popup.rect.w - 2 * PAD) / 4;
    return gfx_rect_make(popup.rect.x + PAD + i * w, tiles_y() + 8, w, TILES_H - 16);
}

static struct gfx_rect power_tile(int i)    /* 0 lock, 1 log off, 2 restart, 3 shut down */
{
    int32_t w = (popup.rect.w - 2 * PAD) / 4;
    return gfx_rect_make(popup.rect.x + PAD + i * w, power_y() + 8, w, POWER_H - 16);
}

static enum target target_at(int32_t x, int32_t y)
{
    if (gfx_rect_contains(search_rect(), x, y))
        return T_SEARCH;
    if (gfx_rect_contains(slider_hit(), x, y))
        return T_SLIDER;
    for (int i = 0; i < 4; i++)
        if (gfx_rect_contains(tile_rect(i), x, y))
            return (enum target)(T_TILE0 + i);
    for (int i = 0; i < 4; i++)
        if (gfx_rect_contains(power_tile(i), x, y))
            return (enum target)(T_LOCK + i);
    return T_NONE;
}

/* -------------------------------------------------------------- drawing -- */

static void separator(struct gfx_surface *s, int32_t y)
{
    gfx_draw_hline(s, popup.rect.x + PAD, y, popup.rect.w - 2 * PAD,
                   look.separator);
}

/* A magnifying glass: the Search button (it opens the Search app). */
void draw_magnifier(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    gfx_draw_circle(s, cx - 2.0f, cy - 2.0f, 6.0f, 2.0f, color);
    gfx_draw_line_smooth(s, cx + 2.4f, cy + 2.4f, cx + 7.5f, cy + 7.5f, 2.6f, color);
}

static void draw_sun(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    gfx_fill_circle(s, cx, cy, 3.5f, color);
    for (int i = 0; i < 8; i++) {
        float a = (float)i * 0.7853982f;
        gfx_draw_line_smooth(s, cx + 5.8f * gfx_cos(a), cy + 5.8f * gfx_sin(a),
                             cx + 8.0f * gfx_cos(a), cy + 8.0f * gfx_sin(a), 1.4f, color);
    }
}

/* The power symbol (as on the panel, larger). */
static void draw_power(struct gfx_surface *s, float cx, float cy, float r, uint32_t color)
{
    const float from = -0.95f, to = 4.1f;
    float px = cx + r * gfx_cos(from), py = cy + r * gfx_sin(from);
    for (int i = 1; i <= 20; i++) {
        float a = from + (to - from) * (float)i / 20.0f;
        float x = cx + r * gfx_cos(a), y = cy + r * gfx_sin(a);
        gfx_draw_line_smooth(s, px, py, x, y, 1.9f, color);
        px = x;
        py = y;
    }
    gfx_draw_line_smooth(s, cx, cy - r - 1.5f, cx, cy - 1.0f, 1.9f, color);
}

/* Restart: a ring, nearly closed, with an arrow head. */
static void draw_restart(struct gfx_surface *s, float cx, float cy, float r, uint32_t color)
{
    const float from = -0.6f, to = 4.4f;
    float px = cx + r * gfx_cos(from), py = cy + r * gfx_sin(from);
    for (int i = 1; i <= 20; i++) {
        float a = from + (to - from) * (float)i / 20.0f;
        float x = cx + r * gfx_cos(a), y = cy + r * gfx_sin(a);
        gfx_draw_line_smooth(s, px, py, x, y, 1.9f, color);
        px = x;
        py = y;
    }
    /* The head, at the start of the ring, pointing along it. */
    float hx = cx + r * gfx_cos(from), hy = cy + r * gfx_sin(from);
    gfx_draw_line_smooth(s, hx, hy, hx - 4.5f, hy - 1.0f, 1.9f, color);
    gfx_draw_line_smooth(s, hx, hy, hx + 0.5f, hy - 4.5f, 1.9f, color);
}

/* Log off: a door frame and an arrow leaving it. */
static void draw_log_off(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    gfx_draw_line_smooth(s, cx - 2.0f, cy - 8.0f, cx - 8.0f, cy - 8.0f, 1.9f, color);
    gfx_draw_line_smooth(s, cx - 8.0f, cy - 8.0f, cx - 8.0f, cy + 8.0f, 1.9f, color);
    gfx_draw_line_smooth(s, cx - 8.0f, cy + 8.0f, cx - 2.0f, cy + 8.0f, 1.9f, color);
    gfx_draw_line_smooth(s, cx - 3.0f, cy, cx + 8.0f, cy, 1.9f, color);
    gfx_draw_line_smooth(s, cx + 8.0f, cy, cx + 4.0f, cy - 4.0f, 1.9f, color);
    gfx_draw_line_smooth(s, cx + 8.0f, cy, cx + 4.0f, cy + 4.0f, 1.9f, color);
}

void draw_padlock(struct gfx_surface *s, float cx, float cy, uint32_t color)
{
    gfx_fill_round_rect(s, gfx_rect_make((int32_t)cx - 8, (int32_t)cy - 2, 16, 12), 2, color);
    gfx_draw_line_smooth(s, cx - 5.0f, cy - 2.0f, cx - 5.0f, cy - 6.0f, 1.9f, color);
    gfx_draw_line_smooth(s, cx + 5.0f, cy - 2.0f, cx + 5.0f, cy - 6.0f, 1.9f, color);
    gfx_draw_line_smooth(s, cx - 5.0f, cy - 6.0f, cx - 3.0f, cy - 9.0f, 1.9f, color);
    gfx_draw_line_smooth(s, cx + 5.0f, cy - 6.0f, cx + 3.0f, cy - 9.0f, 1.9f, color);
    gfx_draw_line_smooth(s, cx - 3.0f, cy - 9.0f, cx + 3.0f, cy - 9.0f, 1.9f, color);
}

static int app_by_program(const char *program)
{
    for (int i = 0; i < app_count; i++)
        if (apps[i].program != NULL && strcmp(apps[i].program, program) == 0 &&
            apps[i].argument == NULL)
            return i;
    return -1;
}

static const char *user_name(void)
{
    static struct account_entry me;
    if (me.name[0] == '\0' && identity(&me) < 0)
        strlcpy(me.name, "Kovalen", sizeof me.name);
    return me.name;
}

static void quick_draw(struct gfx_surface *s)
{
    struct gfx_rect p = popup.rect;
    draw_popup_shadow(s, p, 12);
    draw_flyout(s, p, 12);

    /* You: a round picture, your name, how long it has been up. */
    float ax = (float)(p.x + PAD + 22), ay = (float)(header_y() + 32);
    if (look.high_contrast)             /* no grey disc: an edge round the picture */
        gfx_draw_circle(s, ax, ay, 21.5f, 1.0f, look.flyout_edge);
    else
        gfx_fill_circle(s, ax, ay, 22.0f, look.dark ? gfx_rgb(0x3A, 0x3A, 0x3A) : shell_tint(0x12));
    const struct app_icon *pic = icon_get("user");
    gfx_blit_scaled(s, gfx_rect_make((int32_t)ax - 15, (int32_t)ay - 15, 30, 30), &pic->large,
                    gfx_surface_rect(&pic->large), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    int32_t tx = p.x + PAD + 56;
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(tx, header_y() + 14, 180, 20),
                     user_name(), GFX_ALIGN_LEFT, FLAT_TEXT);
    uint64_t minutes = desktop.now / 60000;
    char up[48];
    if (minutes < 60)
        snprintf(up, sizeof up, "Up %lu min", (unsigned long)minutes);
    else
        snprintf(up, sizeof up, "Up %lu h %lu min", (unsigned long)(minutes / 60),
                 (unsigned long)(minutes % 60));
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(tx, header_y() + 34, 180, 16), up,
                     GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
    struct gfx_rect g = search_rect();
    float gx = (float)g.x + 16.0f, gy = (float)g.y + 16.0f;
    shell_circle_state(s, gx, gy, 16.0f,
                       shell_state_of(q.hover == T_SEARCH, q.pressed == T_SEARCH),
                       q.hover == T_SEARCH ? (q.pressed == T_SEARCH ? 0x3A : 0x26) : 0x12, true);
    draw_magnifier(s, gx, gy, FLAT_TEXT);
    separator(s, bright_y());

    /* Brightness. */
    gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(p.x + PAD, bright_y() + 10, 200, 16),
                     "BRIGHTNESS", GFX_ALIGN_LEFT, FLAT_TEXT_DIM);
    struct gfx_rect t = track_rect();
    draw_sun(s, (float)(p.x + PAD + 10), (float)t.y + 3.0f, FLAT_TEXT);
    int32_t fill = (int32_t)((int64_t)(brightness - BRIGHT_MIN) * t.w / (BRIGHT_MAX - BRIGHT_MIN));
    gfx_fill_round_rect(s, t, 3, shell_track(0x30));
    gfx_fill_round_rect(s, gfx_rect_make(t.x, t.y, fill > 6 ? fill : 6, t.h), 3, look.accent);
    float kx = (float)(t.x + fill), ky = (float)t.y + 3.0f;
    bool knob_hot = q.hover == T_SLIDER || q.dragging;
    gfx_fill_circle(s, kx, ky + 1.0f, knob_hot ? 9.5f : 8.5f, look.knob_shadow);
    gfx_fill_circle(s, kx, ky, knob_hot ? 9.0f : 8.0f, look.knob);
    char percent[8];
    snprintf(percent, sizeof percent, "%d %%", brightness);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(t.x + t.w + 14, t.y - 9, 44, 24), percent,
                     GFX_ALIGN_RIGHT, FLAT_TEXT);
    separator(s, tiles_y());

    /* The shortcuts: round icons with a name under each. */
    for (int i = 0; i < 4; i++) {
        struct gfx_rect r = tile_rect(i);
        bool hot = (int)q.hover == T_TILE0 + i;
        float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + 22.0f;
        bool down = hot && (int)q.pressed == T_TILE0 + i;
        shell_circle_state(s, cx, cy, 20.0f, shell_state_of(hot, down),
                           hot ? (down ? 0x3A : 0x26) : 0x12, true);
        const struct app_icon *icon = tile_programs[i] != NULL
                                      ? (app_by_program(tile_programs[i]) >= 0
                                             ? icon_get(apps[app_by_program(tile_programs[i])].icon)
                                             : icon_get("app"))
                                      : icon_get("info");
        gfx_blit_scaled(s, gfx_rect_make((int32_t)cx - 12, (int32_t)cy - 12, 24, 24),
                        &icon->medium, gfx_surface_rect(&icon->medium),
                        GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(r.x, r.y + 46, r.w, 16),
                         tile_labels[i], GFX_ALIGN_CENTER, FLAT_TEXT);
    }
    separator(s, power_y());

    /* Power: big round buttons; Shut down turns red under the pointer. */
    static const char *const names[4] = { "Lock", "Log off", "Restart", "Shut down" };
    for (int i = 0; i < 4; i++) {
        struct gfx_rect r = power_tile(i);
        enum target me = (enum target)(T_LOCK + i);
        bool hot = q.hover == me, down = hot && q.pressed == me;
        float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + 22.0f;
        if (hot && i == 3)
            gfx_fill_circle(s, cx, cy, 20.0f,
                            down ? gfx_rgb(0xA0, 0x28, 0x1C) : gfx_rgb(0xD8, 0x3B, 0x2B));
        else
            shell_circle_state(s, cx, cy, 20.0f, shell_state_of(hot, down),
                               hot ? (down ? 0x3A : 0x26) : 0x12, true);
        if (i == 0)
            draw_padlock(s, cx, cy, FLAT_TEXT);
        else if (i == 1)
            draw_log_off(s, cx, cy, FLAT_TEXT);
        else if (i == 2)
            draw_restart(s, cx, cy, 8.0f, FLAT_TEXT);
        else
            draw_power(s, cx, cy + 1.0f, 8.0f, FLAT_TEXT);
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(r.x, r.y + 46, r.w, 16), names[i],
                         GFX_ALIGN_CENTER, FLAT_TEXT);
    }
}

/* ---------------------------------------------------------------- input -- */

static void slider_to(int32_t x)
{
    struct gfx_rect t = track_rect();
    int32_t at = x - t.x;
    if (at < 0) at = 0;
    if (at > t.w) at = t.w;
    int percent = BRIGHT_MIN + (int)((int64_t)at * (BRIGHT_MAX - BRIGHT_MIN) / t.w);
    if (percent != brightness)
        apply_brightness(percent);
    damage(popup.rect);
}

static void act(enum target t)
{
    if (t == T_SEARCH || (t >= T_TILE0 && t <= T_TILE3) || t >= T_LOCK)
        popup_close();
    switch (t) {
    case T_SEARCH:
        app_launch(app_by_program("search"), NULL);
        break;
    case T_TILE0: case T_TILE1: case T_TILE2: case T_TILE3: {
        const char *program = tile_programs[t - T_TILE0];
        if (program == NULL)
            about_open();
        else
            app_launch(app_by_program(program), NULL);
        break;
    }
    case T_LOCK:      (void)lock_screen(); break;
    case T_LOG_OFF:   log_off(); break;
    case T_RESTART:   power_action(POWER_RESTART); break;
    case T_SHUT_DOWN: power_action(POWER_OFF); break;
    default: break;
    }
}

static bool quick_pointer(const struct input_event *e)
{
    bool down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    if (q.dragging) {
        slider_to(e->x);
        if (up) {
            q.dragging = false;
            popup.grabbed = false;
            brightness_save();
            damage(popup.rect);
        }
        return true;
    }
    enum target t = target_at(e->x, e->y);
    if (t != q.hover) {
        q.hover = t;
        damage(popup.rect);
    }
    if (down) {
        q.pressed = t;
        if (t == T_SLIDER) {
            q.dragging = true;
            popup.grabbed = true;
            slider_to(e->x);
        }
        damage(popup.rect);
    } else if (up) {
        enum target was = q.pressed;
        q.pressed = T_NONE;
        damage(popup.rect);
        if (t != T_NONE && t == was)
            act(t);
    }
    return true;
}

static bool quick_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    int step = e->key == KEY_RIGHT || e->key == KEY_UP     ? 5
             : e->key == KEY_LEFT || e->key == KEY_DOWN    ? -5 : 0;
    if (step != 0) {
        apply_brightness(brightness + step);
        brightness_save();
        damage(popup.rect);
    } else if (e->key == KEY_ESCAPE) {
        popup_close();
    }
    return true;
}

static void quick_closed(void)
{
    if (q.dragging) {
        q.dragging = false;
        brightness_save();
    }
    q.hover = q.pressed = T_NONE;
    damage(bar_rect());
}

void quick_toggle(struct gfx_rect anchor)
{
    if (popup.kind == POPUP_QUICK) {
        popup_close();
        return;
    }
    int32_t h = HEADER_H + BRIGHT_H + TILES_H + POWER_H;
    int32_t x = anchor.x + anchor.w - QUICK_W + 40;
    if (x + QUICK_W > desktop.width - 4)
        x = desktop.width - 4 - QUICK_W;
    if (x < 4)
        x = 4;
    memset(&q, 0, sizeof q);
    struct popup p = {
        .kind = POPUP_QUICK,
        .rect = panel_flyout(anchor, x, QUICK_W, h),
        .draw = quick_draw,
        .pointer = quick_pointer,
        .key = quick_key,
        .closed = quick_closed,
    };
    popup_open(&p);
    damage(bar_rect());
}
