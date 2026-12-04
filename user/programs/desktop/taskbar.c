/*
 * taskbar.c - the bar along the bottom, Windows 7 style.
 *
 *  [orb] [img] [shp] [   ]                       | 14:05      ||
 *   ^      ^ program buttons: one per PROGRAM    | 2026-12-03 ||
 *   Start    (its windows are grouped), pinned     ^ clock     ^ show desktop
 *            ones stay when closed
 *
 * PROGRAM BUTTONS ("groups")
 * Pinned programs come first, in catalog order, whether running or not;
 * then other programs in the order they opened their first window. A
 * button with several windows gets a second, stacked edge. Clicking:
 *   - not running         -> start it
 *   - one window          -> bring it up, or minimize it if it is active
 *   - several windows     -> show their thumbnails to pick one
 * Middle-click starts another copy; right-click shows a small menu.
 * Resting the pointer on a running button shows LIVE thumbnails of its
 * windows - the windows' own buffers, scaled down.
 *
 * Also here: the clock's calendar, and the Alt+Tab switcher.
 */
#include "desktop.h"
#include "lib/time.h"
#include "gfx/pixel.h"     /* px_sqrtf */

#define ORB_WIDTH       54
#define BUTTON_WIDTH    60
#define SHOW_DESKTOP_W  15
#define MAX_GROUPS      MAX_WINDOWS
#define GROUP_WINDOWS   16
#define HOVER_DELAY_MS  450     /* before thumbnails appear            */
#define LEAVE_DELAY_MS  350     /* before they go when the pointer leaves */

struct group {
    int            app;                 /* apps[] index, or -1             */
    int64_t        pid;                 /* for programs not in the catalog */
    struct window *windows[GROUP_WINDOWS];
    int            count;
};

static struct group groups[MAX_GROUPS];
static int group_count;

static int hover_group = -1;
static int pressed_group = -1;
static bool orb_hover, orb_pressed, show_desktop_hover, clock_hover;
static uint64_t hover_since;            /* when hover_group last changed   */
static uint64_t left_at;                /* when the pointer left the thumbnails */
static int thumbnails_group = -1;

static struct gfx_surface orb_normal, orb_hot;
static bool orb_ready;

/* --------------------------------------------------------------- layout -- */

/* The Classic layout: the bar is at the bottom, the work area above it. */

struct gfx_rect taskbar_rect(void)
{
    return gfx_rect_make(0, desktop.work.h, desktop.width, TASKBAR_HEIGHT);
}

static struct gfx_rect orb_rect(void)
{
    return gfx_rect_make(0, desktop.work.h, ORB_WIDTH, TASKBAR_HEIGHT);
}

static struct gfx_rect show_desktop_rect(void)
{
    return gfx_rect_make(desktop.width - SHOW_DESKTOP_W, desktop.work.h, SHOW_DESKTOP_W,
                         TASKBAR_HEIGHT);
}

/* The two lines of the clock, and the whole date for its tooltip. */
static void clock_text(char *time_line, char *date_line, size_t size, struct date_time *out)
{
    int64_t seconds = 0;
    unix_time(&seconds);
    struct date_time dt;
    time_from_unix(seconds, &dt);
    snprintf(time_line, size, "%02u:%02u", dt.hour, dt.minute);
    snprintf(date_line, size, "%04d-%02u-%02u", (int)dt.year, dt.month, dt.day);
    if (out != NULL)
        *out = dt;
}

struct gfx_rect taskbar_clock_rect(void)
{
    char t[16], d[16];
    clock_text(t, d, sizeof t, NULL);
    int32_t w = gfx_text_width(desktop.font, d) + 20;
    struct gfx_rect sd = show_desktop_rect();
    return gfx_rect_make(sd.x - 4 - w, desktop.work.h, w, TASKBAR_HEIGHT);
}

static struct gfx_rect group_rect(int i)
{
    int32_t x = ORB_WIDTH + 2 + i * BUTTON_WIDTH;
    return gfx_rect_make(x, desktop.work.h, BUTTON_WIDTH, TASKBAR_HEIGHT);
}

/* How many buttons fit before the clock. */
static int visible_groups(void)
{
    int32_t room = taskbar_clock_rect().x - 8 - (ORB_WIDTH + 2);
    int fit = room > 0 ? room / BUTTON_WIDTH : 0;
    return group_count < fit ? group_count : fit;
}

static int group_of_window(const struct window *w)
{
    for (int g = 0; g < group_count; g++)
        for (int i = 0; i < groups[g].count; i++)
            if (groups[g].windows[i] == w)
                return g;
    return -1;
}

/* Rebuild the groups from the windows. */
static void build_groups(void)
{
    group_count = 0;
    for (int a = 0; a < app_count; a++) {
        if (!apps[a].pinned)
            continue;
        memset(&groups[group_count], 0, sizeof groups[0]);
        groups[group_count].app = a;
        group_count++;
    }
    /* Windows in the order they were created (ids grow). */
    struct window *sorted[MAX_WINDOWS];
    int n = 0;
    for (int i = 0; i < stack_count; i++)
        sorted[n++] = stack[i];
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && sorted[j - 1]->id > sorted[j]->id; j--) {
            struct window *t = sorted[j];
            sorted[j] = sorted[j - 1];
            sorted[j - 1] = t;
        }
    for (int i = 0; i < n; i++) {
        struct window *w = sorted[i];
        int64_t pid = w->client != NULL ? w->client->pid : 0;
        int g = 0;
        for (; g < group_count; g++) {
            bool same = w->app >= 0 ? groups[g].app == w->app
                                    : groups[g].app < 0 && groups[g].pid == pid &&
                                      (pid != 0 || groups[g].windows[0] == NULL);
            if (same)
                break;
        }
        /* The desktop's own windows (pid 0) each get their own button. */
        if (g < group_count && w->app < 0 && pid == 0)
            g = group_count;
        if (g == group_count) {
            if (group_count == MAX_GROUPS)
                continue;
            memset(&groups[g], 0, sizeof groups[0]);
            groups[g].app = w->app;
            groups[g].pid = pid;
            group_count++;
        }
        if (groups[g].count < GROUP_WINDOWS)
            groups[g].windows[groups[g].count++] = w;
    }
}

void taskbar_changed(void)
{
    build_groups();
    switcher_check();
    if (hover_group >= group_count)
        hover_group = -1;
    if (thumbnails_group >= 0 && popup.kind == POPUP_THUMBNAILS) {
        if (thumbnails_group >= group_count || groups[thumbnails_group].count == 0)
            popup_close();
        else
            thumbnails_show(thumbnails_group);     /* re-lay it out */
    }
    damage(taskbar_rect());
}

static const struct icon *group_icon(const struct group *g)
{
    if (g->app >= 0)
        return icon_get(apps[g->app].icon);
    if (g->count > 0 && g->windows[0]->icon != NULL)
        return g->windows[0]->icon;
    return icon_get("app");
}

static const char *group_name(const struct group *g)
{
    if (g->count == 1)
        return g->windows[0]->title;
    if (g->app >= 0)
        return apps[g->app].name;
    return g->count > 0 ? g->windows[0]->title : "";
}

/* ------------------------------------------------------------- the orb -- */

/* Draw the round Start button into `out` (46 x 46) pixel by pixel: a
 * glossy sphere in the accent colour, with a white halo when `hot`. Each
 * pixel averages 4x4 samples, which gives smooth edges. Done once. */
static void render_orb(struct gfx_surface *out, bool hot)
{
    const float cx = 23.0f, cy = 23.0f, R = 18.5f;
    uint32_t light = gfx_premultiply(gfx_mix(ACCENT, gfx_rgb(255, 255, 255), hot ? 150 : 90));
    uint32_t dark = gfx_premultiply(gfx_mix(ACCENT, gfx_rgb(0, 0, 0), hot ? 60 : 110));
    for (int32_t y = 0; y < out->height; y++) {
        for (int32_t x = 0; x < out->width; x++) {
            float sum[4] = { 0, 0, 0, 0 };      /* a r g b, premultiplied */
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    float px = (float)x + ((float)sx + 0.5f) / 4.0f;
                    float py = (float)y + ((float)sy + 0.5f) / 4.0f;
                    float dx = px - cx, dy = py - cy;
                    float d2 = dx * dx + dy * dy;
                    float a = 0, r = 0, g = 0, b = 0;
                    if (d2 <= R * R) {
                        /* Radial gradient, lightest above the middle. */
                        float ox = px - cx, oy = py - (cy - R * 0.35f);
                        float t = (ox * ox + oy * oy) / (R * R * 1.9f);
                        if (t > 1) t = 1;
                        uint32_t c = gfx_mix(light, dark, (uint32_t)(t * 255));
                        a = 1;
                        r = (float)((c >> 16) & 0xFF);
                        g = (float)((c >> 8) & 0xFF);
                        b = (float)(c & 0xFF);
                        /* The rim. */
                        if (d2 > (R - 1.2f) * (R - 1.2f)) {
                            r *= 0.45f; g *= 0.45f; b *= 0.45f;
                        }
                        /* The gloss: a white oval over the top half. */
                        float ex = dx / (R * 0.72f), ey = (py - (cy - R * 0.48f)) / (R * 0.44f);
                        if (ex * ex + ey * ey <= 1.0f) {
                            float k = 0.65f - 0.55f * ((ey + 1.0f) / 2.0f);
                            r += (255 - r) * k; g += (255 - g) * k; b += (255 - b) * k;
                        }
                    } else if (hot && d2 <= (R + 4.5f) * (R + 4.5f)) {
                        /* The halo around a hovered orb. */
                        float d = px_sqrtf(d2) - R;
                        a = 0.55f * (1.0f - d / 4.5f);
                        r = g = b = 255 * a;
                    }
                    sum[0] += a * 255; sum[1] += r; sum[2] += g; sum[3] += b;
                }
            }
            uint32_t a = (uint32_t)(sum[0] / 16 + 0.5f), r = (uint32_t)(sum[1] / 16 + 0.5f);
            uint32_t g = (uint32_t)(sum[2] / 16 + 0.5f), b = (uint32_t)(sum[3] / 16 + 0.5f);
            if (r > a) r = a;
            if (g > a) g = a;
            if (b > a) b = a;
            out->pixels[y * out->stride + x] = a << 24 | r << 16 | g << 8 | b;
        }
    }
    /* The LearnOS mark: a hexagon with an "L". */
    float hx[7], hy[7];
    for (int i = 0; i <= 6; i++) {
        float angle = (float)i * 1.0471976f + 0.5235988f;   /* 60 degrees, from 30 */
        hx[i] = cx + 9.0f * gfx_cos(angle);
        hy[i] = cy + 9.0f * gfx_sin(angle);
    }
    for (int i = 0; i < 6; i++)
        gfx_draw_line_smooth(out, hx[i], hy[i], hx[i + 1], hy[i + 1], 1.7f,
                             gfx_rgba(255, 255, 255, 0xF0));
    gfx_draw_line_smooth(out, cx - 2.5f, cy - 4.5f, cx - 2.5f, cy + 4.0f, 2.2f,
                         gfx_rgb(255, 255, 255));
    gfx_draw_line_smooth(out, cx - 2.5f, cy + 4.0f, cx + 3.5f, cy + 4.0f, 2.2f,
                         gfx_rgb(255, 255, 255));
}

static void make_orbs(void)
{
    if (orb_ready)
        return;
    /* Both or neither: if only the first allocation worked, give it back
     * (it used to stay allocated, and the next call - every taskbar
     * redraw - allocated it again: a leak per frame while memory is low). */
    if (gfx_surface_alloc(&orb_normal, 46, 46) < 0)
        return;
    if (gfx_surface_alloc(&orb_hot, 46, 46) < 0) {
        gfx_surface_free(&orb_normal);
        return;
    }
    render_orb(&orb_normal, false);
    render_orb(&orb_hot, true);
    orb_ready = true;
}

/* --------------------------------------------------------------- drawing -- */

static void draw_task_button(struct gfx_surface *s, int i)
{
    struct group *g = &groups[i];
    struct gfx_rect cell = group_rect(i);
    struct gfx_rect frame = gfx_rect_make(cell.x + 1, cell.y + 2, cell.w - 6, cell.h - 4);
    bool running = g->count > 0;
    bool active = false;
    for (int k = 0; k < g->count; k++)
        if (g->windows[k] == window_active())
            active = true;
    bool hot = i == hover_group;

    if (g->count > 1) {
        /* The stacked edge: another frame peeking out on the right. */
        struct gfx_rect behind = frame;
        behind.x += 4;
        fill_round_gradient(s, behind, 3, gfx_rgba(255, 255, 255, 0x30), gfx_rgba(255, 255, 255, 0x0C));
        gfx_draw_round_rect(s, behind, 3, 1, gfx_rgba(255, 255, 255, 0x60));
    }
    if (running || hot) {
        uint32_t top = active ? gfx_rgba(255, 255, 255, 0x60) : gfx_rgba(255, 255, 255, 0x38);
        uint32_t bottom = active ? gfx_rgba(255, 255, 255, 0x26) : gfx_rgba(255, 255, 255, 0x10);
        if (!running) {
            top = gfx_rgba(255, 255, 255, 0x20);
            bottom = gfx_rgba(255, 255, 255, 0x08);
        }
        if (g->count > 1)
            gfx_fill_round_rect(s, frame, 3, gfx_rgba(0x20, 0x2A, 0x36, 0xFF));  /* hide the edge */
        fill_round_gradient(s, frame, 3, top, bottom);
        if (hot) {
            /* Hover: an accent-coloured glow inside. */
            fill_round_gradient(s, gfx_rect_inset(frame, -1), 2,
                                gfx_with_alpha(gfx_mix(ACCENT, gfx_rgb(255, 255, 255), 128), 0x70),
                                gfx_with_alpha(ACCENT, 0x30));
        }
        gfx_draw_round_rect(s, frame, 3, 1,
                            gfx_rgba(255, 255, 255, active || hot ? 0xB0 : 0x70));
        gfx_draw_hline(s, frame.x + 3, frame.y + 1, frame.w - 6, gfx_rgba(255, 255, 255, 0x50));
    }
    const struct icon *icon = group_icon(g);
    int32_t ix = frame.x + (frame.w - 32) / 2, iy = frame.y + (frame.h - 32) / 2;
    if (i == pressed_group) {
        ix++;
        iy++;
    }
    gfx_blend(s, ix, iy, &icon->medium, gfx_surface_rect(&icon->medium), 255);
}

static void draw_clock(struct gfx_surface *s)
{
    struct gfx_rect r = taskbar_clock_rect();
    if (clock_hover || popup.kind == POPUP_CALENDAR)
        draw_glass_hover(s, gfx_rect_make(r.x, r.y + 2, r.w, r.h - 4),
                         popup.kind == POPUP_CALENDAR);
    char t[16], d[16];
    clock_text(t, d, sizeof t, NULL);
    int32_t line = desktop.font->line_height;
    int32_t y = r.y + (r.h - 2 * line) / 2;
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(r.x, y, r.w, line), t, GFX_ALIGN_CENTER,
                     TEXT_LIGHT);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(r.x, y + line, r.w, line), d,
                     GFX_ALIGN_CENTER, TEXT_LIGHT);
}

/* The tooltip of the button under the pointer (Windows shows the window
 * title, or the program name). Drawn above the taskbar. */
static struct gfx_rect tooltip_rect(const char **text_out)
{
    const char *text = NULL;
    struct gfx_rect anchor;
    static char long_date[64];
    if (hover_group >= 0 && popup.kind == POPUP_NONE &&
        desktop.now - hover_since >= HOVER_DELAY_MS && groups[hover_group].count == 0) {
        text = group_name(&groups[hover_group]);
        anchor = group_rect(hover_group);
    } else if (clock_hover && popup.kind == POPUP_NONE) {
        static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday",
                                            "Thursday", "Friday", "Saturday" };
        static const char *const months[] = { "January", "February", "March", "April", "May",
                                              "June", "July", "August", "September",
                                              "October", "November", "December" };
        char t[16], d[16];
        struct date_time dt;
        clock_text(t, d, sizeof t, &dt);
        snprintf(long_date, sizeof long_date, "%s, %s %u, %d", days[dt.weekday % 7],
                 months[(dt.month + 11) % 12], dt.day, (int)dt.year);
        text = long_date;
        anchor = taskbar_clock_rect();
    } else if (orb_hover && popup.kind == POPUP_NONE) {
        text = "Start";
        anchor = orb_rect();
    }
    if (text == NULL)
        return gfx_rect_make(0, 0, 0, 0);
    *text_out = text;
    int32_t w = gfx_text_width(desktop.font, text) + 14, h = desktop.font->line_height + 8;
    int32_t x = anchor.x + anchor.w / 2 - w / 2;
    if (x + w > desktop.width - 2)
        x = desktop.width - 2 - w;
    if (x < 2)
        x = 2;
    return gfx_rect_make(x, desktop.work.h - h - 4, w, h);
}

static struct gfx_rect last_tooltip;

void taskbar_draw(struct gfx_surface *s)
{
    struct gfx_rect bar = taskbar_rect();
    if (!gfx_rect_empty(gfx_rect_intersect(bar, s->clip))) {
        /* Dark glass, lighter at the top; a dark line and a light line
         * along the top edge. */
        gfx_fill_gradient(s, bar, gfx_rgba(0x2C, 0x38, 0x46, 0xB8), gfx_rgba(0x14, 0x1C, 0x28, 0xE0),
                          GFX_VERTICAL);
        gfx_draw_hline(s, bar.x, bar.y, bar.w, gfx_rgba(0, 0, 0, 0xA0));
        gfx_draw_hline(s, bar.x, bar.y + 1, bar.w, gfx_rgba(255, 255, 255, 0x50));

        make_orbs();
        if (orb_ready) {
            struct gfx_rect o = orb_rect();
            const struct gfx_surface *orb = orb_hover || popup.kind == POPUP_START ? &orb_hot
                                                                                 : &orb_normal;
            gfx_blend(s, o.x + (o.w - 46) / 2 + (orb_pressed ? 1 : 0),
                      o.y + (o.h - 46) / 2 + (orb_pressed ? 1 : 0), orb, gfx_surface_rect(orb), 255);
        }
        int visible = visible_groups();
        for (int i = 0; i < visible; i++)
            draw_task_button(s, i);
        draw_clock(s);

        struct gfx_rect sd = show_desktop_rect();
        gfx_fill_gradient(s, sd, gfx_rgba(255, 255, 255, show_desktop_hover ? 0x60 : 0x28),
                          gfx_rgba(255, 255, 255, show_desktop_hover ? 0x30 : 0x0C), GFX_VERTICAL);
        gfx_draw_vline(s, sd.x, sd.y + 2, sd.h - 2, gfx_rgba(255, 255, 255, 0x60));
        gfx_draw_vline(s, sd.x - 1, sd.y + 2, sd.h - 2, gfx_rgba(0, 0, 0, 0x80));
    }
    const char *text = NULL;
    struct gfx_rect tip = tooltip_rect(&text);
    if (text != NULL && !gfx_rect_empty(gfx_rect_intersect(tip, s->clip))) {
        draw_popup_shadow(s, tip, 2);
        fill_round_gradient(s, tip, 2, gfx_rgb(0xFF, 0xFF, 0xFF), gfx_rgb(0xE4, 0xE5, 0xF0));
        gfx_draw_round_rect(s, tip, 2, 1, gfx_rgb(0x76, 0x76, 0x76));
        gfx_draw_text_in(s, desktop.font, tip, text, GFX_ALIGN_CENTER, gfx_rgb(0x57, 0x57, 0x57));
    }
}

/* The tooltip may appear, change or go: repaint the old and new places. */
static void update_tooltip(void)
{
    const char *text = NULL;
    struct gfx_rect now = tooltip_rect(&text);
    if (now.x != last_tooltip.x || now.y != last_tooltip.y || now.w != last_tooltip.w ||
        now.h != last_tooltip.h) {
        damage(gfx_rect_make(last_tooltip.x - 12, last_tooltip.y - 12, last_tooltip.w + 24,
                             last_tooltip.h + 24));
        damage(gfx_rect_make(now.x - 12, now.y - 12, now.w + 24, now.h + 24));
        last_tooltip = now;
    }
}

/* ------------------------------------------------------------ thumbnails -- */

#define THUMB_W     200
#define THUMB_H     140
#define THUMB_PAD   8

static int thumb_hover = -1;
static bool thumb_close_hover;

static struct gfx_rect thumb_rect(int k)
{
    return gfx_rect_make(popup.rect.x + THUMB_PAD + k * (THUMB_W + 4), popup.rect.y + THUMB_PAD,
                         THUMB_W, THUMB_H);
}

static struct gfx_rect thumb_close_rect(int k)
{
    struct gfx_rect t = thumb_rect(k);
    return gfx_rect_make(t.x + t.w - 22, t.y + 4, 18, 18);
}

static void thumbnails_draw(struct gfx_surface *s)
{
    if (thumbnails_group < 0 || thumbnails_group >= group_count)
        return;
    struct group *g = &groups[thumbnails_group];
    draw_popup_shadow(s, popup.rect, 5);
    draw_dark_glass(s, popup.rect, 5);
    for (int k = 0; k < g->count; k++) {
        struct window *w = g->windows[k];
        struct gfx_rect t = thumb_rect(k);
        if (k == thumb_hover)
            draw_glass_hover(s, t, false);
        /* The title line. */
        gfx_blend(s, t.x + 6, t.y + 6, &w->icon->small, gfx_surface_rect(&w->icon->small), 255);
        gfx_draw_text_fit(s, desktop.font, t.x + 26, t.y + 5, w->title,
                          t.w - 26 - (k == thumb_hover ? 26 : 6), TEXT_LIGHT);
        if (k == thumb_hover) {
            struct gfx_rect x = thumb_close_rect(k);
            gfx_fill_round_rect(s, x, 3, thumb_close_hover ? gfx_rgb(0xE0, 0x40, 0x28)
                                                           : gfx_rgba(0xC0, 0x40, 0x30, 0xC0));
            float cx = (float)x.x + 9.0f, cy = (float)x.y + 9.0f;
            gfx_draw_line_smooth(s, cx - 3.5f, cy - 3.5f, cx + 3.5f, cy + 3.5f, 1.8f, TEXT_LIGHT);
            gfx_draw_line_smooth(s, cx - 3.5f, cy + 3.5f, cx + 3.5f, cy - 3.5f, 1.8f, TEXT_LIGHT);
        }
        /* The live preview, scaled to fit, keeping its shape. */
        struct gfx_rect area = gfx_rect_make(t.x + 8, t.y + 26, t.w - 16, t.h - 34);
        int32_t sw = w->shown.width, sh = w->shown.height;
        if (sw <= 0 || sh <= 0 || w->shown.pixels == NULL)
            continue;
        int32_t pw = area.w, ph = (int32_t)((int64_t)sh * area.w / sw);
        if (ph > area.h) {
            ph = area.h;
            pw = (int32_t)((int64_t)sw * area.h / sh);
        }
        if (pw < 1) pw = 1;
        if (ph < 1) ph = 1;
        struct gfx_rect dst = gfx_rect_make(area.x + (area.w - pw) / 2, area.y + (area.h - ph) / 2,
                                            pw, ph);
        gfx_draw_rect(s, gfx_rect_inset(dst, 1), 1, gfx_rgba(0, 0, 0, 0x90));
        gfx_blit_scaled(s, dst, &w->shown, gfx_surface_rect(&w->shown), GFX_SCALE_SMOOTH);
    }
}

static int thumb_at(int32_t x, int32_t y)
{
    if (thumbnails_group < 0)
        return -1;
    for (int k = 0; k < groups[thumbnails_group].count; k++)
        if (gfx_rect_contains(thumb_rect(k), x, y))
            return k;
    return -1;
}

static bool thumbnails_pointer(const struct input_event *e)
{
    int k = thumb_at(e->x, e->y);
    bool on_close = k >= 0 && gfx_rect_contains(thumb_close_rect(k), e->x, e->y);
    if (k != thumb_hover || on_close != thumb_close_hover) {
        thumb_hover = k;
        thumb_close_hover = on_close;
        damage(popup.rect);
    }
    left_at = 0;
    if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT) && k >= 0) {
        struct window *w = groups[thumbnails_group].windows[k];
        if (on_close) {
            window_ask_close(w);
        } else {
            popup_close();
            window_activate(w);
        }
    } else if ((e->changed & BUTTON_MIDDLE) && !(e->buttons & BUTTON_MIDDLE) && k >= 0) {
        window_ask_close(groups[thumbnails_group].windows[k]);
    }
    return true;
}

static void thumbnails_closed(void)
{
    thumbnails_group = -1;
    thumb_hover = -1;
}

void thumbnails_show(int group)
{
    if (group < 0 || group >= group_count || groups[group].count == 0)
        return;
    struct group *g = &groups[group];
    int32_t w = THUMB_PAD * 2 + g->count * THUMB_W + (g->count - 1) * 4;
    int32_t h = THUMB_PAD * 2 + THUMB_H;
    struct gfx_rect anchor = group_rect(group);
    int32_t x = anchor.x + anchor.w / 2 - w / 2;
    if (x + w > desktop.width - 4)
        x = desktop.width - 4 - w;
    if (x < 4)
        x = 4;
    struct gfx_rect r = gfx_rect_make(x, desktop.work.h - h - 6, w, h);
    if (popup.kind == POPUP_THUMBNAILS && thumbnails_group == group) {
        popup_resize(r);
        return;
    }
    struct popup p = {
        .kind = POPUP_THUMBNAILS,
        .rect = r,
        .draw = thumbnails_draw,
        .pointer = thumbnails_pointer,
        .closed = thumbnails_closed,
    };
    popup_open(&p);
    thumbnails_group = group;
    thumb_hover = -1;
    left_at = 0;
}

/* ---------------------------------------------------------- the calendar -- */

#define CAL_W 252
#define CAL_H 292

static int cal_year, cal_month;         /* the month shown */

static struct gfx_rect cal_arrow(int side)  /* -1 previous month, +1 next */
{
    struct gfx_rect panel = gfx_rect_inset(popup.rect, -8);
    int32_t y = panel.y + 78;
    return side < 0 ? gfx_rect_make(panel.x + 6, y, 24, 22)
                    : gfx_rect_make(panel.x + panel.w - 30, y, 24, 22);
}

static void calendar_draw(struct gfx_surface *s)
{
    static const char *const months[] = { "January", "February", "March", "April", "May", "June",
                                          "July", "August", "September", "October", "November",
                                          "December" };
    static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday",
                                        "Friday", "Saturday" };
    /* Classic: white, in a glass frame. Pantheon: a dark flyout. */
    bool flat = desktop.layout == LAYOUT_PANTHEON;
    uint32_t ink = flat ? FLAT_TEXT : gfx_rgb(0x1E, 0x39, 0x5B);
    uint32_t plain = flat ? FLAT_TEXT : TEXT_DARK;
    uint32_t dim = flat ? FLAT_TEXT_DIM : TEXT_GREY;
    uint32_t other = flat ? gfx_rgb(0x70, 0x70, 0x70) : gfx_rgb(0xAA, 0xAA, 0xAA);
    struct gfx_rect panel = gfx_rect_inset(popup.rect, -8);
    if (flat) {
        draw_popup_shadow(s, popup.rect, 10);
        draw_flyout(s, popup.rect, 10);
    } else {
        draw_popup_shadow(s, popup.rect, 5);
        draw_dark_glass(s, popup.rect, 5);
        gfx_fill_rect(s, panel, gfx_rgb(0xFF, 0xFF, 0xFF));
        gfx_draw_rect(s, panel, 1, gfx_rgba(0, 0, 0, 0x60));
    }

    int64_t now = 0;
    unix_time(&now);
    struct date_time today;
    time_from_unix(now, &today);
    char text[64];
    snprintf(text, sizeof text, "%02u:%02u:%02u", today.hour, today.minute, today.second);
    gfx_draw_text_in(s, desktop.font_huge, gfx_rect_make(panel.x, panel.y + 6, panel.w, 36), text,
                     GFX_ALIGN_CENTER, ink);
    snprintf(text, sizeof text, "%s, %s %u, %d", days[today.weekday % 7],
             months[(today.month + 11) % 12], today.day, (int)today.year);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(panel.x, panel.y + 44, panel.w, 20), text,
                     GFX_ALIGN_CENTER, ink);
    gfx_draw_hline(s, panel.x + 8, panel.y + 70, panel.w - 16,
                   flat ? gfx_rgba(0x80, 0x80, 0x80, 0x60) : gfx_rgb(0xD6, 0xE5, 0xF5));

    /* The month, with arrows. */
    snprintf(text, sizeof text, "%s %d", months[(cal_month + 11) % 12], cal_year);
    gfx_draw_text_in(s, desktop.font_bold, gfx_rect_make(panel.x, panel.y + 78, panel.w, 22), text,
                     GFX_ALIGN_CENTER, plain);
    for (int side = -1; side <= 1; side += 2) {
        struct gfx_rect a = cal_arrow(side);
        float cx = (float)a.x + 12.0f, cy = (float)a.y + 11.0f, d = (float)side * 3.0f;
        gfx_draw_line_smooth(s, cx - d, cy - 5.0f, cx + d, cy, 2.0f, flat ? FLAT_TEXT_DIM : gfx_rgb(0x3C, 0x5A, 0x80));
        gfx_draw_line_smooth(s, cx + d, cy, cx - d, cy + 5.0f, 2.0f,
                             flat ? FLAT_TEXT_DIM : gfx_rgb(0x3C, 0x5A, 0x80));
    }

    /* The days: weeks start on Monday. */
    static const char *const initials[] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    int32_t cell_w = (panel.w - 16) / 7, cell_h = 24;
    int32_t gx = panel.x + 8 + (panel.w - 16 - 7 * cell_w) / 2, gy = panel.y + 106;
    for (int i = 0; i < 7; i++)
        gfx_draw_text_in(s, desktop.font_small, gfx_rect_make(gx + i * cell_w, gy, cell_w, 18),
                         initials[i], GFX_ALIGN_CENTER, dim);
    gy += 20;
    struct date_time first = { cal_year, (uint8_t)cal_month, 1, 0, 0, 0, 0 };
    struct date_time f;
    time_from_unix(time_to_unix(&first), &f);
    int lead = (f.weekday + 6) % 7;     /* days of the previous month shown */
    int in_month = time_days_in_month(cal_year, (uint8_t)cal_month);
    int prev_month = cal_month == 1 ? 12 : cal_month - 1;
    int prev_year = cal_month == 1 ? cal_year - 1 : cal_year;
    int in_prev = time_days_in_month(prev_year, (uint8_t)prev_month);
    for (int cell = 0; cell < 42; cell++) {
        int day = cell - lead + 1;
        bool this_month = day >= 1 && day <= in_month;
        int shown = day < 1 ? in_prev + day : day > in_month ? day - in_month : day;
        struct gfx_rect r = gfx_rect_make(gx + (cell % 7) * cell_w, gy + (cell / 7) * cell_h,
                                          cell_w, cell_h);
        bool is_today = this_month && day == today.day && cal_month == today.month &&
                        cal_year == today.year;
        if (is_today && flat) {
            struct gfx_rect dot = gfx_rect_make(r.x + (r.w - 24) / 2, r.y, 24, 24);
            gfx_fill_round_rect(s, dot, 12, ACCENT);
        } else if (is_today) {
            gfx_fill_round_rect(s, gfx_rect_inset(r, -1), 3, gfx_rgb(0xDC, 0xEB, 0xFC));
            gfx_draw_round_rect(s, gfx_rect_inset(r, -1), 3, 1, gfx_rgb(0x3C, 0x7F, 0xB1));
        }
        snprintf(text, sizeof text, "%d", shown);
        gfx_draw_text_in(s, is_today ? desktop.font_bold : desktop.font, r, text, GFX_ALIGN_CENTER,
                         is_today && flat ? FLAT_TEXT : this_month ? plain : other);
    }
}

static bool calendar_pointer(const struct input_event *e)
{
    if (!((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT)))
        return true;
    int step = gfx_rect_contains(cal_arrow(-1), e->x, e->y) ? -1
             : gfx_rect_contains(cal_arrow(1), e->x, e->y) ? 1 : 0;
    if (step != 0) {
        cal_month += step;
        if (cal_month < 1) { cal_month = 12; cal_year--; }
        if (cal_month > 12) { cal_month = 1; cal_year++; }
        damage(popup.rect);
    }
    return true;
}

static bool calendar_key(const struct input_event *e)
{
    if (e->action != KEY_ACTION_RELEASE && e->key == KEY_ESCAPE)
        popup_close();
    return true;
}

static void calendar_closed(void)
{
    damage(bar_clock_rect());
}

void calendar_toggle(void)
{
    if (popup.kind == POPUP_CALENDAR) {
        popup_close();
        return;
    }
    int64_t now = 0;
    unix_time(&now);
    struct date_time today;
    time_from_unix(now, &today);
    cal_year = today.year;
    cal_month = today.month;
    struct gfx_rect c = bar_clock_rect();
    bool below = desktop.layout == LAYOUT_PANTHEON;     /* the clock is at the top */
    int32_t x = below ? c.x + c.w / 2 - CAL_W / 2 : c.x + c.w - CAL_W;
    if (x + CAL_W > desktop.width - 4)
        x = desktop.width - 4 - CAL_W;
    if (x < 4)
        x = 4;
    struct popup p = {
        .kind = POPUP_CALENDAR,
        .rect = gfx_rect_make(x, below ? desktop.work.y + 14 : desktop.work.h - CAL_H - 6, CAL_W,
                              CAL_H),
        .draw = calendar_draw,
        .pointer = calendar_pointer,
        .key = calendar_key,
        .closed = calendar_closed,
    };
    popup_open(&p);
    damage(c);
}

/* The calendar shows seconds: redraw it when the second changes - not on
 * every pass of the main loop (that runs after every event, so moving the
 * mouse over it used to repaint it continuously). Returns `next`, or
 * sooner. */
uint64_t calendar_tick(uint64_t next)
{
    if (popup.kind != POPUP_CALENDAR)
        return next;
    static uint64_t last_second = UINT64_MAX;
    uint64_t second = desktop.now / 1000;
    if (second != last_second) {
        last_second = second;
        damage(popup.rect);
    }
    uint64_t until = 1000 - desktop.now % 1000;
    return until < next ? until : next;
}

/* --------------------------------------------------------- the switcher -- */

#define SWITCH_CELL 96

static struct window *switch_list[MAX_WINDOWS];
static int switch_count, switch_index;

static void switcher_draw(struct gfx_surface *s)
{
    draw_popup_shadow(s, popup.rect, 6);
    draw_dark_glass(s, popup.rect, 6);
    int32_t x0 = popup.rect.x + 14, y0 = popup.rect.y + 40;
    for (int i = 0; i < switch_count; i++) {
        struct gfx_rect cell = gfx_rect_make(x0 + i * SWITCH_CELL, y0, SWITCH_CELL - 6, 78);
        if (i == switch_index)
            draw_glass_hover(s, cell, false);
        const struct icon *icon = switch_list[i]->icon;
        gfx_blend(s, cell.x + (cell.w - 48) / 2, cell.y + 15, &icon->large,
                  gfx_surface_rect(&icon->large), 255);
    }
    if (switch_index < switch_count)
        draw_text_glow(s, desktop.font_bold,
                       gfx_rect_make(popup.rect.x + 10, popup.rect.y + 10, popup.rect.w - 20, 22),
                       switch_list[switch_index]->title, GFX_ALIGN_CENTER, TEXT_DARK);
}

static void switcher_finish(bool choose)
{
    struct window *w = choose && switch_index < switch_count ? switch_list[switch_index] : NULL;
    popup_close();
    if (w != NULL && window_find(w->id) == w)
        window_activate(w);
}

static bool switcher_pointer(const struct input_event *e)
{
    (void)e;
    return true;
}

static bool switcher_popup_key(const struct input_event *e)
{
    switcher_key(e);
    return true;
}

static void switcher_closed(void)
{
    switch_count = 0;
}

/* A window closed while Alt+Tab is up: its entry would point at a freed
 * window. Simplest correct answer: cancel the switcher (Windows does
 * much the same - the list is rebuilt on the next Tab). */
void switcher_check(void)
{
    if (popup.kind != POPUP_SWITCHER)
        return;
    for (int i = 0; i < switch_count; i++)
        if (!switch_list[i]->used) {
            popup_close();
            return;
        }
}

/* Alt+Tab: open with the second-most-recent window chosen; more Tabs
 * move on (Shift+Tab back); letting go of Alt switches; Esc cancels. */
void switcher_key(const struct input_event *e)
{
    bool tab_press = e->key == KEY_TAB && e->action != KEY_ACTION_RELEASE;
    bool back = (e->modifiers & MOD_SHIFT) != 0;
    if (popup.kind != POPUP_SWITCHER) {
        if (!tab_press)
            return;
        switch_count = 0;
        for (int i = stack_count - 1; i >= 0; i--)
            switch_list[switch_count++] = stack[i];
        if (switch_count == 0)
            return;
        /* Minimized windows go after the visible ones, like Windows. */
        int visible = 0;
        struct window *ordered[MAX_WINDOWS];
        for (int i = 0; i < switch_count; i++)
            if (!switch_list[i]->minimized)
                ordered[visible++] = switch_list[i];
        int n = visible;
        for (int i = 0; i < switch_count; i++)
            if (switch_list[i]->minimized)
                ordered[n++] = switch_list[i];
        memcpy(switch_list, ordered, (size_t)switch_count * sizeof ordered[0]);
        int fit = (desktop.width - 60) / SWITCH_CELL;
        if (switch_count > fit)
            switch_count = fit;
        switch_index = switch_count > 1 ? (back ? switch_count - 1 : 1) : 0;
        int32_t w = switch_count * SWITCH_CELL + 22, h = 132;
        struct popup p = {
            .kind = POPUP_SWITCHER,
            .rect = gfx_rect_make((desktop.width - w) / 2, desktop.work.y + (desktop.work.h - h) / 2, w,
                                  h),
            .draw = switcher_draw,
            .pointer = switcher_pointer,
            .key = switcher_popup_key,
            .closed = switcher_closed,
        };
        popup_open(&p);
        return;
    }
    if (tab_press && switch_count > 0) {
        switch_index = (switch_index + (back ? switch_count - 1 : 1)) % switch_count;
        damage(popup.rect);
    } else if (e->key == KEY_ESCAPE && e->action == KEY_ACTION_PRESS) {
        switcher_finish(false);
    } else if ((e->key == KEY_LEFT_ALT || e->key == KEY_RIGHT_ALT) &&
               e->action == KEY_ACTION_RELEASE) {
        switcher_finish(true);
    } else if ((e->key == KEY_ENTER || e->key == KEY_KP_ENTER) && e->action == KEY_ACTION_PRESS) {
        switcher_finish(true);
    }
}

/* ------------------------------------------------------------- pointer -- */

static int group_at(int32_t x, int32_t y)
{
    int visible = visible_groups();
    for (int i = 0; i < visible; i++)
        if (gfx_rect_contains(group_rect(i), x, y))
            return i;
    return -1;
}

static void group_menu_chosen(int index, void *context)
{
    int g = (int)(intptr_t)context;
    if (g < 0 || g >= group_count)
        return;
    if (index == 0 && groups[g].app >= 0) {
        app_launch(groups[g].app, NULL);
    } else if (index == 2) {
        /* Close every window of the program (copy first: closing
         * changes the groups). */
        struct window *list[GROUP_WINDOWS];
        int n = groups[g].count;
        memcpy(list, groups[g].windows, (size_t)n * sizeof list[0]);
        for (int i = 0; i < n; i++)
            if (window_find(list[i]->id) == list[i])
                window_ask_close(list[i]);
    }
}

static void open_group_menu(int g)
{
    struct group *grp = &groups[g];
    struct menu_item items[3] = {
        { grp->app >= 0 ? apps[grp->app].name : grp->windows[0]->title,
          grp->app < 0 || apps[grp->app].internal != NULL, true },
        { NULL, false, false },
        { grp->count > 1 ? "Close all windows" : "Close window", grp->count == 0, false },
    };
    struct gfx_rect r = group_rect(g);
    menu_open(r.x, desktop.work.h - 2, true, items, grp->count > 0 ? 3 : 1,
              group_menu_chosen, (void *)(intptr_t)g);
}

static void click_group(int g)
{
    struct group *grp = &groups[g];
    if (grp->count == 0) {
        app_launch(grp->app, NULL);
        return;
    }
    if (grp->count == 1) {
        struct window *w = grp->windows[0];
        popup_close();
        if (w == window_active())
            window_minimize(w);
        else
            window_activate(w);
        return;
    }
    if (popup.kind == POPUP_THUMBNAILS && thumbnails_group == g) {
        /* Already showing: a second click cycles through the windows. */
        struct window *active = window_active();
        int next = 0;
        for (int i = 0; i < grp->count; i++)
            if (grp->windows[i] == active)
                next = (i + 1) % grp->count;
        window_activate(grp->windows[next]);
    } else {
        thumbnails_show(g);
    }
}

bool taskbar_pointer(const struct input_event *e)
{
    int32_t x = e->x, y = e->y;
    bool inside = gfx_rect_contains(taskbar_rect(), x, y);
    bool down = (e->changed & e->buttons) != 0;
    bool left_up = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    bool right_up = (e->changed & BUTTON_RIGHT) && !(e->buttons & BUTTON_RIGHT);
    bool middle_up = (e->changed & BUTTON_MIDDLE) && !(e->buttons & BUTTON_MIDDLE);

    int g = inside ? group_at(x, y) : -1;
    bool on_orb = inside && gfx_rect_contains(orb_rect(), x, y);
    bool on_sd = inside && gfx_rect_contains(show_desktop_rect(), x, y);
    bool on_clock = inside && gfx_rect_contains(taskbar_clock_rect(), x, y);

    if (g != hover_group) {
        if (hover_group >= 0)
            damage(group_rect(hover_group));
        hover_group = g;
        hover_since = desktop.now;
        if (g >= 0)
            damage(group_rect(g));
        /* Moving onto another running button while thumbnails show:
         * switch to its thumbnails at once. */
        if (g >= 0 && popup.kind == POPUP_THUMBNAILS && groups[g].count > 0)
            thumbnails_show(g);
    }
    if (on_orb != orb_hover) {
        orb_hover = on_orb;
        damage(orb_rect());
    }
    if (on_sd != show_desktop_hover) {
        show_desktop_hover = on_sd;
        damage(show_desktop_rect());
    }
    if (on_clock != clock_hover) {
        clock_hover = on_clock;
        damage(taskbar_clock_rect());
    }
    if (popup.kind == POPUP_THUMBNAILS && g < 0 && left_at == 0)
        left_at = desktop.now;          /* left the button: maybe close soon */
    if (popup.kind == POPUP_THUMBNAILS && g >= 0)
        left_at = 0;
    update_tooltip();

    if (!inside) {
        if (orb_pressed || pressed_group >= 0) {
            orb_pressed = false;
            pressed_group = -1;
            damage(taskbar_rect());
        }
        return false;
    }
    if (down) {
        if (on_orb) {
            orb_pressed = true;
            damage(orb_rect());
        }
        if (g >= 0 && (e->buttons & BUTTON_LEFT)) {
            pressed_group = g;
            damage(group_rect(g));
        }
        return true;
    }
    if (left_up) {
        bool was_orb = orb_pressed;
        int was_group = pressed_group;
        orb_pressed = false;
        pressed_group = -1;
        damage(taskbar_rect());
        if (on_orb && was_orb)
            start_menu_toggle();
        else if (g >= 0 && g == was_group)
            click_group(g);
        else if (on_sd)
            windows_show_desktop();
        else if (on_clock)
            calendar_toggle();
    } else if (right_up && g >= 0) {
        open_group_menu(g);
    } else if (right_up && !on_orb && !on_sd) {
        bar_menu_open(x, desktop.work.h - 2, true);     /* the empty bar: Layout */
    } else if (middle_up && g >= 0 && groups[g].app >= 0 && apps[groups[g].app].internal == NULL) {
        app_launch(groups[g].app, NULL);
    }
    return true;
}

/* --------------------------------------------------------------- ticks -- */

uint64_t taskbar_tick(void)
{
    static char last_time[16];
    char t[16], d[16];
    struct date_time dt;
    clock_text(t, d, sizeof t, &dt);
    if (strcmp(t, last_time) != 0) {
        strlcpy(last_time, t, sizeof last_time);
        damage(taskbar_clock_rect());
        damage(gfx_rect_make(taskbar_clock_rect().x - 40, desktop.work.h, 40, TASKBAR_HEIGHT));
    }
    uint64_t next = calendar_tick((uint64_t)(60 - dt.second) * 1000);
    /* Thumbnails: appear after resting on a running button... */
    if (hover_group >= 0 && popup.kind == POPUP_NONE && groups[hover_group].count > 0 &&
        !windows_dragging()) {
        uint64_t rested = desktop.now - hover_since;
        if (rested >= HOVER_DELAY_MS)
            thumbnails_show(hover_group);
        else if (HOVER_DELAY_MS - rested < next)
            next = HOVER_DELAY_MS - rested;
    }
    /* ...and go some time after the pointer left both. */
    if (popup.kind == POPUP_THUMBNAILS && left_at != 0 &&
        !gfx_rect_contains(popup.rect, desktop.pointer_x, desktop.pointer_y)) {
        uint64_t away = desktop.now - left_at;
        if (away >= LEAVE_DELAY_MS)
            popup_close();
        else if (LEAVE_DELAY_MS - away < next)
            next = LEAVE_DELAY_MS - away;
    }
    /* The tooltip of a pinned button appears after a rest, too. */
    if (hover_group >= 0 && popup.kind == POPUP_NONE) {
        uint64_t rested = desktop.now - hover_since;
        if (rested < HOVER_DELAY_MS && HOVER_DELAY_MS - rested < next)
            next = HOVER_DELAY_MS - rested;
    }
    update_tooltip();
    return next;
}

/* For main.c: the window a taskbar group belongs to changed its picture -
 * a thumbnail of it may be showing. */
void taskbar_window_drawn(const struct window *w)
{
    if (popup.kind == POPUP_THUMBNAILS && group_of_window(w) == thumbnails_group)
        damage(popup.rect);
}
