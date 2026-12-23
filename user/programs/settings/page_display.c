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
 * the slider's last value is saved by work() once the hand rests.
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

static bool save_pending;               /* a value not yet saved            */

static int brightness(void)
{
    return (int)settings_get_int_in(app.desktop, "display", "brightness", BRIGHT_MAX, BRIGHT_MIN,
                                    BRIGHT_MAX);
}

/* Change it (clamped); saved at most every SAVE_EVERY_MS while the slider
 * moves (work() saves the last value), so the screen follows the hand. */
static void set_brightness(int percent)
{
    if (app.desktop == NULL)
        return;
    if (percent < BRIGHT_MIN)
        percent = BRIGHT_MIN;
    if (percent > BRIGHT_MAX)
        percent = BRIGHT_MAX;
    if (percent != brightness())
        settings_set_int(app.desktop, "display", "brightness", percent);
    if (!settings_dirty(app.desktop))
        return;
    uint64_t now = uptime_ms();
    if (now - last_save_ms >= SAVE_EVERY_MS) {
        last_save_ms = now;
        save_pending = false;
        app_save_desktop();
    } else {
        save_pending = true;
        app_work_soon();
    }
}

static uint64_t work(uint64_t now)
{
    if (!save_pending)
        return UINT64_MAX;
    if (now - last_save_ms < SAVE_EVERY_MS)
        return last_save_ms + SAVE_EVERY_MS;
    save_pending = false;
    last_save_ms = now;
    if (app.desktop != NULL && settings_dirty(app.desktop))
        app_save_desktop();
    return UINT64_MAX;
}

/* ------------------------------------------------------------ the page -- */

/* A drawing of the screen, to scale, its size written on it. */
static void paint_screen(void *user, struct gfx_surface *s, struct gfx_rect r,
                         const struct kui_theme *theme, uint32_t scale)
{
    (void)user;
    (void)theme;
    uint32_t sw = have_info ? info.width : (uint32_t)app.screen_w;
    uint32_t sh = have_info ? info.height : (uint32_t)app.screen_h;
    int32_t pw = r.w * 2 / 3 > (int32_t)(260 * scale / 100) ? (int32_t)(260 * scale / 100)
                                                             : r.w * 2 / 3;
    int32_t ph = sw > 0 ? (int32_t)((int64_t)pw * sh / sw) : pw * 10 / 16;
    if (ph > r.h - 30)
        ph = r.h - 30;
    struct gfx_rect screen = gfx_rect_make(r.x + (r.w - pw) / 2, r.y + 8, pw, ph);
    gfx_fill_round_rect(s, gfx_rect_inset(screen, -6), 8, gfx_rgb(0x12, 0x12, 0x12));
    gfx_draw_round_rect(s, gfx_rect_inset(screen, -6), 8, 1, gfx_rgba(0x80, 0x80, 0x80, 0x60));
    gfx_fill_gradient(s, screen, gfx_rgb(0x1E, 0x3A, 0x6E), gfx_rgb(0x2D, 0x7D, 0xD2),
                      GFX_VERTICAL);
    char size_text[48];
    snprintf(size_text, sizeof size_text, "%u \xC3\x97 %u", sw, sh);
    gfx_draw_text_in(s, fonts.title, screen, size_text, GFX_ALIGN_CENTER,
                     gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_fill_rect(s, gfx_rect_make(screen.x + screen.w / 2 - 12, screen.y + screen.h + 6, 24, 8),
                  gfx_rgb(0x20, 0x20, 0x20));
    gfx_fill_round_rect(s, gfx_rect_make(screen.x + screen.w / 2 - 36, screen.y + screen.h + 13,
                                         72, 5), 2, gfx_rgb(0x20, 0x20, 0x20));
}

static struct kui_painter screen_painter = { .paint = paint_screen };

static void view(kui_ui *ui)
{
    uint32_t sw = have_info ? info.width : (uint32_t)app.screen_w;
    uint32_t sh = have_info ? info.height : (uint32_t)app.screen_h;

    screen_painter.version = (uint64_t)sw << 32 | sh;
    kui_custom(ui, .painter = &screen_painter, .width = KUI_GROW, .height = KUI_FIXED(200),
               .background = KUI_TOKEN(KUI_C_CARD), .border = KUI_TOKEN(KUI_C_CARD_BORDER),
               .radius = 8, .name = "Picture of the screen");

    part_heading(ui, "Brightness");
    part_card_open(ui, "brightness");
    char text[16];
    snprintf(text, sizeof text, "%d %%", brightness());
    part_slider(ui, "Brightness", text, ID_BRIGHTNESS, brightness(), BRIGHT_MIN, BRIGHT_MAX,
                BRIGHT_STEP, app.desktop != NULL);
    part_close(ui);
    part_note(ui, wm_standalone()
                      ? "The desktop sets it, and is not running now: the setting is kept for "
                        "when it is."
                      : "The screen's own backlight where Kovalen can set it; elsewhere the "
                        "desktop darkens its picture. 20 % is the least, so the screen never "
                        "goes black. The power menu on the panel has the same slider.");

    part_heading(ui, "This screen");
    char size_text[48], aspect[32], format[64], work_text[64], pixels[48];
    snprintf(size_text, sizeof size_text, "%u \xC3\x97 %u", sw, sh);
    aspect_text(sw, sh, aspect, sizeof aspect);
    uint64_t count = (uint64_t)sw * sh;
    snprintf(pixels, sizeof pixels, "%u.%u million", (unsigned)(count / 1000000),
             (unsigned)(count / 100000 % 10));
    if (!have_info)
        strlcpy(format, "unknown", sizeof format);
    else if (info.format == DISPLAY_FORMAT_XRGB8888)
        strlcpy(format, "32-bit colour (8 bits each for red, green, blue)", sizeof format);
    else
        snprintf(format, sizeof format, "format %u", info.format);
    if (wm_standalone())
        strlcpy(work_text, "all of it (no desktop is running)", sizeof work_text);
    else
        snprintf(work_text, sizeof work_text, "%d \xC3\x97 %d (the rest is the panel)",
                 (int)app.screen_w, (int)app.work_h);
    const char *const labels[] = { "Resolution", "Aspect ratio", "Pixels", "Colours",
                                   "Room for windows" };
    const char *const values[] = { size_text, aspect, pixels, format, work_text };
    part_table(ui, "screen", labels, values, 5);
    part_note(ui, "Kovalen uses the screen mode the firmware chose when the computer started; "
                  "no driver can change it while it runs yet. For another resolution, change "
                  "it in the firmware (or the virtual machine's display settings) and restart.");
}

static void update(int id, int choice, const struct kui_msg *m)
{
    (void)choice;
    if (id == ID_BRIGHTNESS)
        set_brightness((int)m->value);
}

const struct page page_display = {
    .name = "Display",
    .key = "display",
    .keywords = "Brightness|Dim=Brightness|Backlight=Brightness|Resolution|"
                "Screen size=Resolution|Monitor=Resolution|Aspect ratio|Pixels|Colours|"
                "Room for windows",
    .icon = ICON_DISPLAY,
    .enter = enter,
    .view = view,
    .update = update,
    .work = work,
};
