/*
 * page_about.c - About: what this computer and this LearnOS are.
 *
 * Where each fact comes from:
 *   processor model   the CPUID instruction - any program may execute it
 *                     (leaves 0x80000002-4 hold the "brand string", as the
 *                     kernel's own boot screen shows it)
 *   processors        SYS_CPU_STATS: one entry per processor that runs
 *                     programs
 *   memory, programs, kernel log problems, uptime
 *                     SYS_SYSTEM_INFO (as the desktop's About box)
 *   screen            SYS_DISPLAY_INFO
 * The numbers that change (uptime, memory, programs) are read again
 * every second while the page is shown.
 */
#include "settingsapp.h"

static char cpu_model[49];
static int cpu_count;
static struct system_info sys;
static bool have_sys;
static struct display_info screen;
static bool have_screen;

static void cpuid(uint32_t leaf, uint32_t out[4])
{
    __asm__ volatile ("cpuid" : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                      : "a"(leaf), "c"(0));
}

static void read_cpu_model(void)
{
    uint32_t r[4];
    cpuid(0x80000000u, r);
    if (r[0] < 0x80000004u) {
        strlcpy(cpu_model, "x86-64 processor", sizeof cpu_model);
        return;
    }
    for (uint32_t i = 0; i < 3; i++) {
        cpuid(0x80000002u + i, r);
        memcpy(cpu_model + i * 16, r, 16);
    }
    cpu_model[48] = '\0';
    /* The string is often padded with spaces at the front: skip them. */
    size_t start = 0;
    while (cpu_model[start] == ' ')
        start++;
    memmove(cpu_model, cpu_model + start, strlen(cpu_model + start) + 1);
    size_t n = strlen(cpu_model);
    while (n > 0 && cpu_model[n - 1] == ' ')
        cpu_model[--n] = '\0';
    if (n == 0)
        strlcpy(cpu_model, "x86-64 processor", sizeof cpu_model);
}

static void refresh(void)
{
    static struct cpu_stats stats[CPU_STATS_MAX];
    long n = cpu_stats(stats, CPU_STATS_MAX);
    cpu_count = n < 0 ? 0 : (int)n;
    have_sys = system_info(&sys) == 0;
    have_screen = display_info(&screen) == 0;
}

static void enter(void)
{
    if (cpu_model[0] == '\0')
        read_cpu_model();
    refresh();
}

static bool tick(void)
{
    refresh();
    return true;
}

/* The LearnOS mark: the boot screen's blue, as a rounded tile with the
 * name's first letter. */
static void draw_logo(struct gfx_surface *s, int32_t x, int32_t y, int32_t size)
{
    struct gfx_rect r = gfx_rect_make(x, y, size, size);
    gfx_draw_shadow(s, r, size / 4, 12, gfx_rgba(0, 0, 0, 0x70));
    /* A rounded tile with a top-to-bottom gradient: the tile is drawn in
     * 2-pixel bands, each clipped to its band in its own colour, so the
     * corners stay smooth (gfx_fill_gradient only fills rectangles). */
    struct gfx_rect saved = s->clip;
    for (int32_t band = 0; band < size; band += 2) {
        gfx_set_clip(s, gfx_rect_intersect(saved, gfx_rect_make(x, y + band, size, 2)));
        gfx_fill_round_rect(s, r, size / 4, gfx_mix(gfx_rgb(0x7A, 0xB2, 0xFF),
                                                    gfx_rgb(0x1F, 0x5F, 0xB0),
                                                    (uint32_t)(band * 255 / size)));
    }
    s->clip = saved;
    /* An "L" and a cursor block after it, drawn as strokes. */
    float u = (float)size / 16.0f;
    float lx = (float)x + 4.5f * u, ty = (float)y + 3.5f * u, by = (float)y + 12.0f * u;
    gfx_draw_line_smooth(s, lx, ty, lx, by, 1.8f * u, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_draw_line_smooth(s, lx, by, lx + 4.2f * u, by, 1.8f * u, gfx_rgb(0xFF, 0xFF, 0xFF));
    gfx_fill_round_rect(s, gfx_rect_make((int32_t)((float)x + 10.0f * u), (int32_t)(by - 1.3f * u),
                                         (int32_t)(2.6f * u), (int32_t)(2.2f * u)),
                        2, gfx_rgba(0xFF, 0xFF, 0xFF, 0xD0));
}

static int32_t draw(struct gfx_surface *s, struct gfx_rect area)
{
    int32_t x = area.x, w = area.w, y = area.y;

    /* The name, big. */
    struct gfx_rect hero = gfx_rect_make(x, y, w, 124);
    draw_card(s, hero);
    draw_logo(s, x + 26, y + 26, 72);
    gfx_draw_text(s, fonts.large, x + 120, y + 26, OS_NAME, COLOR_TEXT);
    gfx_draw_text(s, fonts.normal, x + 122, y + 26 + fonts.large->line_height + 2,
                  "Version " OS_VERSION " \xC2\xB7 x86-64", COLOR_TEXT_2);
    gfx_draw_text_wrapped(s, fonts.small, gfx_rect_make(x + 122, y + 84, w - 140, 34),
                          "A small operating system written to learn how they work, every "
                          "part of it.", GFX_ALIGN_LEFT, COLOR_TEXT_3);
    y += hero.h + 20;

    y = draw_heading(s, x, y, w, "This computer");
    char processors[96], memory[96], display[48], uptime[64], programs[48], health[96];
    snprintf(processors, sizeof processors, "%d \xC3\x97 %s", cpu_count > 0 ? cpu_count : 1,
             cpu_model);
    if (have_sys) {
        char total[32], available[32];
        format_size(sys.ram_managed, total, sizeof total);
        format_size(sys.ram_available, available, sizeof available);
        snprintf(memory, sizeof memory, "%s (%s free)", total, available);
        snprintf(programs, sizeof programs, "%u running", sys.processes);
        if (sys.log_warnings + sys.log_failures == 0)
            strlcpy(health, "No problems reported", sizeof health);
        else
            snprintf(health, sizeof health, "%u warning%s, %u failure%s ('log problems')",
                     sys.log_warnings, sys.log_warnings == 1 ? "" : "s", sys.log_failures,
                     sys.log_failures == 1 ? "" : "s");
    } else {
        strlcpy(memory, "unknown", sizeof memory);
        strlcpy(programs, "unknown", sizeof programs);
        strlcpy(health, "unknown", sizeof health);
    }
    if (have_screen)
        snprintf(display, sizeof display, "%u \xC3\x97 %u", screen.width, screen.height);
    else
        strlcpy(display, "none", sizeof display);
    format_duration(uptime_ms(), uptime, sizeof uptime);

    const char *labels[] = { "Processor", "Memory", "Screen", "Running for", "Programs",
                             "Kernel log" };
    const char *values[] = { processors, memory, display, uptime, programs, health };
    int rows = 6;
    struct gfx_rect card = gfx_rect_make(x, y, w, rows * ROW_H);
    draw_card(s, card);
    for (int i = 0; i < rows; i++) {
        if (i > 0)
            draw_separator(s, x + 14, y + i * ROW_H, w - 28);
        draw_row(s, gfx_rect_make(x, y + i * ROW_H, w, ROW_H), labels[i], NULL, values[i]);
    }
    y += card.h + 12;
    y = draw_note(s, x, y, w,
                  "Memory is what LearnOS manages - a little less than the virtual machine "
                  "has, as the firmware and the kernel keep some. The Task Manager shows "
                  "what each program uses; in the Terminal, 'mem' and 'cpus' tell more.");
    return y - area.y;
}

static void activate(int id, int value)
{
    (void)id;
    (void)value;
}

const struct page page_about = {
    .name = "About",
    .keywords = "Version|Processor|CPU|Memory|RAM|Uptime|Programs|System",
    .icon = ICON_ABOUT,
    .enter = enter,
    .draw = draw,
    .activate = activate,
    .tick = tick,
};
