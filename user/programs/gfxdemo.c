/*
 * gfxdemo - a tour of the graphics system: a desktop to play with.
 *
 *   gfxdemo
 *
 * Takes over the screen, keyboard and mouse and shows a wallpaper (from
 * /res), desktop icons and three windows - with soft shadows, rounded
 * corners, smooth text, smooth shapes and an animation. Windows can be
 * dragged by their title bars (or moved with the arrow keys; Tab picks
 * the window), raised by clicking, and closed with their red button.
 *
 *   Esc       quit                 Tab      next window
 *   arrows    move window (Shift: faster)
 *   F12       save a screenshot (/disk/screenshot.bmp, or /tmp)
 *   R         bring closed windows back
 *
 * HOW IT DRAWS: DAMAGE, NOT FRAMES
 * The program keeps a picture of the whole screen (the "frame") in its
 * memory. When something changes - the pointer moves, a window is
 * dragged, the animation ticks - it notes the rectangles that changed
 * (damage, gfx/damage.h), redraws ONLY those, with drawing clipped to
 * each, and asks the kernel to copy only those to the screen. Moving the
 * pointer redraws two small squares, not two million pixels. The "Stats"
 * window shows how much is actually redrawn: usually a few percent.
 *
 * The scene is always drawn the same way, back to front: wallpaper,
 * icons, windows from the bottom one up, the pointer. Drawing that
 * whole list for a small damaged rectangle is cheap, because everything
 * outside the clip is skipped before any pixel is touched.
 */
#include "learnos.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/damage.h"
#include "gfx/system.h"

/* ------------------------------------------------------------ look -- */

#define TITLE_HEIGHT   34
#define CORNER         10
#define SHADOW_BLUR    24
#define SHADOW_DROP    8       /* the shadow sits a little lower: light from above */
#define CLOSE_RADIUS   7
#define ANIMATION_MS   33      /* about 30 animation steps per second */

#define COLOR_WINDOW        gfx_rgb(250, 251, 253)
#define COLOR_TITLE         gfx_rgb(234, 237, 243)
#define COLOR_TITLE_ACTIVE  gfx_rgb(222, 229, 244)
#define COLOR_TEXT          gfx_rgb(28, 31, 38)
#define COLOR_TEXT_DIM      gfx_rgb(98, 106, 120)
#define COLOR_ACCENT        gfx_rgb(52, 108, 240)

/* ---------------------------------------------------------- windows -- */

enum window_kind { WINDOW_TEXT, WINDOW_SHAPES, WINDOW_STATS, WINDOW_COUNT };

struct window {
    enum window_kind kind;
    const char *title;
    struct gfx_rect rect;       /* the whole window, title bar included */
    bool visible;
};

static struct window windows[WINDOW_COUNT];
/* Drawing order, bottom to top: z[WINDOW_COUNT - 1] is in front. */
static int z[WINDOW_COUNT];

/* ---------------------------------------------------------- desktop -- */

struct icon {
    const char *file;           /* in /res                 */
    const char *label;
    struct gfx_surface image;   /* empty if it didn't load */
};

static struct icon icons[] = {
    { "folder.bmp", "Documents", { 0 } },
    { "file.bmp", "notes.txt", { 0 } },
    { "image.bmp", "wallpaper.bmp", { 0 } },
    { "app.bmp", "Terminal", { 0 } },
    { "disk.bmp", "Disk", { 0 } },
};
#define ICON_COUNT (sizeof icons / sizeof icons[0])
#define ICON_CELL_W 96
#define ICON_CELL_H 84

/* ----------------------------------------------------------- state -- */

static struct gfx_display display;
static struct gfx_surface wallpaper;        /* screen-sized, prepared once */
static struct gfx_surface cursor;           /* the arrow, with transparency */
static int32_t pointer_x, pointer_y;
static bool have_pointer;
static int dragging = -1;                   /* window index, or -1 */
static int32_t drag_dx, drag_dy;            /* pointer - window corner */
static int hover_close = -1;                /* window whose close button is under the pointer */

static uint32_t animation_step;
static uint64_t frames, presented_pixels, last_frame_ms;
static char message[96];                    /* a short notice in the Stats window */
static uint64_t message_until;

static const struct gfx_font *font_body, *font_small, *font_bold, *font_title,
    *font_big, *font_huge, *font_mono;

/* ------------------------------------------------------------ geometry -- */

/* Everything a window draws, shadow included. */
static struct gfx_rect window_bounds(const struct window *w)
{
    struct gfx_rect r = gfx_rect_inset(w->rect, SHADOW_BLUR + 1);
    r.h += SHADOW_DROP;
    return r;
}

static struct gfx_rect content_rect(const struct window *w)
{
    return gfx_rect_make(w->rect.x, w->rect.y + TITLE_HEIGHT, w->rect.w,
                         w->rect.h - TITLE_HEIGHT);
}

static void close_center(const struct window *w, int32_t *x, int32_t *y)
{
    *x = w->rect.x + w->rect.w - 22;
    *y = w->rect.y + TITLE_HEIGHT / 2;
}

static bool on_close_button(const struct window *w, int32_t x, int32_t y)
{
    int32_t cx, cy;
    close_center(w, &cx, &cy);
    int32_t dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= (CLOSE_RADIUS + 3) * (CLOSE_RADIUS + 3);
}

/* Where the animation is drawn (screen coordinates). */
static struct gfx_rect animation_rect(void)
{
    const struct window *w = &windows[WINDOW_SHAPES];
    struct gfx_rect c = content_rect(w);
    return gfx_rect_make(c.x + c.w - 150, c.y + 16, 134, 134);
}

static struct gfx_rect stats_rect(void)
{
    struct gfx_rect c = content_rect(&windows[WINDOW_STATS]);
    return gfx_rect_make(c.x, c.y, c.w, c.h);
}

static struct gfx_rect cursor_rect(void)
{
    return gfx_rect_make(pointer_x - 1, pointer_y - 1, cursor.width + 2, cursor.height + 2);
}

/* The topmost visible window at (x, y), or -1. */
static int window_at(int32_t x, int32_t y)
{
    for (int i = WINDOW_COUNT - 1; i >= 0; i--) {
        const struct window *w = &windows[z[i]];
        if (w->visible && gfx_rect_contains(w->rect, x, y))
            return z[i];
    }
    return -1;
}

static bool is_front(int index)
{
    return z[WINDOW_COUNT - 1] == index;
}

static void raise(int index)
{
    int at = 0;
    while (at < WINDOW_COUNT && z[at] != index)
        at++;
    for (; at < WINDOW_COUNT - 1; at++)
        z[at] = z[at + 1];
    z[WINDOW_COUNT - 1] = index;
}

static void damage(struct gfx_rect r)
{
    gfx_damage_add(&display.damage, r);
}

/* --------------------------------------------------- window contents -- */

static void draw_text_window(struct gfx_surface *c)
{
    int32_t x = 20, y = 16;
    gfx_draw_text(c, font_huge, x, y, "Smooth text", COLOR_TEXT);
    y += font_huge->line_height + 4;
    gfx_draw_text(c, font_big, x, y, "Proportional, anti-aliased fonts", COLOR_ACCENT);
    y += font_big->line_height + 10;
    static const int sizes[] = { 11, 13, 16 };
    for (int i = 0; i < 3; i++) {
        const struct gfx_font *f = gfx_font_get(GFX_FONT_SANS, sizes[i]);
        char line[96];
        snprintf(line, sizeof line, "%d px: The quick brown fox jumps over the lazy dog",
                 sizes[i]);
        gfx_draw_text_fit(c, f, x, y, line, c->width - 2 * x, COLOR_TEXT);
        y += f->line_height + 4;
    }
    gfx_draw_text(c, font_bold, x, y, "Bold: Ærøskøbing café — naïve “quotes” … €12,50",
                  COLOR_TEXT);
    y += font_bold->line_height + 4;
    gfx_draw_text(c, font_mono, x, y, "mono: for (int i = 0; i < n; i++) ┌─┐", gfx_rgb(20, 120, 60));
    y += font_mono->line_height + 10;
    gfx_draw_hline(c, x, y, c->width - 2 * x, gfx_rgb(222, 226, 234));
    y += 10;
    gfx_draw_text_wrapped(c, font_body,
                          gfx_rect_make(x, y, c->width - 2 * x, c->height - y - 10),
                          "Every letter was drawn ahead of time by FreeType and stored as "
                          "a coverage mask with 16 levels. Text is laid out with fractional "
                          "advances, wrapped at spaces and hyphens, and cut with an ellipsis "
                          "when a column is too narrow - like this very-long-file-name.bmp.",
                          GFX_ALIGN_LEFT, COLOR_TEXT_DIM);
}

static void draw_animation(struct gfx_surface *s, struct gfx_rect r)
{
    float cx = (float)r.x + (float)r.w / 2, cy = (float)r.y + (float)r.h / 2;
    float radius = (float)r.w / 2 - 6;
    gfx_fill_circle(s, cx, cy, radius, gfx_rgb(240, 243, 250));
    gfx_draw_circle(s, cx, cy, radius, 2, gfx_rgb(190, 198, 214));
    /* The tick marks. */
    for (int i = 0; i < 12; i++) {
        float a = (float)i * 0.5235988f;
        float sx = gfx_sin(a), cs = gfx_cos(a);
        gfx_draw_line_smooth(s, cx + sx * (radius - 10), cy - cs * (radius - 10),
                             cx + sx * (radius - 4), cy - cs * (radius - 4),
                             i % 3 == 0 ? 2.5f : 1.2f, gfx_rgb(110, 118, 134));
    }
    /* A sweeping hand and an orbiting dot. */
    float a = (float)animation_step * 0.06f;
    float hx = gfx_sin(a), hy = -gfx_cos(a);
    gfx_draw_line_smooth(s, cx, cy, cx + hx * (radius - 14), cy + hy * (radius - 14), 3,
                         COLOR_ACCENT);
    gfx_fill_circle(s, cx, cy, 5, COLOR_ACCENT);
    float b = -(float)animation_step * 0.11f;
    gfx_fill_circle(s, cx + gfx_cos(b) * (radius - 26), cy + gfx_sin(b) * (radius - 26),
                    6, gfx_rgba(240, 70, 90, 220));
}

static void draw_shapes_window(struct gfx_surface *c, struct gfx_rect content)
{
    /* A starburst of smooth lines, thin to thick. */
    float cx = 90, cy = 90;
    for (int i = 0; i < 16; i++) {
        float a = (float)i * 0.3926991f;
        gfx_draw_line_smooth(c, cx, cy, cx + 70 * gfx_cos(a), cy + 70 * gfx_sin(a),
                             0.6f + (float)i * 0.25f,
                             gfx_mix(gfx_rgb(52, 108, 240), gfx_rgb(240, 70, 140),
                                     (uint32_t)i * 17));
    }
    /* Overlapping transparent circles: colours mix where they overlap. */
    gfx_fill_circle(c, 215, 70, 38, gfx_rgba(255, 70, 70, 170));
    gfx_fill_circle(c, 250, 100, 38, gfx_rgba(60, 200, 90, 170));
    gfx_fill_circle(c, 205, 115, 38, gfx_rgba(60, 120, 255, 170));
    /* Rounded rectangles, a ring, a gradient, crisp lines. */
    gfx_fill_round_rect(c, gfx_rect_make(20, 190, 120, 40), 20, COLOR_ACCENT);
    gfx_draw_text_in(c, font_bold, gfx_rect_make(20, 190, 120, 40), "Button", GFX_ALIGN_CENTER,
                     gfx_rgb(255, 255, 255));
    gfx_draw_round_rect(c, gfx_rect_make(156, 190, 120, 40), 8, 2, COLOR_ACCENT);
    gfx_draw_text_in(c, font_bold, gfx_rect_make(156, 190, 120, 40), "Outline",
                     GFX_ALIGN_CENTER, COLOR_ACCENT);
    gfx_fill_gradient(c, gfx_rect_make(20, 246, c->width - 40, 18), gfx_rgb(255, 120, 60),
                      gfx_rgb(120, 60, 255), GFX_HORIZONTAL);
    /* A wave of smooth line segments, and a crisp 1-pixel frame round it. */
    int32_t wave_w = c->width - 40;
    float px = 20, py = 288;
    for (int32_t x = 4; x <= wave_w; x += 4) {
        float nx = 20 + (float)x, ny = 288 + 10 * gfx_sin((float)x * 0.035f);
        gfx_draw_line_smooth(c, px, py, nx, ny, 2, gfx_rgb(40, 150, 120));
        px = nx;
        py = ny;
    }
    gfx_draw_rect(c, gfx_rect_make(20, 274, wave_w, 29), 1, gfx_rgb(214, 219, 228));
    /* The animation lives in screen coordinates: convert. */
    struct gfx_rect a = animation_rect();
    draw_animation(c, gfx_rect_make(a.x - content.x, a.y - content.y, a.w, a.h));
}

static void draw_stats_window(struct gfx_surface *c)
{
    char line[128];
    int32_t x = 18, y = 14;
    uint64_t screen = (uint64_t)display.frame.width * (uint64_t)display.frame.height;
    snprintf(line, sizeof line, "Screen %d x %d, %lu KB per full frame",
             display.frame.width, display.frame.height, (unsigned long)(screen * 4 / 1024));
    gfx_draw_text(c, font_body, x, y, line, COLOR_TEXT);
    y += font_body->line_height + 6;
    uint64_t average = frames > 0 ? presented_pixels / frames : 0;
    uint64_t percent_x10 = screen > 0 ? average * 1000 / screen : 0;
    snprintf(line, sizeof line, "Frames: %lu   redrawn per frame: %lu.%lu%%",
             (unsigned long)frames, (unsigned long)(percent_x10 / 10),
             (unsigned long)(percent_x10 % 10));
    gfx_draw_text(c, font_body, x, y, line, COLOR_TEXT);
    y += font_body->line_height + 6;
    snprintf(line, sizeof line, "Last frame: %lu ms to draw and present",
             (unsigned long)last_frame_ms);
    gfx_draw_text(c, font_body, x, y, line, COLOR_TEXT);
    y += font_body->line_height + 12;
    static const char *const help[] = {
        "Drag a window by its title bar, click to raise it.",
        "Tab: next window   Arrows: move it (Shift: faster)",
        "F12: screenshot   R: reopen windows   Esc: quit",
    };
    for (size_t i = 0; i < 3; i++) {
        gfx_draw_text_fit(c, font_small, x, y, help[i], c->width - 2 * x, COLOR_TEXT_DIM);
        y += font_small->line_height + 3;
    }
    if (message[0] != '\0' && uptime_ms() < message_until) {
        struct gfx_rect box = gfx_rect_make(x - 6, c->height - 40, c->width - 2 * x + 12, 28);
        gfx_fill_round_rect(c, box, 8, gfx_rgb(226, 245, 232));
        gfx_draw_text_in(c, font_body, gfx_rect_inset(box, -10), message, GFX_ALIGN_LEFT,
                         gfx_rgb(20, 110, 50));
    }
}

/* ------------------------------------------------------------ the scene -- */

static void draw_window(struct gfx_surface *s, int index)
{
    const struct window *w = &windows[index];
    bool front = is_front(index);
    struct gfx_rect r = w->rect;

    /* Nothing of it in the clip: skip the whole thing. */
    if (!gfx_rect_overlaps(window_bounds(w), s->clip))
        return;

    struct gfx_rect shadow = r;
    shadow.y += SHADOW_DROP;
    gfx_draw_shadow(s, shadow, CORNER, SHADOW_BLUR, gfx_rgba(0, 0, 0, front ? 120 : 70));
    gfx_fill_round_rect(s, r, CORNER, COLOR_WINDOW);

    /* The title bar: the same rounded shape, clipped to its top part. */
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, gfx_rect_make(r.x, r.y, r.w, TITLE_HEIGHT));
    gfx_fill_round_rect(s, r, CORNER, front ? COLOR_TITLE_ACTIVE : COLOR_TITLE);
    s->clip = saved;
    gfx_draw_hline(s, r.x, r.y + TITLE_HEIGHT - 1, r.w, gfx_rgb(214, 219, 228));
    gfx_draw_text_in(s, font_title, gfx_rect_make(r.x + 40, r.y, r.w - 80, TITLE_HEIGHT),
                     w->title, GFX_ALIGN_CENTER, front ? COLOR_TEXT : COLOR_TEXT_DIM);

    int32_t cx, cy;
    close_center(w, &cx, &cy);
    gfx_fill_circle(s, (float)cx, (float)cy, CLOSE_RADIUS,
                    front || hover_close == index ? gfx_rgb(255, 95, 86) : gfx_rgb(200, 204, 212));
    if (hover_close == index) {
        float k = 3.2f;
        gfx_draw_line_smooth(s, (float)cx - k, (float)cy - k, (float)cx + k, (float)cy + k,
                             1.6f, gfx_rgb(120, 20, 20));
        gfx_draw_line_smooth(s, (float)cx - k, (float)cy + k, (float)cx + k, (float)cy - k,
                             1.6f, gfx_rgb(120, 20, 20));
    }
    gfx_draw_round_rect(s, r, CORNER, 1, gfx_rgba(0, 0, 0, front ? 70 : 45));

    /* The contents, in the window's own coordinates, clipped to it. */
    struct gfx_rect content = content_rect(w);
    struct gfx_surface c;
    gfx_surface_sub(s, gfx_rect_make(content.x + 1, content.y, content.w - 2, content.h - CORNER),
                    &c);
    if (gfx_rect_empty(c.clip))
        return;
    content.x += 1;
    switch (w->kind) {
    case WINDOW_TEXT:   draw_text_window(&c); break;
    case WINDOW_SHAPES: draw_shapes_window(&c, content); break;
    case WINDOW_STATS:  draw_stats_window(&c); break;
    default: break;
    }
}

static void draw_icons(struct gfx_surface *s)
{
    for (size_t i = 0; i < ICON_COUNT; i++) {
        struct gfx_rect cell = gfx_rect_make(16, 20 + (int32_t)i * ICON_CELL_H, ICON_CELL_W,
                                             ICON_CELL_H);
        if (!gfx_rect_overlaps(cell, s->clip))
            continue;
        const struct gfx_surface *img = &icons[i].image;
        if (img->pixels != NULL)
            gfx_blend(s, cell.x + (ICON_CELL_W - img->width) / 2, cell.y, img,
                      gfx_surface_rect(img), 255);
        struct gfx_rect label = gfx_rect_make(cell.x, cell.y + 52, cell.w, font_small->line_height);
        /* A soft dark copy under the label keeps it readable on any wallpaper. */
        struct gfx_rect under = label;
        under.x += 1;
        under.y += 1;
        gfx_draw_text_in(s, font_small, under, icons[i].label, GFX_ALIGN_CENTER,
                         gfx_rgba(0, 0, 0, 170));
        gfx_draw_text_in(s, font_small, label, icons[i].label, GFX_ALIGN_CENTER,
                         gfx_rgb(255, 255, 255));
    }
}

/* Draw everything inside s->clip. */
static void draw_scene(struct gfx_surface *s)
{
    gfx_blit(s, 0, 0, &wallpaper, gfx_surface_rect(&wallpaper));
    draw_icons(s);
    for (int i = 0; i < WINDOW_COUNT; i++)
        if (windows[z[i]].visible)
            draw_window(s, z[i]);
    if (have_pointer)
        gfx_blend(s, pointer_x, pointer_y, &cursor, gfx_surface_rect(&cursor), 255);
}

/* Redraw the damaged parts and show them. */
static int render(void)
{
    if (gfx_damage_empty(&display.damage))
        return 0;
    uint64_t start = uptime_ms();
    struct gfx_surface *s = &display.frame;
    for (uint32_t i = 0; i < display.damage.count; i++) {
        s->clip = display.damage.rects[i];
        draw_scene(s);
    }
    gfx_reset_clip(s);
    uint64_t area = gfx_damage_area(&display.damage);
    int result = gfx_display_present(&display);
    frames++;
    presented_pixels += area;
    last_frame_ms = uptime_ms() - start;
    return result;
}

/* ------------------------------------------------------------- setup -- */

/* The arrow pointer: a polygon, filled white with a dark outline, drawn
 * smoothly into a small transparent surface once. */
static int make_cursor(void)
{
    int r = gfx_surface_alloc(&cursor, 15, 23);
    if (r < 0)
        return r;
    static const float shape[][2] = {
        { 1, 1 }, { 1, 18 }, { 5, 14 }, { 8.5f, 21 }, { 11, 20 }, { 7.5f, 13 }, { 13, 13 },
    };
    const int n = sizeof shape / sizeof shape[0];
    /* Fill: 4x4 samples per pixel, inside test by the even-odd rule. */
    static uint8_t mask[23 * 15];
    for (int y = 0; y < 23; y++)
        for (int x = 0; x < 15; x++) {
            int inside = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    float px = (float)x + ((float)sx + 0.5f) / 4, py = (float)y + ((float)sy + 0.5f) / 4;
                    bool in = false;
                    for (int i = 0, j = n - 1; i < n; j = i++) {
                        float xi = shape[i][0], yi = shape[i][1], xj = shape[j][0], yj = shape[j][1];
                        if ((yi > py) != (yj > py) &&
                            px < (xj - xi) * (py - yi) / (yj - yi) + xi)
                            in = !in;
                    }
                    inside += in;
                }
            mask[y * 15 + x] = (uint8_t)(inside * 255 / 16);
        }
    gfx_fill_mask(&cursor, 0, 0, mask, 15, 23, 15, gfx_rgb(255, 255, 255));
    for (int i = 0, j = n - 1; i < n; j = i++)
        gfx_draw_line_smooth(&cursor, shape[j][0], shape[j][1], shape[i][0], shape[i][1], 1.1f,
                             gfx_rgb(20, 22, 28));
    return 0;
}

/* The wallpaper, stretched smoothly to the screen once (or a gradient). */
static int make_wallpaper(void)
{
    int r = gfx_surface_alloc(&wallpaper, display.frame.width, display.frame.height);
    if (r < 0)
        return r;
    struct gfx_surface image;
    const char *detail = NULL;
    if (gfx_image_load("/res/wallpaper.bmp", &image, &detail) == 0) {
        gfx_blit_scaled(&wallpaper, gfx_surface_rect(&wallpaper), &image,
                        gfx_surface_rect(&image), GFX_SCALE_SMOOTH);
        gfx_surface_free(&image);
    } else {
        gfx_fill_gradient(&wallpaper, gfx_surface_rect(&wallpaper), gfx_rgb(24, 40, 84),
                          gfx_rgb(80, 40, 110), GFX_VERTICAL);
    }
    return 0;
}

static void place_windows(int32_t width, int32_t height)
{
    /* Sized for 1024x768 and up, shrunk to fit smaller screens. */
    int32_t left = ICON_CELL_W + 40;
    int32_t avail = width - left - 20;
    windows[WINDOW_TEXT] = (struct window){
        WINDOW_TEXT, "Typography", gfx_rect_make(left, 40, avail < 560 ? avail : 560, 370), true };
    windows[WINDOW_SHAPES] = (struct window){
        WINDOW_SHAPES, "Shapes", gfx_rect_make(width - 480 > left + 60 ? width - 480 : left + 60,
                                               height > 700 ? 230 : 120, 440, 360), true };
    windows[WINDOW_STATS] = (struct window){
        WINDOW_STATS, "Stats", gfx_rect_make(left + 40, height - 270 > 300 ? height - 270 : 300,
                                             420, 230), true };
    for (int i = 0; i < WINDOW_COUNT; i++) {
        struct window *w = &windows[i];
        if (w->rect.x + w->rect.w > width - 8)
            w->rect.w = width - 8 - w->rect.x;
        if (w->rect.y + w->rect.h > height - 8)
            w->rect.y = height - 8 - w->rect.h;
        if (w->rect.y < 8)
            w->rect.y = 8;
        z[i] = i;
    }
}

/* -------------------------------------------------------------- input -- */

static void move_window(int index, int32_t x, int32_t y)
{
    struct window *w = &windows[index];
    /* Keep the title bar on the screen, so the window can always be
     * grabbed again. */
    int32_t width = display.frame.width, height = display.frame.height;
    if (x > width - 60) x = width - 60;
    if (x < 60 - w->rect.w) x = 60 - w->rect.w;
    if (y > height - TITLE_HEIGHT) y = height - TITLE_HEIGHT;
    if (y < 0) y = 0;
    if (x == w->rect.x && y == w->rect.y)
        return;
    damage(window_bounds(w));
    w->rect.x = x;
    w->rect.y = y;
    damage(window_bounds(w));
}

static void focus_next(void)
{
    for (int tries = 0; tries < WINDOW_COUNT; tries++) {
        int next = z[0];                    /* the bottom one comes up */
        raise(next);
        if (windows[next].visible) {
            damage(window_bounds(&windows[next]));
            return;
        }
    }
}

static void screenshot(void)
{
    struct file_info info;
    const char *path = file_stat("/disk", &info) == 0 ? "/disk/screenshot.bmp"
                                                       : "/tmp/screenshot.bmp";
    int r = gfx_image_save(path, &display.frame, gfx_surface_rect(&display.frame), false);
    if (r == 0)
        snprintf(message, sizeof message, "Saved %s", path);
    else
        snprintf(message, sizeof message, "Screenshot failed: %s", error_name(-r));
    message_until = uptime_ms() + 4000;
    damage(stats_rect());
}

/* Handle one event; false = quit. */
static bool handle_event(const struct input_event *e)
{
    if (e->type == INPUT_EVENT_KEY) {
        if (e->action == KEY_ACTION_RELEASE)
            return true;
        int front = z[WINDOW_COUNT - 1];
        int32_t step = (e->modifiers & MOD_SHIFT) ? 50 : 10;
        switch (e->key) {
        case KEY_ESCAPE:
            return false;
        case KEY_TAB:
            focus_next();
            break;
        case KEY_F12:
            screenshot();
            break;
        case KEY_R:
            for (int i = 0; i < WINDOW_COUNT; i++)
                if (!windows[i].visible) {
                    windows[i].visible = true;
                    damage(window_bounds(&windows[i]));
                }
            break;
        case KEY_LEFT:
        case KEY_RIGHT:
        case KEY_UP:
        case KEY_DOWN:
            if (windows[front].visible)
                move_window(front,
                            windows[front].rect.x + (e->key == KEY_LEFT ? -step
                                                     : e->key == KEY_RIGHT ? step : 0),
                            windows[front].rect.y + (e->key == KEY_UP ? -step
                                                     : e->key == KEY_DOWN ? step : 0));
            break;
        default:
            break;
        }
        return true;
    }
    if (e->type != INPUT_EVENT_POINTER)
        return true;

    /* The pointer moved: damage where it was and where it is. */
    if (have_pointer)
        damage(cursor_rect());
    pointer_x = e->x;
    pointer_y = e->y;
    have_pointer = true;
    damage(cursor_rect());

    if (dragging >= 0) {
        if (e->buttons & BUTTON_LEFT)
            move_window(dragging, pointer_x - drag_dx, pointer_y - drag_dy);
        else
            dragging = -1;
    }

    int under = window_at(pointer_x, pointer_y);
    int hover = under >= 0 && on_close_button(&windows[under], pointer_x, pointer_y) ? under : -1;
    if (hover != hover_close) {
        if (hover_close >= 0)
            damage(windows[hover_close].rect);
        if (hover >= 0)
            damage(windows[hover].rect);
        hover_close = hover;
    }

    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT) && under >= 0) {
        struct window *w = &windows[under];
        if (hover == under) {
            w->visible = false;                 /* closed */
            hover_close = -1;
            damage(window_bounds(w));
            return true;
        }
        if (!is_front(under)) {
            raise(under);
            damage(window_bounds(w));
            for (int i = 0; i < WINDOW_COUNT; i++)   /* the others' title colours */
                if (i != under && windows[i].visible)
                    damage(gfx_rect_make(windows[i].rect.x, windows[i].rect.y,
                                         windows[i].rect.w, TITLE_HEIGHT));
        }
        if (pointer_y < w->rect.y + TITLE_HEIGHT) {
            dragging = under;
            drag_dx = pointer_x - w->rect.x;
            drag_dy = pointer_y - w->rect.y;
        }
    }
    return true;
}

/* -------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    font_body = gfx_font_get(GFX_FONT_SANS, 13);
    font_small = gfx_font_get(GFX_FONT_SANS, 11);
    font_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    font_title = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    font_big = gfx_font_get(GFX_FONT_SANS, 16);
    font_huge = gfx_font_get(GFX_FONT_SANS_BOLD, 28);
    font_mono = gfx_font_get(GFX_FONT_MONO, 14);

    int r = gfx_display_open(&display);
    if (r < 0) {
        printf("gfxdemo: can't use the screen: %s\n", error_name(-r));
        return 1;
    }
    int input = input_open();
    if (input < 0) {
        gfx_display_close(&display);
        printf("gfxdemo: can't use the keyboard and mouse: %s\n", error_name(-input));
        return 1;
    }
    if (make_wallpaper() < 0 || make_cursor() < 0) {
        handle_close(input);
        gfx_display_close(&display);
        printf("gfxdemo: out of memory\n");
        return 1;
    }
    for (size_t i = 0; i < ICON_COUNT; i++) {
        char path[64];
        snprintf(path, sizeof path, "/res/%s", icons[i].file);
        gfx_image_load(path, &icons[i].image, NULL);    /* missing: just no picture */
    }
    place_windows(display.frame.width, display.frame.height);

    struct input_state state;
    if (input_state(&state) == 0 && (state.devices & INPUT_DEVICE_MOUSE)) {
        pointer_x = state.x;
        pointer_y = state.y;
        have_pointer = true;
    }

    /* The first frame: everything (gfx_display_open marked it all). */
    int status = render();
    uint64_t next_step = uptime_ms() + ANIMATION_MS;
    uint64_t next_stats = uptime_ms() + 1000;
    bool running = status == 0;
    while (running) {
        uint64_t now = uptime_ms();
        uint64_t wait = next_step > now ? next_step - now : 0;
        struct input_event events[32];
        long count = input_read(input, events, 32, wait);
        if (count < 0) {
            status = (int)count;            /* -EPIPE: the user took it back */
            break;
        }
        for (long i = 0; i < count && running; i++)
            running = handle_event(&events[i]);
        now = uptime_ms();
        if (now >= next_step) {
            animation_step++;
            if (windows[WINDOW_SHAPES].visible)
                damage(animation_rect());
            next_step = now + ANIMATION_MS;
        }
        if (now >= next_stats) {
            if (windows[WINDOW_STATS].visible)
                damage(stats_rect());
            next_stats = now + 1000;
        }
        int result = render();
        if (result < 0) {
            status = result;
            break;
        }
    }

    handle_close(input);
    gfx_display_close(&display);
    gfx_surface_free(&wallpaper);
    gfx_surface_free(&cursor);
    for (size_t i = 0; i < ICON_COUNT; i++)
        gfx_surface_free(&icons[i].image);
    if (status == -EPIPE) {
        printf("gfxdemo: the screen was taken back (Ctrl+Alt+Backspace)\n");
        return 1;
    }
    printf("gfxdemo: %lu frames, on average %lu pixels redrawn per frame\n",
           (unsigned long)frames, (unsigned long)(frames ? presented_pixels / frames : 0));
    return status < 0 ? 1 : 0;
}
