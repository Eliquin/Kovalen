/*
 * dialogs.c - the windows the desktop draws itself: message boxes, the
 * Run box, About Kovalen, the power button's question, a copy's progress
 * box, and what Shut down / Restart do.
 *
 * These are ordinary windows in the stack (they move, get focus, show on
 * the taskbar) but they have no program behind them: w->client is NULL,
 * w->shown is a surface the desktop allocated, and w->ops says how to
 * draw them and what to do with their input. They are deliberately
 * independent of the programs: a message saying "X has stopped working"
 * must work however broken X was.
 *
 * Kovalen UI (TK7). Each dialog is a headless kui app (kui_app_create)
 * whose frames the desktop paints into the window's own surface and
 * whose input it translates from its input events - the steps kui_run
 * takes for a program's window (user/kui/run/kovalen.c), without a
 * client in between. So the dialogs look like every app: the person's
 * theme, accent and text size (K481), the toolkit's keyboard use (Tab
 * between the controls, Enter on the focused button, Esc), a focus ring
 * and a meaning tree. A dialog follows a change of theme, accent or
 * text size while open (dialogs_choices_changed); its size and scale are
 * the ones in force when it opened (a new dialog takes new ones).
 *
 * Memory. A dialog's state comes from a fixed pool, and its kui app is
 * small (DIALOG_ELEMENTS elements, DIALOG_TEXT bytes of text). When even
 * that can't be had, a message, the power button's question and a
 * progress box are drawn plainly instead (plain_draw: the text and the
 * buttons, no toolkit), so "X has stopped working" and the question are
 * shown whatever state memory is in. The Run and About boxes, which the
 * person asks for, say instead that memory is short.
 *
 * Agents. The buttons that act on the machine (Shut down, Restart, Run's
 * OK) are KUI_PERSON_ONLY: should the desktop's dialogs ever be offered
 * to agents (K530), no agent can press them.
 *
 * Messages and copying. Ctrl+C in a message box, the question or a
 * progress box copies its title and text (as Windows' message boxes do);
 * About's "Copy details" copies every fact, for a bug report or to give
 * an assistant.
 */
#include "desktop.h"
#include "golden.h"
#include "kui/kui.h"

#define MAX_BUTTONS     3
#define MAX_DIALOGS     12              /* message boxes etc. open at once:
                                           room for the copies' progress
                                           boxes (icons.c) and messages   */
#define PROGRESS_STEP   26              /* each progress box below the last */
#define DIALOG_ELEMENTS 256             /* a dialog's kui elements (About,
                                           the biggest, uses about 60)    */
#define DIALOG_TEXT     (16u * 1024u)   /* ... and its text per frame      */
#define RUN_HISTORY_MAX 16              /* commands kept ([run] history)   */

/* Sizes, in points (the plain fallback's are pixels: PLAIN_...). */
#define PAD            20               /* round the body                  */
#define ICON_PT        32
#define ICON_GAP       14
#define FOOTER_PT      56
#define BUTTON_PT_W    96
#define BUTTON_PT_H    30
#define MESSAGE_PT_W   420
#define RUN_PT_W       460
#define ABOUT_PT_W     480
#define ABOUT_BANNER   84
#define ABOUT_ROW      24

enum dialog_kind { DIALOG_MESSAGE, DIALOG_RUN, DIALOG_ABOUT, DIALOG_POWER_QUESTION };

/* The messages of a dialog's view. */
enum {
    MSG_BUTTON_0 = 1,                   /* .. MSG_BUTTON_0 + MAX_BUTTONS - 1 */
    MSG_COMMAND = 8,                    /* the Run box's field              */
    MSG_KEYS,                           /* keys no control used             */
    MSG_REFRESH,                        /* the state changed outside update */
};

/* The About box's facts: read when it opens, or the reference pictures'
 * fixed ones (dialogs_pictures). */
#define ABOUT_ROWS 9
struct about_facts {
    char version[96], secure_boot[48], screen[48], uptime[48], memory[64], keyboard[64],
         disk[64], programs[64], health[64];
};

struct dialog {
    bool             used;
    enum dialog_kind kind;
    char             title[64];
    char             text[400];         /* message, question, progress     */
    const struct app_icon *icon;            /* shown left of the text          */
    const char      *buttons[MAX_BUTTONS];
    int              button_count;
    bool             quiet;             /* closed by the desktop itself    */
    bool             progress;          /* a copy's box (progress_box_open) */
    struct window   *w;
    /* The toolkit's side; app NULL: drawn plainly (no memory for it). */
    kui_app         *app;
    uint32_t         scale;             /* percent, fixed while it's open  */
    int32_t          text_pt;           /* the wrapped text's height       */
    /* Heights in points that hold a line of their font at the person's
     * text size (up to 200 %; measure_lines): never less than the 100 %
     * look's. */
    struct {
        int32_t caption, field, button, footer, row, title, motto, banner;
    } sz;
    int              chosen;            /* a button pressed in update, acted
                                           on after the event (-1: none)    */
    bool             close_asked;       /* Esc, likewise                   */
    bool             copy_asked;        /* Ctrl+C, likewise                */
    bool             focus_first;       /* give the first control the keys */
    bool             select_all;        /* ... and select the field's text */
    bool             had_keys;          /* was the active window           */
    /* DIALOG_RUN */
    char             command[TEXT_MAX];
    char             typed[TEXT_MAX];   /* what was typed before Up        */
    int              history_at;        /* -1: what was typed              */
    char             error[200];        /* why it didn't start             */
    /* DIALOG_ABOUT */
    struct about_facts facts;
    char             note[64];          /* "Copied." after Copy details    */
    /* The plain fallback */
    int              hover, pressed;
};

/* A fixed pool: a dialog can always be made, even with no memory to spare
 * (that is when "couldn't start" messages are needed most). */
static struct dialog dialogs[MAX_DIALOGS];

/* The self-test (`desktop --selftest dialogs`) runs the dialogs without
 * a screen: what they would do to the machine is noted here instead. */
static struct {
    bool on;
    bool no_kui;                        /* act as if kui_app_create failed */
    int  closed, cancelled, power;      /* power: POWER_OFF/RESTART + 1    */
    int  launch_result;                 /* what "starting" returns         */
    char launched[TEXT_MAX];
    char copied[1024];
} test;

static struct dialog *dialog_new(enum dialog_kind kind)
{
    for (int i = 0; i < MAX_DIALOGS; i++)
        if (!dialogs[i].used) {
            memset(&dialogs[i], 0, sizeof dialogs[i]);
            dialogs[i].used = true;
            dialogs[i].kind = kind;
            dialogs[i].hover = -1;
            dialogs[i].pressed = -1;
            dialogs[i].chosen = -1;
            dialogs[i].history_at = -1;
            return &dialogs[i];
        }
    return NULL;
}

/* Does button i act on the machine (the person's alone)? */
static bool acts(const struct dialog *d, int i)
{
    /* The question's Cancel too: stopping a shutdown the person asked for
     * with the power button is the person's answer, not an agent's. */
    return d->kind == DIALOG_POWER_QUESTION || (d->kind == DIALOG_RUN && i == 0);
}

/* ---------------------------------------------------------- Run history -- */

/* The commands run from the Run box, newest first, in desktop.conf
 * ([run] history), as Windows' Run box remembers its list. */
static char history[RUN_HISTORY_MAX][TEXT_MAX];
static int history_count;
static bool history_loaded;

static void history_load(void)
{
    if (history_loaded)
        return;
    history_loaded = true;
    history_count = 0;
    if (desktop.settings == NULL)
        return;
    const char *items[RUN_HISTORY_MAX];
    size_t n = settings_get_list(desktop.settings, "run", "history", items, RUN_HISTORY_MAX);
    for (size_t i = 0; i < n; i++) {
        /* Outside data (a hand-edited file): only non-empty lines that fit. */
        if (items[i][0] == '\0' || strlen(items[i]) >= TEXT_MAX || strchr(items[i], '\n'))
            continue;
        strlcpy(history[history_count++], items[i], TEXT_MAX);
    }
}

/* `command` ran: to the top of the list (once), the oldest dropped. */
static void history_add(const char *command)
{
    history_load();
    int at = history_count;
    for (int i = 0; i < history_count; i++)
        if (strcmp(history[i], command) == 0) {
            at = i;
            break;
        }
    if (at == history_count && history_count < RUN_HISTORY_MAX)
        history_count++;
    if (at >= RUN_HISTORY_MAX)
        at = RUN_HISTORY_MAX - 1;
    for (int i = at; i > 0; i--)
        memcpy(history[i], history[i - 1], TEXT_MAX);
    strlcpy(history[0], command, TEXT_MAX);
    if (desktop.settings == NULL)
        return;
    const char *items[RUN_HISTORY_MAX];
    for (int i = 0; i < history_count; i++)
        items[i] = history[i];
    /* A settings line holds SETTINGS_LINE_MAX bytes: sixteen long commands
     * don't fit in one. Then the oldest are left out of the file (kept
     * in memory until the desktop ends), so the newest are always saved. */
    size_t keep = (size_t)history_count;
    int err;
    while ((err = settings_set_list(desktop.settings, "run", "history", items, keep)) == -E2BIG &&
           keep > 1)
        keep--;
    if (err == 0)
        settings_save(desktop.settings);    /* a failure: only not kept */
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

/* ---------------------------------------------------------- the facts -- */

static bool facts_fixed;
static struct about_facts fixed_facts;

static void about_facts_read(struct about_facts *f)
{
    if (facts_fixed) {
        *f = fixed_facts;
        return;
    }
    /* The kernel's name and build, and Secure Boot (HWINFO_SYSTEM; the
     * answer is outside data: its strings are ended here). */
    static struct hwinfo_system sys_info;
    memset(&sys_info, 0, sizeof sys_info);
    long rc = hwinfo(HWINFO_SYSTEM, &sys_info, sizeof sys_info, 0);
    if (rc >= (long)HWINFO_SYSTEM_V1_SIZE) {
        sys_info.kernel_name[sizeof sys_info.kernel_name - 1] = '\0';
        sys_info.build_date[sizeof sys_info.build_date - 1] = '\0';
        snprintf(f->version, sizeof f->version, "%s, built %s",
                 sys_info.kernel_name[0] ? sys_info.kernel_name : "unknown",
                 sys_info.build_date[0] ? sys_info.build_date : "at an unknown time");
    } else {
        strlcpy(f->version, "unknown", sizeof f->version);
    }
    const char *sb = "unknown";
    if (rc >= (long)HWINFO_SYSTEM_V2_SIZE)
        switch (sys_info.secure_boot) {
        case HWINFO_SECURE_BOOT_ON:         sb = "on"; break;
        case HWINFO_SECURE_BOOT_OFF:        sb = "off"; break;
        case HWINFO_SECURE_BOOT_SETUP_MODE: sb = "off (setup mode)"; break;
        case HWINFO_SECURE_BOOT_NOT_UEFI:   sb = "not available (BIOS start)"; break;
        default:                            break;
        }
    strlcpy(f->secure_boot, sb, sizeof f->secure_boot);
    snprintf(f->screen, sizeof f->screen, "%d x %d pixels", (int)desktop.width,
             (int)desktop.height);
    format_uptime(f->uptime, sizeof f->uptime, uptime_ms());
    struct input_state st;
    if (input_state(&st) == 0) {
        st.layout[INPUT_LAYOUT_NAME_MAX - 1] = '\0';
        snprintf(f->keyboard, sizeof f->keyboard, "%s%s", st.layout,
                 (st.devices & INPUT_DEVICE_ABSOLUTE) ? ", VMware mouse" : "");
    } else {
        strlcpy(f->keyboard, "unknown", sizeof f->keyboard);
    }
    struct fs_info fs;
    if (fs_info("/disk", &fs) == 0)
        snprintf(f->disk, sizeof f->disk, "%u MB free of %u MB", (unsigned)(fs.free_bytes >> 20),
                 (unsigned)(fs.total_bytes >> 20));
    else
        strlcpy(f->disk, "none", sizeof f->disk);
    /* Memory and health, from the kernel (SYS_SYSTEM_INFO). Read when the
     * box opens; it is a snapshot, like Windows' own About box. */
    struct system_info sys;
    if (system_info(&sys) == 0) {
        /* Available of MANAGED (what programs can actually get), not of
         * the firmware's figure: see src/mm/mem_stats.h. */
        snprintf(f->memory, sizeof f->memory, "%u MB available of %u MB (peak use %u MB)",
                 (unsigned)(sys.ram_available >> 20), (unsigned)(sys.ram_managed >> 20),
                 (unsigned)(sys.ram_peak_used >> 20));
        if (sys.log_warnings + sys.log_failures == 0)
            strlcpy(f->health, "no problems reported", sizeof f->health);
        else
            snprintf(f->health, sizeof f->health, "%u warning(s), %u failure(s) - see 'log'",
                     sys.log_warnings, sys.log_failures);
        /* Programs, not windows: this box is read before it joins the
         * window list, so a window count would be one short. */
        snprintf(f->programs, sizeof f->programs, "%u running (with the desktop)",
                 sys.processes);
    } else {
        strlcpy(f->memory, "unknown", sizeof f->memory);
        strlcpy(f->health, "unknown", sizeof f->health);
        strlcpy(f->programs, "unknown", sizeof f->programs);
    }
}

static const char *const about_labels[ABOUT_ROWS] = {
    "Kernel", "Secure Boot", "Screen", "Running for", "Memory", "Keyboard", "Disk",
    "Programs", "Kernel log",
};

static const char *about_value(const struct about_facts *f, int i)
{
    const char *values[ABOUT_ROWS] = { f->version, f->secure_boot, f->screen, f->uptime,
                                       f->memory, f->keyboard, f->disk, f->programs, f->health };
    return values[i];
}

#define ABOUT_LINE "Kovalen is an operating system written from scratch for people and " \
                   "AI working together. Free software under the MIT licence."

/* ----------------------------------------------------------- the views -- */

/* The footer: an optional note left, the buttons right, the first (the
 * default) in the accent - [ OK ] [Cancel], as before. */
static void view_footer(kui_ui *ui, const struct dialog *d, const char *note)
{
    static const char *const keys[MAX_BUTTONS] = { "button-0", "button-1", "button-2" };
    kui_separator(ui);
    kui_row(ui, KUI_KEY("footer"), .width = KUI_GROW, .height = KUI_FIXED(d->sz.footer), .gap = 8,
            .pad = KUI_EDGES_XY(PAD, 12), .align_y = KUI_CENTER,
            .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
        kui_text(ui, note != NULL ? note : "", KUI_KEY("note"), .width = KUI_GROW,
                 .height = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                 .color = KUI_TOKEN(KUI_C_TEXT_3));
        /* At least BUTTON_PT_W, wider for a long label ("Copy details"):
         * the theme's font at 100 % measures in points. */
        const struct gfx_font *font = kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
        for (int i = 0; i < d->button_count; i++) {
            int32_t width = font != NULL ? gfx_text_width(font, d->buttons[i]) + 32
                                         : (int32_t)strlen(d->buttons[i]) * 8 + 32;
            if (width < BUTTON_PT_W)
                width = BUTTON_PT_W;
            kui_button(ui, d->buttons[i], KUI_KEY(keys[i]), .msg = MSG_BUTTON_0 + (uint32_t)i,
                       .variant = i == 0 ? KUI_BUTTON_PRIMARY : 0,
                       .width = KUI_FIXED(width), .height = KUI_FIXED(d->sz.button),
                       .flags = acts(d, i) ? KUI_PERSON_ONLY : 0);
        }
    }
}

/* The icon at 32 points: the large picture once a point is 1.5 pixels. */
static const struct gfx_surface *icon_picture(const struct dialog *d, const struct app_icon *icon)
{
    return d->scale >= 150 ? &icon->large : &icon->medium;
}

/* A message, the power button's question, a progress box. */
static void view_message(kui_ui *ui, const struct dialog *d)
{
    kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW, .gap = ICON_GAP,
            .pad = KUI_EDGES_XY(PAD, PAD)) {
        kui_image(ui, KUI_KEY("icon"), .image = icon_picture(d, d->icon),
                  .width = KUI_FIXED(ICON_PT), .height = KUI_FIXED(ICON_PT));
        kui_text(ui, d->text, KUI_KEY("text"), .width = KUI_GROW,
                 .height = KUI_FIXED(d->text_pt), .flags = KUI_WRAP, .name = d->text);
    }
    view_footer(ui, d, NULL);
}

static void view_run(kui_ui *ui, const struct dialog *d)
{
    kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW, .gap = 12,
               .pad = KUI_EDGES_XY(PAD, PAD)) {
        kui_row(ui, KUI_KEY("intro"), .width = KUI_GROW, .gap = ICON_GAP) {
            kui_image(ui, KUI_KEY("icon"), .image = icon_picture(d, icon_get("run")),
                      .width = KUI_FIXED(ICON_PT), .height = KUI_FIXED(ICON_PT));
            kui_text(ui, "Type the name of a program, and Kovalen will start it for you. "
                         "Add a file after it to open that file; put a name with spaces "
                         "in quotes.", KUI_KEY("text"), .width = KUI_GROW,
                     .height = KUI_FIXED(d->text_pt), .flags = KUI_WRAP);
        }
        kui_row(ui, KUI_KEY("open"), .width = KUI_GROW, .align_y = KUI_CENTER) {
            /* The field lines up with the text above it. */
            kui_text(ui, "Open:", KUI_KEY("label"), .width = KUI_FIXED(ICON_PT + ICON_GAP),
                     .height = KUI_FIXED(d->sz.field));
            kui_field(ui, d->command, KUI_KEY("command"), .msg = MSG_COMMAND,
                      .placeholder = "e.g. imgview /res/wallpaper.png",
                      .max_length = TEXT_MAX - 1, .width = KUI_GROW, .height = KUI_FIXED(d->sz.field),
                      .name = "Program to start",
                      /* Only the person types what the person then starts:
                       * an agent can't fill it in for an Enter. */
                      .flags = KUI_PERSON_ONLY);
        }
        if (d->error[0] != '\0')
            kui_text(ui, d->error, KUI_KEY("error"), .width = KUI_GROW,
                     .height = KUI_FIXED(d->sz.caption),
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_DANGER),
                     .name = d->error);
        else
            kui_text(ui, history_count > 0 ? "Up and Down: the commands you ran before." : "",
                     KUI_KEY("hint"), .width = KUI_GROW, .height = KUI_FIXED(d->sz.caption),
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
    view_footer(ui, d, NULL);
}

static void view_about(kui_ui *ui, const struct dialog *d)
{
    /* A banner in the accent, with the name big on it. */
    kui_row(ui, KUI_KEY("banner"), .width = KUI_GROW, .height = KUI_FIXED(d->sz.banner),
            .gap = 14, .pad = KUI_EDGES_XY(PAD, 16), .align_y = KUI_CENTER,
            .background = KUI_TOKEN(KUI_C_ACCENT)) {
        kui_image(ui, KUI_KEY("icon"), .image = &icon_get("info")->large,
                  .width = KUI_FIXED(48), .height = KUI_FIXED(48));
        kui_column(ui, KUI_KEY("name"), .width = KUI_GROW, .gap = 2) {
            kui_text(ui, "Kovalen", KUI_KEY("title"), .width = KUI_GROW,
                     .height = KUI_FIXED(d->sz.title), .font = KUI_FONT(KUI_F_DISPLAY),
                     .color = KUI_TOKEN(KUI_C_ON_ACCENT));
            kui_text(ui, "For people and AI, together", KUI_KEY("motto"), .width = KUI_GROW,
                     .height = KUI_FIXED(d->sz.motto), .color = KUI_TOKEN(KUI_C_ON_ACCENT));
        }
    }
    kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = { .left = PAD, .right = PAD, .top = 12, .bottom = 8 }) {
        static const char *const keys[ABOUT_ROWS] = {
            "kernel", "secure-boot", "screen", "uptime", "memory", "keyboard", "disk",
            "programs", "log",
        };
        for (int i = 0; i < ABOUT_ROWS; i++)
            kui_row(ui, KUI_KEY(keys[i]), .width = KUI_GROW, .height = KUI_FIXED(d->sz.row),
                    .align_y = KUI_CENTER) {
                kui_text(ui, about_labels[i], KUI_KEY("label"), .width = KUI_FIXED(110),
                         .color = KUI_TOKEN(KUI_C_TEXT_2));
                const char *v = about_value(&d->facts, i);
                kui_text(ui, v, KUI_KEY("value"), .width = KUI_GROW, .name = v);
            }
        kui_column(ui, KUI_KEY("about-line"), .width = KUI_GROW, .pad = { .top = 10 })
            kui_text(ui, ABOUT_LINE, KUI_KEY("line"), .width = KUI_GROW,
                     .height = KUI_FIXED(d->text_pt), .flags = KUI_WRAP,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
    }
    view_footer(ui, d, d->note[0] ? d->note : NULL);
}

static void dialog_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct dialog *d = state;
    int32_t w, h;
    kui_frame_points(ui, &w, &h);
    kui_column(ui, KUI_KEY("dialog"), .width = KUI_FIXED(w), .height = KUI_FIXED(h),
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        if (d->kind == DIALOG_RUN)
            view_run(ui, d);
        else if (d->kind == DIALOG_ABOUT)
            view_about(ui, d);
        else
            view_message(ui, d);
    }
}

/* ------------------------------------------------------------- update -- */

static void dialog_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)app;
    (void)user;
    struct dialog *d = state;
    if (m->msg >= MSG_BUTTON_0 && m->msg < MSG_BUTTON_0 + MAX_BUTTONS) {
        int i = (int)(m->msg - MSG_BUTTON_0);
        /* An agent can't reach the person-only ones (kui_act refuses);
         * checked again here, so no other path ever can. */
        if (i < d->button_count && !(acts(d, i) && m->source == KUI_SOURCE_AGENT))
            d->chosen = i;
        return;
    }
    switch (m->msg) {
    case MSG_COMMAND: {
        size_t n = m->text_len < TEXT_MAX - 1 ? m->text_len : TEXT_MAX - 1;
        if (m->text == NULL)
            n = 0;
        if (n > 0)
            memcpy(d->command, m->text, n);
        d->command[n] = '\0';
        if (m->source == KUI_SOURCE_AGENT)
            return;                     /* person-only; refused by kui already */
        if (m->value == KUI_EDIT_SUBMIT) {
            d->chosen = 0;
        } else {
            d->error[0] = '\0';         /* typing again: the refusal is old */
            d->history_at = -1;
        }
        return;
    }
    case MSG_KEYS:
        if (m->what != KUI_WHAT_KEY)
            return;
        if (m->value == KUI_KEY_ESCAPE && m->last == 0) {
            d->close_asked = true;
        } else if (m->value == KUI_KEY_ENTER && m->last == 0) {
            d->chosen = 0;              /* nothing focused took it */
        } else if (m->value == 'c' && m->last == KUI_MOD_CTRL && d->kind != DIALOG_RUN) {
            d->copy_asked = true;
        } else if (d->kind == DIALOG_RUN && m->last == 0 &&
                   (m->value == KUI_KEY_UP || m->value == KUI_KEY_DOWN)) {
            /* The commands run before, newest first; Down past the newest
             * gives back what was typed. */
            int at = d->history_at + (m->value == KUI_KEY_UP ? 1 : -1);
            if (at >= history_count || at < -1)
                return;
            if (d->history_at == -1)
                strlcpy(d->typed, d->command, sizeof d->typed);
            d->history_at = at;
            strlcpy(d->command, at == -1 ? d->typed : history[at], sizeof d->command);
            d->error[0] = '\0';
            d->select_all = true;
        }
        return;
    case MSG_REFRESH:
        return;                         /* the view is described again */
    }
}

/* ------------------------------------------------- the plain fallback -- */

/* Pixels: the look of the dialogs before the toolkit, kept for when no
 * memory can be had for one (a message or the question must show). */
#define PLAIN_PAD      14
#define PLAIN_BUTTON_W 84
#define PLAIN_BUTTON_H 26
#define PLAIN_GAP      8
#define PLAIN_FOOTER   (PLAIN_BUTTON_H + 2 * 11)
#define PLAIN_WIDTH    400

static struct gfx_rect plain_button(const struct window *w, int i)
{
    const struct dialog *d = w->data;
    int32_t total = d->button_count * PLAIN_BUTTON_W + (d->button_count - 1) * PLAIN_GAP;
    int32_t x = w->shown.width - PLAIN_PAD - total + i * (PLAIN_BUTTON_W + PLAIN_GAP);
    return gfx_rect_make(x, w->shown.height - PLAIN_FOOTER + 11, PLAIN_BUTTON_W, PLAIN_BUTTON_H);
}

static void plain_draw(struct window *w)
{
    struct gfx_surface *s = &w->shown;
    struct dialog *d = w->data;
    gfx_reset_clip(s);
    gfx_clear(s, gfx_rgb(0xFF, 0xFF, 0xFF));
    struct gfx_rect footer = gfx_rect_make(0, s->height - PLAIN_FOOTER, s->width, PLAIN_FOOTER);
    gfx_fill_rect(s, footer, WINDOW_BACKGROUND);
    gfx_draw_hline(s, 0, footer.y, s->width, gfx_rgb(0xDF, 0xDF, 0xDF));
    for (int i = 0; i < d->button_count; i++)
        draw_button(s, plain_button(w, i), d->buttons[i], d->hover == i,
                    d->pressed == i && d->hover == i, i == 0);
    gfx_blend(s, PLAIN_PAD, PLAIN_PAD, &d->icon->medium, gfx_surface_rect(&d->icon->medium), 255);
    int32_t x = PLAIN_PAD + 32 + 12;
    gfx_draw_text_wrapped(s, desktop.font,
                          gfx_rect_make(x, PLAIN_PAD + 6, s->width - x - PLAIN_PAD,
                                        s->height - PLAIN_FOOTER - PLAIN_PAD - 6),
                          d->text, GFX_ALIGN_LEFT, TEXT_DARK);
}

static int32_t plain_height(const struct dialog *d)
{
    int32_t text_h = d->progress ? 3 * desktop.font->line_height
                                 : gfx_text_wrapped_height(desktop.font, d->text,
                                                           PLAIN_WIDTH - PLAIN_PAD * 2 - 44);
    int32_t body = text_h + 12 > 32 ? text_h + 12 : 32;
    return PLAIN_PAD * 2 + body + PLAIN_FOOTER;
}

/* ----------------------------------------------------- the toolkit side -- */

/* Paint what changed into the window's surface and have the desktop show
 * it (everything when `all`). */
static void paint(struct dialog *d, bool all)
{
    struct window *w = d->w;
    if (d->app == NULL) {
        plain_draw(w);
        if (!test.on)
            damage(window_content(w));
        return;
    }
    kui_ui *ui = kui_app_ui(d->app);
    const struct gfx_damage *dmg = kui_damage(ui);
    if (!all && gfx_damage_empty(dmg))
        return;
    struct gfx_rect rects[GFX_DAMAGE_MAX];
    uint32_t count = 0;
    if (!all)
        for (uint32_t i = 0; i < dmg->count && count < GFX_DAMAGE_MAX; i++)
            rects[count++] = dmg->rects[i];
    kui_paint(ui, &w->shown, all);
    if (test.on)
        return;
    struct gfx_rect c = window_content(w);
    if (all) {
        damage(c);
        return;
    }
    for (uint32_t i = 0; i < count; i++)
        damage(gfx_rect_make(c.x + rects[i].x, c.y + rects[i].y, rects[i].w, rects[i].h));
}

/* The id of an element by its keys from the dialog's column down. */
static kui_id element_id(const char *const *path, size_t count)
{
    kui_id id = kui_child_id(kui_child_id(0, kui_key("kui-root")), kui_key("dialog"));
    for (size_t i = 0; i < count; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return id;
}

static void dialog_close(struct window *w);
static void act(struct dialog *d);

/* Describe the frame again if the state changed, paint, then do what the
 * person chose (which may close the dialog: d is not used after). */
static void settle(struct dialog *d)
{
    if (d->app == NULL)
        return;
    if (kui_app_frame(d->app, d->w->shown.width, d->w->shown.height) < 0) {
        /* Too many elements or no memory for this frame: the last one
         * stays (a dialog's view is fixed and small; not expected). */
        printf("desktop: a dialog's frame couldn't be described\n");
    }
    kui_ui *ui = kui_app_ui(d->app);
    if (d->focus_first) {
        d->focus_first = false;
        static const char *const field[] = { "body", "open", "command" };
        static const char *const button[] = { "footer", "button-0" };
        kui_id id = d->kind == DIALOG_RUN ? element_id(field, 3) : element_id(button, 2);
        (void)kui_act(ui, id, KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    }
    if (d->select_all) {
        /* The field's text chosen whole (a command from the history, or
         * the last one as the box opens): typing replaces it. */
        d->select_all = false;
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = 'a',
                               .modifiers = KUI_MOD_CTRL, .time_ms = uptime_ms() };
        kui_app_event(d->app, &e);
    }
    paint(d, false);
    act(d);
}

/* Something outside the view changed the state (a progress box's text,
 * the question's seconds, Run's refusal): describe the frame again. */
static void refresh(struct dialog *d)
{
    if (d->app == NULL) {
        paint(d, true);
        return;
    }
    struct kui_msg m = { .size = sizeof m, .msg = MSG_REFRESH, .source = KUI_SOURCE_PROGRAM };
    kui_app_deliver(d->app, &m);
    settle(d);
}

static uint32_t kui_mods(uint32_t mods)
{
    /* Left Alt only: the right one is AltGr (as kui_run). */
    return ((mods & MOD_SHIFT) ? KUI_MOD_SHIFT : 0) | ((mods & MOD_CTRL) ? KUI_MOD_CTRL : 0) |
           ((mods & MOD_LEFT_ALT) ? KUI_MOD_ALT : 0);
}

static size_t utf8_put(uint32_t c, char *out)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if ((c >= 0xD800 && c < 0xE000) || c > 0x10FFFF)
        return 0;                       /* not a character */
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | c >> 12);
        out[1] = (char)(0x80 | (c >> 6 & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | c >> 18);
    out[1] = (char)(0x80 | (c >> 12 & 0x3F));
    out[2] = (char)(0x80 | (c >> 6 & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

static void type_char(kui_app *app, uint32_t c, uint64_t time)
{
    char text[4];
    size_t n = utf8_put(c, text);
    if (n == 0)
        return;
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)n, .time_ms = time };
    kui_app_event(app, &e);
}

/* A key for the dialog with the keys: what kui_run's key_event does
 * (no menu bar here, so a lone Alt means nothing). */
static void key_to_kui(struct dialog *d, const struct input_event *in)
{
    uint64_t time = in->time_ms != 0 ? in->time_ms : uptime_ms();
    switch (in->key) {
    case KEY_LEFT_SHIFT: case KEY_RIGHT_SHIFT: case KEY_LEFT_CTRL: case KEY_RIGHT_CTRL:
    case KEY_LEFT_ALT: case KEY_RIGHT_ALT: {
        static const struct { uint32_t key, bit; } bits[] = {
            { KEY_LEFT_SHIFT, KUI_MOD_SHIFT }, { KEY_RIGHT_SHIFT, KUI_MOD_SHIFT },
            { KEY_LEFT_CTRL, KUI_MOD_CTRL }, { KEY_RIGHT_CTRL, KUI_MOD_CTRL },
            { KEY_LEFT_ALT, KUI_MOD_ALT }, { KEY_RIGHT_ALT, 0 },
        };
        uint32_t bit = 0;
        for (size_t i = 0; i < sizeof bits / sizeof bits[0]; i++)
            if (bits[i].key == in->key)
                bit = bits[i].bit;
        uint32_t mods = kui_mods(in->modifiers);
        mods = in->action != KEY_ACTION_RELEASE ? (mods | bit) : (mods & ~bit);
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_MODIFIERS, .modifiers = mods,
                               .time_ms = time };
        kui_app_event(d->app, &e);
        return;
    }
    default:
        break;
    }
    if (in->action == KEY_ACTION_RELEASE)
        return;
    uint32_t mods;
    uint32_t key = kui_key_of_event(in, sizeof *in, &mods);
    if (key != 0) {
        struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                               .modifiers = mods, .time_ms = time };
        kui_app_event(d->app, &e);
        return;
    }
    if (mods & (KUI_MOD_CTRL | KUI_MOD_ALT))
        return;                         /* no character is typed with them */
    if (in->accent >= 0x20)
        type_char(d->app, in->accent, time);
    if (in->codepoint >= 0x20 && in->codepoint != 0x7F)
        type_char(d->app, in->codepoint, time);
}

static void pointer_to_kui(struct dialog *d, const struct input_event *in)
{
    uint64_t time = in->time_ms != 0 ? in->time_ms : uptime_ms();
    struct kui_event e = { .size = sizeof e, .x = in->x, .y = in->y,
                           .modifiers = kui_mods(in->modifiers), .time_ms = time };
    if (in->dx != 0 || in->dy != 0 || in->changed == 0) {
        e.kind = KUI_EV_POINTER_MOVE;
        kui_app_event(d->app, &e);
    }
    static const struct { uint32_t bit, button; } buttons[] = {
        { BUTTON_LEFT, 1 }, { BUTTON_MIDDLE, 2 }, { BUTTON_RIGHT, 3 },
    };
    for (size_t b = 0; b < sizeof buttons / sizeof buttons[0]; b++) {
        if (!(in->changed & buttons[b].bit))
            continue;
        e.kind = (in->buttons & buttons[b].bit) ? KUI_EV_POINTER_DOWN : KUI_EV_POINTER_UP;
        e.button = buttons[b].button;
        kui_app_event(d->app, &e);
    }
    if (in->wheel != 0) {
        e.kind = KUI_EV_WHEEL;
        e.delta = -in->wheel;           /* the toolkit's + is down */
        kui_app_event(d->app, &e);
    }
}

/* ------------------------------------------------------------ closing -- */

static void dialog_close(struct window *w)
{
    struct dialog *d = w->data;
    /* The power button's question closed by the person (X, Esc, Cancel):
     * the kernel must not shut down after all. */
    if (d != NULL && d->kind == DIALOG_POWER_QUESTION && !d->quiet) {
        if (test.on)
            test.cancelled++;
        else
            power_policy(POWER_POLICY_BUTTON_CANCEL, 0);
    }
    if (d != NULL) {
        if (d->app != NULL)
            kui_app_destroy(d->app);
        d->app = NULL;
        d->used = false;
    }
    if (test.on) {
        test.closed++;
        gfx_surface_free(&w->shown);
        return;
    }
    window_destroy(w);
}

/* Words of a Run command (program_launch's rules) - or why not. */
static int run_command(const char *command)
{
    if (test.on) {
        strlcpy(test.launched, command, sizeof test.launched);
        return test.launch_result;
    }
    return program_launch(command);
}

static void copy_text(const char *text)
{
    if (test.on) {
        strlcpy(test.copied, text, sizeof test.copied);
        return;
    }
    (void)clipboard_put_text(text, strlen(text));   /* nothing to say if not */
}

/* Do what the person chose in the last event, if anything. */
static void act(struct dialog *d)
{
    if (d->copy_asked) {
        d->copy_asked = false;
        char text[sizeof d->title + sizeof d->text + 4];
        snprintf(text, sizeof text, "%s\n\n%s", d->title, d->text);
        copy_text(text);
    }
    if (d->close_asked) {
        d->close_asked = false;
        d->chosen = -1;
        dialog_close(d->w);
        return;
    }
    int i = d->chosen;
    d->chosen = -1;
    if (i < 0)
        return;
    if (d->kind == DIALOG_POWER_QUESTION && i < 2) {
        /* Shut down / Restart: the usual way (initk), as the menu's. */
        d->quiet = true;
        dialog_close(d->w);
        if (test.on)
            test.power = (i == 0 ? POWER_OFF : POWER_RESTART) + 1;
        else
            power_action(i == 0 ? POWER_OFF : POWER_RESTART);
        return;
    }
    if (d->kind == DIALOG_RUN && i == 0) {
        char command[TEXT_MAX];
        strlcpy(command, d->command, sizeof command);
        /* Leading and trailing blanks are not part of it. */
        char *start = command;
        while (*start == ' ')
            start++;
        size_t n = strlen(start);
        while (n > 0 && start[n - 1] == ' ')
            start[--n] = '\0';
        if (*start == '\0')
            return;                     /* nothing typed: nothing to do */
        /* The words first (program_launch's rules), so a refusal names
         * the program as it was meant, quotes and all. */
        char words[TEXT_MAX];
        strlcpy(words, start, sizeof words);
        const char *argv[PROGRAM_WORDS_MAX];
        size_t argc = 0;
        int split = command_split(words, argv, &argc);
        int err = split == 0 ? run_command(start) : split;
        if (err < 0) {
            if (split == -E2BIG)
                snprintf(d->error, sizeof d->error, "Couldn't start it: at most %d words.",
                         PROGRAM_WORDS_MAX);
            else if (split == -EINVAL)
                snprintf(d->error, sizeof d->error, "Couldn't start it: a quote is not closed.");
            else if (split < 0)
                snprintf(d->error, sizeof d->error, "Couldn't start it: no program name.");
            else
                snprintf(d->error, sizeof d->error, "Couldn't start \"%.60s\": %s.", argv[0],
                         error_name(err));
            d->select_all = true;
            refresh(d);
            return;
        }
        history_add(start);
        dialog_close(d->w);
        return;
    }
    if (d->kind == DIALOG_ABOUT && i == 1) {
        /* Copy details: every fact, one per line. */
        char text[1024];
        size_t at = (size_t)snprintf(text, sizeof text, "Kovalen\n");
        for (int r = 0; r < ABOUT_ROWS && at < sizeof text; r++)
            at += (size_t)snprintf(text + at, sizeof text - at, "%s: %s\n", about_labels[r],
                                   about_value(&d->facts, r));
        copy_text(text);
        strlcpy(d->note, "Copied.", sizeof d->note);
        refresh(d);
        return;
    }
    dialog_close(d->w);
}

/* ------------------------------------------------------------- input -- */

static void dialog_pointer(struct window *w, const struct input_event *e)
{
    struct dialog *d = w->data;
    if (d->app != NULL) {
        pointer_to_kui(d, e);
        settle(d);
        return;
    }
    /* Plain: the buttons alone. */
    int hit = -1;
    for (int i = 0; i < d->button_count; i++)
        if (gfx_rect_contains(plain_button(w, i), e->x, e->y))
            hit = i;
    bool changed = hit != d->hover;
    d->hover = hit;
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT)) {
        d->pressed = hit;
        changed = true;
    } else if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT)) {
        int pressed = d->pressed;
        d->pressed = -1;
        if (pressed >= 0 && pressed == hit) {
            d->chosen = hit;
            act(d);                     /* may close w */
            return;
        }
        changed = true;
    }
    if (changed)
        paint(d, true);
}

static void dialog_key(struct window *w, const struct input_event *e)
{
    struct dialog *d = w->data;
    if (d->app != NULL) {
        key_to_kui(d, e);
        settle(d);
        return;
    }
    if (e->action == KEY_ACTION_RELEASE)
        return;
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        d->chosen = 0;
        act(d);
    } else if (e->key == KEY_ESCAPE) {
        d->close_asked = true;
        act(d);
    }
}

static void dialog_draw(struct window *w)
{
    struct dialog *d = w->data;
    paint(d, true);
}

static const struct window_ops dialog_ops = { dialog_draw, dialog_pointer, dialog_key,
                                              dialog_close };

/* Time for every dialog: the caret's blink, and the keys lost when another
 * window became the active one. The ms until it wants to be called. */
uint64_t dialogs_tick(void)
{
    uint64_t timeout = UINT64_MAX;
    struct window *active = test.on ? NULL : window_active();
    for (int i = 0; i < MAX_DIALOGS; i++) {
        struct dialog *d = &dialogs[i];
        if (!d->used || d->app == NULL || d->w == NULL)
            continue;
        bool now_active = active == d->w;
        if (d->had_keys && !now_active) {
            struct kui_event e = { .size = sizeof e, .kind = KUI_EV_FOCUS_LOST,
                                   .time_ms = desktop.now };
            kui_app_event(d->app, &e);
        }
        d->had_keys = now_active;
        uint32_t ms = kui_app_tick(d->app, desktop.now);
        settle(d);                      /* may close it: d->used is then false */
        if (d->used && ms < timeout)
            timeout = ms;
    }
    return timeout;
}

/* ------------------------------------------------------------ opening -- */

/* The person's choices (desktop.choices, K481) as kui takes them. */
static void follow(struct dialog *d)
{
    const struct system_choices *s = &desktop.choices;
    struct kui_choices k = {
        .size = sizeof k, .dark = s->dark != 0, .accent = s->accent, .scale = d->scale,
        .text_size = s->text_size, .reduce_motion = s->reduce_motion != 0,
        .focus_always = s->focus_always != 0, .week_start = s->week_start,
        .date_format = s->date_format, .temperature = s->temperature,
        .high_contrast = s->high_contrast != 0,
    };
    (void)kui_app_follow(d->app, &k, kui_system_theme(k.dark));  /* checked choices */
}

/* Wrapped text's height in points, `width` points wide. */
static int32_t text_points(const struct dialog *d, enum kui_font_token f, const char *text,
                           int32_t width)
{
    kui_ui *ui = kui_app_ui(d->app);
    const struct gfx_font *font = kui_theme_font(kui_get_theme(ui), f, d->scale);
    int32_t px = gfx_text_wrapped_height(font, text, kui_px(ui, width));
    return (int32_t)(((int64_t)px * 100 + d->scale - 1) / d->scale);
}

/* How many points taller a font token's line is at the person's text
 * size than at 100 % (the theme kui_app_follow gave the app has the size
 * applied; the built-in one is the 100 % look). 0 at 100 %. */
static int32_t grown(const struct dialog *d, enum kui_font_token f)
{
    const struct gfx_font *now = kui_theme_font(kui_get_theme(kui_app_ui(d->app)), f, 100);
    const struct gfx_font *base = kui_theme_font(kui_theme_builtin(), f, 100);
    if (now == NULL || base == NULL || now->line_height <= base->line_height)
        return 0;
    return now->line_height - base->line_height;
}

/* The fixed heights, grown with the text size: the 100 % look's exactly
 * (the approved pictures), and nothing cut off up to 200 %. */
static void measure_lines(struct dialog *d)
{
    int32_t body = grown(d, KUI_F_BODY), caption = grown(d, KUI_F_CAPTION);
    d->sz.caption = 18 + caption;
    d->sz.field = 30 + body;
    d->sz.button = BUTTON_PT_H + body;
    d->sz.footer = FOOTER_PT + body;
    d->sz.row = ABOUT_ROW + body;
    d->sz.title = 34 + grown(d, KUI_F_DISPLAY);
    d->sz.motto = 18 + body;
    d->sz.banner = ABOUT_BANNER + (d->sz.title - 34) + body;
}

/* The window's size in points for the dialog's contents. */
static void size_points(struct dialog *d, int32_t *width, int32_t *height)
{
    measure_lines(d);
    switch (d->kind) {
    case DIALOG_RUN:
        *width = RUN_PT_W;
        d->text_pt = text_points(d, KUI_F_BODY,
                                 "Type the name of a program, and Kovalen will start it for you. "
                                 "Add a file after it to open that file; put a name with spaces "
                                 "in quotes.", RUN_PT_W - 2 * PAD - ICON_PT - ICON_GAP);
        if (d->text_pt < ICON_PT)
            d->text_pt = ICON_PT;
        *height = 2 * PAD + d->text_pt + 12 + d->sz.field + 12 + d->sz.caption + 1 + d->sz.footer;
        return;
    case DIALOG_ABOUT:
        *width = ABOUT_PT_W;
        d->text_pt = text_points(d, KUI_F_CAPTION, ABOUT_LINE, ABOUT_PT_W - 2 * PAD);
        *height = d->sz.banner + 12 + ABOUT_ROWS * d->sz.row + 10 + d->text_pt + 8 + 1 +
                  d->sz.footer;
        return;
    default: {
        *width = MESSAGE_PT_W;
        int32_t text_w = MESSAGE_PT_W - 2 * PAD - ICON_PT - ICON_GAP;
        /* A progress box: room for three lines; its text changes, the box
         * doesn't. The question: its seconds change, never its lines. */
        d->text_pt = d->progress ? text_points(d, KUI_F_BODY, "1\n2\n3", text_w)
                                 : text_points(d, KUI_F_BODY, d->text, text_w);
        if (d->text_pt < ICON_PT)
            d->text_pt = ICON_PT;
        *height = 2 * PAD + d->text_pt + 1 + d->sz.footer;
        return;
    }
    }
}

/* The self-test's windows: no stack, no screen. */
static struct window test_windows[MAX_DIALOGS];

/* Make dialog d's window and show it; NULL (d given back) if it can't. */
static struct window *dialog_show(struct dialog *d, const char *title, const char *icon)
{
    strlcpy(d->title, title, sizeof d->title);
    uint32_t scale = desktop.choices.scale;
    d->scale = scale >= 100 && scale <= 400 ? scale : 100;
    if (!test.no_kui) {
        struct kui_app_def def = {
            .size = sizeof def, .title = d->title, .state = d, .view = dialog_view,
            .update = dialog_update, .keys_msg = MSG_KEYS, .scale = d->scale,
            .max_elements = DIALOG_ELEMENTS, .text_bytes = DIALOG_TEXT,
        };
        if (kui_app_create(&def, &d->app) < 0)
            d->app = NULL;
        else
            follow(d);
    }
    int32_t width, height;
    if (d->app != NULL) {
        int32_t w_pt, h_pt;
        size_points(d, &w_pt, &h_pt);
        kui_ui *ui = kui_app_ui(d->app);
        width = kui_px(ui, w_pt);
        height = kui_px(ui, h_pt);
    } else if (d->kind == DIALOG_RUN || d->kind == DIALOG_ABOUT) {
        /* Asked for by the person: say why it didn't come. */
        bool run = d->kind == DIALOG_RUN;
        d->used = false;
        message_box(run ? "Run" : "About Kovalen",
                    run ? "Kovalen is short of memory, so the Run box couldn't open. Close a "
                          "program and try again."
                        : "Kovalen is short of memory, so About Kovalen couldn't open. Close a "
                          "program and try again.", "info");
        return NULL;
    } else {
        width = PLAIN_WIDTH;
        height = plain_height(d);
    }

    struct window *w;
    if (test.on) {
        w = &test_windows[d - dialogs];
        memset(w, 0, sizeof *w);
    } else {
        w = window_new(NULL, title, width, height, 0, icon);
        if (w == NULL)
            goto fail;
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
        width = c.w;
        height = c.h;
    }
    if (gfx_surface_alloc(&w->shown, width, height) < 0) {
        if (!test.on)
            window_destroy(w);          /* never shown: just frees the slot */
        goto fail;
    }
    w->ops = &dialog_ops;
    w->data = d;
    w->drawn = true;
    d->w = w;
    if (d->app != NULL) {
        d->focus_first = true;
        settle(d);                      /* the first frame, the keys given */
        if (!d->used)
            return NULL;                /* not expected: nothing is chosen yet */
    }
    paint(d, true);
    if (!test.on && window_show_new(w, 0) < 0) {
        window_destroy(w);
        goto fail;
    }
    return w;
fail:
    if (d->app != NULL)
        kui_app_destroy(d->app);
    d->app = NULL;
    d->used = false;
    return NULL;
}

void dialogs_choices_changed(void)
{
    for (int i = 0; i < MAX_DIALOGS; i++) {
        struct dialog *d = &dialogs[i];
        if (!d->used || d->app == NULL || d->w == NULL)
            continue;
        follow(d);                      /* the scale stays: def.scale is set */
        if (kui_app_frame(d->app, d->w->shown.width, d->w->shown.height) < 0)
            printf("desktop: a dialog's frame couldn't be described\n");
        paint(d, true);
    }
}

/* ------------------------------------------------------------- public -- */

static struct window *message_open(const char *title, const char *text, const char *icon)
{
    struct dialog *d = dialog_new(DIALOG_MESSAGE);
    if (d == NULL)
        return NULL;                    /* twelve open: enough */
    strlcpy(d->text, text, sizeof d->text);
    d->icon = icon_get(icon);
    d->buttons[0] = "OK";
    d->button_count = 1;
    return dialog_show(d, title, icon);
}

void message_box(const char *title, const char *text, const char *icon)
{
    (void)message_open(title, text, icon);
}

/* The open dialog of a kind, or NULL. */
static struct dialog *open_of(enum dialog_kind kind)
{
    for (int i = 0; i < MAX_DIALOGS; i++)
        if (dialogs[i].used && dialogs[i].kind == kind && dialogs[i].w != NULL)
            return &dialogs[i];
    return NULL;
}

void run_dialog_open(void)
{
    /* One Run box is enough: bring it forward if it is already open. */
    struct dialog *open = open_of(DIALOG_RUN);
    if (open != NULL) {
        if (!test.on)
            window_activate(open->w);
        return;
    }
    struct dialog *d = dialog_new(DIALOG_RUN);
    if (d == NULL)
        return;
    d->buttons[0] = "OK";
    d->buttons[1] = "Cancel";
    d->button_count = 2;
    /* The last command, chosen whole: Enter runs it again, typing
     * replaces it (as Windows' Run box). */
    history_load();
    if (history_count > 0) {
        strlcpy(d->command, history[0], sizeof d->command);
        d->select_all = true;
    }
    d->icon = icon_get("run");
    (void)dialog_show(d, "Run", "run");
}

void about_open(void)
{
    struct dialog *open = open_of(DIALOG_ABOUT);
    if (open != NULL) {
        if (!test.on)
            window_activate(open->w);
        return;
    }
    struct dialog *d = dialog_new(DIALOG_ABOUT);
    if (d == NULL)
        return;
    d->buttons[0] = "OK";
    d->buttons[1] = "Copy details";
    d->button_count = 2;
    d->icon = icon_get("info");
    about_facts_read(&d->facts);
    (void)dialog_show(d, "About Kovalen", "info");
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
    struct window *w = message_open(title, text, icon);
    return w != NULL ? w->id : 0;
}

/* A dialog window of the desktop's own, by id: NULL if gone or another's. */
static struct dialog *dialog_of(uint32_t id)
{
    struct window *w = id != 0 ? window_find(id) : NULL;
    if (w == NULL || w->client != NULL || w->ops != &dialog_ops || w->data == NULL)
        return NULL;
    return w->data;
}

/* Close a dialog by its window id (gone already: nothing). */
void dialog_close_id(uint32_t id)
{
    struct dialog *d = dialog_of(id);
    if (d == NULL || d->kind != DIALOG_MESSAGE)
        return;
    d->quiet = true;
    dialog_close(d->w);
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
    struct window *w = dialog_show(d, title, "folder");
    return w != NULL ? w->id : 0;
}

static void set_text(struct dialog *d, const char *text)
{
    if (strcmp(d->text, text) == 0)
        return;
    strlcpy(d->text, text, sizeof d->text);
    refresh(d);
}

void progress_box_update(uint32_t id, const char *text)
{
    struct dialog *d = dialog_of(id);
    if (d != NULL && d->kind == DIALOG_MESSAGE)
        set_text(d, text);
}

static struct dialog *question;         /* the power button's, or NULL */

static void question_text(char *out, size_t size, uint32_t seconds)
{
    snprintf(out, size,
             "Shut down Kovalen? Your programs are asked to save first. Without an answer "
             "it shuts down in %u second%s.", seconds, seconds == 1 ? "" : "s");
}

static bool question_open(void)
{
    return question != NULL && question->used && question->kind == DIALOG_POWER_QUESTION &&
           question->w != NULL;
}

void power_question_show(uint32_t seconds)
{
    char text[sizeof question->text];
    question_text(text, sizeof text, seconds);
    if (question_open()) {
        set_text(question, text);
        return;
    }
    struct dialog *d = dialog_new(DIALOG_POWER_QUESTION);
    if (d == NULL)
        return;
    strlcpy(d->text, text, sizeof d->text);
    d->icon = icon_get("info");
    d->buttons[0] = "Shut down";
    d->buttons[1] = "Restart";
    d->buttons[2] = "Cancel";
    d->button_count = 3;
    struct window *w = dialog_show(d, "Shut down?", "info");
    question = w != NULL ? d : NULL;
    if (w != NULL && !test.on)
        window_activate(w);
}

void power_question_close(void)
{
    if (!question_open()) {
        question = NULL;
        return;
    }
    struct dialog *d = question;
    question = NULL;
    d->quiet = true;
    dialog_close(d->w);
}

bool power_question_open(void)
{
    return question_open();
}

/* ------------------------------------------------- the self-test -- */

#define CHECK SELFTEST_CHECK

/* Fonts as main() loads them, for a self-test without a screen. */
static void fonts_for_test(void)
{
    if (desktop.font != NULL)
        return;
    desktop.font = gfx_font_get(GFX_FONT_SANS, 13);
    desktop.font_bold = gfx_font_get(GFX_FONT_SANS_BOLD, 13);
    desktop.font_small = gfx_font_get(GFX_FONT_SANS, 11);
    desktop.font_large = gfx_font_get(GFX_FONT_SANS, 20);
    desktop.font_huge = gfx_font_get(GFX_FONT_SANS, 28);
}

/* The last dialog opened (the self-test opens one at a time). */
static struct dialog *last_open(void)
{
    for (int i = MAX_DIALOGS - 1; i >= 0; i--)
        if (dialogs[i].used)
            return &dialogs[i];
    return NULL;
}

static void send_key(struct dialog *d, uint32_t key, uint32_t mods)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_KEY_DOWN, .key = key,
                           .modifiers = mods, .time_ms = 5000 };
    kui_app_event(d->app, &e);
    settle(d);
}

static void send_text(struct dialog *d, const char *text)
{
    struct kui_event e = { .size = sizeof e, .kind = KUI_EV_TEXT, .text = text,
                           .text_len = (uint32_t)strlen(text), .time_ms = 5000 };
    kui_app_event(d->app, &e);
    settle(d);
}

/* Press a footer button with the pointer, where it was drawn. */
static void click_button(struct dialog *d, int i)
{
    static const char *const keys[MAX_BUTTONS] = { "button-0", "button-1", "button-2" };
    const char *path[] = { "footer", keys[i] };
    struct gfx_rect r;
    if (!kui_rect_of(kui_app_ui(d->app), element_id(path, 2), &r))
        return;
    struct input_event in = { .x = r.x + r.w / 2, .y = r.y + r.h / 2, .time_ms = 6000 };
    dialog_pointer(d->w, &in);                  /* over it */
    in.changed = in.buttons = BUTTON_LEFT;
    dialog_pointer(d->w, &in);                  /* down */
    if (!d->used)
        return;
    in.buttons = 0;
    dialog_pointer(d->w, &in);                  /* up: pressed */
}

static void close_all(void)
{
    for (int i = 0; i < MAX_DIALOGS; i++)
        if (dialogs[i].used && dialogs[i].w != NULL) {
            dialogs[i].quiet = true;
            dialog_close(dialogs[i].w);
        }
    question = NULL;
}

/* Each dialog's behaviour: keys, buttons, the person-only rule, Run's
 * history and refusals, copying, the plain fallback. */
static void dialogs_checks(const char *root)
{
    /* A message: Enter is OK (the button has the keys), Esc closes, Ctrl+C
     * copies the title and the text. */
    message_box("Notepad", "Notepad has stopped working.", "info");
    struct dialog *d = last_open();
    CHECK(d != NULL && d->app != NULL, "a message box opens on kui");
    if (d == NULL || d->app == NULL)
        return;
    send_key(d, 'c', KUI_MOD_CTRL);
    CHECK(strcmp(test.copied, "Notepad\n\nNotepad has stopped working.") == 0,
          "Ctrl+C copies the message (\"%s\")", test.copied);
    int closed = test.closed;
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(test.closed == closed + 1 && !d->used, "Enter closes the message box");
    message_box("Notepad", "Again.", "info");
    d = last_open();
    send_key(d, KUI_KEY_ESCAPE, 0);
    CHECK(test.closed == closed + 2, "Esc closes it");

    /* The power button's question: an agent can't press Shut down or
     * Restart; Esc is Cancel, and tells the power policy; Restart by the
     * pointer restarts; the seconds change in place. */
    power_question_show(30);
    d = last_open();
    CHECK(d != NULL && power_question_open(), "the question is open");
    const char *shut[] = { "footer", "button-0" }, *restart[] = { "footer", "button-1" },
               *cancel[] = { "footer", "button-2" };
    kui_ui *ui = kui_app_ui(d->app);
    CHECK(kui_act(ui, element_id(shut, 2), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES,
          "an agent can't press Shut down");
    CHECK(kui_act(ui, element_id(restart, 2), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES,
          "... nor Restart");
    CHECK(kui_act(ui, element_id(cancel, 2), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES,
          "... nor Cancel (stopping the shutdown is the person's answer)");
    CHECK(kui_focused(ui) == element_id(shut, 2), "Shut down has the keys");
    power_question_show(29);
    CHECK(strstr(d->text, "29 seconds") != NULL, "the seconds change in place");
    int cancelled = test.cancelled;
    send_key(d, KUI_KEY_ESCAPE, 0);
    CHECK(test.cancelled == cancelled + 1 && !power_question_open(),
          "Esc cancels the shutdown (the policy told)");
    power_question_show(10);
    d = last_open();
    test.power = 0;
    click_button(d, 1);
    CHECK(test.power == POWER_RESTART + 1 && test.cancelled == cancelled + 1,
          "Restart restarts, and is no cancel");
    power_question_show(10);
    power_question_close();
    CHECK(!power_question_open() && test.cancelled == cancelled + 1,
          "closed by the desktop: no cancel");

    /* Run: typed and refused (the field keeps it, the reason shown);
     * typing clears the reason; a start remembered at the top of the
     * history; Up and Down through it; the next box opens with the last
     * command. */
    history_loaded = true;
    history_count = 0;
    run_dialog_open();
    d = last_open();
    CHECK(d != NULL && d->kind == DIALOG_RUN && d->command[0] == '\0', "the Run box opens empty");
    send_text(d, "imgview /x.png");
    CHECK(strcmp(d->command, "imgview /x.png") == 0, "typing fills the command");
    test.launch_result = -ENOENT;
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(strcmp(test.launched, "imgview /x.png") == 0 && d->used,
          "Enter starts it; refused, the box stays");
    CHECK(strcmp(d->error, "Couldn't start \"imgview\": not found.") == 0,
          "the reason is said (\"%s\")", d->error);
    send_text(d, "notepad");
    CHECK(d->error[0] == '\0' && strcmp(d->command, "notepad") == 0,
          "the text was chosen whole: typing replaces it and clears the reason");
    send_text(d, "a b c d e f g h i");
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(strcmp(d->error, "Couldn't start it: at most 8 words.") == 0,
          "nine words: refused before starting (\"%s\")", d->error);
    send_text(d, "notepad \"a b");
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(strcmp(d->error, "Couldn't start it: a quote is not closed.") == 0,
          "a quote not closed: said");
    send_text(d, "\"\" x");
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(strcmp(d->error, "Couldn't start it: no program name.") == 0, "no program name: said");
    send_text(d, "\"my prog\" \"My notes.txt\"");
    test.launch_result = -ENOENT;
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(strcmp(d->error, "Couldn't start \"my prog\": not found.") == 0,
          "a quoted program is named whole (\"%s\")", d->error);
    {
        char line[] = "  a  \"b c\" d ";
        const char *argv[PROGRAM_WORDS_MAX];
        size_t argc = 0;
        CHECK(command_split(line, argv, &argc) == 0 && argc == 3 && strcmp(argv[0], "a") == 0 &&
              strcmp(argv[1], "b c") == 0 && strcmp(argv[2], "d") == 0,
              "command_split: blanks, a quoted word");
        char eight[] = "1 2 3 4 5 6 7 8";
        CHECK(command_split(eight, argv, &argc) == 0 && argc == 8, "eight words fit");
        char empty[] = "   ";
        CHECK(command_split(empty, argv, &argc) == -ENOENT, "only blanks: no program");
    }
    const char *field[] = { "body", "open", "command" };
    CHECK(kui_act_text(kui_app_ui(d->app), element_id(field, 3), "rm", 2, KUI_SOURCE_AGENT, 7) ==
              -EACCES, "an agent can't type the command");
    send_text(d, "x");
    test.launch_result = 0;
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(!d->used && history_count == 1 && strcmp(history[0], "x") == 0,
          "started: closed and remembered");
    run_dialog_open();
    d = last_open();
    CHECK(strcmp(d->command, "x") == 0, "the next Run box offers the last command");
    send_text(d, "y");
    test.launch_result = 0;
    send_key(d, KUI_KEY_ENTER, 0);
    run_dialog_open();
    d = last_open();
    send_text(d, "typed");
    send_key(d, KUI_KEY_UP, 0);
    CHECK(strcmp(d->command, "y") == 0, "Up: the newest command (\"%s\")", d->command);
    send_key(d, KUI_KEY_UP, 0);
    CHECK(strcmp(d->command, "x") == 0, "Up again: the one before");
    send_key(d, KUI_KEY_UP, 0);
    CHECK(strcmp(d->command, "x") == 0, "no older one: it stays");
    send_key(d, KUI_KEY_DOWN, 0);
    send_key(d, KUI_KEY_DOWN, 0);
    CHECK(strcmp(d->command, "typed") == 0, "Down past the newest: what was typed");
    const char *ok[] = { "footer", "button-0" };
    CHECK(kui_act(kui_app_ui(d->app), element_id(ok, 2), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) ==
              -EACCES, "an agent can't press Run's OK");
    run_dialog_open();
    CHECK(last_open() == d, "a second Run box isn't made");
    click_button(d, 1);
    CHECK(!d->used, "Cancel closes it");
    for (int i = 0; i < RUN_HISTORY_MAX + 3; i++) {
        char c[16];
        snprintf(c, sizeof c, "c%d", i);
        history_add(c);
    }
    history_add("c5");
    CHECK(history_count == RUN_HISTORY_MAX && strcmp(history[0], "c5") == 0 &&
          strcmp(history[1], "c18") == 0, "the history keeps %d, newest first, once each",
          RUN_HISTORY_MAX);

    /* Sixteen long commands don't fit on one settings line: the newest
     * are saved all the same, and read back. */
    struct settings *saved = desktop.settings;
    desktop.settings = settings_open_in(root, "desktop");
    CHECK(desktop.settings != NULL, "a settings file in the test's folder");
    if (desktop.settings != NULL) {
        for (int i = 0; i < RUN_HISTORY_MAX; i++) {
            char c[TEXT_MAX];
            memset(c, 'a' + i % 26, 120);
            snprintf(c + 120, sizeof c - 120, "%d", i);
            history_add(c);
        }
        history_loaded = false;
        history_load();
        CHECK(history_count > 0 && history_count < RUN_HISTORY_MAX && history[0][0] == 'p',
              "long commands: the newest %d saved and read back", history_count);
        settings_close(desktop.settings);
    }
    desktop.settings = saved;
    history_loaded = true;

    /* About: Copy details copies every fact; OK closes. */
    about_open();
    d = last_open();
    CHECK(d != NULL && d->kind == DIALOG_ABOUT, "About opens");
    click_button(d, 1);
    CHECK(strstr(test.copied, "Kernel: ") != NULL && strstr(test.copied, "Secure Boot: ") != NULL &&
          strcmp(d->note, "Copied.") == 0, "Copy details copies the facts and says so");
    click_button(d, 0);
    CHECK(!d->used, "OK closes About");

    /* A progress box: its text changes in place; Cancel closes it. */
    uint32_t id = progress_box_open("Copying", "Copying 1 of 3 items");
    d = last_open();
    CHECK(id == 0 && d != NULL && d->progress, "a progress box opens (no window id headless)");
    set_text(d, "Copying 2 of 3 items");
    CHECK(strcmp(d->text, "Copying 2 of 3 items") == 0, "its text changes");
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(!d->used, "Cancel (Enter) closes it");

    /* No memory for the toolkit: a message and the question still show,
     * drawn plainly; Run says why it can't open. */
    test.no_kui = true;
    message_box("Low memory", "Plain.", "info");
    d = last_open();
    CHECK(d != NULL && d->app == NULL && d->w != NULL && d->w->shown.width == PLAIN_WIDTH,
          "a message is drawn plainly without kui");
    struct input_event enter = { .key = KEY_ENTER, .action = KEY_ACTION_PRESS };
    dialog_key(d->w, &enter);
    CHECK(!d->used, "... and Enter closes it");
    run_dialog_open();
    d = last_open();
    CHECK(d != NULL && d->kind == DIALOG_MESSAGE && strstr(d->text, "short of memory") != NULL,
          "Run says memory is short");
    close_all();
    test.no_kui = false;

    /* The text size: the fixed heights grow with it (at 200 % nothing is
     * cut), and an open dialog follows a change of theme. */
    desktop.choices.text_size = 200;
    run_dialog_open();
    d = last_open();
    CHECK(d != NULL && d->app != NULL && d->sz.field > 30 && d->sz.button > BUTTON_PT_H &&
          d->sz.caption > 18, "at 200 %% the field, buttons and hint are taller (%d, %d, %d)",
          d != NULL ? d->sz.field : 0, d != NULL ? d->sz.button : 0, d != NULL ? d->sz.caption : 0);
    close_all();
    desktop.choices.text_size = 100;
    message_box("Theme", "Follows.", "info");
    d = last_open();
    uint32_t dark = kui_theme_color(kui_get_theme(kui_app_ui(d->app)), KUI_C_WINDOW);
    desktop.choices.dark = 0;
    dialogs_choices_changed();
    CHECK(kui_theme_color(kui_get_theme(kui_app_ui(d->app)), KUI_C_WINDOW) != dark,
          "an open dialog follows light and dark");
    desktop.choices.dark = 1;
    close_all();
}

/* Each dialog's picture (golden.h), with fixed facts. */
struct dialog_picture { const char *name; uint64_t expected; };
static const struct dialog_picture dialog_pictures[] = {
    { "message", 0x41dbda1d6980f862ull }, { "message-long", 0xc97b0ed63f91d75full }, { "run", 0x3c767c7cd72e7840ull },
    { "about", 0xf241487cdc5a951bull }, { "power", 0x2bb2c1b112dffd32ull }, { "progress", 0x7a7fbfa0d9ace4c3ull },
    { "message-light", 0x1917e95095b29ee3ull }, { "message-plain", 0xc5fd4d606e5c0425ull },
};

static int dialogs_pictures(void)
{
    facts_fixed = true;
    fixed_facts = (struct about_facts){
        .version = "Helium-838, built 2026-12-23 10:00 UTC", .secure_boot = "on",
        .screen = "1920 x 1080 pixels", .uptime = "1 h 5 min",
        .memory = "6120 MB available of 7890 MB (peak use 2310 MB)",
        .keyboard = "us", .disk = "120 MB free of 256 MB",
        .programs = "14 running (with the desktop)", .health = "no problems reported",
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof dialog_pictures / sizeof dialog_pictures[0]; i++) {
        const char *name = dialog_pictures[i].name;
        struct system_choices before = desktop.choices;
        if (strcmp(name, "message-light") == 0)
            desktop.choices.dark = 0;
        test.no_kui = strcmp(name, "message-plain") == 0;
        if (strncmp(name, "message", 7) == 0 && strcmp(name, "message-long") != 0) {
            message_box("Notepad", "Notepad has stopped working.", "info");
        } else if (strcmp(name, "message-long") == 0) {
            message_box("Run", "Couldn't start \"imgview\": not a valid program. The file "
                        "/bin/imgview is not a Kovalen program (its header is damaged); "
                        "install it again from its package.", "info");
        } else if (strcmp(name, "run") == 0) {
            history_count = 0;
            run_dialog_open();
            struct dialog *d = last_open();
            if (d != NULL && d->app != NULL) {
                send_text(d, "imgview /res/wallpaper.png");
                test.launch_result = -ENOENT;
                send_key(d, KUI_KEY_ENTER, 0);
            }
        } else if (strcmp(name, "about") == 0) {
            about_open();
        } else if (strcmp(name, "power") == 0) {
            power_question_show(30);
        } else {
            progress_box_open("Copying", "Copying 3 of 12 items to Documents: report.pdf "
                              "(1.2 MB of 4.0 MB)");
        }
        struct dialog *d = last_open();
        if (d == NULL || d->w == NULL) {
            printf("desktop selftest: the %s dialog didn't open\n", name);
            failures++;
        } else {
            paint(d, true);
            if (golden_check("desktop", name, &d->w->shown, dialog_pictures[i].expected) < 0)
                failures++;
        }
        close_all();
        desktop.choices = before;
        test.no_kui = false;
    }
    facts_fixed = false;
    return failures;
}

int dialogs_selftest(void)
{
    int before = selftest_failures();
    fonts_for_test();
    test.on = true;
    system_choices_defaults(&desktop.choices);
    desktop.choices.dark = 1;           /* the pictures: the dark theme */
    desktop.width = 1920;
    desktop.height = 1080;
    char root[64];
    snprintf(root, sizeof root, "/tmp/desktop-dialogs-%lld", (long long)getpid());
    if (dir_create(root) == 0) {
        dialogs_checks(root);
        struct op_report r;
        report_init(&r);
        delete_tree(root, &r, NULL);
    } else {
        CHECK(false, "made %s", root);
    }
    int failures = dialogs_pictures() + selftest_failures() - before;
    test.on = false;
    printf("desktop dialogs selftest: %s\n", failures == 0 ? "all passed" : "FAILED");
    return failures > 100 ? 100 : failures;
}
