/*
 * dialogs.c - the windows the desktop draws itself: message boxes, the
 * Run box, About Kovalen, and what Shut down / Restart do.
 *
 * These are ordinary windows in the stack (they move, get focus, show on
 * the taskbar) but they have no program behind them: w->client is NULL,
 * w->shown is a surface the desktop allocated, and w->ops says how to
 * draw them and what to do with their input. They are deliberately
 * independent of the programs: a message saying "X has stopped working"
 * must work however broken X was.
 *
 * Each dialog keeps its state in a `struct dialog` (w->data), freed when
 * the window closes. Drawing is always a full repaint of the contents,
 * then window_damage - dialogs are small, so that is cheap.
 */
#include "desktop.h"

#define DIALOG_PAD     14
#define BUTTON_W       84
#define BUTTON_H       26
#define BUTTON_GAP     8
#define FOOTER_H       (BUTTON_H + 2 * 11)
#define MAX_BUTTONS    3
#define MAX_DIALOGS    12               /* message boxes etc. open at once:
                                           room for the copies' progress
                                           boxes (icons.c) and messages   */
#define PROGRESS_STEP  26               /* each progress box below the last */

enum dialog_kind { DIALOG_MESSAGE, DIALOG_RUN, DIALOG_ABOUT, DIALOG_POWER_QUESTION };

struct dialog {
    bool             used;
    enum dialog_kind kind;
    char             text[400];         /* the message (DIALOG_MESSAGE)    */
    const struct icon *icon;            /* shown left of the message       */
    struct text_box  input;             /* DIALOG_RUN                      */
    char             error[120];        /* DIALOG_RUN: why it didn't start */
    const char      *buttons[MAX_BUTTONS];
    int              button_count;
    int              hover;             /* button under the pointer, or -1 */
    int              pressed;           /* button held down, or -1         */
    bool             quiet;             /* closed by the desktop itself    */
    bool             progress;          /* a copy's box (progress_box_open) */
};

/* A fixed pool: a dialog can always be made, even with no memory to spare
 * (that is when "couldn't start" messages are needed most). */
static struct dialog dialogs[MAX_DIALOGS];

static struct dialog *dialog_new(enum dialog_kind kind)
{
    for (int i = 0; i < MAX_DIALOGS; i++)
        if (!dialogs[i].used) {
            memset(&dialogs[i], 0, sizeof dialogs[i]);
            dialogs[i].used = true;
            dialogs[i].kind = kind;
            dialogs[i].hover = -1;
            dialogs[i].pressed = -1;
            return &dialogs[i];
        }
    return NULL;
}

/* ------------------------------------------------------------- layout -- */

/* Buttons sit at the bottom right, the first one (the default) leftmost
 * - like Windows: [  OK  ] [Cancel]. */
static struct gfx_rect button_rect(const struct window *w, int i)
{
    const struct dialog *d = w->data;
    int32_t width = w->shown.width, height = w->shown.height;
    int32_t total = d->button_count * BUTTON_W + (d->button_count - 1) * BUTTON_GAP;
    int32_t x = width - DIALOG_PAD - total + i * (BUTTON_W + BUTTON_GAP);
    return gfx_rect_make(x, height - FOOTER_H + 11, BUTTON_W, BUTTON_H);
}

static int button_at(const struct window *w, int32_t x, int32_t y)
{
    const struct dialog *d = w->data;
    for (int i = 0; i < d->button_count; i++)
        if (gfx_rect_contains(button_rect(w, i), x, y))
            return i;
    return -1;
}

/* The Run box's text field. */
static struct gfx_rect run_input_rect(const struct window *w)
{
    return gfx_rect_make(DIALOG_PAD + 56, 70, w->shown.width - 2 * DIALOG_PAD - 56, 24);
}

/* ------------------------------------------------------------ drawing -- */

/* The common parts: white body, grey footer with the buttons. */
static void draw_frame(struct window *w)
{
    struct gfx_surface *s = &w->shown;
    struct dialog *d = w->data;
    gfx_reset_clip(s);
    gfx_clear(s, gfx_rgb(0xFF, 0xFF, 0xFF));
    struct gfx_rect footer = gfx_rect_make(0, s->height - FOOTER_H, s->width, FOOTER_H);
    gfx_fill_rect(s, footer, WINDOW_BACKGROUND);
    gfx_draw_hline(s, 0, footer.y, s->width, gfx_rgb(0xDF, 0xDF, 0xDF));
    for (int i = 0; i < d->button_count; i++)
        draw_button(s, button_rect(w, i), d->buttons[i], d->hover == i,
                    d->pressed == i && d->hover == i, i == 0);
}

static void message_draw(struct window *w)
{
    struct dialog *d = w->data;
    draw_frame(w);
    struct gfx_surface *s = &w->shown;
    gfx_blend(s, DIALOG_PAD, DIALOG_PAD, &d->icon->medium, gfx_surface_rect(&d->icon->medium), 255);
    int32_t x = DIALOG_PAD + 32 + 12;
    gfx_draw_text_wrapped(s, desktop.font,
                          gfx_rect_make(x, DIALOG_PAD + 6, s->width - x - DIALOG_PAD,
                                        s->height - FOOTER_H - DIALOG_PAD - 6),
                          d->text, GFX_ALIGN_LEFT, TEXT_DARK);
}

static void run_draw(struct window *w)
{
    struct dialog *d = w->data;
    draw_frame(w);
    struct gfx_surface *s = &w->shown;
    const struct icon *icon = icon_get("run");
    gfx_blend(s, DIALOG_PAD, DIALOG_PAD, &icon->medium, gfx_surface_rect(&icon->medium), 255);
    int32_t x = DIALOG_PAD + 32 + 12;
    gfx_draw_text_wrapped(s, desktop.font,
                          gfx_rect_make(x, DIALOG_PAD + 2, s->width - x - DIALOG_PAD, 40),
                          "Type the name of a program, and Kovalen will start it for you. "
                          "Add a file after it to open that file.",
                          GFX_ALIGN_LEFT, TEXT_DARK);
    struct gfx_rect field = run_input_rect(w);
    gfx_draw_text_in(s, desktop.font, gfx_rect_make(DIALOG_PAD, field.y, 52, field.h), "Open:",
                     GFX_ALIGN_LEFT, TEXT_DARK);
    text_box_draw(s, field, &d->input, "e.g. imgview /res/wallpaper.png", true);
    if (d->error[0] != '\0')
        gfx_draw_text_fit(s, desktop.font_small, field.x, field.y + field.h + 6, d->error,
                          field.w, gfx_rgb(0xC4, 0x2B, 0x1C));
}

/* "1 h 5 min", "3 min 12 s". */
static void format_uptime(char *out, size_t size, uint64_t ms)
{
    uint64_t s = ms / 1000, m = s / 60, h = m / 60, days = h / 24;
    if (days > 0)
        snprintf(out, size, "%u d %u h %u min", (unsigned)days, (unsigned)(h % 24),
                 (unsigned)(m % 60));
    else if (h > 0)
        snprintf(out, size, "%u h %u min", (unsigned)h, (unsigned)(m % 60));
    else
        snprintf(out, size, "%u min %u s", (unsigned)m, (unsigned)(s % 60));
}

/* Label: value rows in the About box. */
#define ABOUT_ROWS 7

static void about_draw(struct window *w)
{
    draw_frame(w);
    struct gfx_surface *s = &w->shown;
    /* A banner in the taskbar's colours, with the name big on it. */
    struct gfx_rect banner = gfx_rect_make(0, 0, s->width, 74);
    gfx_fill_gradient(s, banner, gfx_rgb(0x1C, 0x3E, 0x66), gfx_rgb(0x2D, 0x7D, 0xD2), GFX_HORIZONTAL);
    gfx_fill_gradient(s, gfx_rect_make(0, 0, s->width, 30), gfx_rgba(255, 255, 255, 0x30),
                      gfx_rgba(255, 255, 255, 0x00), GFX_VERTICAL);
    const struct icon *icon = icon_get("info");
    gfx_blend(s, DIALOG_PAD, 13, &icon->large, gfx_surface_rect(&icon->large), 255);
    gfx_draw_text(s, desktop.font_huge, DIALOG_PAD + 60, 12, "Kovalen", TEXT_LIGHT);
    gfx_draw_text(s, desktop.font, DIALOG_PAD + 62, 46, "Version " DESKTOP_VERSION, TEXT_LIGHT);

    /* Facts, as label: value rows. */
    char screen[48], uptime[48], keyboard[64], disk[64];
    snprintf(screen, sizeof screen, "%d x %d pixels", (int)desktop.width, (int)desktop.height);
    format_uptime(uptime, sizeof uptime, uptime_ms());
    struct input_state st;
    if (input_state(&st) == 0) {
        st.layout[INPUT_LAYOUT_NAME_MAX - 1] = '\0';
        snprintf(keyboard, sizeof keyboard, "%s%s", st.layout,
                 (st.devices & INPUT_DEVICE_ABSOLUTE) ? ", VMware mouse" : "");
    } else {
        strlcpy(keyboard, "unknown", sizeof keyboard);
    }
    struct fs_info fs;
    if (fs_info("/disk", &fs) == 0)
        snprintf(disk, sizeof disk, "%u MB free of %u MB", (unsigned)(fs.free_bytes >> 20),
                 (unsigned)(fs.total_bytes >> 20));
    else
        strlcpy(disk, "none", sizeof disk);
    /* Memory and health, from the kernel (SYS_SYSTEM_INFO). Drawn when
     * the box opens; it is a snapshot, like Windows' own About box. */
    char memory[64], health[64], programs[64];
    struct system_info sys;
    bool have_sys = system_info(&sys) == 0;
    if (have_sys) {
        /* Available of MANAGED (what programs can actually get), not of
         * the firmware's figure: see src/mm/mem_stats.h. */
        snprintf(memory, sizeof memory, "%u MB available of %u MB (peak use %u MB)",
                 (unsigned)(sys.ram_available >> 20), (unsigned)(sys.ram_managed >> 20),
                 (unsigned)(sys.ram_peak_used >> 20));
        if (sys.log_warnings + sys.log_failures == 0)
            strlcpy(health, "no problems reported", sizeof health);
        else
            snprintf(health, sizeof health, "%u warning(s), %u failure(s) - see 'log'",
                     sys.log_warnings, sys.log_failures);
        /* Programs, not windows: this box is drawn before it joins the
         * window list, so a window count would be one short. */
        snprintf(programs, sizeof programs, "%u running (with the desktop)", sys.processes);
    } else {
        strlcpy(memory, "unknown", sizeof memory);
        strlcpy(health, "unknown", sizeof health);
        strlcpy(programs, "unknown", sizeof programs);
    }
    const char *labels[ABOUT_ROWS] = { "Screen", "Running for", "Memory", "Keyboard", "Disk",
                                       "Programs", "Kernel log" };
    const char *values[ABOUT_ROWS] = { screen, uptime, memory, keyboard, disk, programs,
                                       health };
    int32_t y = banner.h + 12;
    for (int i = 0; i < ABOUT_ROWS; i++, y += 22) {
        gfx_draw_text(s, desktop.font, DIALOG_PAD, y, labels[i], TEXT_GREY);
        gfx_draw_text_fit(s, desktop.font, DIALOG_PAD + 100, y, values[i],
                          s->width - DIALOG_PAD * 2 - 100, TEXT_DARK);
    }
    gfx_draw_text_wrapped(s, desktop.font_small,
                          gfx_rect_make(DIALOG_PAD, y + 6, s->width - 2 * DIALOG_PAD, 34),
                          "A small operating system written to learn how they work: "
                          "x86-64, made for VMware.",
                          GFX_ALIGN_LEFT, TEXT_GREY);
}

static void redraw(struct window *w)
{
    w->ops->draw(w);
    damage(window_content(w));
}

/* ------------------------------------------------------------ closing -- */

static void dialog_close(struct window *w)
{
    struct dialog *d = w->data;
    /* The power button's question closed by the person (X, Esc, Cancel):
     * the kernel must not shut down after all. */
    if (d != NULL && d->kind == DIALOG_POWER_QUESTION && !d->quiet)
        power_policy(POWER_POLICY_BUTTON_CANCEL, 0);
    if (d != NULL)
        d->used = false;
    window_destroy(w);
}

/* Button `i` was clicked (or Enter / Esc). */
static void dialog_button(struct window *w, int i)
{
    struct dialog *d = w->data;
    if (d->kind == DIALOG_POWER_QUESTION && i < 2) {
        /* Shut down / Restart: the usual way (initk), as the menu's. */
        d->quiet = true;
        dialog_close(w);
        power_action(i == 0 ? POWER_OFF : POWER_RESTART);
        return;
    }
    if (d->kind == DIALOG_RUN && i == 0) {
        if (d->input.length == 0)
            return;
        int err = program_launch(d->input.text);
        if (err < 0) {
            snprintf(d->error, sizeof d->error, "Couldn't start \"%s\": %s.", d->input.text,
                     error_name(err));
            redraw(w);
            return;
        }
    }
    dialog_close(w);
}

/* ------------------------------------------------------------- input -- */

static void dialog_pointer(struct window *w, const struct input_event *e)
{
    struct dialog *d = w->data;
    int hit = button_at(w, e->x, e->y);
    bool changed = hit != d->hover;
    d->hover = hit;
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT)) {
        d->pressed = hit;
        changed = true;
    } else if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT)) {
        int pressed = d->pressed;
        d->pressed = -1;
        if (pressed >= 0 && pressed == hit) {
            dialog_button(w, hit);      /* may close w */
            return;
        }
        changed = true;
    }
    if (changed)
        redraw(w);
}

static void dialog_key(struct window *w, const struct input_event *e)
{
    struct dialog *d = w->data;
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        dialog_button(w, 0);
        return;
    }
    if (e->key == KEY_ESCAPE) {
        dialog_close(w);
        return;
    }
    if (d->kind == DIALOG_RUN && text_box_key(&d->input, e)) {
        d->error[0] = '\0';
        redraw(w);
    }
}

static const struct window_ops message_ops = { message_draw, dialog_pointer, dialog_key,
                                               dialog_close };
static const struct window_ops run_ops = { run_draw, dialog_pointer, dialog_key, dialog_close };
static const struct window_ops about_ops = { about_draw, dialog_pointer, dialog_key,
                                             dialog_close };

/* Make the window for dialog d, contents width x height, and show it. */
static struct window *dialog_show(struct dialog *d, const struct window_ops *ops,
                                  const char *title, const char *icon, int32_t width,
                                  int32_t height)
{
    struct window *w = window_new(NULL, title, width, height, 0, icon);
    if (w == NULL) {
        d->used = false;
        return NULL;
    }
    if (d->progress) {
        /* Several copies run at once (K261): each box a step down and
         * right of the ones open, so none hides another. */
        int steps = 0;
        for (int i = 0; i < MAX_DIALOGS; i++)
            steps += dialogs[i].used && dialogs[i].progress && &dialogs[i] != d;
        int32_t step = (steps % 6) * PROGRESS_STEP;
        if (w->frame.y + w->frame.h + step <= desktop.work.y + desktop.work.h &&
            w->frame.x + w->frame.w + step <= desktop.width) {
            w->frame.x += step;
            w->frame.y += step;
            w->restore = w->frame;
        }
    }
    struct gfx_rect c = window_content(w);
    if (gfx_surface_alloc(&w->shown, c.w, c.h) < 0) {
        d->used = false;
        window_destroy(w);              /* never shown: just frees the slot */
        return NULL;
    }
    w->ops = ops;
    w->data = d;
    w->drawn = true;
    ops->draw(w);
    if (window_show_new(w, 0) < 0) {
        d->used = false;
        window_destroy(w);
        return NULL;
    }
    return w;
}

/* ------------------------------------------------------------- public -- */

void message_box(const char *title, const char *text, const char *icon)
{
    struct dialog *d = dialog_new(DIALOG_MESSAGE);
    if (d == NULL)
        return;                         /* eight messages open: enough */
    strlcpy(d->text, text, sizeof d->text);
    d->icon = icon_get(icon);
    d->buttons[0] = "OK";
    d->button_count = 1;
    /* Size: wide enough for a comfortable line, tall enough for the text. */
    int32_t width = 380;
    int32_t text_w = width - DIALOG_PAD * 2 - 44;
    int32_t text_h = gfx_text_wrapped_height(desktop.font, d->text, text_w);
    int32_t body = text_h + 12 > 32 ? text_h + 12 : 32;
    dialog_show(d, &message_ops, title, icon, width, DIALOG_PAD * 2 + body + FOOTER_H);
}

void run_dialog_open(void)
{
    /* One Run box is enough: bring it forward if it is already open. */
    for (int i = 0; i < stack_count; i++)
        if (stack[i]->ops == &run_ops) {
            window_activate(stack[i]);
            return;
        }
    struct dialog *d = dialog_new(DIALOG_RUN);
    if (d == NULL)
        return;
    d->buttons[0] = "OK";
    d->buttons[1] = "Cancel";
    d->button_count = 2;
    dialog_show(d, &run_ops, "Run", "run", 400, 126 + FOOTER_H);
}

void about_open(void)
{
    for (int i = 0; i < stack_count; i++)
        if (stack[i]->ops == &about_ops) {
            window_activate(stack[i]);
            return;
        }
    struct dialog *d = dialog_new(DIALOG_ABOUT);
    if (d == NULL)
        return;
    d->buttons[0] = "OK";
    d->button_count = 1;
    dialog_show(d, &about_ops, "About Kovalen", "info", 420,
                74 + 12 + ABOUT_ROWS * 22 + 46 + FOOTER_H);
}

/* --------------------------------------------------------------- power -- */

/* Fade the whole screen to black and say what is happening, the same
 * picture the kernel then keeps up while it saves and stops (shell/
 * power.c), so the hand-over is seamless. About a third of a second. */
static void fade_out(const char *text)
{
    struct gfx_surface *s = &desktop.display.frame;
    struct gfx_rect all = gfx_rect_make(0, 0, s->width, s->height);
    gfx_reset_clip(s);
    for (int step = 0; step < 8; step++) {
        gfx_fill_rect(s, all, gfx_rgba(0, 0, 0, 0x40));
        gfx_damage_all(&desktop.display.damage);
        gfx_display_present(&desktop.display);
        sleep_ms(40);
    }
    gfx_fill_rect(s, all, gfx_rgb(0, 0, 0));
    gfx_draw_text_in(s, desktop.font_large, all, text, GFX_ALIGN_CENTER, gfx_rgb(0xB0, 0xB0, 0xB0));
    gfx_damage_all(&desktop.display.damage);
    gfx_display_present(&desktop.display);
}

void power_action(unsigned action)
{
    /* power() asks initk, process 1: it lets the foreground program -
     * that's us - or root switch off, stops the services in order, and
     * then the kernel asks every program left to stop (SIGTERM), saves
     * the disks and tells the devices. If it refuses (already shutting
     * down, or initk doesn't answer), say why rather than doing nothing. */
    const char *text = action == POWER_RESTART ? "Restarting..." : "Shutting down...";
    fade_out(text);
    int err = power(action);
    if (err < 0) {
        damage_all();                   /* the desktop back */
        char message[120];
        snprintf(message, sizeof message, "Kovalen couldn't %s: %s.",
                 action == POWER_RESTART ? "restart" : "shut down", error_name(err));
        message_box(action == POWER_RESTART ? "Restart" : "Shut down", message, "info");
    }
}

void log_off(void)
{
    /* The session ends: every program of ours, then the login screen
     * again (the kernel does it all - this desktop is ended with it). */
    logout();
    desktop.quit = true;
}

/* ------------------------------------------- the power policy's dialogs -- */

/* A message box the desktop closes itself later (battery.c): its window
 * id, or 0. */
uint32_t message_box_kept(const char *title, const char *text, const char *icon)
{
    struct dialog *d = dialog_new(DIALOG_MESSAGE);
    if (d == NULL)
        return 0;
    strlcpy(d->text, text, sizeof d->text);
    d->icon = icon_get(icon);
    d->buttons[0] = "OK";
    d->button_count = 1;
    int32_t width = 380;
    int32_t text_w = width - DIALOG_PAD * 2 - 44;
    int32_t text_h = gfx_text_wrapped_height(desktop.font, d->text, text_w);
    int32_t body = text_h + 12 > 32 ? text_h + 12 : 32;
    struct window *w = dialog_show(d, &message_ops, title, icon, width,
                                   DIALOG_PAD * 2 + body + FOOTER_H);
    return w != NULL ? w->id : 0;
}

/* Close a dialog by its window id (gone already: nothing). */
void dialog_close_id(uint32_t id)
{
    struct window *w = id != 0 ? window_find(id) : NULL;
    if (w == NULL || w->client != NULL || w->data == NULL)
        return;
    if (w->ops != &message_ops)
        return;
    struct dialog *d = w->data;
    d->quiet = true;
    dialog_close(w);
}

/* A long copy's box (icons.c): its text changes as the copy goes on; its
 * one button, Cancel - or X, or Esc - closes it, which is how the copy
 * learns it should stop (progress_box_open's caller watches the id). */
uint32_t progress_box_open(const char *title, const char *text)
{
    struct dialog *d = dialog_new(DIALOG_MESSAGE);
    if (d == NULL)
        return 0;
    strlcpy(d->text, text, sizeof d->text);
    d->icon = icon_get("folder");
    d->progress = true;
    d->buttons[0] = "Cancel";
    d->button_count = 1;
    /* Room for three lines: the text changes, the box doesn't. */
    int32_t body = 3 * desktop.font->line_height + 12;
    struct window *w = dialog_show(d, &message_ops, title, "folder", 400,
                                   DIALOG_PAD * 2 + body + FOOTER_H);
    return w != NULL ? w->id : 0;
}

void progress_box_update(uint32_t id, const char *text)
{
    struct window *w = id != 0 ? window_find(id) : NULL;
    if (w == NULL || w->client != NULL || w->ops != &message_ops || w->data == NULL)
        return;
    struct dialog *d = w->data;
    if (strcmp(d->text, text) == 0)
        return;
    strlcpy(d->text, text, sizeof d->text);
    redraw(w);
}

static uint32_t question_id;

static void question_text(struct dialog *d, uint32_t seconds)
{
    snprintf(d->text, sizeof d->text,
             "Shut down Kovalen? Your programs are asked to save first. Without an answer "
             "it shuts down in %u second%s.", seconds, seconds == 1 ? "" : "s");
}

void power_question_show(uint32_t seconds)
{
    struct window *w = question_id != 0 ? window_find(question_id) : NULL;
    if (w != NULL && w->data != NULL && ((struct dialog *)w->data)->kind ==
                                            DIALOG_POWER_QUESTION) {
        struct dialog *d = w->data;
        char before[sizeof d->text];
        strlcpy(before, d->text, sizeof before);
        question_text(d, seconds);
        if (strcmp(before, d->text) != 0)
            redraw(w);
        return;
    }
    struct dialog *d = dialog_new(DIALOG_POWER_QUESTION);
    if (d == NULL)
        return;
    question_text(d, seconds);
    d->icon = icon_get("info");
    d->buttons[0] = "Shut down";
    d->buttons[1] = "Restart";
    d->buttons[2] = "Cancel";
    d->button_count = 3;
    int32_t width = 400;
    int32_t text_w = width - DIALOG_PAD * 2 - 44;
    int32_t text_h = gfx_text_wrapped_height(desktop.font, d->text, text_w);
    int32_t body = text_h + 12 > 32 ? text_h + 12 : 32;
    w = dialog_show(d, &message_ops, "Shut down?", "info", width,
                    DIALOG_PAD * 2 + body + FOOTER_H);
    question_id = w != NULL ? w->id : 0;
    if (w != NULL)
        window_activate(w);
}

void power_question_close(void)
{
    struct window *w = question_id != 0 ? window_find(question_id) : NULL;
    question_id = 0;
    if (w == NULL || w->data == NULL ||
        ((struct dialog *)w->data)->kind != DIALOG_POWER_QUESTION)
        return;
    ((struct dialog *)w->data)->quiet = true;
    dialog_close(w);
}

bool power_question_open(void)
{
    struct window *w = question_id != 0 ? window_find(question_id) : NULL;
    return w != NULL && w->data != NULL &&
           ((struct dialog *)w->data)->kind == DIALOG_POWER_QUESTION;
}
