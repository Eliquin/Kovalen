/*
 * imgview - show a BMP picture on the whole screen.
 *
 *   imgview FILE.bmp            e.g. imgview /res/wallpaper.bmp
 *
 * The picture starts fitted to the screen (shrunk if it's too big, never
 * blown up). Then:
 *
 *   + / -  or the wheel     zoom in / out (around the screen's middle,
 *                           or the pointer for the wheel)
 *   1                       actual size (one image pixel per screen pixel)
 *   0 or F                  fit to the screen again
 *   arrows, or drag         move around a picture larger than the screen
 *   S                       toggle smooth / sharp (nearest-pixel) scaling
 *   Esc or Q                quit
 *
 * Transparent pictures (32-bit BMPs with alpha, like the icons in /res)
 * are drawn over a checkerboard, so you can see which parts are see-
 * through. A bar at the bottom shows the file's name, size and the zoom.
 *
 * Every change redraws the whole frame (one scaled copy plus the bar):
 * unlike gfxdemo, almost everything moves when you zoom or pan.
 */
#include "learnos.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/bmp.h"
#include "gfx/system.h"

#define BAR_HEIGHT   30
#define ZOOM_MIN     1          /* in percent */
#define ZOOM_MAX     3200
#define CHECKER      12         /* checkerboard square size */

static struct gfx_display display;
static struct gfx_surface image;
static const char *path;
static const struct gfx_font *font, *font_bold;

static int32_t zoom;            /* percent */
static int32_t fit_zoom;
static int64_t center_x, center_y;  /* the image point (in 1/100 pixels) at the view's middle */
static bool smooth = true;
static bool has_alpha;
static uint32_t bits_per_pixel;

/* The area the picture is shown in: the screen minus the bar. */
static struct gfx_rect view(void)
{
    return gfx_rect_make(0, 0, display.frame.width, display.frame.height - BAR_HEIGHT);
}

static int32_t clamp_zoom(int64_t z)
{
    return (int32_t)(z < ZOOM_MIN ? ZOOM_MIN : z > ZOOM_MAX ? ZOOM_MAX : z);
}

/* Keep the picture from drifting off: the centre stays inside it. */
static void clamp_center(void)
{
    int64_t w = (int64_t)image.width * 100, h = (int64_t)image.height * 100;
    if (center_x < 0) center_x = 0;
    if (center_y < 0) center_y = 0;
    if (center_x > w) center_x = w;
    if (center_y > h) center_y = h;
}

static void fit(void)
{
    struct gfx_rect v = view();
    int64_t zx = (int64_t)v.w * 100 / image.width, zy = (int64_t)v.h * 100 / image.height;
    int64_t z = zx < zy ? zx : zy;
    fit_zoom = clamp_zoom(z > 100 ? 100 : z);       /* shrink, never enlarge */
    zoom = fit_zoom;
    center_x = (int64_t)image.width * 50;
    center_y = (int64_t)image.height * 50;
}

/* Zoom to `z`, keeping the image point under screen point (sx, sy) fixed. */
static void zoom_to(int32_t z, int32_t sx, int32_t sy)
{
    struct gfx_rect v = view();
    z = clamp_zoom(z);
    /* The image point under (sx, sy), before... */
    int64_t ix = center_x + ((int64_t)sx - v.w / 2) * 10000 / zoom;
    int64_t iy = center_y + ((int64_t)sy - v.h / 2) * 10000 / zoom;
    zoom = z;
    /* ...must stay there after. */
    center_x = ix - ((int64_t)sx - v.w / 2) * 10000 / zoom;
    center_y = iy - ((int64_t)sy - v.h / 2) * 10000 / zoom;
    clamp_center();
}

static void draw_checkerboard(struct gfx_surface *s, struct gfx_rect r)
{
    struct gfx_rect saved = s->clip;
    s->clip = gfx_rect_intersect(saved, r);
    for (int32_t y = r.y - (r.y % CHECKER); y < r.y + r.h; y += CHECKER)
        for (int32_t x = r.x - (r.x % CHECKER); x < r.x + r.w; x += CHECKER) {
            bool dark = ((x / CHECKER) + (y / CHECKER)) & 1;
            gfx_fill_rect(s, gfx_rect_make(x, y, CHECKER, CHECKER),
                          dark ? gfx_rgb(160, 160, 166) : gfx_rgb(210, 210, 216));
        }
    s->clip = saved;
}

static void draw(void)
{
    struct gfx_surface *s = &display.frame;
    struct gfx_rect v = view();
    gfx_reset_clip(s);
    gfx_fill_rect(s, v, gfx_rgb(28, 30, 36));

    /* Where the whole picture lands on the screen at this zoom. */
    int64_t w = (int64_t)image.width * zoom / 100, h = (int64_t)image.height * zoom / 100;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int64_t x = v.w / 2 - center_x * zoom / 10000;
    int64_t y = v.h / 2 - center_y * zoom / 10000;
    /* Only the visible part is scaled: cut the destination to the view
     * and work out which part of the image that is. Scaling the whole
     * picture at 3200% would be 1000 times too much work. */
    int64_t vx0 = x < 0 ? 0 : x, vy0 = y < 0 ? 0 : y;
    int64_t vx1 = x + w > v.w ? v.w : x + w, vy1 = y + h > v.h ? v.h : y + h;
    if (vx1 > vx0 && vy1 > vy0) {
        /* Image pixels covering [vx0, vx1): floor at the start, ceil at the end. */
        int64_t ix0 = (vx0 - x) * image.width / w, iy0 = (vy0 - y) * image.height / h;
        int64_t ix1 = ((vx1 - x) * image.width + w - 1) / w;
        int64_t iy1 = ((vy1 - y) * image.height + h - 1) / h;
        /* Back to the screen: exactly where those whole image pixels go. */
        struct gfx_rect dst = gfx_rect_make((int32_t)(x + ix0 * w / image.width),
                                            (int32_t)(y + iy0 * h / image.height),
                                            (int32_t)((ix1 - ix0) * w / image.width),
                                            (int32_t)((iy1 - iy0) * h / image.height));
        struct gfx_rect src = gfx_rect_make((int32_t)ix0, (int32_t)iy0, (int32_t)(ix1 - ix0),
                                            (int32_t)(iy1 - iy0));
        s->clip = v;
        if (has_alpha)
            draw_checkerboard(s, gfx_rect_intersect(dst, v));
        unsigned flags = (smooth && zoom != 100 ? GFX_SCALE_SMOOTH : 0) |
                         (has_alpha ? GFX_SCALE_BLEND : 0);
        gfx_blit_scaled(s, dst, &image, src, flags);
        gfx_reset_clip(s);
    }

    /* The bar. */
    struct gfx_rect bar = gfx_rect_make(0, v.h, s->width, BAR_HEIGHT);
    gfx_fill_rect(s, bar, gfx_rgb(244, 245, 248));
    gfx_draw_hline(s, 0, v.h, s->width, gfx_rgb(210, 214, 222));
    char info[160];
    snprintf(info, sizeof info, "%d x %d, %u-bit%s    %d%%%s    + - wheel: zoom   1: actual size"
             "   0: fit   S: smooth   Esc: quit",
             image.width, image.height, bits_per_pixel, has_alpha ? " with transparency" : "",
             zoom, smooth ? "" : " (sharp)");
    int32_t name_w = gfx_text_width(font_bold, path);
    if (name_w > s->width / 3)
        name_w = s->width / 3;
    gfx_draw_text_in(s, font_bold, gfx_rect_make(12, bar.y, name_w, BAR_HEIGHT), path,
                     GFX_ALIGN_LEFT, gfx_rgb(28, 31, 38));
    gfx_draw_text_in(s, font, gfx_rect_make(24 + name_w, bar.y, s->width - name_w - 36,
                                            BAR_HEIGHT),
                     info, GFX_ALIGN_LEFT, gfx_rgb(98, 106, 120));
    gfx_damage_all(&display.damage);
}

/* Read the file's BMP details (for the bar). */
static void read_details(void)
{
    has_alpha = false;
    for (int32_t y = 0; y < image.height && !has_alpha; y++)
        for (int32_t x = 0; x < image.width; x++)
            if (gfx_get_pixel(&image, x, y) >> 24 != 255) {
                has_alpha = true;
                break;
            }
    /* The header has the bit depth: read just its first bytes. */
    bits_per_pixel = 0;
    int handle = file_open(path, FILE_READ);
    if (handle >= 0) {
        uint8_t header[64];
        long n = file_read(handle, header, sizeof header);
        struct gfx_bmp_info bmp;
        /* The pixels are missing here, so this may report "cut off";
         * the fields it needs come first, so look at them directly. */
        if (n >= 30 && gfx_bmp_info(header, (size_t)n, &bmp) != GFX_BMP_NOT_BMP) {
            uint32_t header_size = (uint32_t)header[14] | (uint32_t)header[15] << 8;
            bits_per_pixel = header_size == 12 ? (uint32_t)(header[24] | header[25] << 8)
                                               : (uint32_t)(header[28] | header[29] << 8);
        }
        handle_close(handle);
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: imgview FILE.bmp     (try: imgview /res/wallpaper.bmp)\n");
        return 2;
    }
    path = argv[1];
    font = gfx_font_get(GFX_FONT_SANS, 13);
    font_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);

    const char *detail = NULL;
    int r = gfx_image_load(path, &image, &detail);
    if (r < 0) {
        printf("imgview: %s: %s\n", path, detail != NULL ? detail : error_name(-r));
        return 1;
    }
    read_details();
    r = gfx_display_open(&display);
    if (r < 0) {
        printf("imgview: can't use the screen: %s\n", error_name(-r));
        gfx_surface_free(&image);
        return 1;
    }
    int input = input_open();
    if (input < 0) {
        gfx_display_close(&display);
        gfx_surface_free(&image);
        printf("imgview: can't use the keyboard: %s\n", error_name(-input));
        return 1;
    }

    fit();
    draw();
    int status = gfx_display_present(&display);
    bool dragging = false;
    int32_t last_x = 0, last_y = 0;
    while (status == 0) {
        struct input_event events[32];
        long count = input_read(input, events, 32, TIMEOUT_FOREVER);
        if (count < 0) {
            status = (int)count;
            break;
        }
        bool changed = false, quit = false;
        struct gfx_rect v = view();
        for (long i = 0; i < count; i++) {
            const struct input_event *e = &events[i];
            if (e->type == INPUT_EVENT_KEY && e->action != KEY_ACTION_RELEASE) {
                int64_t step = (int64_t)(e->modifiers & MOD_SHIFT ? 400 : 80) * 10000 / zoom;
                changed = true;
                switch (e->key) {
                case KEY_ESCAPE:
                case KEY_Q:
                    quit = true;
                    break;
                case KEY_EQUAL:
                case KEY_KP_PLUS:
                    zoom_to(zoom * 5 / 4 + 1, v.w / 2, v.h / 2);
                    break;
                case KEY_MINUS:
                case KEY_KP_MINUS:
                    zoom_to(zoom * 4 / 5, v.w / 2, v.h / 2);
                    break;
                case KEY_1:
                    zoom_to(100, v.w / 2, v.h / 2);
                    break;
                case KEY_0:
                case KEY_F:
                    fit();
                    break;
                case KEY_S:
                    smooth = !smooth;
                    break;
                case KEY_LEFT:  center_x -= step; clamp_center(); break;
                case KEY_RIGHT: center_x += step; clamp_center(); break;
                case KEY_UP:    center_y -= step; clamp_center(); break;
                case KEY_DOWN:  center_y += step; clamp_center(); break;
                default:
                    changed = false;
                    break;
                }
            } else if (e->type == INPUT_EVENT_POINTER) {
                if (e->wheel != 0) {
                    zoom_to(e->wheel > 0 ? zoom * 5 / 4 + 1 : zoom * 4 / 5, e->x, e->y);
                    changed = true;
                }
                if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT)) {
                    dragging = true;
                    last_x = e->x;
                    last_y = e->y;
                } else if (!(e->buttons & BUTTON_LEFT)) {
                    dragging = false;
                } else if (dragging && (e->x != last_x || e->y != last_y)) {
                    center_x -= (int64_t)(e->x - last_x) * 10000 / zoom;
                    center_y -= (int64_t)(e->y - last_y) * 10000 / zoom;
                    clamp_center();
                    last_x = e->x;
                    last_y = e->y;
                    changed = true;
                }
            }
        }
        if (quit)
            break;
        if (changed) {
            draw();
            status = gfx_display_present(&display);
        }
    }

    handle_close(input);
    gfx_display_close(&display);
    gfx_surface_free(&image);
    if (status == -EPIPE)
        printf("imgview: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return status < 0 ? 1 : 0;
}
