/*
 * ui.c - drawing the Photos window.
 *
 *   +--------------------------------------------------------------+
 *   | [#] photo.jpg  3 of 25       [-]---o---[+] 50% [fit] [r][x][i] ...|  tool bar
 *   |                                                              |  (shows when
 *   | <                                                          > |   the mouse
 *   |                      the picture                             |   moves)
 *   |                                                              |
 *   |  [thumb][thumb][THUMB][thumb][thumb]                          |  filmstrip
 *   +--------------------------------------------------------------+
 *
 * The tool bar and the arrows float over the picture and fade away when
 * the mouse rests (the picture is what matters); the filmstrip and the
 * information pane take their own room when switched on. In the grid
 * ("All photos") the window is a scrolling grid of thumbnails.
 *
 * DRAWING IS IMMEDIATE: every frame draws everything from the app's
 * state, and records where each clickable thing went (the "hits"); a
 * click is matched against the hits of the frame the user saw. The
 * picture itself is the expensive part, so it is drawn into `layer` and
 * only drawn again when the view or the picture changed - moving the
 * mouse over the tool bar only redraws the bars over a copy of it.
 */
#include "photos.h"
#include "lib/time.h"

#define BAR_H       48
#define STRIP_H     96
#define STRIP_TILE  76              /* thumbnails in the filmstrip           */
#define PANE_W      320
#define ARROW_W     44
#define ARROW_H     88
#define BUTTON      36              /* a square tool bar button              */
#define TILE        176             /* a grid tile (thumbnail + its margin)  */
#define TILE_TEXT   20
#define BACKGROUND  gfx_rgb(0x16, 0x16, 0x16)

/* -------------------------------------------------------------- hits -- */

static void hit_add(struct gfx_rect r, enum hit_kind kind, enum command command, int index)
{
    if (app.hit_count >= MAX_HITS)
        return;
    struct hit *h = &app.hits[app.hit_count++];
    h->rect = r;
    h->kind = kind;
    h->command = command;
    h->index = index;
}

const struct hit *ui_hit_at(int32_t x, int32_t y)
{
    /* Last drawn = on top. */
    for (int i = app.hit_count - 1; i >= 0; i--)
        if (gfx_rect_contains(app.hits[i].rect, x, y))
            return &app.hits[i];
    return NULL;
}

static bool hovered(enum hit_kind kind, enum command command, int index)
{
    return app.hover.kind == kind && app.hover.command == command && app.hover.index == index;
}

/* ------------------------------------------------------------ layout -- */

static struct gfx_surface *surface(void)
{
    return app.target != NULL ? app.target : wm_window_surface(app.window);
}

bool ui_chrome_visible(void)
{
    if (app.immersive || app.slideshow)
        return app.menu_open;
    return app.mode == MODE_GRID || app.menu_open || app.dialog != DIALOG_NONE ||
           uptime_ms() < app.chrome_until || app.current < 0 ||
           (app.hover.kind != HIT_NONE && app.hover.kind != HIT_PICTURE);
}

static bool pane_shown(void)
{
    return app.info_open && !app.immersive && !app.slideshow && app.mode == MODE_PHOTO;
}

static bool strip_shown(void)
{
    return app.filmstrip_open && !app.immersive && !app.slideshow && app.mode == MODE_PHOTO &&
           app.folder.count > 1;
}

struct gfx_rect ui_picture_area(void)
{
    struct gfx_surface *s = surface();
    int32_t w = s->width - (pane_shown() ? PANE_W : 0);
    int32_t h = s->height - (strip_shown() ? STRIP_H : 0);
    return gfx_rect_make(0, 0, w > 1 ? w : 1, h > 1 ? h : 1);
}

int ui_grid_tile_size(void)
{
    return TILE;
}

struct gfx_rect ui_grid_area(void)
{
    struct gfx_surface *s = surface();
    return gfx_rect_make(0, BAR_H, s->width, s->height > BAR_H ? s->height - BAR_H : 1);
}

static int grid_columns(void)
{
    int c = (ui_grid_area().w - 24) / TILE;
    return c < 1 ? 1 : c;
}

int32_t ui_grid_content_height(void)
{
    int c = grid_columns();
    int rows = (app.folder.count + c - 1) / c;
    return rows * (TILE + TILE_TEXT) + 24;
}

/* ------------------------------------------------------------- icons -- */

/* Small line drawings for the tool bar, centred in r. */
static void icon(struct gfx_surface *s, struct gfx_rect r, enum command c, uint32_t color)
{
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    switch (c) {
    case CMD_GRID:
        for (int i = 0; i < 4; i++) {
            int32_t x = (int32_t)cx - 8 + (i & 1) * 9, y = (int32_t)cy - 8 + (i >> 1) * 9;
            gfx_draw_round_rect(s, gfx_rect_make(x, y, 7, 7), 1, 1, color);
        }
        break;
    case CMD_ZOOM_OUT:
    case CMD_ZOOM_IN:
        gfx_draw_circle(s, cx - 2, cy - 2, 6.5f, 1.6f, color);
        gfx_draw_line_smooth(s, cx + 3, cy + 3, cx + 8, cy + 8, 2.0f, color);
        gfx_draw_line_smooth(s, cx - 5, cy - 2, cx + 1, cy - 2, 1.5f, color);
        if (c == CMD_ZOOM_IN)
            gfx_draw_line_smooth(s, cx - 2, cy - 5, cx - 2, cy + 1, 1.5f, color);
        break;
    case CMD_TOGGLE_FIT:
        /* four corners */
        for (int i = 0; i < 4; i++) {
            float sx = (i & 1) ? 1.0f : -1.0f, sy = (i >> 1) ? 1.0f : -1.0f;
            float x = cx + sx * 8, y = cy + sy * 7;
            gfx_draw_line_smooth(s, x, y, x - sx * 5, y, 1.6f, color);
            gfx_draw_line_smooth(s, x, y, x, y - sy * 5, 1.6f, color);
        }
        break;
    case CMD_ROTATE_RIGHT: {
        /* an arc of a circle with an arrow head */
        float px = cx - 7, py = cy;
        for (int k = 1; k <= 12; k++) {
            float a = 3.14159f * (1.0f + 1.25f * (float)k / 12.0f);
            float x = cx + 7 * gfx_cos(a), y = cy + 7 * gfx_sin(a);
            gfx_draw_line_smooth(s, px, py, x, y, 1.6f, color);
            px = x;
            py = y;
        }
        gfx_draw_line_smooth(s, px, py, px - 5, py - 1, 1.6f, color);
        gfx_draw_line_smooth(s, px, py, px + 1, py - 5, 1.6f, color);
        break;
    }
    case CMD_DELETE:
        gfx_draw_line_smooth(s, cx - 8, cy - 5, cx + 8, cy - 5, 1.6f, color);
        gfx_draw_line_smooth(s, cx - 3, cy - 8, cx + 3, cy - 8, 1.6f, color);
        gfx_draw_line_smooth(s, cx - 6, cy - 5, cx - 5, cy + 8, 1.6f, color);
        gfx_draw_line_smooth(s, cx + 6, cy - 5, cx + 5, cy + 8, 1.6f, color);
        gfx_draw_line_smooth(s, cx - 5, cy + 8, cx + 5, cy + 8, 1.6f, color);
        break;
    case CMD_INFO:
        gfx_draw_circle(s, cx, cy, 8.5f, 1.5f, color);
        gfx_fill_circle(s, cx, cy - 4, 1.4f, color);
        gfx_draw_line_smooth(s, cx, cy - 1, cx, cy + 5, 1.8f, color);
        break;
    case CMD_FILMSTRIP:
        gfx_draw_round_rect(s, gfx_rect_make((int32_t)cx - 9, (int32_t)cy - 7, 18, 14), 2, 1,
                            color);
        for (int i = 0; i < 3; i++)
            gfx_fill_rect(s, gfx_rect_make((int32_t)cx - 6 + i * 5, (int32_t)cy + 1, 3, 3), color);
        break;
    case CMD_SLIDESHOW:
        gfx_draw_line_smooth(s, cx - 4, cy - 7, cx - 4, cy + 7, 1.6f, color);
        gfx_draw_line_smooth(s, cx - 4, cy - 7, cx + 7, cy, 1.6f, color);
        gfx_draw_line_smooth(s, cx - 4, cy + 7, cx + 7, cy, 1.6f, color);
        break;
    case CMD_MENU:
        for (int i = -1; i <= 1; i++)
            gfx_fill_circle(s, cx + (float)i * 6, cy, 1.7f, color);
        break;
    case CMD_PREV:
    case CMD_NEXT: {
        float d = c == CMD_PREV ? 4.0f : -4.0f;
        gfx_draw_line_smooth(s, cx + d, cy - 9, cx - d, cy, 2.2f, color);
        gfx_draw_line_smooth(s, cx - d, cy, cx + d, cy + 9, 2.2f, color);
        break;
    }
    default:
        break;
    }
}

static void bar_button(struct gfx_surface *s, struct gfx_rect r, enum command c, bool on,
                       bool enabled)
{
    unsigned flags = (hovered(HIT_COMMAND, c, 0) && enabled ? LOOK_HOT : 0) |
                     (on ? LOOK_ON : 0) | (enabled ? 0 : LOOK_OFF);
    if (on)
        gfx_fill_round_rect(s, r, LOOK_RADIUS, LOOK_PRESSED);
    look_hover(s, r, LOOK_RADIUS, flags);
    icon(s, r, c, enabled ? LOOK_TEXT : LOOK_DISABLED);
    if (enabled)
        hit_add(r, HIT_COMMAND, c, 0);
}

/* ----------------------------------------------------------- picture -- */

static void draw_centered_text(struct gfx_surface *s, struct gfx_rect area, const char *text,
                               bool badge)
{
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    int32_t w = area.w - 80 > 520 ? 520 : area.w - 80;
    if (w < 80)
        w = area.w;
    int32_t h = gfx_text_wrapped_height(f, text, w);
    int32_t y = area.y + area.h / 2 - h / 2;
    if (badge) {
        look_badge(s, area.x + area.w / 2 - 16, y - 48, 32, LOOK_BADGE_WARNING);
    }
    gfx_draw_text_wrapped(s, f, gfx_rect_make(area.x + area.w / 2 - w / 2, y, w, h + 4), text,
                          GFX_ALIGN_CENTER, LOOK_TEXT_2);
}

/* The picture (or what stands in for it) into the layer. */
static void draw_picture_layer(struct gfx_surface *s, struct gfx_rect area,
                               enum render_quality q)
{
    gfx_fill_rect(s, area, BACKGROUND);
    if (app.current < 0) {
        draw_centered_text(s, area, app.folder.count == 0 && app.folder.path[0] != '\0'
                                    ? "There are no pictures in this folder."
                                    : "No picture.", false);
        return;
    }
    const struct cache_entry *e = loader_entry(app.current);
    if (e != NULL && e->state == ENTRY_FAILED) {
        char text[400];
        describe_failure(path_name(app.path), e->status, e->format, text, sizeof text);
        draw_centered_text(s, area, text, true);
        return;
    }
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, area);
    if (app.anim.active && app.anim.index == app.current) {
        render_surface(s, area, &app.anim.gif.canvas, &app.view, q);
    } else if (e != NULL && e->state == ENTRY_READY) {
        render_picture(s, area, &e->picture, &app.view, q);
    } else {
        const struct gfx_surface *preview = loader_preview(app.current);
        if (preview != NULL)
            render_surface(s, area, preview, &app.view, q);
    }
    s->clip = saved;
}

/* The bar at the bottom of the picture while it loads. */
static void draw_loading(struct gfx_surface *s, struct gfx_rect area)
{
    if (app.current < 0)
        return;
    const struct cache_entry *e = loader_entry(app.current);
    bool ready = e != NULL && (e->state == ENTRY_READY || e->state == ENTRY_FAILED);
    if (ready)
        return;
    uint32_t permille = e != NULL ? e->permille : 0;
    int32_t w = 220, h = 34;
    struct gfx_rect r = gfx_rect_make(area.x + area.w / 2 - w / 2, area.y + area.h - h - 24, w, h);
    gfx_fill_round_rect(s, r, h / 2, gfx_rgba(0x20, 0x20, 0x20, 0xE0));
    char text[48];
    if (permille > 0)
        snprintf(text, sizeof text, "Loading... %u%%", permille / 10);
    else
        strlcpy(text, "Loading...", sizeof text);
    gfx_draw_text_in(s, look_font(LOOK_FONT_SMALL), gfx_rect_make(r.x, r.y + 4, r.w, 16), text,
                     GFX_ALIGN_CENTER, LOOK_TEXT_2);
    struct gfx_rect track = gfx_rect_make(r.x + 24, r.y + 24, r.w - 48, 3);
    gfx_fill_rect(s, track, gfx_rgba(0xFF, 0xFF, 0xFF, 0x30));
    if (permille > 0)
        gfx_fill_rect(s, gfx_rect_make(track.x, track.y, track.w * (int32_t)permille / 1000, 3),
                      LOOK_ACCENT);
    else {
        /* Not known yet: a bit that slides along. */
        int32_t at = (int32_t)(uptime_ms() / 4 % (uint64_t)(track.w + 40)) - 40;
        struct gfx_rect bit = gfx_rect_intersect(gfx_rect_make(track.x + at, track.y, 40, 3),
                                                 track);
        gfx_fill_rect(s, bit, LOOK_ACCENT);
    }
}

static void draw_arrows(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t y = area.y + area.h / 2 - ARROW_H / 2;
    for (int side = 0; side < 2; side++) {
        enum command c = side == 0 ? CMD_PREV : CMD_NEXT;
        if (!app_has_neighbour(side == 0 ? -1 : 1))
            continue;
        struct gfx_rect r = gfx_rect_make(side == 0 ? area.x + 8 : area.x + area.w - 8 - ARROW_W,
                                          y, ARROW_W, ARROW_H);
        bool hot = hovered(HIT_COMMAND, c, 0);
        gfx_fill_round_rect(s, r, LOOK_RADIUS, hot ? gfx_rgba(0x30, 0x30, 0x30, 0xF0)
                                                   : gfx_rgba(0x10, 0x10, 0x10, 0xA0));
        icon(s, r, c, LOOK_TEXT);
        hit_add(r, HIT_COMMAND, c, 0);
    }
}

/* ----------------------------------------------------------- tool bar -- */

static void draw_title(struct gfx_surface *s, int32_t x, int32_t right, int32_t y,
                       const char *title, const char *sub)
{
    const struct gfx_font *bold = look_font(LOOK_FONT_BOLD), *small = look_font(LOOK_FONT_SMALL);
    int32_t w = right - x;
    if (w < 20)
        return;
    gfx_draw_text_in(s, bold, gfx_rect_make(x, y + 7, w, 18), title, GFX_ALIGN_LEFT, LOOK_TEXT);
    gfx_draw_text_in(s, small, gfx_rect_make(x, y + 25, w, 16), sub, GFX_ALIGN_LEFT,
                     LOOK_TEXT_3);
}

static void draw_photo_bar(struct gfx_surface *s, struct gfx_rect area)
{
    struct gfx_rect bar = gfx_rect_make(area.x, area.y, area.w, BAR_H);
    gfx_fill_rect(s, bar, gfx_rgba(0x1C, 0x1C, 0x1C, 0xE8));
    hit_add(bar, HIT_BAR, CMD_NONE, 0);
    int32_t x = bar.x + 6, y = bar.y + (BAR_H - BUTTON) / 2;
    bar_button(s, gfx_rect_make(x, y, BUTTON, BUTTON), CMD_GRID, false,
               app.folder.count > 0);
    x += BUTTON + 8;

    /* From the right: menu, slideshow, filmstrip, info, delete, rotate,
     * fit, zoom (if there is room). */
    int32_t r = bar.x + bar.w - 6;
    bool have = app_picture() != NULL || (app.anim.active && app.anim.index == app.current);
    static const enum command right_side[] = { CMD_MENU, CMD_SLIDESHOW, CMD_FILMSTRIP,
                                               CMD_INFO, CMD_DELETE, CMD_ROTATE_RIGHT,
                                               CMD_TOGGLE_FIT };
    for (size_t i = 0; i < sizeof right_side / sizeof right_side[0]; i++) {
        enum command c = right_side[i];
        if (r - BUTTON < x + 160)
            break;
        r -= BUTTON + 2;
        bool on = (c == CMD_INFO && app.info_open) || (c == CMD_FILMSTRIP && app.filmstrip_open);
        bool enabled = c == CMD_MENU || c == CMD_INFO || c == CMD_FILMSTRIP ? app.current >= 0
                     : c == CMD_SLIDESHOW ? app.folder.count > 0
                     : c == CMD_DELETE ? app.current >= 0 : have;
        if (c == CMD_FILMSTRIP)
            enabled = app.folder.count > 1;
        bar_button(s, gfx_rect_make(r, y, BUTTON, BUTTON), c, on, enabled);
        if (c == CMD_INFO)
            r -= 8;                     /* a gap between the groups */
    }
    /* The zoom: [-] slider [+] 100% */
    if (have && r - x > 480) {
        const struct gfx_font *f = look_font(LOOK_FONT_SMALL);
        char percent[16];
        snprintf(percent, sizeof percent, "%d%%", (int)(app.view.scale * 100 + 0.5));
        r -= 46;
        gfx_draw_text_in(s, f, gfx_rect_make(r, bar.y, 44, BAR_H), percent, GFX_ALIGN_RIGHT,
                         LOOK_TEXT_2);
        r -= BUTTON + 4;
        bar_button(s, gfx_rect_make(r, y, BUTTON, BUTTON), CMD_ZOOM_IN, false, true);
        r -= 120;
        struct gfx_rect slider = gfx_rect_make(r, y, 118, BUTTON);
        look_slider(s, slider, view_scale_to_permille(&app.view, app.view.scale),
                    hovered(HIT_SLIDER, CMD_NONE, 0) || app.slider_drag ? LOOK_HOT : 0);
        hit_add(slider, HIT_SLIDER, CMD_NONE, 0);
        r -= BUTTON + 2;
        bar_button(s, gfx_rect_make(r, y, BUTTON, BUTTON), CMD_ZOOM_OUT, false, true);
    }
    char sub[96];
    if (app.folder.count > 0 && app.current >= 0 && !app.single)
        snprintf(sub, sizeof sub, "%d of %d", app.current + 1, app.folder.count);
    else
        strlcpy(sub, app.folder.path, sizeof sub);
    draw_title(s, x, r - 12, bar.y, app.current >= 0 ? path_name(app.path) : APP_NAME, sub);
}

/* ---------------------------------------------------------- filmstrip -- */

/* A thumbnail fitted into r (or a dim placeholder while it comes). */
static void draw_thumb(struct gfx_surface *s, struct gfx_rect r, int index, bool selected,
                       bool hot)
{
    const struct gfx_surface *t = loader_thumb(index, 0);
    if (t == NULL) {
        gfx_fill_round_rect(s, r, 4, gfx_rgba(0xFF, 0xFF, 0xFF, 0x10));
        if (loader_thumb_failed(index)) {
            int32_t b = r.w < 60 ? 20 : 28;
            look_badge(s, r.x + (r.w - b) / 2, r.y + (r.h - b) / 2, b, LOOK_BADGE_WARNING);
        }
    } else {
        int32_t w = t->width, h = t->height;
        if (w > r.w || h > r.h) {
            /* fit, keeping the shape */
            if ((int64_t)w * r.h > (int64_t)h * r.w) {
                h = (int32_t)((int64_t)h * r.w / w);
                w = r.w;
            } else {
                w = (int32_t)((int64_t)w * r.h / h);
                h = r.h;
            }
            if (w < 1) w = 1;
            if (h < 1) h = 1;
        }
        struct gfx_rect d = gfx_rect_make(r.x + (r.w - w) / 2, r.y + (r.h - h) / 2, w, h);
        if (w == t->width && h == t->height)
            gfx_blend(s, d.x, d.y, t, gfx_surface_rect(t), 255);
        else
            gfx_blit_scaled(s, d, t, gfx_surface_rect(t), GFX_SCALE_SMOOTH | GFX_SCALE_BLEND);
    }
    if (selected)
        gfx_draw_round_rect(s, gfx_rect_inset(r, -3), 5, 2, LOOK_ACCENT);
    else if (hot)
        gfx_draw_round_rect(s, gfx_rect_inset(r, -3), 5, 1, LOOK_TEXT_3);
}

static void draw_filmstrip(struct gfx_surface *s)
{
    struct gfx_surface *win = surface();
    struct gfx_rect strip = gfx_rect_make(0, win->height - STRIP_H, ui_picture_area().w, STRIP_H);
    gfx_fill_rect(s, strip, LOOK_SIDEBAR);
    hit_add(strip, HIT_BAR, CMD_NONE, 0);
    int32_t step = STRIP_TILE + 12;
    int visible = strip.w / step;
    if (visible < 1)
        visible = 1;
    int first = app.current - visible / 2;
    if (first > app.folder.count - visible)
        first = app.folder.count - visible;
    if (first < 0)
        first = 0;
    int last = first + visible - 1;
    if (last >= app.folder.count)
        last = app.folder.count - 1;
    int shown = last - first + 1;
    int32_t x = strip.x + (strip.w - shown * step) / 2 + 6;
    for (int i = first; i <= last; i++, x += step) {
        struct gfx_rect r = gfx_rect_make(x, strip.y + (STRIP_H - STRIP_TILE) / 2, STRIP_TILE,
                                          STRIP_TILE);
        draw_thumb(s, r, i, i == app.current, hovered(HIT_STRIP, CMD_NONE, i));
        hit_add(r, HIT_STRIP, CMD_NONE, i);
    }
    loader_thumbs_visible(first, last);
}

/* --------------------------------------------------------- info pane -- */

static int32_t info_row(struct gfx_surface *s, int32_t x, int32_t y, int32_t w,
                        const char *label, const char *value)
{
    if (value == NULL || value[0] == '\0')
        return y;
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL), *f = look_font(LOOK_FONT_NORMAL);
    gfx_draw_text_in(s, small, gfx_rect_make(x, y, w, 16), label, GFX_ALIGN_LEFT, LOOK_TEXT_3);
    int32_t h = gfx_draw_text_wrapped(s, f, gfx_rect_make(x, y + 17, w, 60), value,
                                      GFX_ALIGN_LEFT, LOOK_TEXT);
    return y + 17 + (h < 18 ? 18 : h) + 10;
}

static void exif_date(const char *exif, char *out, size_t size)
{
    /* "2024:06:01 14:03:22" -> "2024-06-01 14:03" */
    if (strlen(exif) < 16) {
        strlcpy(out, exif, size);
        return;
    }
    snprintf(out, size, "%.4s-%.2s-%.2s %.5s", exif, exif + 5, exif + 8, exif + 11);
}

static void unix_date(int64_t t, char *out, size_t size)
{
    if (t == 0) {
        out[0] = '\0';
        return;
    }
    struct date_time dt;
    time_from_unix(t, &dt);
    snprintf(out, size, "%d-%02u-%02u %02u:%02u", (int)dt.year, dt.month, dt.day, dt.hour,
             dt.minute);
}

static void degrees(int64_t e7, bool latitude, char *out, size_t size)
{
    char hemi = latitude ? (e7 < 0 ? 'S' : 'N') : (e7 < 0 ? 'W' : 'E');
    uint64_t a = (uint64_t)(e7 < 0 ? -e7 : e7);
    snprintf(out, size, "%lu.%05lu %c", (unsigned long)(a / 10000000),
             (unsigned long)(a % 10000000 / 100), hemi);
}

static void draw_info_pane(struct gfx_surface *s)
{
    struct gfx_surface *win = surface();
    struct gfx_rect pane = gfx_rect_make(win->width - PANE_W, 0, PANE_W, win->height);
    gfx_fill_rect(s, pane, LOOK_SIDEBAR);
    gfx_draw_vline(s, pane.x, pane.y, pane.h, LOOK_SEPARATOR);
    hit_add(pane, HIT_BAR, CMD_NONE, 0);
    int32_t x = pane.x + 20, w = PANE_W - 40, y = 16;
    gfx_draw_text_in(s, look_font(LOOK_FONT_MEDIUM), gfx_rect_make(x, y, w, 24), "Info",
                     GFX_ALIGN_LEFT, LOOK_TEXT);
    struct gfx_rect close = gfx_rect_make(pane.x + PANE_W - 44, y - 4, 32, 32);
    look_hover(s, close, LOOK_RADIUS, hovered(HIT_COMMAND, CMD_INFO, 0) ? LOOK_HOT : 0);
    gfx_draw_line_smooth(s, close.x + 11, close.y + 11, close.x + 21, close.y + 21, 1.6f, LOOK_TEXT);
    gfx_draw_line_smooth(s, close.x + 21, close.y + 11, close.x + 11, close.y + 21, 1.6f, LOOK_TEXT);
    hit_add(close, HIT_COMMAND, CMD_INFO, 0);
    y += 44;
    if (app.current < 0)
        return;
    char text[160], more[96];
    y = info_row(s, x, y, w, "File name", path_name(app.path));
    char folder[FILE_PATH_MAX];
    const char *name;
    if (path_split(app.path, folder, sizeof folder, &name))
        y = info_row(s, x, y, w, "Folder", folder);
    const struct picture *p = app_picture();
    const struct cache_entry *e = loader_entry(app.current);
    if (p == NULL) {
        y = info_row(s, x, y, w, "Picture", e != NULL && e->state == ENTRY_FAILED
                                            ? "Can't be shown" : "Loading...");
        return;
    }
    if (p->exif.date_taken[0] != '\0') {
        exif_date(p->exif.date_taken, text, sizeof text);
        y = info_row(s, x, y, w, "Date taken", text);
    }
    unix_date(p->modified, text, sizeof text);
    y = info_row(s, x, y, w, "Modified", text);
    uint64_t mp10 = ((uint64_t)p->info.width * p->info.height + 50000) / 100000;
    snprintf(text, sizeof text, "%d x %d pixels (%lu.%lu MP)", p->info.width, p->info.height,
             (unsigned long)(mp10 / 10), (unsigned long)(mp10 % 10));
    y = info_row(s, x, y, w, "Dimensions", text);
    format_bytes(p->file_size, more, sizeof more);
    y = info_row(s, x, y, w, "Size", more);
    snprintf(text, sizeof text, "%s, %s%s%s%s", gfx_image_format_name(p->info.format),
             p->info.color, p->info.progressive ? ", progressive" : "",
             p->info.interlaced ? ", interlaced" : "", p->info.partial ? " (damaged)" : "");
    y = info_row(s, x, y, w, "Type", text);
    if (p->info.frame_count > 1) {
        if (p->info.loop_count == 0)
            snprintf(text, sizeof text, "%u frames, %u.%u s, loops forever", p->info.frame_count,
                     p->info.duration_ms / 1000, p->info.duration_ms % 1000 / 100);
        else
            snprintf(text, sizeof text, "%u frames, %u.%u s, plays %u times",
                     p->info.frame_count, p->info.duration_ms / 1000,
                     p->info.duration_ms % 1000 / 100, p->info.loop_count + 1);
        y = info_row(s, x, y, w, "Animation", text);
    }
    const struct gfx_exif *x_ = &p->exif;
    if (x_->make[0] != '\0' || x_->model[0] != '\0') {
        /* "Canon Canon EOS 80D" reads badly: skip a make the model repeats. */
        bool repeat = x_->make[0] != '\0' &&
                      strncmp(x_->model, x_->make, strlen(x_->make)) == 0;
        snprintf(text, sizeof text, "%s%s%s", repeat ? "" : x_->make,
                 repeat || x_->make[0] == '\0' ? "" : " ", x_->model);
        y = info_row(s, x, y, w, "Camera", text);
    }
    text[0] = '\0';
    size_t n = 0;
    if (x_->exposure_den != 0 && x_->exposure_num != 0) {
        if (x_->exposure_num < x_->exposure_den)
            n += snprintf(text + n, sizeof text - n, "1/%u s   ",
                          (x_->exposure_den + x_->exposure_num / 2) / x_->exposure_num);
        else
            n += snprintf(text + n, sizeof text - n, "%u s   ",
                          x_->exposure_num / x_->exposure_den);
    }
    if (x_->fnumber_den != 0 && x_->fnumber_num != 0 && n < sizeof text)
        n += snprintf(text + n, sizeof text - n, "f/%u.%u   ",
                      x_->fnumber_num / x_->fnumber_den,
                      x_->fnumber_num * 10 / x_->fnumber_den % 10);
    if (x_->iso != 0 && n < sizeof text)
        n += snprintf(text + n, sizeof text - n, "ISO %u   ", x_->iso);
    if (x_->focal_den != 0 && x_->focal_num != 0 && n < sizeof text)
        n += snprintf(text + n, sizeof text - n, "%u mm", x_->focal_num / x_->focal_den);
    y = info_row(s, x, y, w, "Exposure", text);
    if (x_->present && x_->flash >= 0)
        y = info_row(s, x, y, w, "Flash", (x_->flash & 1) ? "Fired" : "Did not fire");
    if (x_->has_gps) {
        char lat[32], lon[32];
        degrees(x_->latitude_e7, true, lat, sizeof lat);
        degrees(x_->longitude_e7, false, lon, sizeof lon);
        if (x_->has_altitude)
            snprintf(text, sizeof text, "%s, %s, %d m", lat, lon, (int)(x_->altitude_cm / 100));
        else
            snprintf(text, sizeof text, "%s, %s", lat, lon);
        y = info_row(s, x, y, w, "Location", text);
    }
    if (x_->software[0] != '\0')
        y = info_row(s, x, y, w, "Software", x_->software);
    if (!turn_is_none(app.turn))
        y = info_row(s, x, y, w, "Shown", "Turned (not saved: right-click, Save rotation)");
    (void)y;
}

/* -------------------------------------------------------------- grid -- */

static void draw_grid(struct gfx_surface *s)
{
    struct gfx_rect area = ui_grid_area();
    gfx_fill_rect(s, area, BACKGROUND);
    int c = grid_columns();
    app.grid_columns = c;
    int32_t left = area.x + (area.w - c * TILE) / 2;
    int32_t content = ui_grid_content_height();
    int32_t max_scroll = content - area.h > 0 ? content - area.h : 0;
    if (app.grid_scroll > max_scroll) app.grid_scroll = max_scroll;
    if (app.grid_scroll < 0) app.grid_scroll = 0;
    int row_h = TILE + TILE_TEXT;
    int first_row = app.grid_scroll / row_h;
    int last_row = (app.grid_scroll + area.h) / row_h;
    struct gfx_rect saved = s->clip;
    gfx_set_clip(s, area);
    int first = first_row * c, last = (last_row + 1) * c - 1;
    if (last >= app.folder.count)
        last = app.folder.count - 1;
    const struct gfx_font *small = look_font(LOOK_FONT_SMALL);
    for (int i = first; i <= last; i++) {
        int row = i / c, col = i % c;
        int32_t x = left + col * TILE, y = area.y + 12 + row * row_h - app.grid_scroll;
        struct gfx_rect tile = gfx_rect_make(x + 8, y + 8, TILE - 16, TILE - 16);
        bool hot = hovered(HIT_TILE, CMD_NONE, i);
        if (hot)
            gfx_fill_round_rect(s, gfx_rect_inset(tile, -6), 8, LOOK_HOVER);
        draw_thumb(s, tile, i, i == app.current, false);
        gfx_draw_text_in(s, small, gfx_rect_make(x + 6, y + TILE - 6, TILE - 12, 16),
                         app.folder.names[i], GFX_ALIGN_CENTER,
                         i == app.current ? LOOK_TEXT : LOOK_TEXT_3);
        struct gfx_rect hit = gfx_rect_intersect(gfx_rect_make(x, y, TILE, row_h), area);
        if (!gfx_rect_empty(hit))
            hit_add(hit, HIT_TILE, CMD_NONE, i);
    }
    s->clip = saved;
    loader_thumbs_visible(first, last);
    /* The scroll bar. */
    if (max_scroll > 0) {
        struct look_scrollbar sb = {
            .rect = gfx_rect_make(area.x + area.w - LOOK_SCROLLBAR_SIZE - 2, area.y + 2,
                                  LOOK_SCROLLBAR_SIZE, area.h - 4),
            .vertical = true, .total = content, .visible = area.h,
            .position = app.grid_scroll,
            .hot = app.hover.kind == HIT_SCROLLBAR ? LOOK_SCROLL_THUMB : LOOK_SCROLL_NONE,
            .pressed = app.scroll_drag,
        };
        look_scrollbar_draw(s, &sb);
        hit_add(sb.rect, HIT_SCROLLBAR, CMD_NONE, 0);
    }
    if (app.folder.count == 0)
        draw_centered_text(s, area, "There are no pictures in this folder.", false);
}

static void draw_grid_bar(struct gfx_surface *s)
{
    struct gfx_surface *win = surface();
    struct gfx_rect bar = gfx_rect_make(0, 0, win->width, BAR_H);
    gfx_fill_rect(s, bar, LOOK_TOOLBAR);
    gfx_draw_hline(s, 0, BAR_H - 1, bar.w, LOOK_SEPARATOR);
    hit_add(bar, HIT_BAR, CMD_NONE, 0);
    int32_t x = 6, y = (BAR_H - BUTTON) / 2;
    if (app.current >= 0) {
        struct gfx_rect back = gfx_rect_make(x, y, BUTTON, BUTTON);
        look_hover(s, back, LOOK_RADIUS, hovered(HIT_COMMAND, CMD_GRID, 0) ? LOOK_HOT : 0);
        icon(s, back, CMD_PREV, LOOK_TEXT);
        hit_add(back, HIT_COMMAND, CMD_GRID, 0);
        x += BUTTON + 8;
    } else {
        x += 8;
    }
    int32_t r = bar.w - 6 - BUTTON;
    bar_button(s, gfx_rect_make(r, y, BUTTON, BUTTON), CMD_MENU, false, app.current >= 0);
    r -= BUTTON + 2;
    bar_button(s, gfx_rect_make(r, y, BUTTON, BUTTON), CMD_SLIDESHOW, false,
               app.folder.count > 0);
    char sub[48];
    snprintf(sub, sizeof sub, "%d picture%s", app.folder.count, app.folder.count == 1 ? "" : "s");
    const char *title = path_name(app.folder.path)[0] != '\0' ? path_name(app.folder.path)
                                                              : app.folder.path;
    draw_title(s, x, r - 12, 0, title, sub);
}

/* ------------------------------------------------------ menu, dialog -- */

void ui_menu_build(void)
{
    const struct picture *p = app_picture();
    bool have = p != NULL;
    bool alone = !wm_standalone();
    int n = 0;
#define ITEM(l, k, c, e) app.menu[n++] = (struct menu_item){ l, k, c, e, false, false }
#define SEPARATOR() app.menu[n++] = (struct menu_item){ NULL, NULL, CMD_NONE, false, false, true }
    ITEM("Copy", "Ctrl+C", CMD_COPY, have);
    ITEM("Open with Paint", "E", CMD_PAINT, app.current >= 0 && alone);
    ITEM("Open file location", NULL, CMD_LOCATION, app.current >= 0 && alone);
    SEPARATOR();
    ITEM("Rotate right", "Ctrl+R", CMD_ROTATE_RIGHT, have || app.anim.active);
    ITEM("Rotate left", "Ctrl+Shift+R", CMD_ROTATE_LEFT, have || app.anim.active);
    ITEM("Flip horizontally", "H", CMD_FLIP, have || app.anim.active);
    ITEM("Save rotation", "Ctrl+S", CMD_SAVE_TURN, have && !turn_is_none(app.turn));
    SEPARATOR();
    ITEM("Set as desktop background", NULL, CMD_BACKGROUND, have && alone);
    ITEM("Slideshow", "F5", CMD_SLIDESHOW, app.folder.count > 0);
    ITEM("Full screen", "F11", CMD_IMMERSIVE, true);
    app.menu[n - 1].checked = app.immersive;
    ITEM("Mouse wheel zooms", NULL, CMD_WHEEL_MODE, true);
    app.menu[n - 1].checked = prefs.wheel_zooms;
    SEPARATOR();
    ITEM("Delete", "Delete", CMD_DELETE, app.current >= 0);
    ITEM("Properties", NULL, CMD_PROPERTIES, app.current >= 0 && alone);
#undef ITEM
#undef SEPARATOR
    app.menu_count = n;
}

struct gfx_rect ui_menu_rect(void)
{
    int32_t h = LOOK_MENU_PAD * 2;
    for (int i = 0; i < app.menu_count; i++)
        h += app.menu[i].separator ? LOOK_MENU_SEPARATOR : LOOK_MENU_ROW;
    int32_t w = 270;
    struct gfx_surface *s = surface();
    int32_t x = app.menu_x, y = app.menu_y;
    if (x + w > s->width - 4) x = s->width - 4 - w;
    if (y + h > s->height - 4) y = s->height - 4 - h;
    if (x < 4) x = 4;
    if (y < 4) y = 4;
    return gfx_rect_make(x, y, w, h);
}

static void draw_menu(struct gfx_surface *s)
{
    struct gfx_rect r = ui_menu_rect();
    look_menu(s, r);
    hit_add(r, HIT_BAR, CMD_NONE, -1);
    int32_t y = r.y + LOOK_MENU_PAD;
    for (int i = 0; i < app.menu_count; i++) {
        const struct menu_item *m = &app.menu[i];
        if (m->separator) {
            look_menu_separator(s, r.x, y, r.w);
            y += LOOK_MENU_SEPARATOR;
            continue;
        }
        struct gfx_rect row = gfx_rect_make(r.x, y, r.w, LOOK_MENU_ROW);
        unsigned flags = (m->enabled ? 0 : LOOK_OFF) | (m->checked ? LOOK_ON : 0) |
                         (m->enabled && hovered(HIT_MENU_ITEM, CMD_NONE, i) ? LOOK_HOT : 0);
        look_menu_item(s, row, m->label, m->shortcut, flags);
        hit_add(row, HIT_MENU_ITEM, CMD_NONE, i);
        y += LOOK_MENU_ROW;
    }
}

static void draw_dialog(struct gfx_surface *s)
{
    struct gfx_surface *win = surface();
    look_dim(s, gfx_surface_rect(win));
    hit_add(gfx_surface_rect(win), HIT_BAR, CMD_NONE, -1);
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    int32_t w = win->width - 40 < 440 ? win->width - 40 : 440;
    int32_t text_h = gfx_text_wrapped_height(f, app.dialog_text, w - 44);
    int32_t h = 60 + text_h + 24 + LOOK_BUTTON_H + 20;
    struct gfx_rect box = gfx_rect_make((win->width - w) / 2, (win->height - h) / 2, w, h);
    int32_t y = look_dialog(s, box, app.dialog_title);
    gfx_draw_text_wrapped(s, f, gfx_rect_make(box.x + 22, y + 4, w - 44, text_h + 4),
                          app.dialog_text, GFX_ALIGN_LEFT, LOOK_TEXT_2);
    int32_t by = box.y + box.h - 20 - LOOK_BUTTON_H, bx = box.x + box.w - 22;
    if (app.dialog == DIALOG_DELETE) {
        int32_t cw = look_button_width("Cancel");
        struct gfx_rect cancel = gfx_rect_make(bx - cw, by, cw, LOOK_BUTTON_H);
        look_button(s, cancel, "Cancel", LOOK_BUTTON_NORMAL,
                    app.hover.kind == HIT_DIALOG_CANCEL ? LOOK_HOT : 0);
        hit_add(cancel, HIT_DIALOG_CANCEL, CMD_NONE, 0);
        bx -= cw + 10;
        const char *label = action_trash_available() ? "Move to Trash" : "Delete";
        int32_t dw = look_button_width(label);
        struct gfx_rect ok = gfx_rect_make(bx - dw, by, dw, LOOK_BUTTON_H);
        look_button(s, ok, label, LOOK_BUTTON_DANGER,
                    LOOK_FOCUS | (app.hover.kind == HIT_DIALOG_OK ? LOOK_HOT : 0));
        hit_add(ok, HIT_DIALOG_OK, CMD_NONE, 0);
    } else {
        int32_t ow = look_button_width("OK");
        struct gfx_rect ok = gfx_rect_make(bx - ow, by, ow, LOOK_BUTTON_H);
        look_button(s, ok, "OK", LOOK_BUTTON_PRIMARY,
                    app.hover.kind == HIT_DIALOG_OK ? LOOK_HOT : 0);
        hit_add(ok, HIT_DIALOG_OK, CMD_NONE, 0);
    }
}

static void draw_toast(struct gfx_surface *s, struct gfx_rect area)
{
    if (app.toast[0] == '\0' || uptime_ms() >= app.toast_until)
        return;
    const struct gfx_font *f = look_font(LOOK_FONT_NORMAL);
    int32_t max = area.w - 60 > 600 ? 600 : area.w - 60;
    int32_t tw = gfx_text_width(f, app.toast) + 40;
    int32_t w = tw < max ? tw : max;
    int32_t h = gfx_text_wrapped_height(f, app.toast, w - 40) + 18;
    struct gfx_rect r = gfx_rect_make(area.x + (area.w - w) / 2, area.y + area.h - h - 70, w, h);
    gfx_fill_round_rect(s, r, 10, gfx_rgba(0x30, 0x30, 0x30, 0xF2));
    if (app.toast_error)
        gfx_fill_rect(s, gfx_rect_make(r.x + 8, r.y + 8, 3, r.h - 16), LOOK_DANGER);
    gfx_draw_text_wrapped(s, f, gfx_rect_make(r.x + 20, r.y + 9, w - 40, h), app.toast,
                          GFX_ALIGN_CENTER, LOOK_TEXT);
}

/* ------------------------------------------------------------- frame -- */

static bool ensure_layer(int32_t w, int32_t h)
{
    if (app.layer.pixels != NULL && app.layer.width == w && app.layer.height == h)
        return true;
    gfx_surface_free(&app.layer);
    app.layer_valid = false;
    return gfx_surface_alloc(&app.layer, w, h) == 0;
}

void ui_draw(void)
{
    struct gfx_surface *s = surface();
    app.hit_count = 0;
    gfx_reset_clip(s);
    if (app.mode == MODE_GRID) {
        draw_grid(s);
        draw_grid_bar(s);
        draw_toast(s, ui_grid_area());
    } else {
        struct gfx_rect area = ui_picture_area();
        enum render_quality q = app.rough || !prefs.smooth ? RENDER_FAST : RENDER_SMOOTH;
        if (ensure_layer(area.w, area.h)) {
            if (!app.layer_valid) {
                draw_picture_layer(&app.layer, gfx_rect_make(0, 0, area.w, area.h), q);
                app.layer_valid = true;
            }
            gfx_blit(s, area.x, area.y, &app.layer, gfx_surface_rect(&app.layer));
        } else {
            draw_picture_layer(s, area, q);
        }
        hit_add(area, HIT_PICTURE, CMD_NONE, 0);
        draw_loading(s, area);
        if (strip_shown())
            draw_filmstrip(s);
        if (pane_shown())
            draw_info_pane(s);
        if (ui_chrome_visible() && !app.immersive && !app.slideshow) {
            draw_arrows(s, area);
            draw_photo_bar(s, area);
        }
        draw_toast(s, area);
    }
    if (app.menu_open)
        draw_menu(s);
    if (app.dialog != DIALOG_NONE)
        draw_dialog(s);
    if (app.target == NULL)
        wm_window_present(app.window, NULL, 0);
}

void ui_free(void)
{
    gfx_surface_free(&app.layer);
}
