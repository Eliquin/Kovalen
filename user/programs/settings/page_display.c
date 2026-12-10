/*
 * page_display.c - Display: what the screen is, and how bright.
 *
 * THE SIZE is read-only, because that is the truth: Kovalen draws on the
 * framebuffer the boot loader set up (Limine asks the firmware for a
 * graphics mode before the kernel starts) and has no graphics driver
 * that could switch to another mode later. So this page tells what there
 * is - the size, its shape, the pixel format, the room left for windows -
 * from SYS_DISPLAY_INFO and the window manager, and how to get another
 * size: change the virtual machine's display, then restart.
 *
 * THE BRIGHTNESS is the screen's real one where the kernel can set it
 * (the Intel GPU's backlight or the firmware's _BCM); elsewhere the
 * desktop lays black of some transparency over its whole picture. The
 * desktop does either (desktop/quick.c, which has the same slider in the
 * panel's power pop-over). The setting is display.brightness in the
 * "desktop" domain, 20-100 per cent; the desktop re-reads its settings
 * every 2 seconds. While the slider is dragged the value is saved now and
 * then (at most every SAVE_EVERY_MS), so the screen follows the hand;
 * letting go saves the final value.
 */
#include "settingsapp.h"

enum { ID_BRIGHTNESS = 1 };

#define BRIGHT_MIN     20               /* per cent: never black            */
#define BRIGHT_MAX     100
#define BRIGHT_STEP    5                /* Left / Right                     */
#define SAVE_EVERY_MS  250

static uint64_t last_save_ms;

static struct display_info info;
static bool have_info;

static void enter(void)
{
    have_info = display_info(&info) == 0;
    wm_screen_size(&app.screen_w, &app.screen_h, &app.work_h);
}

static uint32_t gcd(uint32_t a, uint32_t b)
{
    while (b != 0) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* The common names: 16:10 rather than 8:5. */
static void aspect_text(uint32_t w, uint32_t h, char *out, size_t size)
{
    uint32_t g = gcd(w, h);
    if (g == 0) {
        strlcpy(out, "unknown", size);
        return;
    }
    uint32_t a = w / g, b = h / g;
    if (a == 8 && b == 5) {
        a = 16;
        b = 10;
    }
    if (a > 64 || b > 64)               /* an odd size: say it as a number */
        snprintf(out, size, "%u.%02u : 1", w * 100 / h / 100, w * 100 / h % 100);
    else
        snprintf(out, size, "%u:%u", a, b);
}

/* ------------------------------------------------------- brightness -- */

static int brightness(void)
{
    return (int)settings_get_int_in(app.desktop, "display", "brightness", BRIGHT_MAX, BRIGHT_MIN,
                                    BRIGHT_MAX);
}

/* Change it (clamped); saved now if `save`, else at most every
 * SAVE_EVERY_MS. */
static void set_brightness(int percent, bool save)
{
    if (app.desktop == NULL)
        return;
    if (percent < BRIGHT_MIN)
        percent = BRIGHT_MIN;
    if (percent > BRIGHT_MAX)
        percent = BRIGHT_MAX;
    bool changed = percent != brightness();
    if (changed)
        settings_set_int(app.desktop, "display", "brightness", percent);
    uint64_t now = uptime_ms();
    if (settings_dirty(app.desktop) && (save || now - last_save_ms >= SAVE_EVERY_MS)) {
        last_save_ms = now;
        app_save_desktop();
    }
}

/* A small sun: rays around a disc (bigger rays for "bright"). */
static void draw_sun(struct gfx_surface *s, float cx, float cy, float size, uint32_t color)
{
    gfx_fill_circle(s, cx, cy, size * 0.42f, color);
    for (int i = 0; i < 8; i++) {
        float a = (float)i * 0.7853982f;
        gfx_draw_line_smooth(s, cx + size * 0.68f * gfx_cos(a), cy + size * 0.68f * gfx_sin(a),
                             cx + size * 0.95f * gfx_cos(a), cy + size * 0.95f * gfx_sin(a),
                             1.3f, color);
    }
}

/* The card with the slider; returns the y below the note under it. */
static int32_t draw_brightness(struct gfx_surface *s, int32_t x, int32_t y, int32_t w)
{
    y = draw_heading(s, x, y, w, "Brightness");
    struct gfx_rect card = gfx_rect_make(x, y, w, 56);
    draw_card(s, card);
    anchor_add("Brightness", card);
    int percent = brightness();
    float cy = (float)card.y + (float)card.h / 2.0f;
    draw_sun(s, (float)x + 24.0f, cy, 5.5f, COLOR_TEXT_3);
    int32_t value_w = 52;
    int32_t right = x + w - 14 - value_w - 30;
    draw_sun(s, (float)right + 16.0f, cy, 8.0f, COLOR_TEXT_2);
    struct gfx_rect slider = gfx_rect_make(x + 40, card.y + 14, right - 6 - (x + 40), 28);
    ui_slider(s, slider, ID_BRIGHTNESS,
              (uint32_t)(percent - BRIGHT_MIN) * 1000 / (BRIGHT_MAX - BRIGHT_MIN),
              app.desktop != NULL);
    char text[16];
    snprintf(text, sizeof text, "%d %%", percent);
    gfx_draw_text_in(s, fonts.normal, gfx_rect_make(x + w - 14 - value_w, card.y, value_w, card.h),
                     text, GFX_ALIGN_RIGHT, COLOR_TEXT);
    y += card.h + 10;
    y = draw_note(s, x, y, w,
                  wm_standalone()
                      ? "Done in software by the desktop, which is not running now: the "
                        "setting is kept for when it is."
                      : "Done in software: Kovalen has no backlight driver, so the desktop "
                        "darkens its picture. 20 % is the least, so the screen never goes "
                        "black. The power menu on the panel has the same slider.");
    return y + 20;
}

static void slide(int id, uint32_t permille, bool done)
{
    if (id != ID_BRIGHTNESS)
        return;
    int percent = BRIGHT_MIN + (int)((permille * (BRIGHT_MAX - BRIGHT_MIN) + 500) / 1000);
    set_brightness(percent, done);
}

/* Left / Right (Home / End) on the focused slider: 5 % at a time. */
static bool key(const struct input_event *e)
{
    if (!control_focused(ID_BRIGHTNESS, 0) || app.desktop == NULL)
        return false;
    int percent = brightness();
    switch (e->key) {
    case KEY_LEFT:  percent -= BRIGHT_STEP; break;
    case KEY_RIGHT: percent += BRIGHT_STEP; break;
    case KEY_HOME:  percent = BRIGHT_MIN; break;
    case KEY_END:   percent = BRIGHT_MAX; break;
    default:        return false;
    }
    set_brightness(percent, true);
    return true;
}

/* ------------------------------------------------------------ the page -- */

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;
    uint32_t sw = have_info ? info.width : (uint32_t)app.screen_w;
    uint32_t sh = have_info ? info.height : (uint32_t)app.screen_h;

    /* A drawing of the screen, to scale, with the windows' area marked. */
    int32_t pw = w >= 420 ? 260 : w - 40;
    int32_t ph = sw > 0 ? (int32_t)((int64_t)pw * sh / sw) : pw * 10 / 16;
    struct gfx_rect card = gfx_rect_make(x, y, w, ph + 70);
    draw_card(s, card);
    struct gfx_rect screen = gfx_rect_make(x + (w - pw) / 2, y + 22, pw, ph);
    gfx_fill_round_rect(s, gfx_rect_inset(screen, 6), 8, gfx_rgb(0x12, 0x12, 0x12));
    gfx_draw_round_rect(s, gfx_rect_inset(screen, 6), 8, 1, gfx_rgba(0x80, 0x80, 0x80, 0x60));
    gfx_fill_gradient(s, screen, gfx_rgb(0x1E, 0x3A, 0x6E), gfx_rgb(0x2D, 0x7D, 0xD2),
                      GFX_VERTICAL);
    char size_text[48];
    snprintf(size_text, sizeof size_text, "%u \xC3\x97 %u", sw, sh);
    gfx_draw_text_in(s, fonts.title, screen, size_text, GFX_ALIGN_CENTER, COLOR_TEXT);
    gfx_fill_rect(s, gfx_rect_make(screen.x + screen.w / 2 - 12, screen.y + screen.h + 6, 24, 8),
                  gfx_rgb(0x20, 0x20, 0x20));
    gfx_fill_round_rect(s, gfx_rect_make(screen.x + screen.w / 2 - 36, screen.y + screen.h + 13,
                                         72, 5), 2, gfx_rgb(0x20, 0x20, 0x20));
    y += card.h + 20;

    y = draw_brightness(s, x, y, w);

    y = draw_heading(s, x, y, w, "This screen");
    char aspect[32], format[64], work[64], pixels[48];
    aspect_text(sw, sh, aspect, sizeof aspect);
    uint32_t count = sw * sh;
    snprintf(pixels, sizeof pixels, "%u.%u million", count / 1000000, count / 100000 % 10);
    if (!have_info)
        strlcpy(format, "unknown", sizeof format);
    else if (info.format == DISPLAY_FORMAT_XRGB8888)
        strlcpy(format, "32-bit colour (8 bits each for red, green, blue)", sizeof format);
    else
        snprintf(format, sizeof format, "format %u", info.format);
    if (wm_standalone())
        strlcpy(work, "all of it (no desktop is running)", sizeof work);
    else
        snprintf(work, sizeof work, "%d \xC3\x97 %d (the rest is the panel)", (int)app.screen_w,
                 (int)app.work_h);
    const char *labels[] = { "Resolution", "Aspect ratio", "Pixels", "Colours", "Room for windows" };
    const char *values[] = { size_text, aspect, pixels, format, work };
    int rows = 5;
    card = gfx_rect_make(x, y, w, rows * ROW_H);
    draw_card(s, card);
    for (int i = 0; i < rows; i++) {
        if (i > 0)
            draw_separator(s, x + 14, y + i * ROW_H, w - 28);
        draw_row(s, gfx_rect_make(x, y + i * ROW_H, w, ROW_H), labels[i], NULL, values[i]);
    }
    y += card.h + 12;
    y = draw_note(s, x, y, w,
                  "Kovalen uses the screen mode chosen when the computer starts; it has no "
                  "driver that could change it while running. For another resolution, change "
                  "the virtual machine's display settings (in VMware: Settings, Display) and "
                  "restart Kovalen.");
    return y - area.y;
}

static void activate(int id, int value)
{
    (void)id;
    (void)value;
}

const struct page page_display = {
    .name = "Display",
    .key = "display",
    .keywords = "Brightness|Dim=Brightness|Resolution|Screen size=Resolution|Monitor=Resolution|"
                "Aspect ratio|Pixels|Colours|Room for windows",
    .icon = ICON_DISPLAY,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .key_press = key,
    .slide = slide,
};
