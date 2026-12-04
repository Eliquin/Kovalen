/*
 * page_display.c - Display: what the screen is.
 *
 * Read-only, because that is the truth: LearnOS draws on the framebuffer
 * the boot loader set up (Limine asks the firmware for a graphics mode
 * before the kernel starts) and has no graphics driver that could switch
 * to another mode later. So this page tells what there is - the size,
 * its shape, the pixel format, the room left for windows - from
 * SYS_DISPLAY_INFO and the window manager, and how to get another size:
 * change the virtual machine's display, then restart.
 */
#include "settingsapp.h"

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
                  "LearnOS uses the screen mode chosen when the computer starts; it has no "
                  "driver that could change it while running. For another resolution, change "
                  "the virtual machine's display settings (in VMware: Settings, Display) and "
                  "restart LearnOS.");
    return y - area.y;
}

static void activate(int id, int value)
{
    (void)id;
    (void)value;
}

const struct page page_display = {
    .name = "Display",
    .keywords = "Resolution|Screen size|Aspect ratio|Colours|Monitor",
    .icon = ICON_DISPLAY,
    .group_end = true,
    .enter = enter,
    .draw = draw,
    .activate = activate,
};
