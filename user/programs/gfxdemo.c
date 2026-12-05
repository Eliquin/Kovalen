/*
 * gfxdemo - the Graphics Demo: a tour of the gfx library, in a window.
 *
 *   gfxdemo
 *
 * Three pages, picked with the tabs at the top (or Tab / Ctrl+Tab, or
 * the keys 1 2 3):
 *
 *   Shapes      smooth lines, see-through circles, rounded rectangles,
 *               gradients - and an animated clock face
 *   Text        the fonts: sizes, bold, mono, accents, wrapping
 *   Drawing     how the window is drawn: what was redrawn, how often,
 *               how long it took
 *
 *   F12        save a picture of the window (/disk/gfxdemo.bmp, or /tmp)
 *   Esc        quit
 *
 * On the desktop it is an ordinary resizable window; from the console it
 * takes the whole screen (the wm library does that, not this program).
 *
 * HOW IT ANIMATES: ONE PICTURE PER REFRESH
 * The clock is drawn on the desktop's FRAME CALLBACK (wm_window_animate,
 * WM_EVENT_FRAME): once for every frame the screen shows, no more and no
 * less, and placed by the TIME that frame will be on the screen
 * (e.frame.next_ns) rather than by counting steps - so the hand turns at
 * the same speed at 60 Hz, at 75 or at 144, and a frame that came late
 * doesn't slow it down.
 *
 * HOW IT DRAWS: ONLY WHAT CHANGED
 * The animation changes a small square. Redrawing and sending the whole
 * window each time would be wasteful, so the program redraws only that
 * square and presents only that rectangle (wm_window_present with one
 * rectangle). The desktop then copies just that square to the screen.
 * The Drawing page shows the numbers: most presents cover a few percent
 * of the window, and how many frames a second arrive.
 *
 * And it STOPS animating when nobody can see it: on another page, or
 * minimized or covered (the desktop then sends no frame callbacks at
 * all) - a hidden window costs nothing.
 */
#include "kovalen.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/system.h"
#include "wm/wm.h"

#define HAND_SPEED     1.8f     /* radians per second                  */
#define DOT_SPEED      -3.3f
#define TABS_HEIGHT    38
#define TAB_W          104
#define CLOCK_SIZE     150

#define COLOR_PAGE     gfx_rgb(250, 251, 253)
#define COLOR_TEXT     gfx_rgb(28, 31, 38)
#define COLOR_TEXT_DIM gfx_rgb(98, 106, 120)
#define COLOR_ACCENT   gfx_rgb(45, 125, 210)
#define COLOR_LINE     gfx_rgb(214, 219, 228)

enum page { PAGE_SHAPES, PAGE_TEXT, PAGE_DRAWING, PAGE_COUNT };
static const char *const page_names[PAGE_COUNT] = { "Shapes", "Text", "Drawing" };

static struct wm_window *window;
static enum page page = PAGE_SHAPES;
static int tab_hover = -1;
static bool visible = true;

static const struct gfx_font *font_body, *font_small, *font_bold, *font_big, *font_huge,
                             *font_mono;

/* Where the animation is: seconds since it started (from the frame
 * callbacks' times). */
static float animation_seconds;
static uint64_t animation_origin_ns;

/* For the Drawing page. */
static uint64_t frames_seen, frames_window_start, frames_window_count;
static uint32_t frames_per_second;
static uint64_t frame_period_ns;
static uint64_t presents, presented_pixels, full_presents, last_draw_us;
static char message[96];
static uint64_t message_until;

/* ------------------------------------------------------------- layout -- */

static struct gfx_surface *surface(void)
{
    return wm_window_surface(window);
}

static struct gfx_rect tab_rect(int i)
{
    return gfx_rect_make(12 + i * (TAB_W + 4), 6, TAB_W, TABS_HEIGHT - 6);
}

static struct gfx_rect page_rect(void)
{
    struct gfx_surface *s = surface();
    return gfx_rect_make(0, TABS_HEIGHT, s->width, s->height - TABS_HEIGHT);
}

/* The animated clock: top right of the Shapes page. */
static struct gfx_rect clock_rect(void)
{
    struct gfx_rect p = page_rect();
    int32_t x = p.w - CLOCK_SIZE - 20;
    if (x < 300)
        x = 300;
    return gfx_rect_make(x, p.y + 20, CLOCK_SIZE, CLOCK_SIZE);
}

/* ------------------------------------------------------------ drawing -- */

static void draw_tabs(struct gfx_surface *s)
{
    struct gfx_rect strip = gfx_rect_make(0, 0, s->width, TABS_HEIGHT);
    gfx_fill_gradient(s, strip, gfx_rgb(0xF4, 0xF7, 0xFB), gfx_rgb(0xDF, 0xE7, 0xF1),
                      GFX_VERTICAL);
    gfx_draw_hline(s, 0, TABS_HEIGHT - 1, s->width, gfx_rgb(0xB8, 0xC4, 0xD4));
    for (int i = 0; i < PAGE_COUNT; i++) {
        struct gfx_rect r = tab_rect(i);
        if (i == (int)page) {
            /* The chosen tab joins the page below it. */
            struct gfx_rect t = gfx_rect_make(r.x, r.y, r.w, r.h + 4);
            gfx_fill_round_rect(s, t, 5, COLOR_PAGE);
            gfx_draw_round_rect(s, t, 5, 1, gfx_rgb(0xB8, 0xC4, 0xD4));
            gfx_fill_rect(s, gfx_rect_make(r.x + 1, TABS_HEIGHT - 1, r.w - 2, 4), COLOR_PAGE);
            gfx_draw_hline(s, r.x + 6, r.y + 1, r.w - 12, COLOR_ACCENT);
        } else if (i == tab_hover) {
            gfx_fill_round_rect(s, gfx_rect_make(r.x, r.y + 2, r.w, r.h - 4), 5,
                                gfx_rgba(255, 255, 255, 0xB0));
        }
        gfx_draw_text_in(s, i == (int)page ? font_bold : font_body, r, page_names[i],
                         GFX_ALIGN_CENTER, COLOR_TEXT);
    }
}

static void draw_clock(struct gfx_surface *s, struct gfx_rect r)
{
    gfx_fill_rect(s, r, COLOR_PAGE);
    float cx = (float)r.x + (float)r.w / 2, cy = (float)r.y + (float)r.h / 2;
    float radius = (float)r.w / 2 - 6;
    gfx_draw_shadow(s, gfx_rect_make(r.x + 6, r.y + 8, r.w - 12, r.h - 12), r.w / 2 - 6, 6,
                    gfx_rgba(0, 0, 0, 0x30));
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
    float a = animation_seconds * HAND_SPEED;
    float hx = gfx_sin(a), hy = -gfx_cos(a);
    gfx_draw_line_smooth(s, cx, cy, cx + hx * (radius - 14), cy + hy * (radius - 14), 3,
                         COLOR_ACCENT);
    gfx_fill_circle(s, cx, cy, 5, COLOR_ACCENT);
    float b = animation_seconds * DOT_SPEED;
    gfx_fill_circle(s, cx + gfx_cos(b) * (radius - 26), cy + gfx_sin(b) * (radius - 26), 6,
                    gfx_rgba(240, 70, 90, 220));
}

static void draw_shapes(struct gfx_surface *s, struct gfx_rect p)
{
    int32_t ox = p.x, oy = p.y;
    /* A starburst of smooth lines, thin to thick. */
    float cx = (float)ox + 100, cy = (float)oy + 100;
    for (int i = 0; i < 16; i++) {
        float a = (float)i * 0.3926991f;
        gfx_draw_line_smooth(s, cx, cy, cx + 75 * gfx_cos(a), cy + 75 * gfx_sin(a),
                             0.6f + (float)i * 0.25f,
                             gfx_mix(gfx_rgb(52, 108, 240), gfx_rgb(240, 70, 140),
                                     (uint32_t)i * 17));
    }
    /* Overlapping see-through circles: colours mix where they overlap. */
    gfx_fill_circle(s, (float)ox + 225, (float)oy + 75, 40, gfx_rgba(255, 70, 70, 170));
    gfx_fill_circle(s, (float)ox + 262, (float)oy + 108, 40, gfx_rgba(60, 200, 90, 170));
    gfx_fill_circle(s, (float)ox + 214, (float)oy + 122, 40, gfx_rgba(60, 120, 255, 170));
    /* Rounded rectangles, an outline, a gradient. */
    gfx_fill_round_rect(s, gfx_rect_make(ox + 24, oy + 200, 120, 40), 20, COLOR_ACCENT);
    gfx_draw_text_in(s, font_bold, gfx_rect_make(ox + 24, oy + 200, 120, 40), "Rounded",
                     GFX_ALIGN_CENTER, gfx_rgb(255, 255, 255));
    gfx_draw_round_rect(s, gfx_rect_make(ox + 160, oy + 200, 120, 40), 8, 2, COLOR_ACCENT);
    gfx_draw_text_in(s, font_bold, gfx_rect_make(ox + 160, oy + 200, 120, 40), "Outline",
                     GFX_ALIGN_CENTER, COLOR_ACCENT);
    int32_t wide = p.w - 48;
    gfx_fill_gradient(s, gfx_rect_make(ox + 24, oy + 258, wide, 18), gfx_rgb(255, 120, 60),
                      gfx_rgb(120, 60, 255), GFX_HORIZONTAL);
    /* A wave of smooth line segments inside a crisp 1-pixel frame. */
    float px = (float)ox + 24, py = (float)oy + 304;
    for (int32_t x = 4; x <= wide; x += 4) {
        float nx = (float)ox + 24 + (float)x, ny = (float)oy + 304 + 10 * gfx_sin((float)x * 0.035f);
        gfx_draw_line_smooth(s, px, py, nx, ny, 2, gfx_rgb(40, 150, 120));
        px = nx;
        py = ny;
    }
    gfx_draw_rect(s, gfx_rect_make(ox + 24, oy + 290, wide, 29), 1, COLOR_LINE);
    /* A soft shadow under a card. */
    struct gfx_rect card = gfx_rect_make(ox + 24, oy + 340, 200, 56);
    if (card.y + card.h < p.y + p.h) {
        gfx_draw_shadow(s, gfx_rect_make(card.x, card.y + 4, card.w, card.h), 8, 14,
                        gfx_rgba(0, 0, 0, 0x50));
        gfx_fill_round_rect(s, card, 8, gfx_rgb(255, 255, 255));
        gfx_draw_text_in(s, font_body, card, "A card with a shadow", GFX_ALIGN_CENTER,
                         COLOR_TEXT);
    }
    draw_clock(s, clock_rect());
}

static void draw_text_page(struct gfx_surface *s, struct gfx_rect p)
{
    int32_t x = p.x + 22, y = p.y + 16, w = p.w - 44;
    gfx_draw_text(s, font_huge, x, y, "Smooth text", COLOR_TEXT);
    y += font_huge->line_height + 4;
    gfx_draw_text(s, font_big, x, y, "Proportional, anti-aliased fonts", COLOR_ACCENT);
    y += font_big->line_height + 10;
    static const int sizes[] = { 11, 13, 16 };
    for (int i = 0; i < 3; i++) {
        const struct gfx_font *f = gfx_font_get(GFX_FONT_SANS, sizes[i]);
        char line[96];
        snprintf(line, sizeof line, "%d px: The quick brown fox jumps over the lazy dog",
                 sizes[i]);
        gfx_draw_text_fit(s, f, x, y, line, w, COLOR_TEXT);
        y += f->line_height + 4;
    }
    gfx_draw_text_fit(s, font_bold, x, y, "Bold: Ærøskøbing café — naïve “quotes” … €12,50",
                      w, COLOR_TEXT);
    y += font_bold->line_height + 4;
    gfx_draw_text_fit(s, font_mono, x, y, "mono: for (int i = 0; i < n; i++) ┌─┐", w,
                      gfx_rgb(20, 120, 60));
    y += font_mono->line_height + 10;
    gfx_draw_hline(s, x, y, w, COLOR_LINE);
    y += 10;
    gfx_draw_text_wrapped(s, font_body, gfx_rect_make(x, y, w, p.y + p.h - y - 10),
                          "Every letter was drawn ahead of time by FreeType and stored as "
                          "a coverage mask with 16 levels. Text is laid out with fractional "
                          "advances, wrapped at spaces and hyphens, and cut with an ellipsis "
                          "when a column is too narrow - like this very-long-file-name.bmp. "
                          "Resize the window: this paragraph wraps again to fit.",
                          GFX_ALIGN_LEFT, COLOR_TEXT_DIM);
}

static void draw_drawing_page(struct gfx_surface *s, struct gfx_rect p)
{
    char line[128];
    int32_t x = p.x + 22, y = p.y + 18, w = p.w - 44;
    uint64_t area = (uint64_t)s->width * (uint64_t)s->height;
    snprintf(line, sizeof line, "This window: %d x %d pixels, %lu KB", s->width, s->height,
             (unsigned long)(area * 4 / 1024));
    gfx_draw_text(s, font_body, x, y, line, COLOR_TEXT);
    y += font_body->line_height + 6;
    uint64_t average = presents > 0 ? presented_pixels / presents : 0;
    uint64_t percent_x10 = area > 0 ? average * 1000 / area : 0;
    snprintf(line, sizeof line, "Presents: %lu (%lu of all of it)   average: %lu.%lu%% of the "
             "window", (unsigned long)presents, (unsigned long)full_presents,
             (unsigned long)(percent_x10 / 10), (unsigned long)(percent_x10 % 10));
    gfx_draw_text_fit(s, font_body, x, y, line, w, COLOR_TEXT);
    y += font_body->line_height + 6;
    snprintf(line, sizeof line, "Last full redraw: %lu.%lu ms", (unsigned long)(last_draw_us / 1000),
             (unsigned long)(last_draw_us % 1000 / 100));
    gfx_draw_text(s, font_body, x, y, line, COLOR_TEXT);
    y += font_body->line_height + 6;
    snprintf(line, sizeof line, "Running %s", wm_standalone()
             ? "alone (no desktop): the window is the screen"
             : "on the desktop");
    gfx_draw_text(s, font_body, x, y, line, COLOR_TEXT);
    y += font_body->line_height + 6;
    uint64_t period_us = frame_period_ns / 1000;
    snprintf(line, sizeof line, "Frame callbacks: %lu, %u a second (the screen: one every "
             "%lu.%02lu ms)", (unsigned long)frames_seen, frames_per_second,
             (unsigned long)(period_us / 1000), (unsigned long)(period_us % 1000 / 10));
    gfx_draw_text_fit(s, font_body, x, y, line, w, COLOR_TEXT);
    y += font_body->line_height + 14;
    gfx_draw_hline(s, x, y, w, COLOR_LINE);
    y += 12;
    gfx_draw_text_wrapped(s, font_body, gfx_rect_make(x, y, w, 120),
                          "The clock on the Shapes page is redrawn once per frame of the "
                          "screen, on the desktop's frame callback, but only its square is "
                          "sent to the desktop - so most presents are a small part of the "
                          "window. On this page, or minimized, nothing is drawn at all.",
                          GFX_ALIGN_LEFT, COLOR_TEXT_DIM);
    y += 96;
    static const char *const help[] = {
        "1 2 3 or Ctrl+Tab: change page",
        "F12: save a picture of this window   Esc: quit",
    };
    for (size_t i = 0; i < 2; i++) {
        gfx_draw_text_fit(s, font_small, x, y, help[i], w, COLOR_TEXT_DIM);
        y += font_small->line_height + 3;
    }
    if (message[0] != '\0' && uptime_ms() < message_until) {
        struct gfx_rect box = gfx_rect_make(x - 6, y + 10, w + 12, 28);
        gfx_fill_round_rect(s, box, 8, gfx_rgb(226, 245, 232));
        gfx_draw_text_in(s, font_body, gfx_rect_inset(box, -10), message, GFX_ALIGN_LEFT,
                         gfx_rgb(20, 110, 50));
    }
}

/* Present rectangles and count them for the Drawing page. */
static void present(const struct gfx_rect *rects, size_t count)
{
    struct gfx_surface *s = surface();
    presents++;
    if (count == 0) {
        full_presents++;
        presented_pixels += (uint64_t)s->width * (uint64_t)s->height;
    }
    for (size_t i = 0; i < count; i++)
        presented_pixels += gfx_rect_area(gfx_rect_intersect(rects[i], gfx_surface_rect(s)));
    wm_window_present(window, rects, count);
}

static void redraw_all(void)
{
    uint64_t start = uptime_ms();
    struct gfx_surface *s = surface();
    gfx_reset_clip(s);
    draw_tabs(s);
    struct gfx_rect p = page_rect();
    gfx_fill_rect(s, p, COLOR_PAGE);
    s->clip = gfx_rect_intersect(gfx_surface_rect(s), p);
    switch (page) {
    case PAGE_SHAPES:  draw_shapes(s, p); break;
    case PAGE_TEXT:    draw_text_page(s, p); break;
    case PAGE_DRAWING: draw_drawing_page(s, p); break;
    default: break;
    }
    gfx_reset_clip(s);
    last_draw_us = (uptime_ms() - start) * 1000;
    present(NULL, 0);
}

/* Animate only while there is something to see move. */
static void update_animation(void)
{
    wm_window_animate(window, visible && page == PAGE_SHAPES);
}

/* A frame callback: the clock as it will be at the next frame (only its
 * square). */
static void animate(const struct wm_frame_info *f)
{
    frames_seen++;
    frame_period_ns = f->period_ns;
    /* Frames a second, counted over each whole second. */
    if (f->time_ns - frames_window_start >= 1000000000ull) {
        frames_per_second = (uint32_t)(frames_seen - frames_window_count);
        frames_window_start = f->time_ns;
        frames_window_count = frames_seen;
    }
    if (animation_origin_ns == 0)
        animation_origin_ns = f->next_ns;
    /* A float of seconds loses precision after hours; wrap at a whole
     * number of turns of both hands (about 10 minutes). */
    uint64_t ns = (f->next_ns - animation_origin_ns) % 600000000000ull;
    animation_seconds = (float)(ns / 1000) / 1000000.0f;
    if (page != PAGE_SHAPES)
        return;
    struct gfx_surface *s = surface();
    struct gfx_rect r = gfx_rect_intersect(clock_rect(), page_rect());
    if (gfx_rect_empty(r))
        return;
    gfx_set_clip(s, r);
    draw_clock(s, clock_rect());
    gfx_reset_clip(s);
    present(&r, 1);
}

/* ------------------------------------------------------------ actions -- */

static void set_page(int p)
{
    p = (p + PAGE_COUNT) % PAGE_COUNT;
    if (p == (int)page)
        return;
    page = (enum page)p;
    redraw_all();
    update_animation();
}

static void save_picture(void)
{
    struct file_info info;
    const char *path = file_stat("/disk", &info) == 0 ? "/disk/gfxdemo.bmp" : "/tmp/gfxdemo.bmp";
    struct gfx_surface *s = surface();
    int r = gfx_image_save(path, s, gfx_surface_rect(s), false);
    if (r == 0)
        snprintf(message, sizeof message, "Saved %s", path);
    else
        snprintf(message, sizeof message, "Couldn't save %s: %s", path, error_name(r));
    message_until = uptime_ms() + 4000;
    page = PAGE_DRAWING;                /* where the message shows */
    redraw_all();
}

static bool on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    switch (e->key) {
    case KEY_ESCAPE:
        return false;
    case KEY_1: set_page(PAGE_SHAPES); break;
    case KEY_2: set_page(PAGE_TEXT); break;
    case KEY_3: set_page(PAGE_DRAWING); break;
    case KEY_TAB:
        if (e->modifiers & MOD_CTRL)
            set_page((int)page + (e->modifiers & MOD_SHIFT ? -1 : 1));
        break;
    case KEY_F12:
        save_picture();
        break;
    default:
        break;
    }
    return true;
}

static void on_pointer(const struct input_event *e)
{
    int hit = -1;
    for (int i = 0; i < PAGE_COUNT; i++)
        if (gfx_rect_contains(tab_rect(i), e->x, e->y))
            hit = i;
    if (hit != tab_hover) {
        tab_hover = hit;
        struct gfx_surface *s = surface();
        draw_tabs(s);
        struct gfx_rect strip = gfx_rect_make(0, 0, s->width, TABS_HEIGHT + 4);
        present(&strip, 1);
    }
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT) && hit >= 0)
        set_page(hit);
    if (e->wheel != 0 && hit >= 0)
        set_page((int)page - e->wheel);
}

/* --------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1) {
        printf("usage: gfxdemo\n");
        return 2;
    }
    font_body = gfx_font_get(GFX_FONT_SANS, 13);
    font_small = gfx_font_get(GFX_FONT_SANS, 11);
    font_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    font_big = gfx_font_get(GFX_FONT_SANS, 20);
    font_huge = gfx_font_get(GFX_FONT_SANS_BOLD, 28);
    font_mono = gfx_font_get(GFX_FONT_MONO, 14);

    int err = 0;
    window = wm_window_open("Graphics Demo", 560, 440, WM_FLAG_RESIZABLE, "shapes", &err);
    if (window == NULL) {
        printf("gfxdemo: can't open a window: %s\n", error_name(err));
        return 1;
    }
    frame_period_ns = wm_frame_period_ns();
    redraw_all();
    update_animation();

    int status = 0;
    for (;;) {
        struct wm_event e;
        int r = wm_wait_event(&e, TIMEOUT_FOREVER);
        if (r < 0) {
            status = r;
            break;
        }
        if (r == 0)
            continue;
        bool quit = false;
        switch (e.type) {
        case WM_EVENT_GONE:
            status = -EPIPE;
            quit = true;
            break;
        case WM_EVENT_CLOSE:
            quit = true;
            break;
        case WM_EVENT_KEY:
            quit = !on_key(&e.input);
            break;
        case WM_EVENT_POINTER:
            on_pointer(&e.input);
            break;
        case WM_EVENT_RESIZE:
            redraw_all();
            break;
        case WM_EVENT_FRAME:
            animate(&e.frame);
            break;
        case WM_EVENT_VISIBLE:
            visible = e.on;
            if (visible)
                redraw_all();           /* the Drawing numbers moved on */
            update_animation();
            break;
        default:
            break;
        }
        if (quit)
            break;
    }
    wm_window_close(window);
    if (status == -EPIPE && wm_standalone())
        printf("gfxdemo: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return 0;
}
