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
 * shown whatever state memory is in. A plain progress box keeps the
 * toolkit box's rows (K933): its line, the bar with the Transfers button
 * right of it, and the counts. The Run and About boxes, which the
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
#include "fileops/fileops.h"

#define MAX_BUTTONS     3
#define MAX_DIALOGS     12              /* message boxes etc. open at once:
                                           room for the copies' progress
                                           boxes (icons.c) and messages   */
#define PROGRESS_STEP   26              /* each progress box below the last */
#define DIALOG_ELEMENTS 384             /* a dialog's kui elements (Run's
                                           card, the biggest, about 220)  */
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
#define RUN_RADIUS     10               /* the box's and the card's corners */
#define RUN_GAP        6                /* between the box and the card    */
#define RUN_BOX_PAD_Y  17               /* above and below the field       */
#define RUN_BUTTON_W   84
#define ABOUT_PT_W     480
#define ABOUT_BANNER   84
#define ABOUT_ROW      24
#define PROGRESS_GAP   6                /* between a copy box's three rows  */

enum dialog_kind { DIALOG_MESSAGE, DIALOG_RUN, DIALOG_ABOUT, DIALOG_POWER_QUESTION };

/* The messages of a dialog's view. */
enum {
    MSG_BUTTON_0 = 1,                   /* .. MSG_BUTTON_0 + MAX_BUTTONS - 1 */
    MSG_COMMAND = 8,                    /* the Run box's field              */
    MSG_KEYS,                           /* keys no control used             */
    MSG_REFRESH,                        /* the state changed outside update */
    MSG_PICK,                           /* a suggestion clicked (.value: row) */
    MSG_TRANSFERS,                      /* a progress box's Transfers button */
};

/* The About box's facts: read when it opens, or the reference pictures'
 * fixed ones (dialogs_pictures). */
#define ABOUT_ROWS 9
struct about_facts {
    char version[96], secure_boot[48], screen[48], uptime[48], memory[64], keyboard[64],
         disk[64], programs[64], health[64];
    char name[SYSTEM_NAME_MAX + 1];     /* the person's Kovalen name, or "" */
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
    char             line[PROGRESS_LINE_MAX];   /* ... its action and item */
    char             detail[160];       /* ... "3 of 12 items ..."         */
    int32_t          permille;          /* ... its bar, -1 not known       */
    bool             open_transfers;    /* its Transfers button, pressed   */
    struct window   *w;
    /* The toolkit's side; app NULL: drawn plainly (no memory for it). */
    kui_app         *app;
    uint32_t         scale;             /* percent, fixed while it's open  */
    int32_t          text_pt;           /* the wrapped text's height       */
    /* Heights in points that hold a line of their font at the person's
     * text size (up to 200 %; measure_lines): never less than the 100 %
     * look's. */
    struct {
        int32_t caption, field, button, footer, row, title, motto, banner, box, item;
    } sz;
    int              chosen;            /* a button pressed in update, acted
                                           on after the event (-1: none)    */
    bool             close_asked;       /* Esc, likewise                   */
    bool             copy_asked;        /* Ctrl+C, likewise                */
    bool             focus_first;       /* give the first control the keys */
    bool             select_all;        /* ... and select the field's text */
    bool             had_keys;          /* was the active window           */
    /* DIALOG_RUN: a bare window (no frame), the box and, when open, the
     * card of suggestions below it - or above it when there is no room
     * below (run_layout). */
    char             command[TEXT_MAX];
    char             error[200];        /* why it didn't start (in the card) */
    bool             edited;            /* typed since it opened: filter   */
    bool             list_open;
    bool             list_above;        /* the card over the box           */
    int              pick;              /* the highlighted row, -1 none    */
    bool             pick_nearest;      /* opened by a key: the row by the box */
    int32_t          card_pt;
    bool             relayout;          /* the card opened, closed or changed */
    bool             repaint;           /* the window's size changed       */
    bool             reveal;            /* scroll the pick into sight      */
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
    int  transfers_opened;              /* the Transfers button's opens    */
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
            dialogs[i].pick = -1;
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
        desk_save_soon();                   /* saving.c: off the screen's path */
}

/* ------------------------------------------------------ Run suggestions -- */

/* The card under (or over) the Run box: the commands run before and the
 * catalogue's apps while nothing is typed; while typing, what starts
 * with it - commands run before, apps by program or name, /bin's
 * programs, folders and files of a typed path. One Run box is open at a
 * time (open_of), so the list is kept here, not in each dialog. */
#define RUN_ROWS_MAX   40               /* the card's rows, headers too    */
#define RUN_ROWS_SHOWN 10               /* in sight at once; more scroll   */
#define RUN_RECENT     5                /* commands run before, untyped    */
#define RUN_BIN_MAX    160              /* /bin's programs, read once      */
#define RUN_SCAN_MAX   256              /* a folder's entries read per key */

struct run_row {
    bool header;                        /* a section's title, not a choice */
    bool recent;                        /* run before: the clock mark      */
    char text[TEXT_MAX];                /* the command, or the title       */
    char note[48];                      /* "App", "Folder", "Task Manager" */
    const struct app_icon *icon;
};

static struct {
    struct run_row row[RUN_ROWS_MAX];
    int count;
    char bin[RUN_BIN_MAX][32];
    int bin_count;
    bool bin_read;
} run;

/* A candidate while typing, and how well it matches (lower: better). */
struct run_candidate {
    struct run_row row;
    int score;
};
static struct run_candidate run_found[RUN_ROWS_MAX * 2];
static int run_found_count;

static char lower_ascii(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* Does `text` start with `prefix`, letter case aside? */
static bool starts_with_ci(const char *text, const char *prefix)
{
    for (; *prefix != '\0'; text++, prefix++)
        if (lower_ascii(*text) != lower_ascii(*prefix))
            return false;
    return true;
}

/* Does `text` hold `part` anywhere, letter case aside? */
static bool contains_ci(const char *text, const char *part)
{
    if (*part == '\0')
        return true;
    for (; *text != '\0'; text++)
        if (starts_with_ci(text, part))
            return true;
    return false;
}

/* The catalogue's app that starts `program` (a program of /bin, not one
 * of the desktop's own windows), or -1. */
static int run_app_of(const char *program)
{
    const char *named = strncmp(program, "/bin/", 5) == 0 ? program + 5 : program;
    for (int i = 0; i < app_count; i++)
        if (apps[i].program != NULL && apps[i].internal == NULL && apps[i].argument == NULL &&
            strcmp(apps[i].program, named) == 0)
            return i;
    return -1;
}

/* What a lone absolute path is: KIND_FOLDER, another kind, or KIND_COUNT
 * (not there). */
static enum item_kind run_path_kind(const char *path)
{
    struct file_info info;
    if (path[0] != '/' || file_stat(path, &info) < 0)
        return KIND_COUNT;
    if (info.type == FILE_TYPE_DIR)
        return KIND_FOLDER;
    char folder[FILE_PATH_MAX];
    path_parent(path, folder);
    return kind_for(folder, path_name(path), info.type);
}

/* The icon of what opens a file of `kind` at `path`. */
static const struct app_icon *run_file_icon(const char *path, enum item_kind kind)
{
    char program[FILE_PATH_MAX];
    open_program_for(path, kind, program);
    int app = run_app_of(program);
    return app >= 0 ? icon_get(apps[app].icon) : icon_get(kind_icon_name(kind));
}

/* A command run before, described: its icon and what it is ("App",
 * "App + file", "Folder", "File", "Command"). */
static void run_describe(const char *command, struct run_row *r)
{
    char words[TEXT_MAX];
    const char *argv[PROGRAM_WORDS_MAX];
    size_t argc = 0;
    strlcpy(r->text, command, sizeof r->text);
    strlcpy(words, command, sizeof words);
    strlcpy(r->note, "Command", sizeof r->note);
    r->icon = icon_get("app");
    if (command_split(words, argv, &argc) < 0 || argc == 0)
        return;
    int app = run_app_of(argv[0]);
    if (app >= 0) {
        strlcpy(r->note, argc > 1 ? "App + file" : "App", sizeof r->note);
        r->icon = icon_get(apps[app].icon);
        return;
    }
    if (argc == 1 && argv[0][0] == '/') {
        enum item_kind kind = run_path_kind(argv[0]);
        if (kind == KIND_FOLDER) {
            strlcpy(r->note, "Folder", sizeof r->note);
            r->icon = icon_get("folder");
        } else if (kind != KIND_COUNT) {
            strlcpy(r->note, "File", sizeof r->note);
            r->icon = run_file_icon(argv[0], kind);
        }
    }
}

static void run_header(const char *title)
{
    if (run.count >= RUN_ROWS_MAX)
        return;
    struct run_row *r = &run.row[run.count++];
    memset(r, 0, sizeof *r);
    r->header = true;
    strlcpy(r->text, title, sizeof r->text);
}

/* Add a row unless the same command is already there. */
static void run_add(const struct run_row *row)
{
    if (run.count >= RUN_ROWS_MAX)
        return;
    for (int i = 0; i < run.count; i++)
        if (!run.row[i].header && strcmp(run.row[i].text, row->text) == 0)
            return;
    run.row[run.count++] = *row;
}

static void run_found_add(const char *text, const char *note, const struct app_icon *icon,
                          bool recent, int score)
{
    if (run_found_count >= (int)(sizeof run_found / sizeof run_found[0]))
        return;
    for (int i = 0; i < run_found_count; i++)
        if (strcmp(run_found[i].row.text, text) == 0) {
            if (score < run_found[i].score)
                run_found[i].score = score;     /* the better reason counts */
            return;
        }
    struct run_candidate *c = &run_found[run_found_count++];
    memset(c, 0, sizeof *c);
    strlcpy(c->row.text, text, sizeof c->row.text);
    strlcpy(c->row.note, note, sizeof c->row.note);
    c->row.icon = icon;
    c->row.recent = recent;
    c->score = score;
}

/* /bin's programs, read once per Run box (a few dozen names). */
static void run_read_bin(void)
{
    if (run.bin_read)
        return;
    run.bin_read = true;
    run.bin_count = 0;
    int h = file_open("/bin", FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return;                         /* no list of commands: apps only */
    struct file_entry e;
    for (int n = 0; n < RUN_SCAN_MAX && run.bin_count < RUN_BIN_MAX && dir_read(h, &e) == 1;
         n++) {
        e.name[sizeof e.name - 1] = '\0';
        if (e.type != FILE_TYPE_FILE || e.name[0] == '.' ||
            strlen(e.name) >= sizeof run.bin[0])
            continue;
        strlcpy(run.bin[run.bin_count++], e.name, sizeof run.bin[0]);
    }
    handle_close(h);
}

/* The folders and files of `folder` whose names start with `prefix`,
 * each as folder + name; folders only when `folders_only`. */
static void run_scan(const char *folder, const char *prefix, bool folders_only, int score)
{
    int h = file_open(folder, FILE_READ | FILE_DIRECTORY);
    if (h < 0)
        return;                         /* not a folder, or not ours: nothing */
    struct file_entry e;
    for (int n = 0; n < RUN_SCAN_MAX && dir_read(h, &e) == 1; n++) {
        e.name[sizeof e.name - 1] = '\0';
        if (e.name[0] == '\0' || strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0 ||
            (e.attributes & FILE_ATTR_HIDDEN) || !starts_with_ci(e.name, prefix))
            continue;
        bool dir = e.type == FILE_TYPE_DIR;
        if (folders_only && !dir)
            continue;
        char path[TEXT_MAX];
        size_t len = strlen(folder);
        bool slash = len > 0 && folder[len - 1] == '/';
        if ((size_t)snprintf(path, sizeof path, "%s%s%s", folder, slash ? "" : "/", e.name) >=
            sizeof path)
            continue;                   /* too long for the field */
        if (dir) {
            run_found_add(path, "Folder", icon_get("folder"), false, score);
        } else {
            enum item_kind kind = kind_for(folder, e.name, e.type);
            run_found_add(path, "File", run_file_icon(path, kind), false, score + 1);
        }
    }
    handle_close(h);
}

/* The rows for what is in the field. `typed` is "" for the untyped list
 * (the box just opened, or the field emptied). The best match, when
 * there is one that starts with what was typed: its row index, else -1. */
static int run_build(const char *typed)
{
    run.count = 0;
    history_load();
    while (*typed == ' ')
        typed++;
    if (*typed == '\0') {
        if (history_count > 0)
            run_header("Recent");
        for (int i = 0; i < history_count && i < RUN_RECENT; i++) {
            struct run_row r;
            memset(&r, 0, sizeof r);
            run_describe(history[i], &r);
            r.recent = true;
            run_add(&r);
        }
        run_header("Apps");
        int before = run.count;
        for (int i = 0; i < app_count; i++) {
            /* a command-line app's program is the Terminal: not offered */
            if (apps[i].program == NULL || apps[i].internal != NULL || apps[i].argument != NULL)
                continue;
            struct run_row r;
            memset(&r, 0, sizeof r);
            strlcpy(r.text, apps[i].program, sizeof r.text);
            strlcpy(r.note, apps[i].name, sizeof r.note);
            r.icon = icon_get(apps[i].icon);
            run_add(&r);
        }
        if (run.count == before)
            run.count--;                /* no apps: no empty section */
        return -1;
    }

    run_found_count = 0;
    bool words = strchr(typed, ' ') != NULL;
    for (int i = 0; i < history_count; i++) {
        bool start = starts_with_ci(history[i], typed);
        if (!start && !contains_ci(history[i], typed))
            continue;
        struct run_row r;
        memset(&r, 0, sizeof r);
        run_describe(history[i], &r);
        run_found_add(r.text, r.note, r.icon, true, start ? 0 : 20);
    }
    if (!words) {
        for (int i = 0; i < app_count; i++) {
            if (apps[i].program == NULL || apps[i].internal != NULL || apps[i].argument != NULL)
                continue;
            int score = starts_with_ci(apps[i].program, typed) ? 1
                      : starts_with_ci(apps[i].name, typed)    ? 2
                      : contains_ci(apps[i].name, typed)       ? 21
                                                               : -1;
            if (score >= 0)
                run_found_add(apps[i].program, apps[i].name, icon_get(apps[i].icon), false,
                              score);
        }
        if (typed[0] == '/') {
            /* A path: what its folder holds that starts with the rest. */
            char folder[TEXT_MAX];
            strlcpy(folder, typed, sizeof folder);
            char *slash = strrchr(folder, '/');
            const char *rest = typed + (slash - folder) + 1;
            slash[slash == folder ? 1 : 0] = '\0';  /* "/" stays "/" */
            run_scan(folder, rest, false, 4);
        } else {
            run_read_bin();
            for (int i = 0; i < run.bin_count; i++)
                if (starts_with_ci(run.bin[i], typed) && run_app_of(run.bin[i]) < 0)
                    run_found_add(run.bin[i], "Command", icon_get("app"), false, 3);
            run_scan("/", typed, true, 5);      /* "t": /tmp */
        }
    }
    /* Best first; equal ones in the order found (history: newest first). */
    for (int i = 1; i < run_found_count; i++) {
        struct run_candidate c = run_found[i];
        int j = i - 1;
        while (j >= 0 && run_found[j].score > c.score) {
            run_found[j + 1] = run_found[j];
            j--;
        }
        run_found[j + 1] = c;
    }
    if (run_found_count == 0)
        return -1;
    int best = -1, from = 0;
    /* The best match is offered to Enter only when it is what was typed,
     * completed: never a command that would drop words the person typed. */
    if (starts_with_ci(run_found[0].row.text, typed)) {
        run_header("Best match");
        best = run.count;
        run_add(&run_found[0].row);
        from = 1;
    }
    if (from < run_found_count)
        run_header("Apps and commands");
    for (int i = from; i < run_found_count; i++)
        run_add(&run_found[i].row);
    return best;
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
    /* The person's name for their Kovalen (Settings > About; checked when
     * the system settings were read: system_prefs_read). */
    strlcpy(f->name, desktop.system_prefs.name, sizeof f->name);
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

/* A copy's box: the action and the item worked on (one line, cut with
 * "..." when long - the whole line is its meaning-tree name), the bar
 * with the small Transfers button to its right (the panel's Transfers
 * mark; it opens the Transfers window, as the panel's item does), and
 * how many items and bytes are done. Cancel in the footer. */
static void view_progress(kui_ui *ui, const struct dialog *d)
{
    kui_row(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW, .gap = ICON_GAP,
            .pad = KUI_EDGES_XY(PAD, PAD)) {
        kui_image(ui, KUI_KEY("icon"), .image = icon_picture(d, d->icon),
                  .width = KUI_FIXED(ICON_PT), .height = KUI_FIXED(ICON_PT));
        kui_column(ui, KUI_KEY("status"), .width = KUI_GROW, .gap = PROGRESS_GAP) {
            kui_text(ui, d->line, KUI_KEY("item"), .width = KUI_GROW,
                     .height = KUI_FIXED(d->sz.row), .name = d->line);
            kui_row(ui, KUI_KEY("bar-row"), .width = KUI_GROW, .height = KUI_FIXED(d->sz.button),
                    .gap = 8, .align_y = KUI_CENTER) {
                bool known = d->permille >= 0;
                kui_progress(ui, KUI_KEY("bar"), .width = KUI_GROW, .height = KUI_FIXED(8),
                             .min = 0, .max = 1000, .value = known ? d->permille : 0,
                             .name = known ? "Progress" : "Progress: not known yet");
                kui_button(ui, "", KUI_KEY("transfers"), .msg = MSG_TRANSFERS,
                           .variant = KUI_BUTTON_ICON, .mark = KUI_MARK_TRANSFERS,
                           .name = "Open Transfers", .tooltip = "Open Transfers",
                           /* as WM_TRANSFER_SHOW: an agent can't open the
                            * window (TRANSFERS.md 14b, 7) */
                           .flags = KUI_PERSON_ONLY);
            }
            kui_text(ui, d->detail, KUI_KEY("detail"), .width = KUI_GROW,
                     .height = KUI_FIXED(d->sz.caption), .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_2), .name = d->detail);
        }
    }
    view_footer(ui, d, NULL);
}

/* The box: the icon (holding it moves the box: dialog_grab), the field
 * and the Run button. */
static void view_run_box(kui_ui *ui, const struct dialog *d)
{
    kui_row(ui, KUI_KEY("box"), .width = KUI_GROW, .height = KUI_FIXED(d->sz.box), .gap = 12,
            .pad = KUI_EDGES_XY(14, RUN_BOX_PAD_Y), .align_y = KUI_CENTER,
            .background = KUI_TOKEN(KUI_C_DIALOG), .border = KUI_TOKEN(KUI_C_CARD_BORDER),
            .radius = RUN_RADIUS) {
        kui_image(ui, KUI_KEY("icon"), .image = icon_picture(d, icon_get("run")),
                  .width = KUI_FIXED(ICON_PT), .height = KUI_FIXED(ICON_PT));
        /* Bare (kui 1.12; owner, 29 December 2026): the field has no face
         * or edge of its own, the box's ground under its text - "like not
         * there, but it really is". */
        kui_field(ui, d->command, KUI_KEY("command"), .msg = MSG_COMMAND,
                  .variant = KUI_FIELD_BARE, .placeholder = "Type a program, folder or file to open",
                  .max_length = TEXT_MAX - 1, .width = KUI_GROW, .height = KUI_FIXED(d->sz.field),
                  .name = "Program, folder or file to open",
                  /* Only the person types what the person then starts:
                   * an agent can't fill it in for an Enter. */
                  .flags = KUI_PERSON_ONLY);
        kui_button(ui, "Run", KUI_KEY("run"), .msg = MSG_BUTTON_0,
                   .variant = KUI_BUTTON_PRIMARY, .width = KUI_FIXED(RUN_BUTTON_W),
                   .height = KUI_FIXED(d->sz.field), .flags = KUI_PERSON_ONLY);
    }
}

/* The card: why the last command didn't start, or the suggestions -
 * section titles and rows of icon, command, what it is (and a clock for
 * a command run before); the highlighted row in the accent. */
static void view_run_card(kui_ui *ui, const struct dialog *d)
{
    kui_column(ui, KUI_KEY("card"), .width = KUI_GROW, .height = KUI_FIXED(d->card_pt),
               .pad = KUI_EDGES_XY(6, 6), .background = KUI_TOKEN(KUI_C_FLYOUT),
               .border = KUI_TOKEN(KUI_C_CARD_BORDER), .radius = RUN_RADIUS) {
        if (d->error[0] != '\0') {
            kui_column(ui, KUI_KEY("why"), .width = KUI_GROW, .height = KUI_GROW,
                       .pad = KUI_EDGES_XY(10, 6))
                kui_text(ui, d->error, KUI_KEY("error"), .width = KUI_GROW, .height = KUI_GROW,
                         .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_DANGER), .name = d->error);
        } else {
            kui_scroll(ui, KUI_KEY("list"), .width = KUI_GROW, .height = KUI_GROW,
                       .name = "Suggestions") {
                for (int i = 0; i < run.count; i++) {
                    const struct run_row *r = &run.row[i];
                    if (r->header) {
                        kui_row(ui, KUI_KEY_N("row", (uint64_t)i), .width = KUI_GROW,
                                .height = KUI_FIXED(d->sz.item), .pad = KUI_EDGES_XY(12, 0),
                                .align_y = KUI_END)
                            kui_text(ui, r->text, KUI_KEY("title"), .width = KUI_GROW,
                                     .height = KUI_FIXED(d->sz.caption),
                                     .font = KUI_FONT(KUI_F_CAPTION),
                                     .color = KUI_TOKEN(KUI_C_TEXT_3));
                        continue;
                    }
                    bool on = i == d->pick;
                    struct kui_color ink = on ? KUI_TOKEN(KUI_C_ON_ACCENT) : KUI_TOKEN(KUI_C_TEXT);
                    struct kui_color faint = on ? KUI_TOKEN(KUI_C_ON_ACCENT)
                                                : KUI_TOKEN(KUI_C_TEXT_3);
                    kui_item(ui, KUI_KEY_N("row", (uint64_t)i), .value = i, .msg = MSG_PICK,
                             .checked = on, .width = KUI_GROW, .height = KUI_FIXED(d->sz.item),
                             .gap = 12, .pad = KUI_EDGES_XY(12, 0), .align_y = KUI_CENTER,
                             .radius = 6, .name = r->text,
                             .background = on ? KUI_TOKEN(KUI_C_ACCENT) : (struct kui_color){ 0 },
                             /* a click starts it: the person's alone */
                             .flags = KUI_PERSON_ONLY) {
                        kui_image(ui, KUI_KEY("icon"), .image = &r->icon->small,
                                  .width = KUI_FIXED(16), .height = KUI_FIXED(16));
                        kui_text(ui, r->text, KUI_KEY("text"), .width = KUI_GROW, .color = ink);
                        kui_text(ui, r->note, KUI_KEY("note"), .font = KUI_FONT(KUI_F_CAPTION),
                                 .color = faint);
                        if (r->recent)
                            kui_mark(ui, KUI_KEY("recent"), .mark = KUI_MARK_CLOCK,
                                     .width = KUI_FIXED(16), .height = KUI_FIXED(16),
                                     .color = faint, .name = "Run before");
                    }
                }
            }
        }
    }
}

static void view_run(kui_ui *ui, const struct dialog *d)
{
    bool card = d->card_pt > 0;
    if (card && d->list_above)
        view_run_card(ui, d);
    view_run_box(ui, d);
    if (card && !d->list_above)
        view_run_card(ui, d);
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
            bool named = d->facts.name[0] != '\0';
            kui_text(ui, named ? d->facts.name : "Kovalen", KUI_KEY("title"), .width = KUI_GROW,
                     .height = KUI_FIXED(d->sz.title), .font = KUI_FONT(KUI_F_DISPLAY),
                     .color = KUI_TOKEN(KUI_C_ON_ACCENT));
            kui_text(ui, named ? "Kovalen, for people and AI, together"
                               : "For people and AI, together", KUI_KEY("motto"),
                     .width = KUI_GROW, .height = KUI_FIXED(d->sz.motto),
                     .color = KUI_TOKEN(KUI_C_ON_ACCENT));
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
    /* The Run box is see-through round its box and card (a bare window). */
    bool run_box = d->kind == DIALOG_RUN;
    kui_column(ui, KUI_KEY("dialog"), .width = KUI_FIXED(w), .height = KUI_FIXED(h),
               .gap = run_box ? RUN_GAP : 0,
               .background = run_box ? KUI_ARGB(0) : KUI_TOKEN(KUI_C_WINDOW)) {
        if (d->kind == DIALOG_RUN)
            view_run(ui, d);
        else if (d->kind == DIALOG_ABOUT)
            view_about(ui, d);
        else if (d->progress)
            view_progress(ui, d);
        else
            view_message(ui, d);
    }
}

/* ------------------------------------------------------------- update -- */

/* The next row that can be chosen from `from` going `step` (+1 down, -1
 * up), or -1 past the end. */
static int run_next_row(int from, int step)
{
    for (int i = from + step; i >= 0 && i < run.count; i += step)
        if (!run.row[i].header)
            return i;
    return -1;
}

/* The suggestions for what is in the field now, the card opened. */
static void run_refilter(struct dialog *d)
{
    int best = run_build(d->edited ? d->command : "");
    d->pick = best;
    d->error[0] = '\0';
    d->list_open = run.count > 0;
    d->relayout = true;
    d->reveal = true;
}

/* Up or Down. The rows go top to bottom with the card below or above the
 * box alike, so Down is the next row and Up the one before; from the
 * field (no row), the key toward the card enters it at the row nearest
 * the box, and leaving the card on that side gives the field back. */
static void run_arrow(struct dialog *d, int step)
{
    if (!d->list_open) {
        run_refilter(d);
        d->pick = -1;
        d->pick_nearest = d->list_open;     /* known once the side is (run_layout) */
        return;
    }
    if (d->error[0] != '\0')
        return;
    int next;
    if (d->pick < 0) {
        bool toward = d->list_above ? step < 0 : step > 0;
        if (!toward)
            return;
        next = d->list_above ? run_next_row(run.count, -1) : run_next_row(-1, 1);
    } else {
        next = run_next_row(d->pick, step);
        bool by_box = d->list_above ? step > 0 : step < 0;
        if (next < 0 && !by_box)
            return;                     /* the far end: stay */
    }
    d->pick = next;
    d->reveal = true;
}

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
        } else if (d->kind == DIALOG_RUN) {
            /* Typing filters the card; an emptied field closes it. */
            d->edited = true;
            const char *t = d->command;
            while (*t == ' ')
                t++;
            if (*t == '\0') {
                d->error[0] = '\0';
                d->pick = -1;
                d->list_open = false;
                d->relayout = true;
            } else {
                run_refilter(d);
            }
        }
        return;
    }
    case MSG_TRANSFERS:
        /* The person's alone, as the panel's Show Transfers (an agent
         * opening windows is a nuisance; TRANSFERS.md 14b, 7): kui
         * refuses an agent already, checked again here. */
        if (d->progress && m->source != KUI_SOURCE_AGENT)
            d->open_transfers = true;
        return;
    case MSG_PICK:
        /* A suggestion clicked: it runs (person-only; checked again). */
        if (d->kind != DIALOG_RUN || m->source == KUI_SOURCE_AGENT || m->value < 0 ||
            m->value >= run.count || run.row[m->value].header)
            return;
        d->pick = (int)m->value;
        d->chosen = 0;
        return;
    case MSG_KEYS:
        if (m->what != KUI_WHAT_KEY)
            return;
        if (m->value == KUI_KEY_ESCAPE && m->last == 0) {
            /* Run: Esc closes the card first, then the box. */
            if (d->kind == DIALOG_RUN && d->list_open) {
                d->list_open = false;
                d->pick = -1;
                d->error[0] = '\0';
                d->relayout = true;
            } else {
                d->close_asked = true;
            }
        } else if (m->value == KUI_KEY_ENTER && m->last == 0) {
            d->chosen = 0;              /* nothing focused took it */
        } else if (m->value == 'c' && m->last == KUI_MOD_CTRL && d->kind != DIALOG_RUN) {
            d->copy_asked = true;
        } else if (d->kind == DIALOG_RUN && m->last == 0 &&
                   (m->value == KUI_KEY_UP || m->value == KUI_KEY_DOWN)) {
            run_arrow(d, m->value == KUI_KEY_UP ? -1 : 1);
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
#define PLAIN_TEXT_X   (PLAIN_PAD + 32 + 12)    /* right of the icon       */
#define PLAIN_TX       24               /* a progress box's Transfers button */
#define PLAIN_BAR_H    8
#define PLAIN_HIT_TX   MAX_BUTTONS      /* hover/pressed: the Transfers button */

static struct gfx_rect plain_button(const struct window *w, int i)
{
    const struct dialog *d = w->data;
    int32_t total = d->button_count * PLAIN_BUTTON_W + (d->button_count - 1) * PLAIN_GAP;
    int32_t x = w->shown.width - PLAIN_PAD - total + i * (PLAIN_BUTTON_W + PLAIN_GAP);
    return gfx_rect_make(x, w->shown.height - PLAIN_FOOTER + 11, PLAIN_BUTTON_W, PLAIN_BUTTON_H);
}

/* A plain progress box's rows (K933), as view_progress lays them out:
 * the line, then the bar with the square Transfers button right of it,
 * then the counts in the small font. */
static int32_t plain_bar_row_y(void)
{
    return PLAIN_PAD + 6 + desktop.font->line_height + PROGRESS_GAP;
}

static struct gfx_rect plain_transfers(const struct window *w)
{
    return gfx_rect_make(w->shown.width - PLAIN_PAD - PLAIN_TX, plain_bar_row_y(), PLAIN_TX,
                         PLAIN_TX);
}

static void plain_draw_progress(struct gfx_surface *s, const struct window *w,
                                const struct dialog *d)
{
    int32_t x = PLAIN_TEXT_X, width = s->width - x - PLAIN_PAD;
    gfx_draw_text_fit(s, desktop.font, x, PLAIN_PAD + 6, d->line, width, TEXT_DARK);
    struct gfx_rect tx = plain_transfers(w);
    struct gfx_rect track = gfx_rect_make(x, tx.y + (PLAIN_TX - PLAIN_BAR_H) / 2,
                                          tx.x - 8 - x, PLAIN_BAR_H);
    gfx_fill_round_rect(s, track, PLAIN_BAR_H / 2, gfx_rgb(0xDF, 0xDF, 0xDF));
    if (d->permille > 0) {              /* not known (-1): the track alone */
        struct gfx_rect done = track;
        done.w = (int32_t)((int64_t)track.w * d->permille / 1000);
        if (done.w < PLAIN_BAR_H)
            done.w = PLAIN_BAR_H;       /* a sliver still shows as a dot */
        gfx_fill_round_rect(s, done, PLAIN_BAR_H / 2, ACCENT);
    }
    /* An icon button, as the toolkit's: a face only under the pointer. */
    if (d->hover == PLAIN_HIT_TX)
        draw_button(s, tx, "", true, d->pressed == PLAIN_HIT_TX, false);
    /* the panel's Transfers glyph: two arrows, one each way (panel.c) */
    float cx = (float)tx.x + (float)tx.w / 2.0f, cy = (float)tx.y + (float)tx.h / 2.0f;
    float x0 = cx - 6.0f, x1 = cx + 5.0f;
    gfx_draw_line_smooth(s, x0, cy - 3.0f, x1, cy - 3.0f, 1.5f, TEXT_DARK);
    gfx_draw_line_smooth(s, x1 - 3.0f, cy - 6.0f, x1, cy - 3.0f, 1.5f, TEXT_DARK);
    gfx_draw_line_smooth(s, x0, cy + 3.5f, x1, cy + 3.5f, 1.5f, TEXT_DARK);
    gfx_draw_line_smooth(s, x0 + 3.0f, cy + 6.5f, x0, cy + 3.5f, 1.5f, TEXT_DARK);
    gfx_draw_text_fit(s, desktop.font_small, x, tx.y + PLAIN_TX + PROGRESS_GAP, d->detail,
                      width, TEXT_GREY);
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
    if (d->progress) {
        plain_draw_progress(s, w, d);
        return;
    }
    int32_t x = PLAIN_TEXT_X;
    gfx_draw_text_wrapped(s, desktop.font,
                          gfx_rect_make(x, PLAIN_PAD + 6, s->width - x - PLAIN_PAD,
                                        s->height - PLAIN_FOOTER - PLAIN_PAD - 6),
                          d->text, GFX_ALIGN_LEFT, TEXT_DARK);
}

static int32_t plain_height(const struct dialog *d)
{
    int32_t text_h = d->progress ? desktop.font->line_height + PROGRESS_GAP + PLAIN_TX +
                                       PROGRESS_GAP + desktop.font_small->line_height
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
    if (d->kind == DIALOG_RUN) {
        /* A bare window: what kui paints over is clear, not last frame's
         * (round the box and card, the pixels stay see-through). */
        if (all || count == 0 || dmg->count > count) {
            gfx_reset_clip(&w->shown);
            gfx_clear(&w->shown, 0);
            all = true;
        } else {
            for (uint32_t i = 0; i < count; i++) {
                gfx_set_clip(&w->shown, rects[i]);
                gfx_clear(&w->shown, 0);
            }
            gfx_reset_clip(&w->shown);
        }
    }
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

/* Where the Run box's card may go: the work area (the self-test's own
 * screen when there is none). */
static struct gfx_rect run_area(void)
{
    if (test.on || desktop.work.w <= 0 || desktop.work.h <= 0)
        return gfx_rect_make(0, 0, 1280, 800);
    return desktop.work;
}

/* The Run box's window for its card: as tall as the box, or the box and
 * the card - below the box when it fits there, else above it when there
 * is more room above (fewer rows when neither has room for all). The box
 * itself stays where it is on the screen. */
static void run_layout(struct dialog *d)
{
    struct window *w = d->w;
    kui_ui *ui = kui_app_ui(d->app);
    int32_t box_px = kui_px(ui, d->sz.box), gap_px = kui_px(ui, RUN_GAP);
    int32_t box_y = d->card_pt > 0 && d->list_above ? w->frame.y + w->frame.h - box_px
                                                     : w->frame.y;
    bool show = d->list_open && (d->error[0] != '\0' || run.count > 0);
    int32_t card_pt = 0, want = 0;
    bool above = false;
    if (show) {
        struct gfx_rect area = run_area();
        int rows = d->error[0] != '\0' ? 2 : run.count < RUN_ROWS_SHOWN ? run.count
                                                                        : RUN_ROWS_SHOWN;
        card_pt = 12 + rows * d->sz.item;
        want = gap_px + kui_px(ui, card_pt);
        int32_t below = area.y + area.h - (box_y + box_px), over = box_y - area.y;
        above = want > below && over > below;
        int32_t room = above ? over : below;
        while (want > room && rows > 1) {
            rows--;
            card_pt = 12 + rows * d->sz.item;
            want = gap_px + kui_px(ui, card_pt);
        }
    }
    int32_t height = box_px + want;
    struct gfx_rect frame = gfx_rect_make(w->frame.x, above ? box_y - want : box_y,
                                          w->shown.width, height);
    if (height != w->shown.height) {
        struct gfx_surface fresh;
        if (gfx_surface_alloc(&fresh, w->shown.width, height) < 0) {
            /* No memory for the bigger window: the box stays as it is. */
            if (show) {
                d->list_open = false;
                d->pick = -1;
            }
            return;
        }
        gfx_surface_free(&w->shown);
        w->shown = fresh;
        d->repaint = true;
    }
    d->card_pt = card_pt;
    d->list_above = above;
    if (test.on)
        w->frame = frame;
    else
        window_set_frame(w, frame);
}

/* The shadows under the Run box and its card (windows.c draws them). */
static void run_parts(struct dialog *d)
{
    kui_ui *ui = kui_app_ui(d->app);
    static const char *const box[] = { "box" }, *const card[] = { "card" };
    d->w->bare_part_count = 0;
    d->w->bare_radius = kui_px(ui, RUN_RADIUS);
    struct gfx_rect r;
    if (kui_rect_of(ui, element_id(box, 1), &r))
        d->w->bare_parts[d->w->bare_part_count++] = r;
    if (d->card_pt > 0 && kui_rect_of(ui, element_id(card, 1), &r))
        d->w->bare_parts[d->w->bare_part_count++] = r;
}

/* Describe the frame again if the state changed, paint, then do what the
 * person chose (which may close the dialog: d is not used after). */
static void settle(struct dialog *d)
{
    if (d->app == NULL)
        return;
    if (d->relayout) {
        d->relayout = false;
        run_layout(d);
        if (d->pick_nearest) {
            d->pick_nearest = false;
            d->pick = d->list_above ? run_next_row(run.count, -1) : run_next_row(-1, 1);
        }
    }
    if (kui_app_frame(d->app, d->w->shown.width, d->w->shown.height) < 0) {
        /* Too many elements or no memory for this frame: the last one
         * stays (a dialog's view is fixed and small; not expected). */
        printf("desktop: a dialog's frame couldn't be described\n");
    }
    kui_ui *ui = kui_app_ui(d->app);
    if (d->focus_first) {
        d->focus_first = false;
        static const char *const field[] = { "box", "command" };
        static const char *const button[] = { "footer", "button-0" };
        kui_id id = d->kind == DIALOG_RUN ? element_id(field, 2) : element_id(button, 2);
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
    if (d->kind == DIALOG_RUN) {
        if (d->reveal) {
            d->reveal = false;
            static const char *const list[] = { "card", "list" };
            if (d->pick >= 0 && d->card_pt > 0)
                (void)kui_reveal(ui, kui_child_id(element_id(list, 2),
                                                  kui_key_n("row", (uint64_t)d->pick)));
        }
        run_parts(d);
    }
    bool all = d->repaint;
    d->repaint = false;
    paint(d, all);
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

/* Start a Run command (program_launch's rules) - or why not. A lone
 * absolute path is opened as Files and the desktop open it: a folder in
 * Files, a file with what opens its kind (a program file runs). */
static int run_command(const char *command, const char *const *argv, size_t argc)
{
    if (test.on) {
        strlcpy(test.launched, command, sizeof test.launched);
        return test.launch_result;
    }
    if (argc == 1 && argv[0][0] == '/') {
        enum item_kind kind = run_path_kind(argv[0]);
        if (kind == KIND_FOLDER) {
            const char *words[] = { "files", argv[0] };
            return program_launch_argv("files", words, 2);
        }
        if (kind != KIND_COUNT) {
            struct open_command cmd;            /* the person's default app */
            open_command_for(argv[0], kind, &cmd);
            if (!cmd.runs_itself && cmd.flag != NULL) {
                const char *words[] = { cmd.program, cmd.flag, argv[0] };
                return program_launch_argv(cmd.program, words, 3);
            }
            if (!cmd.runs_itself) {
                const char *words[] = { cmd.program, argv[0] };
                return program_launch_argv(cmd.program, words, 2);
            }
        }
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
        char text[sizeof d->title + sizeof d->line + sizeof d->detail + 8];
        if (d->progress)            /* the whole line, not the text's cut one */
            snprintf(text, sizeof text, "%s\n\n%s\n%s", d->title, d->line, d->detail);
        else
            snprintf(text, sizeof text, "%s\n\n%s", d->title, d->text);
        copy_text(text);
    }
    if (d->open_transfers) {
        d->open_transfers = false;
        if (test.on)
            test.transfers_opened++;
        else
            transfers_open_window();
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
        /* The highlighted suggestion, else what was typed. */
        if (d->list_open && d->error[0] == '\0' && d->pick >= 0 && d->pick < run.count &&
            !run.row[d->pick].header)
            strlcpy(d->command, run.row[d->pick].text, sizeof d->command);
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
        int err = split == 0 ? run_command(start, argv, argc) : split;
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
            /* Said in the card, which opens for it. */
            d->list_open = true;
            d->pick = -1;
            d->relayout = true;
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
    /* Plain: the buttons alone, and a progress box's Transfers button. */
    int hit = -1;
    for (int i = 0; i < d->button_count; i++)
        if (gfx_rect_contains(plain_button(w, i), e->x, e->y))
            hit = i;
    if (d->progress && gfx_rect_contains(plain_transfers(w), e->x, e->y))
        hit = PLAIN_HIT_TX;
    bool changed = hit != d->hover;
    d->hover = hit;
    if ((e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT)) {
        d->pressed = hit;
        changed = true;
    } else if ((e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT)) {
        int pressed = d->pressed;
        d->pressed = -1;
        if (pressed >= 0 && pressed == hit) {
            /* Transfers opens the window and the box stays (as the
             * toolkit's button; a person's click: the plain box has no
             * meaning tree for an agent to press with). */
            if (hit == PLAIN_HIT_TX)
                d->open_transfers = true;
            else
                d->chosen = hit;
            act(d);                     /* may close w */
            if (hit == PLAIN_HIT_TX)
                paint(d, true);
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

/* Holding the Run box's body - anywhere on the box but its field and
 * button - moves it, as a title bar would. The card closes first, so it
 * never hangs off the screen; the next key opens it again, below or above
 * the box wherever it is then. */
static bool dialog_grab(struct window *w, int32_t x, int32_t y)
{
    struct dialog *d = w->data;
    if (d == NULL || d->kind != DIALOG_RUN || d->app == NULL)
        return false;
    kui_ui *ui = kui_app_ui(d->app);
    static const char *const box[] = { "box" };
    static const char *const field[] = { "box", "command" }, *const run_button[] = { "box", "run" };
    struct gfx_rect r;
    if (!kui_rect_of(ui, element_id(box, 1), &r) || !gfx_rect_contains(r, x, y))
        return false;
    if ((kui_rect_of(ui, element_id(field, 2), &r) && gfx_rect_contains(r, x, y)) ||
        (kui_rect_of(ui, element_id(run_button, 2), &r) && gfx_rect_contains(r, x, y)))
        return false;
    if (d->list_open) {
        d->list_open = false;
        d->pick = -1;
        d->error[0] = '\0';
        d->relayout = true;
        settle(d);
    }
    return true;
}

static const struct window_ops dialog_ops = { dialog_draw, dialog_pointer, dialog_key,
                                              dialog_close, dialog_grab };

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
        if (d->had_keys && !now_active && d->kind == DIALOG_RUN && d->list_open) {
            /* Another window took the keys: the card closes, the box stays. */
            d->list_open = false;
            d->pick = -1;
            d->relayout = true;
        }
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
    d->sz.box = d->sz.field + 2 * RUN_BOX_PAD_Y;
    d->sz.item = 34 + body;
}

/* The window's size in points for the dialog's contents. */
static void size_points(struct dialog *d, int32_t *width, int32_t *height)
{
    measure_lines(d);
    switch (d->kind) {
    case DIALOG_RUN:
        /* The box alone; run_layout grows the window for the card. */
        *width = RUN_PT_W;
        *height = d->sz.box;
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
        /* A progress box: its line, the bar's row and the counts; its
         * text changes, the box doesn't. The question: its seconds
         * change, never its lines. */
        d->text_pt = d->progress ? d->sz.row + PROGRESS_GAP + d->sz.button + PROGRESS_GAP +
                                   d->sz.caption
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
    bool bare = d->kind == DIALOG_RUN && d->app != NULL;
    if (test.on) {
        w = &test_windows[d - dialogs];
        memset(w, 0, sizeof *w);
        if (bare) {
            /* The self-test's screen is run_area's 1280 x 800. */
            w->frame = gfx_rect_make(410, 300, width, height);
            w->bare = true;
        }
    } else {
        w = window_new(NULL, title, width, height, 0, icon);
        if (w == NULL)
            goto fail;
        if (bare) {
            /* No frame: the box draws its own edge (windows.c). */
            struct gfx_rect c = window_content(w);
            w->bare = true;
            w->frame = c;
            w->restore = c;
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
    d->buttons[0] = "Run";              /* the box's own button (view_run_box) */
    d->button_count = 1;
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
/* A progress box's contents. The line and the detail are made safe to
 * show (gfx_text_safe: controls, direction and invisible characters
 * become U+FFFD, so a hostile file name can't hide or reorder what the
 * person reads); the text (Ctrl+C, the plain fallback) is both lines.
 * True if anything changed. */
static bool progress_set(struct dialog *d, const struct progress_info *p)
{
    char line[sizeof d->line], detail[sizeof d->detail];
    gfx_text_safe(p->line != NULL ? p->line : "", sizeof d->line, line, sizeof line);
    gfx_text_safe(p->detail != NULL ? p->detail : "", sizeof d->detail, detail, sizeof detail);
    int32_t permille = p->permille < 0 ? -1 : p->permille > 1000 ? 1000 : p->permille;
    if (strcmp(line, d->line) == 0 && strcmp(detail, d->detail) == 0 &&
        permille == d->permille)
        return false;
    strlcpy(d->line, line, sizeof d->line);
    strlcpy(d->detail, detail, sizeof d->detail);
    d->permille = permille;
    /* (cut whole characters only: gfx_text_safe never cuts inside one) */
    gfx_text_safe(d->line, sizeof d->line, d->text, sizeof d->text - sizeof d->detail - 1);
    size_t n = strlen(d->text);
    snprintf(d->text + n, sizeof d->text - n, "\n%s", d->detail);
    return true;
}

uint32_t progress_box_open(const char *title, const struct progress_info *p)
{
    struct dialog *d = dialog_new(DIALOG_MESSAGE);
    if (d == NULL)
        return 0;
    d->permille = -1;
    (void)progress_set(d, p);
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

void progress_box_update(uint32_t id, const struct progress_info *p)
{
    struct dialog *d = dialog_of(id);
    if (d != NULL && d->kind == DIALOG_MESSAGE && d->progress && progress_set(d, p))
        refresh(d);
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

    /* Run: typed and refused (the field keeps it, the reason shown in
     * the card); typing clears the reason; a start remembered at the top
     * of the history; the next box opens with the last command. */
    history_loaded = true;
    history_count = 0;
    run_dialog_open();
    d = last_open();
    CHECK(d != NULL && d->kind == DIALOG_RUN && d->command[0] == '\0', "the Run box opens empty");
    kui_ui *rui = kui_app_ui(d->app);
    int32_t box_px = kui_px(rui, d->sz.box);
    CHECK(d->w->bare && d->card_pt == 0 && d->w->shown.height == box_px &&
          d->w->bare_part_count == 1, "it opens as the box alone, a bare window (%d px)",
          d->w->shown.height);
    CHECK(d->w->frame.h == d->w->shown.height && d->w->frame.w == d->w->shown.width,
          "no frame round it");
    send_text(d, "imgview /x.png");
    CHECK(strcmp(d->command, "imgview /x.png") == 0, "typing fills the command");
    test.launch_result = -ENOENT;
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(strcmp(test.launched, "imgview /x.png") == 0 && d->used,
          "Enter starts it; refused, the box stays");
    CHECK(strcmp(d->error, "Couldn't start \"imgview\": not found.") == 0,
          "the reason is said (\"%s\")", d->error);
    CHECK(d->list_open && d->card_pt > 0 && d->w->shown.height > box_px &&
          d->w->bare_part_count == 2, "... in the card, which opens for it");
    send_text(d, "notepad");
    CHECK(d->error[0] == '\0' && strcmp(d->command, "notepad") == 0,
          "the text was chosen whole: typing replaces it and clears the reason");
    send_text(d, " a b c d e f g h");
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
    const char *field[] = { "box", "command" };
    CHECK(kui_act_text(rui, element_id(field, 2), "rm", 2, KUI_SOURCE_AGENT, 7) == -EACCES,
          "an agent can't type the command");
    const char *run_button[] = { "box", "run" };
    CHECK(kui_act(rui, element_id(run_button, 2), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES,
          "an agent can't press Run");
    send_key(d, KUI_KEY_ESCAPE, 0);
    CHECK(d->used && !d->list_open && d->card_pt == 0 && d->w->shown.height == box_px,
          "Esc closes the card first: the box alone again");
    send_text(d, "x");
    test.launch_result = 0;
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(!d->used && history_count == 1 && strcmp(history[0], "x") == 0,
          "started: closed and remembered");
    run_dialog_open();
    d = last_open();
    CHECK(strcmp(d->command, "x") == 0, "the next Run box offers the last command");
    send_key(d, KUI_KEY_ESCAPE, 0);
    CHECK(!d->used, "Esc with no card closes the box");

    /* The suggestions: Down opens the card under the box (room below),
     * on the first row; Recent (the history, a clock on each), then the
     * catalogue's apps; Up and Down walk it, Up from the first row gives
     * the field back; Enter runs the highlighted row. */
    history_count = 0;
    history_add("sysmon");
    history_add("notepad /tmp/notes.txt");
    history_add("/tmp");
    history_add("terminal");
    run_dialog_open();
    d = last_open();
    rui = kui_app_ui(d->app);
    int32_t top = d->w->frame.y;
    send_key(d, KUI_KEY_DOWN, 0);
    CHECK(d->list_open && !d->list_above && d->w->frame.y == top && d->pick == 1,
          "Down: the card opens below, the first row highlighted (pick %d)", d->pick);
    CHECK(run.count > 6 && run.row[0].header && strcmp(run.row[0].text, "Recent") == 0 &&
          strcmp(run.row[1].text, "terminal") == 0 && run.row[1].recent &&
          strcmp(run.row[1].note, "App") == 0 && strcmp(run.row[2].note, "Folder") == 0 &&
          strcmp(run.row[3].note, "App + file") == 0 && run.row[5].header &&
          strcmp(run.row[5].text, "Apps") == 0 && strcmp(run.row[6].text, "files") == 0 &&
          strcmp(run.row[6].note, "Files") == 0,
          "Recent (App, Folder, App + file) then Apps by program and name");
    CHECK(d->card_pt == 12 + RUN_ROWS_SHOWN * d->sz.item && run.count > RUN_ROWS_SHOWN,
          "ten rows in sight, the rest scroll");
    send_key(d, KUI_KEY_DOWN, 0);
    send_key(d, KUI_KEY_DOWN, 0);
    send_key(d, KUI_KEY_DOWN, 0);
    send_key(d, KUI_KEY_DOWN, 0);
    CHECK(d->pick == 6, "Down passes over a section's title (pick %d)", d->pick);
    send_key(d, KUI_KEY_UP, 0);
    CHECK(d->pick == 4, "... and so does Up");
    for (int i = 0; i < 4; i++)
        send_key(d, KUI_KEY_UP, 0);
    CHECK(d->pick == -1 && d->list_open, "Up from the first row: the field again, the card open");
    for (int i = 0; i < 60; i++)
        send_key(d, KUI_KEY_DOWN, 0);
    CHECK(d->pick == run.count - 1, "Down stops at the last row");
    send_key(d, KUI_KEY_UP, 0);
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(!d->used && strcmp(test.launched, run.row[run.count - 2].text) == 0,
          "Enter runs the highlighted row (%s)", test.launched);

    /* Near the bottom of the screen: the card opens above, the box stays
     * where it is, and the row nearest the box is highlighted. */
    run_dialog_open();
    d = last_open();
    rui = kui_app_ui(d->app);
    box_px = kui_px(rui, d->sz.box);
    d->w->frame.y = run_area().h - box_px - 10;
    int32_t bottom = d->w->frame.y + box_px;
    send_key(d, KUI_KEY_UP, 0);
    CHECK(d->list_open && d->list_above && d->w->frame.y + d->w->frame.h == bottom &&
          d->w->frame.y < bottom - box_px, "near the bottom: the card opens above the box");
    CHECK(d->pick == run.count - 1, "... with the row nearest the box highlighted");
    send_key(d, KUI_KEY_UP, 0);
    CHECK(d->pick == run.count - 2, "Up walks away from the box");
    send_key(d, KUI_KEY_DOWN, 0);
    send_key(d, KUI_KEY_DOWN, 0);
    CHECK(d->pick == -1, "Down past the row by the box: the field again");
    send_key(d, KUI_KEY_ESCAPE, 0);
    CHECK(!d->list_open && d->w->frame.y == bottom - box_px && d->w->frame.h == box_px,
          "the card closed: the box where it was");

    /* Typing filters: what starts with it, the best match first and
     * highlighted; words after a program are never dropped for one. */
    send_text(d, "termi");
    CHECK(d->list_open && run.row[0].header && strcmp(run.row[0].text, "Best match") == 0 &&
          strcmp(run.row[1].text, "terminal") == 0 && d->pick == 1,
          "\"termi\": the best match is terminal, highlighted");
    send_text(d, "nal /x");
    CHECK(strcmp(d->command, "terminal /x") == 0 && d->pick == -1,
          "words typed: no row is highlighted for Enter (pick %d)", d->pick);
    /* Nothing suggests "terminal /x", so the card may already be shut:
     * then one Esc closes the box (a second would reach a closed dialog). */
    bool card = d->list_open;
    send_key(d, KUI_KEY_ESCAPE, 0);
    CHECK(d->used == card && !d->list_open, "Esc: the card first if open (%d), else the box", card);
    if (d->used)
        send_key(d, KUI_KEY_ESCAPE, 0);
    CHECK(!d->used, "Esc again: the box closed");
    run_dialog_open();
    d = last_open();
    rui = kui_app_ui(d->app);
    send_text(d, "/t");
    bool tmp = false;
    for (int i = 0; i < run.count; i++)
        tmp |= strcmp(run.row[i].text, "/tmp") == 0 && strcmp(run.row[i].note, "Folder") == 0;
    CHECK(tmp, "a path: the folders that start with it");
    send_text(d, "q");                  /* "/tq": nothing */
    CHECK(!d->list_open || run.count == 0, "nothing matches: no card");

    /* A click on a row runs it - the person's; an agent's is refused.
     * (No card is open, so Esc would close the box: empty the field.) */
    for (int i = 0; i < 3; i++)
        send_key(d, KUI_KEY_BACKSPACE, 0);
    CHECK(d->used && d->command[0] == 0 && !d->list_open, "the field emptied: no card");
    send_key(d, KUI_KEY_DOWN, 0);
    struct kui_msg pick = { .size = sizeof pick, .msg = MSG_PICK, .value = 2,
                            .source = KUI_SOURCE_AGENT };
    kui_app_deliver(d->app, &pick);
    settle(d);
    CHECK(d->used, "an agent's pick of a row is refused");
    const char *list_path[] = { "card", "list" };
    CHECK(kui_act(rui, kui_child_id(element_id(list_path, 2), kui_key_n("row", 2)),
                  KUI_ACT_PRESS, KUI_SOURCE_AGENT, 7) == -EACCES,
          "an agent can't press a row");

    /* Holding the box's body moves it (not its field or button); the
     * card closes for the move. */
    struct gfx_rect icon_r, field_r;
    const char *icon_path[] = { "box", "icon" };
    CHECK(kui_rect_of(rui, element_id(icon_path, 2), &icon_r) &&
          kui_rect_of(rui, element_id(field, 2), &field_r), "the box's parts have places");
    CHECK(!dialog_grab(d->w, field_r.x + 4, field_r.y + 4), "the field doesn't move the box");
    CHECK(dialog_grab(d->w, icon_r.x + 2, icon_r.y + 2) && !d->list_open && d->card_pt == 0,
          "the icon does, and the card closes for it");
    CHECK(dialog_grab(d->w, icon_r.x + icon_r.w + 4, 3), "... and so does the box's edge");
    pick.source = KUI_SOURCE_PERSON;
    send_key(d, KUI_KEY_DOWN, 0);
    pick.value = -1;                    /* the /tmp row, wherever history put it */
    for (int i = 0; i < run.count; i++)
        if (!run.row[i].header && strcmp(run.row[i].text, "/tmp") == 0)
            pick.value = i;
    CHECK(pick.value > 0, "the /tmp row is suggested");
    kui_app_deliver(d->app, &pick);
    settle(d);
    CHECK(!d->used && strcmp(test.launched, "/tmp") == 0,
          "the person's click on a row runs it (%s)", test.launched);
    run_dialog_open();
    struct dialog *again = last_open();
    run_dialog_open();
    CHECK(last_open() == again, "a second Run box isn't made");
    close_all();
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

    /* A progress box (a copy's): its line, bar and counts change in
     * place; the bar shows the share given, "not known" as empty; names
     * are made safe; the Transfers button is named, reachable by keys and
     * opens Transfers; Cancel closes it. */
    struct progress_info pi = { .line = "Copying report.pdf", .detail = "1 of 3 items",
                                .permille = -1 };
    uint32_t id = progress_box_open("Copying to the desktop", &pi);
    d = last_open();
    CHECK(id == 0 && d != NULL && d->progress && d->app != NULL,
          "a progress box opens (no window id headless)");
    static const char *const bar_path[] = { "body", "status", "bar-row", "bar" };
    static const char *const tx_path[] = { "body", "status", "bar-row", "transfers" };
    static const char *const item_path[] = { "body", "status", "item" };
    kui_ui *pui = d != NULL && d->app != NULL ? kui_app_ui(d->app) : NULL;
    char meaning[4096] = "";
    if (pui != NULL)
        kui_meaning(pui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "Copying report.pdf") != NULL &&
          strstr(meaning, "Progress: not known yet") != NULL &&
          strstr(meaning, "value=0/0-1000") != NULL &&
          strstr(meaning, "Open Transfers") != NULL && strstr(meaning, "1 of 3 items") != NULL,
          "its meaning tree: the line, the bar not known yet, Open Transfers, the counts");
    struct gfx_rect bar_r = { 0 }, tx_r = { 0 }, item_r = { 0 };
    bool placed = pui != NULL && kui_rect_of(pui, element_id(bar_path, 4), &bar_r) &&
                  kui_rect_of(pui, element_id(tx_path, 4), &tx_r) &&
                  kui_rect_of(pui, element_id(item_path, 3), &item_r);
    CHECK(placed && tx_r.x >= bar_r.x + bar_r.w && tx_r.y < bar_r.y + bar_r.h &&
          tx_r.y + tx_r.h > bar_r.y && bar_r.y > item_r.y && bar_r.w > 200,
          "the Transfers button sits right of the bar, the bar under the line");
    pi = (struct progress_info){ .line = "Copying holiday \xe2\x80\xae" "fdp.exe\x07",
                                 .detail = "2 of 3 items - 1 MB of 4 MB", .permille = 250 };
    progress_box_update(id, &pi);         /* (id 0 headless: refused, nothing) */
    CHECK(d->permille == -1, "an update for no window changes nothing");
    CHECK(progress_set(d, &pi) && !progress_set(d, &pi), "changed once, then the same");
    refresh(d);
    CHECK(d->permille == 250 && strstr(d->line, "\xe2\x80\xae") == NULL &&
          strchr(d->line, '\a') == NULL && strstr(d->line, "\xef\xbf\xbd" "fdp.exe") != NULL,
          "a name's direction and control characters are shown as U+FFFD: %s", d->line);
    meaning[0] = '\0';
    kui_meaning(pui, meaning, sizeof meaning);
    CHECK(strstr(meaning, "value=250/0-1000") != NULL,
          "the bar's value is the share given (250 of 1000)");
    pi.permille = 4000;
    (void)progress_set(d, &pi);
    CHECK(d->permille == 1000, "a share over the whole is the whole");
    /* the button: the pointer, then the keys (Shift+Tab from Cancel) */
    test.transfers_opened = 0;
    struct input_event in = { .x = tx_r.x + tx_r.w / 2, .y = tx_r.y + tx_r.h / 2,
                              .time_ms = 6000 };
    dialog_pointer(d->w, &in);
    in.changed = in.buttons = BUTTON_LEFT;
    dialog_pointer(d->w, &in);
    in.buttons = 0;
    dialog_pointer(d->w, &in);
    CHECK(test.transfers_opened == 1 && d->used, "its Transfers button opens Transfers; the "
          "box stays (%d)", test.transfers_opened);
    /* (the click gave it the keys: back to Cancel, where the box opens) */
    static const char *const cancel_path[] = { "footer", "button-0" };
    (void)kui_act(pui, element_id(cancel_path, 2), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
    send_key(d, KUI_KEY_TAB, KUI_MOD_SHIFT);
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(test.transfers_opened == 2 && d->used, "... and from the keys (%d)",
          test.transfers_opened);
    if (!d->used) {
        close_all();
        return;                         /* (the rest needs the box) */
    }
    CHECK(kui_act(pui, element_id(tx_path, 4), KUI_ACT_PRESS, KUI_SOURCE_AGENT, 0) < 0,
          "an agent can't press it (as Show Transfers)");
    settle(d);
    CHECK(test.transfers_opened == 2, "... and nothing opened");
    send_key(d, 'c', KUI_MOD_CTRL);
    CHECK(strstr(test.copied, "Copying to the desktop") != NULL &&
          strstr(test.copied, "2 of 3 items") != NULL, "Ctrl+C copies the box's words");
    send_key(d, KUI_KEY_TAB, 0);
    send_key(d, KUI_KEY_ENTER, 0);
    CHECK(!d->used, "Cancel (Enter) closes it");
    /* a plain message's view has none of it */
    message_box("Notepad", "Notepad has stopped working.", "info");
    d = last_open();
    CHECK(d != NULL && !kui_rect_of(kui_app_ui(d->app), element_id(tx_path, 4), &tx_r),
          "a message has no Transfers button");
    close_all();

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
    /* K933: a plain progress box keeps the toolkit box's rows - the line,
     * the bar (the share done in the accent, the rest the track) with the
     * Transfers button right of it, the counts - and the button opens
     * Transfers while the box stays. */
    pi = (struct progress_info){ .line = "Copying report.pdf", .detail = "1 of 2 items",
                                 .permille = 500 };
    (void)progress_box_open("Copying to the desktop", &pi);
    d = last_open();
    CHECK(d != NULL && d->app == NULL && d->progress && d->w != NULL,
          "a progress box is drawn plainly without kui");
    if (d != NULL && d->w != NULL) {
        paint(d, true);
        struct gfx_rect ptx = plain_transfers(d->w);
        int32_t bar_y = ptx.y + PLAIN_TX / 2;
        int32_t bar_x0 = PLAIN_TEXT_X, bar_x1 = ptx.x - 8;
        uint32_t done_px = gfx_get_pixel(&d->w->shown, bar_x0 + (bar_x1 - bar_x0) / 4, bar_y);
        uint32_t left_px = gfx_get_pixel(&d->w->shown, bar_x0 + (bar_x1 - bar_x0) * 3 / 4, bar_y);
        CHECK(ptx.x > bar_x0 + 200 && ptx.y > PLAIN_PAD + 6 &&
              ptx.y + ptx.h < d->w->shown.height - PLAIN_FOOTER,
              "its Transfers button sits right of the bar, between the line and the footer");
        CHECK((done_px & 0xFFFFFF) == (ACCENT & 0xFFFFFF) &&
              (left_px & 0xFFFFFF) == (gfx_rgb(0xDF, 0xDF, 0xDF) & 0xFFFFFF),
              "its bar: half in the accent, half the track (0x%x, 0x%x)", done_px, left_px);
        test.transfers_opened = 0;
        struct input_event pin = { .x = ptx.x + ptx.w / 2, .y = ptx.y + ptx.h / 2 };
        dialog_pointer(d->w, &pin);
        pin.changed = pin.buttons = BUTTON_LEFT;
        dialog_pointer(d->w, &pin);
        pin.buttons = 0;
        dialog_pointer(d->w, &pin);
        CHECK(test.transfers_opened == 1 && d->used,
              "its Transfers button opens Transfers; the box stays (%d)", test.transfers_opened);
        struct gfx_rect cancel = plain_button(d->w, 0);
        pin = (struct input_event){ .x = cancel.x + 4, .y = cancel.y + 4 };
        dialog_pointer(d->w, &pin);
        pin.changed = pin.buttons = BUTTON_LEFT;
        dialog_pointer(d->w, &pin);
        pin.buttons = 0;
        dialog_pointer(d->w, &pin);
        CHECK(!d->used && test.transfers_opened == 1, "... and Cancel closes it");
    }
    close_all();
    test.no_kui = false;

    /* The text size: the fixed heights grow with it (at 200 % nothing is
     * cut), and an open dialog follows a change of theme. */
    desktop.choices.text_size = 200;
    run_dialog_open();
    d = last_open();
    CHECK(d != NULL && d->app != NULL && d->sz.field > 30 && d->sz.box > 64 &&
          d->sz.item > 34 && d->sz.caption > 18,
          "at 200 %% the field, the box and the rows are taller (%d, %d, %d)",
          d != NULL ? d->sz.field : 0, d != NULL ? d->sz.box : 0, d != NULL ? d->sz.item : 0);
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

/* Each dialog's picture (golden.h), with fixed facts. The progress
 * boxes' Transfers button changed by a hair on 30 December 2026 (K932:
 * the mark is the panel's one drawing, its 1.5-pixel line; only its
 * 14x16 pixels differ, looked at side by side). */
struct dialog_picture { const char *name; uint64_t expected; };
static const struct dialog_picture dialog_pictures[] = {
    { "message", 0x41dbda1d6980f862ull }, { "message-long", 0xc97b0ed63f91d75full }, { "run", 0xb31bf53433744cdfull }, { "run-list", 0xfc738c30a4fa93c7ull }, { "run-above", 0x1e2cfc13e643be94ull },
    { "run-typing", 0xc03ceef501b1b7bdull }, { "run-light", 0x0db177a13fd20af8ull }, { "run-contrast", 0x0f78781a5dc4a3e6ull },
    { "about", 0xf241487cdc5a951bull }, { "power", 0x2bb2c1b112dffd32ull }, { "progress", 0xaf043ea9d9beca7dull },
    { "progress-light", 0x9c122c31d51ee2baull }, { "progress-contrast", 0x8597a25a25f4f63full },
    { "progress-long", 0x567ffba45488dff5ull },
    { "progress-waiting", 0x9757177b69e9ef26ull },
    { "message-light", 0x1917e95095b29ee3ull }, { "message-plain", 0xc5fd4d606e5c0425ull },
    { "progress-plain", 0x4d6c23a660a765d7ull },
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
        test.no_kui = strcmp(name, "message-plain") == 0 || strcmp(name, "progress-plain") == 0;
        if (strncmp(name, "message", 7) == 0 && strcmp(name, "message-long") != 0) {
            message_box("Notepad", "Notepad has stopped working.", "info");
        } else if (strcmp(name, "message-long") == 0) {
            message_box("Run", "Couldn't start \"imgview\": not a valid program. The file "
                        "/bin/imgview is not a Kovalen program (its header is damaged); "
                        "install it again from its package.", "info");
        } else if (strncmp(name, "run", 3) == 0) {
            /* The box alone; the card below (Recent and Apps), above
             * (near the bottom), filtered while typing; light; high
             * contrast. */
            if (strcmp(name, "run-light") == 0)
                desktop.choices.dark = 0;
            if (strcmp(name, "run-contrast") == 0)
                desktop.choices.high_contrast = true;
            history_count = 0;
            history_add("sysmon");
            history_add("notepad /tmp/notes.txt");
            history_add("/tmp");
            history_add("terminal");
            run_dialog_open();
            struct dialog *d = last_open();
            if (d != NULL && d->app != NULL && strcmp(name, "run") != 0) {
                if (strcmp(name, "run-above") == 0)
                    d->w->frame.y = run_area().h - kui_px(kui_app_ui(d->app), d->sz.box) - 10;
                if (strcmp(name, "run-typing") == 0) {
                    send_text(d, "termi");
                } else {
                    send_text(d, "x");          /* the last command replaced, then gone */
                    send_key(d, KUI_KEY_BACKSPACE, 0);
                    send_key(d, strcmp(name, "run-above") == 0 ? KUI_KEY_UP : KUI_KEY_DOWN, 0);
                }
            }
        } else if (strcmp(name, "about") == 0) {
            about_open();
        } else if (strcmp(name, "power") == 0) {
            power_question_show(30);
        } else {
            /* A copy's box: dark, light and high contrast; a long name cut
             * to the box; a job still waiting for its turn. */
            if (strcmp(name, "progress-light") == 0)
                desktop.choices.dark = 0;
            if (strcmp(name, "progress-contrast") == 0)
                desktop.choices.high_contrast = true;
            struct progress_info p = { .line = "Copying report.pdf",
                                       .detail = "3 of 12 items - 1.2 MB of 4.0 MB",
                                       .permille = 300 };
            if (strcmp(name, "progress-long") == 0)
                p = (struct progress_info){
                    .line = "Moving The quarterly report for the board meeting, final version "
                            "with all the appendices (2).pdf",
                    .detail = "7 of 40 items - 61.5 MB of 102 MB", .permille = 603 };
            if (strcmp(name, "progress-waiting") == 0)
                p = (struct progress_info){
                    .line = "Waiting for its turn",
                    .detail = "Another copy goes first, and 1 more waits", .permille = -1 };
            progress_box_open("Copying to the desktop", &p);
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
    if (app_count == 0)
        apps_catalog_init();            /* the Run box suggests the catalogue */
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
