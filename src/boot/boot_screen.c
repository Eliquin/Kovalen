/*
 * boot_screen.c - the boot screen: logo, boot messages, progress bar.
 * See boot_screen.h for the picture.
 *
 * HOW IT IS BUILT
 * Everything is measured in text cells (16 x 18 pixels with our font), so
 * the pictures line up with the text grid the messages use:
 *
 *   row 1 ..             the logo: "Kovalen" in the 8x8 font scaled up
 *                        (as large as fits), each font row drawn as a bar
 *                        with a dark gap under it - the "scan line" look -
 *                        and a light-to-dark blue gradient. Beside it a
 *                        white divider and three lines about this build.
 *   then                 a blue line across the screen
 *   log_top..log_bottom  the TEXT WINDOW: the boot messages scroll here
 *   rows - 6             what is being done now ("Setting up memory...")
 *                        and how far the boot is (72%)
 *   rows - 5             the progress bar
 *   rows - 3             a blue line
 *   rows - 2             the footer
 *
 * The sizes adapt to the screen: on 1280x800 the logo is 13x scaled; on
 * 800x600 it shrinks to fit beside the build information. Below about
 * 640x480 there is no room, and the plain console is used instead.
 *
 * LOCKING
 * All drawing happens inside console_draw(), which holds the console lock:
 * a message printed at the same moment by another thread (or an interrupt
 * handler) can never be drawn half-way through a picture.
 */
#include <stdint.h>
#include <stddef.h>
#include "boot/boot_screen.h"
#include "boot/build_info.h"
#include "boot/boot_policy.h"
#include "kernel.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "input/input.h"
#include "input/tty.h"
#include "lib/klog.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "sched/thread.h"
#include "boot/boot_info.h"
#include "fs/vfs.h"
#include "proc/cred.h"
#include "mm/kheap.h"

/* ------------------------------------------------------------ colours -- */

#define BS_BACKGROUND   0x05070C    /* almost black, a hint of blue        */
#define BS_TEXT         0xD9DEE7    /* the messages                        */
#define BS_BLUE         0x3D86F5    /* lines, the bar, the build info      */
#define BS_LOGO_TOP     0x7AB2FF    /* the logo's gradient                 */
#define BS_LOGO_BOTTOM  0x2C66DD
#define BS_WHITE        0xF2F4F8    /* divider, bar outline, labels        */
#define BS_BAR_EMPTY    0x111827    /* the part of the bar still to go     */

/* The console's normal colours, for after the boot (as in shell.c). */
#define CONSOLE_BACKGROUND COLOR_BLUE
#define CONSOLE_TEXT       COLOR_GRAY

#define LOGO_TEXT   "Kovalen"
#define TAGLINE     "A new journey begins..."
#define LINE_THICKNESS 3

/* ------------------------------------------------------------- layout -- */

static struct {
    bool     active;             /* the boot screen is up                  */
    int64_t  cell_w, cell_h;     /* one text cell in pixels                */
    uint64_t cols, rows;         /* the text grid                          */
    int64_t  width, height;      /* the screen in pixels                   */
    int64_t  margin;             /* left/right margin in pixels            */
    uint64_t margin_cols;        /* ... in text columns                    */

    unsigned logo_scale;         /* 0 = no logo (narrow screen)            */
    int64_t  logo_x, logo_y;
    int64_t  divider_x;
    int64_t  info_x, info_y;
    int64_t  header_height;      /* logo or info, whichever is taller      */
    int64_t  rule_y;             /* the line under the header              */

    uint64_t log_top, log_bottom;    /* the text window's rows             */
    uint64_t label_row, bar_row, rule2_row, footer_row;

    unsigned percent;            /* progress so far                        */
    char     task[64];           /* what is being done                     */
} layout;

/* The three lines beside the logo. */
static char info_lines[3][48];

/* "2026" from the build date, or "" if the date is unknown. */
static void build_year(char out[5])
{
    out[0] = '\0';
    for (int i = 0; i < 4; i++)
        if (kovalen_build_date[i] < '0' || kovalen_build_date[i] > '9')
            return;
    memcpy(out, kovalen_build_date, 4);
    out[4] = '\0';
}

/*
 * Work out where everything goes. Returns false if the screen is too
 * small for the boot screen (then it isn't used).
 */
static bool compute_layout(void)
{
    layout.cols = screen_columns();
    layout.rows = screen_rows();
    layout.cell_w = (int64_t)screen_cell_width();
    layout.cell_h = (int64_t)screen_cell_height();
    layout.width = (int64_t)screen_width();
    layout.height = (int64_t)screen_height();
    if (layout.cols < 40 || layout.rows < 24)
        return false;

    layout.margin_cols = layout.cols >= 60 ? 2 : 1;
    layout.margin = (int64_t)layout.margin_cols * layout.cell_w;

    /* A development build says so where the version is: its policy lets
     * changed boot files go (boot/boot_policy.h). */
    ksnprintf(info_lines[0], sizeof info_lines[0], "%s%s", KOVALEN_VERSION,
              boot_policy_built() == BOOT_POLICY_RELEASE ? "" : " - DEVELOPMENT BUILD");
    ksnprintf(info_lines[1], sizeof info_lines[1], "x86_64 learning kernel");
    ksnprintf(info_lines[2], sizeof info_lines[2], "Build %s", kovalen_build_date);
    int64_t info_w = 0;
    for (int i = 0; i < 3; i++) {
        int64_t w = (int64_t)screen_text_width(info_lines[i], 2);
        if (w > info_w)
            info_w = w;
    }
    int64_t info_h = 3 * layout.cell_h;

    /*
     * The logo as large as fits: beside it go a gap, the divider, another
     * gap and the info text. At most 1/6 of the screen's height, and not
     * absurdly large on huge screens.
     */
    int64_t gap = 2 * layout.cell_w;
    int64_t logo_room = layout.width - 2 * layout.margin - 2 * gap - LINE_THICKNESS - info_w;
    int64_t logo_chars = (int64_t)strlen(LOGO_TEXT);
    int64_t scale = logo_room / (logo_chars * 8);
    int64_t max_by_height = layout.height / 6 / 8;
    if (scale > max_by_height)
        scale = max_by_height;
    if (scale > 16)
        scale = 16;
    layout.logo_scale = scale >= 3 ? (unsigned)scale : 0;

    int64_t logo_w = layout.logo_scale * 8 * logo_chars;
    int64_t logo_h = layout.logo_scale * 8;
    layout.header_height = logo_h > info_h ? logo_h : info_h;
    layout.logo_x = layout.margin;
    layout.logo_y = layout.cell_h + (layout.header_height - logo_h) / 2;
    if (layout.logo_scale > 0) {
        layout.divider_x = layout.logo_x + logo_w + gap;
        layout.info_x = layout.divider_x + LINE_THICKNESS + gap;
    } else {
        layout.divider_x = -1;                      /* no logo, no divider */
        layout.info_x = layout.margin;
    }
    layout.info_y = layout.cell_h + (layout.header_height - info_h) / 2;

    /* The line under the header, half a row below it; the messages start
     * on the first whole row after that. */
    layout.rule_y = layout.cell_h + layout.header_height + layout.cell_h / 2;
    int64_t log_top_px = layout.rule_y + LINE_THICKNESS + layout.cell_h / 2;
    layout.log_top = (uint64_t)((log_top_px + layout.cell_h - 1) / layout.cell_h);

    layout.footer_row = layout.rows - 2;
    layout.rule2_row = layout.rows - 3;
    layout.bar_row = layout.rows - 5;
    layout.label_row = layout.rows - 6;
    layout.log_bottom = layout.rows - 7;            /* one empty row before the label */
    return layout.log_bottom >= layout.log_top + 6;   /* room for some messages? */
}

/* ------------------------------------------------------------ drawing -- */

static int64_t row_y(uint64_t row)
{
    return (int64_t)row * layout.cell_h;
}

static void draw_label_and_bar(void)
{
    const struct screen_text_style text = { .scale = 2, .color = BS_WHITE };
    int64_t y = row_y(layout.label_row);
    int64_t inner_w = layout.width - 2 * layout.margin;

    /* "Setting up memory...                                 72%" */
    screen_fill_rect(0, y, layout.width, layout.cell_h, BS_BACKGROUND);
    char percent[8];
    ksnprintf(percent, sizeof percent, "%u%%", layout.percent);
    int64_t percent_x = layout.width - layout.margin - (int64_t)screen_text_width(percent, 2);
    screen_draw_text(percent_x, y + 1, percent, &text);

    /* The label, cut short if it would run into the percentage (labels
     * are ASCII, so characters = bytes). */
    char label[96];
    ksnprintf(label, sizeof label, "%s%s", layout.task,
              layout.percent < 100 ? "..." : "");
    int64_t room = (percent_x - layout.cell_w - layout.margin) / layout.cell_w;
    if (room < 0)
        room = 0;
    if ((int64_t)strlen(label) > room)
        label[room] = '\0';
    screen_draw_text(layout.margin, y + 1, label, &text);

    /* The bar: a 2-pixel white outline, filled blue as far as we got. */
    int64_t bar_y = row_y(layout.bar_row) + 1;
    int64_t bar_h = layout.cell_h - 2;
    int64_t x = layout.margin;
    screen_fill_rect(x, bar_y, inner_w, 2, BS_WHITE);
    screen_fill_rect(x, bar_y + bar_h - 2, inner_w, 2, BS_WHITE);
    screen_fill_rect(x, bar_y, 2, bar_h, BS_WHITE);
    screen_fill_rect(x + inner_w - 2, bar_y, 2, bar_h, BS_WHITE);
    int64_t fill_max = inner_w - 6;                 /* inside, 1 pixel apart */
    int64_t fill = fill_max * layout.percent / 100;
    screen_fill_rect(x + 3, bar_y + 3, fill, bar_h - 6, BS_BLUE);
    screen_fill_rect(x + 3 + fill, bar_y + 3, fill_max - fill, bar_h - 6, BS_BAR_EMPTY);
}

static void draw_frame(void *context)
{
    (void)context;
    screen_set_background(BS_BACKGROUND);
    screen_set_color(BS_TEXT);
    screen_reset();                                 /* everything dark */

    /* The logo, with scan lines: a quarter of each font row left dark. */
    if (layout.logo_scale > 0) {
        const struct screen_text_style logo = {
            .scale = layout.logo_scale,
            .color = BS_LOGO_TOP,
            .color_bottom = BS_LOGO_BOTTOM,
            .gap = layout.logo_scale / 4 > 0 ? layout.logo_scale / 4 : 1,
        };
        screen_draw_text(layout.logo_x, layout.logo_y, LOGO_TEXT, &logo);
        screen_fill_rect(layout.divider_x, layout.cell_h, LINE_THICKNESS,
                         layout.header_height, BS_WHITE);
    }
    const struct screen_text_style info = { .scale = 2, .color = BS_BLUE };
    for (int i = 0; i < 3; i++)
        screen_draw_text(layout.info_x, layout.info_y + i * layout.cell_h + 1,
                         info_lines[i], &info);

    /* The lines across. */
    int64_t inner_w = layout.width - 2 * layout.margin;
    screen_fill_rect(layout.margin, layout.rule_y, inner_w, LINE_THICKNESS, BS_BLUE);
    screen_fill_rect(layout.margin, row_y(layout.rule2_row) + layout.cell_h / 2,
                     inner_w, LINE_THICKNESS, BS_BLUE);

    /* The footer: name and year left, the tagline (slanted, if there is
     * room for it) in the middle, ">>>" right. */
    char left[32], year[5];
    build_year(year);
    ksnprintf(left, sizeof left, year[0] ? "Kovalen \xC2\xA9 %s" : "Kovalen", year);
    const struct screen_text_style footer = { .scale = 2, .color = BS_BLUE };
    const struct screen_text_style tagline = { .scale = 2, .color = BS_BLUE, .slant = 4 };
    int64_t y = row_y(layout.footer_row) + 1;
    int64_t left_end = screen_draw_text(layout.margin, y, left, &footer);
    int64_t right_x = layout.width - layout.margin - (int64_t)screen_text_width(">>>", 2);
    screen_draw_text(right_x, y, ">>>", &footer);
    int64_t tag_w = (int64_t)screen_text_width(TAGLINE, 2);
    int64_t tag_x = (layout.width - tag_w) / 2;
    if (tag_x > left_end + layout.cell_w && tag_x + tag_w + layout.cell_w < right_x)
        screen_draw_text(tag_x, y, TAGLINE, &tagline);

    draw_label_and_bar();

    /* From now on, text goes between the two lines. */
    screen_set_text_window(layout.log_top, layout.log_bottom, layout.margin_cols,
                           layout.cols - layout.margin_cols);
}

static void draw_progress(void *context)
{
    (void)context;
    draw_label_and_bar();
}

/* Back to the normal console for the shell. */
static void restore_console(void *context)
{
    (void)context;
    screen_set_background(CONSOLE_BACKGROUND);
    screen_set_color(CONSOLE_TEXT);
    screen_reset();
}

/* --------------------------------------------------------------- API -- */

void boot_screen_start(void)
{
    if (screen_width() == 0 || !compute_layout())
        return;                         /* plain console (or serial only) */
    layout.percent = 0;
    strlcpy(layout.task, "Starting", sizeof layout.task);
    console_draw(draw_frame, NULL);
    layout.active = true;
}

void boot_screen_progress(unsigned percent, const char *task)
{
    if (!layout.active)
        return;
    if (percent > 100)
        percent = 100;
    if (percent > layout.percent)
        layout.percent = percent;
    strlcpy(layout.task, task, sizeof layout.task);
    console_draw(draw_progress, NULL);
}

/* Keys pressed so far (any key, any time). */
static uint64_t key_presses(void)
{
    struct input_state state;
    input_get_state(&state);
    return state.key_events;
}

static bool have_keyboard(void)
{
    struct input_state state;
    input_get_state(&state);
    return (state.devices & INPUT_DEVICE_KEYBOARD) != 0;
}

/*
 * Wait up to `ms` milliseconds or until a key is pressed. `label_format`
 * (with one %lu for the seconds left) is shown and updated every second;
 * NULL leaves the label as it is.
 */
static void pause_for_reader(uint64_t ms, const char *label_format)
{
    uint64_t start_keys = key_presses();
    uint64_t end = timer_uptime_ms() + ms;
    uint64_t shown_seconds = UINT64_MAX;
    for (;;) {
        uint64_t now = timer_uptime_ms();
        if (now >= end || key_presses() != start_keys)
            break;
        uint64_t seconds_left = (end - now + 999) / 1000;
        if (label_format != NULL && seconds_left != shown_seconds) {
            ksnprintf(layout.task, sizeof layout.task, label_format, seconds_left);
            console_draw(draw_progress, NULL);
            shown_seconds = seconds_left;
        }
        thread_sleep_ms(20);
    }
    /* The key that ended the pause is not meant for the shell. */
    tty_discard_input();
}

/* ------------------------------------------------- when to pause -- */

static enum boot_pause pause_policy = BOOT_PAUSE_PROBLEMS;

static bool word_is(const char *s, size_t n, const char *word)
{
    return n == strlen(word) && memcmp(s, word, n) == 0;
}

static bool policy_word(const char *s, size_t n, enum boot_pause *out)
{
    if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
        s++;
        n -= 2;
    }
    static const char *const words[] = { "always", "problems", "failures", "never" };
    for (int i = 0; i < 4; i++)
        if (word_is(s, n, words[i])) {
            *out = (enum boot_pause)i;
            return true;
        }
    return false;
}

enum boot_pause boot_pause_parse(const char *text, size_t size, enum boot_pause fallback)
{
    bool in_pause = false;
    size_t i = 0;
    while (i < size) {
        size_t end = i;
        while (end < size && text[end] != '\n')
            end++;
        const char *s = text + i;
        size_t n = end - i;
        i = end + 1;
        while (n > 0 && (*s == ' ' || *s == '\t')) {
            s++;
            n--;
        }
        while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
            n--;
        if (n == 0 || *s == '#')
            continue;
        if (*s == '[') {
            in_pause = word_is(s, n, "[pause]");
            continue;
        }
        if (!in_pause || n < 4 || memcmp(s, "when", 4) != 0)
            continue;
        size_t k = 4;
        while (k < n && (s[k] == ' ' || s[k] == '\t'))
            k++;
        if (k == n || s[k] != '=')
            continue;
        k++;
        while (k < n && (s[k] == ' ' || s[k] == '\t'))
            k++;
        enum boot_pause p;
        if (policy_word(s + k, n - k, &p))
            return p;
    }
    return fallback;
}

void boot_screen_choose_pause(void)
{
    /* Without a choice: a development build pauses for warnings too, a
     * release build only for failures (PLAN.md Boot hardening item 6). */
    pause_policy = boot_policy_built() == BOOT_POLICY_RELEASE ? BOOT_PAUSE_FAILURES
                                                              : BOOT_PAUSE_PROBLEMS;
    static const char *const options[] = { "bootpause=always", "bootpause=problems",
                                           "bootpause=failures", "bootpause=never" };
    for (int i = 0; i < 4; i++)
        if (boot_cmdline_has(options[i])) {
            pause_policy = (enum boot_pause)i;
            return;
        }
    if (boot_cmdline_has("nopause")) {
        pause_policy = BOOT_PAUSE_NEVER;
        return;
    }
    void *data = NULL;
    size_t size = 0;
    struct cred saved = cred_begin_system_work();
    int err = vfs_read_whole("/home/root/Settings/boot.conf", 4096, &data, &size);
    cred_end_system_work(saved);
    if (err == 0) {
        pause_policy = boot_pause_parse(data, size, pause_policy);
        kfree(data);
    }
}

enum boot_pause boot_screen_pause(void)
{
    return pause_policy;
}

void boot_screen_finish(bool pause)
{
    struct klog_counts counts;
    klog_get_counts(&counts);
    uint64_t problems = counts.warn + counts.fail;
    switch (pause_policy) {
    case BOOT_PAUSE_ALWAYS:   break;
    case BOOT_PAUSE_PROBLEMS: pause = pause && problems > 0; break;
    case BOOT_PAUSE_FAILURES: pause = pause && counts.fail > 0; break;
    case BOOT_PAUSE_NEVER:    pause = false; break;
    }

    if (layout.active) {
        layout.percent = 100;
        if (problems == 0)
            strlcpy(layout.task, "Ready", sizeof layout.task);
        else
            ksnprintf(layout.task, sizeof layout.task, "Ready, with %lu problem(s)", problems);
        console_draw(draw_progress, NULL);

        /*
         * All well: a moment to see it, then on. Problems: time to read
         * them - a key press ends the wait (with no keyboard to press, a
         * shorter wait and no promise about keys).
         */
        if (pause) {
            if (problems == 0)
                pause_for_reader(1500, NULL);
            else if (have_keyboard())
                pause_for_reader(15000, "Problems found - any key continues (%lus)");
            else
                pause_for_reader(8000, "Problems found - continuing in %lus");
        }
        console_draw(restore_console, NULL);
        layout.active = false;
    }
    klog_boot_finished();
}
