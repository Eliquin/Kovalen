/*
 * imgview - the Image Viewer: look at BMP pictures, in a window.
 *
 *   imgview FILE.bmp            one picture  (e.g. imgview /res/wallpaper.bmp)
 *   imgview FOLDER              every .bmp in it  (e.g. imgview /res)
 *   imgview                     the pictures in /res
 *
 * On the desktop it opens a normal, resizable window; from the console
 * (no desktop running) the window is the whole screen. The picture starts
 * fitted to the window (shrunk if too big, never blown up). Then:
 *
 *   + / -  or the wheel     zoom in / out (around the middle, or around
 *                           the pointer for the wheel)
 *   1                       actual size (one picture pixel per screen pixel)
 *   0 or F                  fit to the window again
 *   drag, or arrows         move around a picture bigger than the window
 *   Left / Right            the previous / next picture of the folder,
 *   PgUp / PgDn, Space        when the picture fits (else they move it)
 *   S                       toggle smooth / sharp (nearest-pixel) scaling
 *   Esc or Q                quit
 *
 * The bar at the bottom shows the name, the size and the zoom, and has
 * buttons for the previous and next picture.
 *
 * Transparent pictures (32-bit BMPs with alpha, like the icons in /res)
 * are drawn over a checkerboard, so you can see which parts are
 * see-through. A file that can't be read is not fatal: the window says
 * why, and the other pictures of the folder can still be shown.
 *
 * Every change redraws the whole window (one scaled copy plus the bar):
 * when you zoom or pan, almost every pixel changes anyway.
 */
#include "learnos.h"
#include "gfx/gfx.h"
#include "gfx/font.h"
#include "gfx/bmp.h"
#include "gfx/system.h"
#include "wm/wm.h"

#define BAR_HEIGHT   34
#define ZOOM_MIN     1          /* in percent */
#define ZOOM_MAX     3200
#define CHECKER      12         /* checkerboard square size */
#define MAX_FILES    128
#define NAV_W        34         /* a previous/next button in the bar */

static struct wm_window *window;
static const struct gfx_font *font, *font_bold;

/* The pictures we can show: one file, or the .bmp files of a folder. */
static char folder[FILE_PATH_MAX];
static char files[MAX_FILES][FILE_NAME_MAX];
static int file_count, current;
static char path[FILE_PATH_MAX];        /* the one being shown */

static struct gfx_surface image;        /* empty if it couldn't be read    */
static char load_error[160];            /* ... and why                     */

static int32_t zoom;                    /* percent */
static int32_t fit_zoom;
static bool zoom_is_fit;                /* re-fit when the window resizes  */
static int64_t center_x, center_y;      /* the picture point (1/100 pixel) at the view's middle */
static bool smooth = true;
static bool has_alpha;
static uint32_t bits_per_pixel;

static int nav_hover;                   /* -1 previous, +1 next, 0 none    */

/* ------------------------------------------------------------- layout -- */

static struct gfx_surface *surface(void)
{
    return wm_window_surface(window);
}

/* The area the picture is shown in: the window minus the bar. */
static struct gfx_rect view(void)
{
    struct gfx_surface *s = surface();
    int32_t h = s->height - BAR_HEIGHT;
    return gfx_rect_make(0, 0, s->width, h > 1 ? h : 1);
}

static struct gfx_rect nav_rect(int which)
{
    struct gfx_surface *s = surface();
    int32_t x = s->width - 8 - (which < 0 ? 2 : 1) * (NAV_W + 4);
    return gfx_rect_make(x, s->height - BAR_HEIGHT + 4, NAV_W, BAR_HEIGHT - 8);
}

/* -------------------------------------------------------------- zoom -- */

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
    if (image.pixels == NULL)
        return;
    struct gfx_rect v = view();
    int64_t zx = (int64_t)v.w * 100 / image.width, zy = (int64_t)v.h * 100 / image.height;
    int64_t z = zx < zy ? zx : zy;
    fit_zoom = clamp_zoom(z > 100 ? 100 : z);       /* shrink, never enlarge */
    zoom = fit_zoom;
    zoom_is_fit = true;
    center_x = (int64_t)image.width * 50;
    center_y = (int64_t)image.height * 50;
}

/* Zoom to `z`, keeping the picture point under view point (sx, sy) fixed. */
static void zoom_to(int32_t z, int32_t sx, int32_t sy)
{
    if (image.pixels == NULL)
        return;
    struct gfx_rect v = view();
    z = clamp_zoom(z);
    /* The picture point under (sx, sy), before... */
    int64_t ix = center_x + ((int64_t)sx - v.w / 2) * 10000 / zoom;
    int64_t iy = center_y + ((int64_t)sy - v.h / 2) * 10000 / zoom;
    zoom = z;
    zoom_is_fit = false;
    /* ...must stay there after. */
    center_x = ix - ((int64_t)sx - v.w / 2) * 10000 / zoom;
    center_y = iy - ((int64_t)sy - v.h / 2) * 10000 / zoom;
    clamp_center();
}

/* Is all of the picture visible (nothing to pan)? */
static bool fits(void)
{
    struct gfx_rect v = view();
    return image.pixels == NULL || ((int64_t)image.width * zoom / 100 <= v.w &&
                                    (int64_t)image.height * zoom / 100 <= v.h);
}

/* ----------------------------------------------------------- drawing -- */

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

static void draw_picture(struct gfx_surface *s, struct gfx_rect v)
{
    /* Where the whole picture lands in the view at this zoom. */
    int64_t w = (int64_t)image.width * zoom / 100, h = (int64_t)image.height * zoom / 100;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int64_t x = v.w / 2 - center_x * zoom / 10000;
    int64_t y = v.h / 2 - center_y * zoom / 10000;
    /* Only the visible part is scaled: cut the destination to the view
     * and work out which part of the picture that is. Scaling the whole
     * picture at 3200% would be 1000 times too much work. */
    int64_t vx0 = x < 0 ? 0 : x, vy0 = y < 0 ? 0 : y;
    int64_t vx1 = x + w > v.w ? v.w : x + w, vy1 = y + h > v.h ? v.h : y + h;
    if (vx1 <= vx0 || vy1 <= vy0)
        return;
    /* Picture pixels covering [vx0, vx1): floor at the start, ceil at the end. */
    int64_t ix0 = (vx0 - x) * image.width / w, iy0 = (vy0 - y) * image.height / h;
    int64_t ix1 = ((vx1 - x) * image.width + w - 1) / w;
    int64_t iy1 = ((vy1 - y) * image.height + h - 1) / h;
    /* Back to the view: exactly where those whole picture pixels go. */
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

static void draw_nav(struct gfx_surface *s, int which)
{
    struct gfx_rect r = nav_rect(which);
    bool enabled = file_count > 1;
    if (enabled && nav_hover == which) {
        gfx_fill_round_rect(s, r, 3, gfx_rgb(0xE5, 0xF1, 0xFB));
        gfx_draw_round_rect(s, r, 3, 1, gfx_rgb(0x7D, 0xA2, 0xCE));
    }
    uint32_t color = enabled ? gfx_rgb(0x30, 0x40, 0x58) : gfx_rgb(0xB8, 0xBC, 0xC4);
    float cx = (float)r.x + (float)r.w / 2.0f, cy = (float)r.y + (float)r.h / 2.0f;
    float d = which < 0 ? 3.0f : -3.0f;
    gfx_draw_line_smooth(s, cx + d, cy - 6.0f, cx - d, cy, 2.0f, color);
    gfx_draw_line_smooth(s, cx - d, cy, cx + d, cy + 6.0f, 2.0f, color);
}

static void draw(void)
{
    struct gfx_surface *s = surface();
    struct gfx_rect v = view();
    gfx_reset_clip(s);
    gfx_fill_rect(s, v, gfx_rgb(28, 30, 36));
    if (image.pixels != NULL) {
        draw_picture(s, v);
    } else {
        /* Say why, in the middle of the view. */
        struct gfx_rect box = gfx_rect_make(v.x + 24, v.y + v.h / 2 - 30, v.w - 48, 60);
        gfx_draw_text_wrapped(s, font, box, load_error, GFX_ALIGN_CENTER,
                              gfx_rgb(220, 222, 228));
    }

    /* The bar: name, details, previous/next. */
    struct gfx_rect bar = gfx_rect_make(0, v.h, s->width, s->height - v.h);
    gfx_fill_gradient(s, bar, gfx_rgb(0xF7, 0xF9, 0xFC), gfx_rgb(0xE4, 0xE9, 0xF1), GFX_VERTICAL);
    gfx_draw_hline(s, 0, v.h, s->width, gfx_rgb(0xC5, 0xCD, 0xD9));
    const char *name = file_count > 0 ? files[current] : path;
    char details[160];
    if (image.pixels != NULL)
        snprintf(details, sizeof details, "%d x %d, %u-bit%s    %d%%%s", image.width,
                 image.height, bits_per_pixel, has_alpha ? " with transparency" : "", zoom,
                 smooth ? "" : " (sharp)");
    else
        strlcpy(details, "can't be shown", sizeof details);
    char position[32] = "";
    if (file_count > 1)
        snprintf(position, sizeof position, "%d of %d", current + 1, file_count);
    int32_t right = nav_rect(-1).x - 10;
    int32_t pos_w = gfx_text_width(font, position);
    if (pos_w > 0)
        gfx_draw_text_in(s, font, gfx_rect_make(right - pos_w, bar.y, pos_w, bar.h), position,
                         GFX_ALIGN_RIGHT, gfx_rgb(98, 106, 120));
    int32_t name_w = gfx_text_width(font_bold, name);
    if (name_w > s->width / 3)
        name_w = s->width / 3;
    gfx_draw_text_in(s, font_bold, gfx_rect_make(12, bar.y, name_w, bar.h), name,
                     GFX_ALIGN_LEFT, gfx_rgb(28, 31, 38));
    gfx_draw_text_in(s, font, gfx_rect_make(24 + name_w, bar.y, right - pos_w - 36 - name_w,
                                            bar.h),
                     details, GFX_ALIGN_LEFT, gfx_rgb(98, 106, 120));
    draw_nav(s, -1);
    draw_nav(s, 1);
}

static void show(void)
{
    draw();
    wm_window_present(window, NULL, 0);
}

/* ------------------------------------------------------------ loading -- */

/* The BMP's bit depth, from the first bytes of its header (for the bar). */
static uint32_t read_bit_depth(const char *file)
{
    uint32_t bits = 0;
    int handle = file_open(file, FILE_READ);
    if (handle < 0)
        return 0;
    uint8_t header[64];
    long n = file_read(handle, header, sizeof header);
    struct gfx_bmp_info bmp;
    /* The pixels are missing here, so this may report "cut off"; the
     * fields it needs come first, so look at them directly. */
    if (n >= 30 && gfx_bmp_info(header, (size_t)n, &bmp) != GFX_BMP_NOT_BMP) {
        uint32_t header_size = (uint32_t)header[14] | (uint32_t)header[15] << 8;
        bits = header_size == 12 ? (uint32_t)(header[24] | header[25] << 8)
                                 : (uint32_t)(header[28] | header[29] << 8);
    }
    handle_close(handle);
    return bits;
}

static void set_title(void)
{
    char title[WM_TITLE_MAX];
    const char *name = file_count > 0 ? files[current] : path;
    snprintf(title, sizeof title, "%s - Image Viewer", name);
    wm_window_set_title(window, title);
}

/* Load `path` into `image` (or set load_error), and fit it. */
static void load(void)
{
    gfx_surface_free(&image);
    load_error[0] = '\0';
    const char *detail = NULL;
    int r = gfx_image_load(path, &image, &detail);
    if (r < 0) {
        snprintf(load_error, sizeof load_error, "%s can't be shown: %s.", path,
                 detail != NULL ? detail : error_name(r));
        bits_per_pixel = 0;
        has_alpha = false;
        return;
    }
    has_alpha = false;
    for (int32_t y = 0; y < image.height && !has_alpha; y++)
        for (int32_t x = 0; x < image.width; x++)
            if (gfx_get_pixel(&image, x, y) >> 24 != 255) {
                has_alpha = true;
                break;
            }
    bits_per_pixel = read_bit_depth(path);
}

static void open_current(void)
{
    if (file_count > 0)
        snprintf(path, sizeof path, "%s%s%s", folder,
                 folder[strlen(folder) - 1] == '/' ? "" : "/", files[current]);
    load();
    if (window != NULL) {               /* before the window opens: main fits */
        fit();
        set_title();
    }
}

static void step(int by)
{
    if (file_count < 2)
        return;
    current = (current + by + file_count) % file_count;
    open_current();
    show();
}

static bool is_bmp(const char *name)
{
    size_t n = strlen(name);
    if (n < 5)
        return false;
    const char *ext = name + n - 4;
    return ext[0] == '.' && (ext[1] | 0x20) == 'b' && (ext[2] | 0x20) == 'm' &&
           (ext[3] | 0x20) == 'p';
}

/* Fill files[] with the folder's pictures, sorted by name. -errno if the
 * folder can't be read; 0 if it can (maybe with no pictures in it). */
static int list_folder(void)
{
    int dir = file_open(folder, FILE_READ | FILE_DIRECTORY);
    if (dir < 0)
        return dir;
    struct file_entry entry;
    int r;
    file_count = 0;
    while (file_count < MAX_FILES && (r = dir_read(dir, &entry)) == 1)
        if (!(entry.type == FILE_TYPE_DIR) && is_bmp(entry.name))
            strlcpy(files[file_count++], entry.name, FILE_NAME_MAX);
    handle_close(dir);
    /* Insertion sort: at most MAX_FILES names. */
    for (int i = 1; i < file_count; i++) {
        char key[FILE_NAME_MAX];
        strlcpy(key, files[i], sizeof key);
        int j = i - 1;
        while (j >= 0 && strcmp(files[j], key) > 0) {
            strlcpy(files[j + 1], files[j], FILE_NAME_MAX);
            j--;
        }
        strlcpy(files[j + 1], key, FILE_NAME_MAX);
    }
    return 0;
}

/* Work out what to show from the argument: a folder, or a file (whose
 * folder's other pictures are then a click away too). */
static int choose(const char *argument)
{
    struct file_info info;
    int r = file_stat(argument, &info);
    if (r < 0) {
        printf("imgview: %s: %s\n", argument, error_name(r));
        return r;
    }
    if (info.type == FILE_TYPE_DIR) {
        strlcpy(folder, argument, sizeof folder);
        r = list_folder();
        if (r < 0) {
            printf("imgview: %s: %s\n", argument, error_name(r));
            return r;
        }
        if (file_count == 0) {
            printf("imgview: there are no .bmp pictures in %s\n", argument);
            return -ENOENT;
        }
        current = 0;
        return 0;
    }
    /* A file: its folder is everything before the last '/'. */
    strlcpy(path, argument, sizeof path);
    const char *slash = strrchr(argument, '/');
    if (slash != NULL && is_bmp(argument)) {
        size_t n = (size_t)(slash - argument);
        if (n == 0)
            n = 1;                      /* "/x.bmp": the root */
        if (n < sizeof folder) {
            memcpy(folder, argument, n);
            folder[n] = '\0';
            if (list_folder() == 0)
                for (int i = 0; i < file_count; i++)
                    if (strcmp(files[i], slash + 1) == 0) {
                        current = i;
                        return 0;
                    }
        }
    }
    file_count = 0;                     /* just this one file */
    return 0;
}

/* -------------------------------------------------------------- input -- */

static bool on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    struct gfx_rect v = view();
    int64_t move = (int64_t)(e->modifiers & MOD_SHIFT ? 400 : 80) * 10000 / (zoom > 0 ? zoom : 1);
    switch (e->key) {
    case KEY_ESCAPE:
    case KEY_Q:
        return false;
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
    case KEY_PAGE_UP:
    case KEY_BACKSPACE:
        step(-1);
        return true;
    case KEY_PAGE_DOWN:
    case KEY_SPACE:
        step(1);
        return true;
    case KEY_LEFT:
        if (fits()) { step(-1); return true; }
        center_x -= move;
        clamp_center();
        break;
    case KEY_RIGHT:
        if (fits()) { step(1); return true; }
        center_x += move;
        clamp_center();
        break;
    case KEY_UP:    center_y -= move; clamp_center(); break;
    case KEY_DOWN:  center_y += move; clamp_center(); break;
    default:
        return true;                    /* not ours: nothing to redraw */
    }
    show();
    return true;
}

static void on_pointer(const struct input_event *e)
{
    static bool dragging;
    static int32_t last_x, last_y;
    bool changed = false;

    int hover = gfx_rect_contains(nav_rect(-1), e->x, e->y)  ? -1
              : gfx_rect_contains(nav_rect(1), e->x, e->y)   ? 1 : 0;
    if (hover != nav_hover) {
        nav_hover = hover;
        changed = true;
    }
    bool left_down = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    if (left_down && hover != 0) {
        step(hover);
        return;
    }
    if (e->wheel != 0 && gfx_rect_contains(view(), e->x, e->y)) {
        zoom_to(e->wheel > 0 ? zoom * 5 / 4 + 1 : zoom * 4 / 5, e->x, e->y);
        changed = true;
    }
    if (e->changed & BUTTON_BACK) {
        if (e->buttons & BUTTON_BACK) step(-1);
        return;
    }
    if (e->changed & BUTTON_FORWARD) {
        if (e->buttons & BUTTON_FORWARD) step(1);
        return;
    }
    if (left_down && gfx_rect_contains(view(), e->x, e->y)) {
        dragging = true;
        last_x = e->x;
        last_y = e->y;
    } else if (!(e->buttons & BUTTON_LEFT)) {
        dragging = false;
    } else if (dragging && (e->x != last_x || e->y != last_y) && zoom > 0) {
        center_x -= (int64_t)(e->x - last_x) * 10000 / zoom;
        center_y -= (int64_t)(e->y - last_y) * 10000 / zoom;
        clamp_center();
        last_x = e->x;
        last_y = e->y;
        zoom_is_fit = false;
        changed = true;
    }
    if (changed)
        show();
}

/* --------------------------------------------------------------- main -- */

int main(int argc, char **argv)
{
    if (argc > 2) {
        printf("usage: imgview [FILE.bmp | FOLDER]     (try: imgview /res)\n");
        return 2;
    }
    if (choose(argc == 2 ? argv[1] : "/res") < 0)
        return 1;
    font = gfx_font_get(GFX_FONT_SANS, 13);
    font_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    open_current();

    /* A window that fits the picture, within reason. */
    int32_t width = 640, height = 480;
    if (image.pixels != NULL) {
        width = image.width;
        height = image.height + BAR_HEIGHT;
        if (width < 480) width = 480;
        if (height < 320) height = 320;
        if (width > 1000) width = 1000;
        if (height > 680) height = 680;
    }
    int err = 0;
    window = wm_window_open("Image Viewer", width, height, WM_FLAG_RESIZABLE, "image", &err);
    if (window == NULL) {
        printf("imgview: can't open a window: %s\n", error_name(err));
        gfx_surface_free(&image);
        return 1;
    }
    set_title();
    fit();
    show();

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
        if (e.type == WM_EVENT_GONE) {
            status = -EPIPE;
            break;
        }
        if (e.type == WM_EVENT_CLOSE)
            break;
        if (e.type == WM_EVENT_KEY && !on_key(&e.input))
            break;
        if (e.type == WM_EVENT_POINTER)
            on_pointer(&e.input);
        if (e.type == WM_EVENT_RESIZE) {
            if (zoom_is_fit)
                fit();
            else
                clamp_center();
            show();
        }
    }
    wm_window_close(window);
    gfx_surface_free(&image);
    if (status == -EPIPE && wm_standalone())
        printf("imgview: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return 0;
}
