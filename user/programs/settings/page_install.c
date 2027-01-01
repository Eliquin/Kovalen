/*
 * page_install.c - the install window: `settings --install-app FILE.kapp`
 * (debt K228). Files' *Install* on a .kapp opens it.
 *
 *   +----------------------------------------------+
 *   | [#] Hello Window                             |
 *   |     hello-window - version 1.0               |
 *   |     A tiny window from an installed app      |
 *   |  +----------------------------------------+  |
 *   |  | Size        120 KB in 4 files          |  |
 *   |  | Replaces    Version 0.9, installed now |  |
 *   |  | Package     /disk/hello-window.kapp    |  |
 *   |  +----------------------------------------+  |
 *   |  (not root: the system's root dialog asks)   |
 *   |  [progress / what happened]                  |
 *   |                          [Cancel] [Install]  |
 *   +----------------------------------------------+
 *
 * WHAT IT SHOWS is read from the package itself, as you (apppackage.h:
 * the installer's own rules - kapp_open), before anything is asked: its
 * name, version, title, description, size, and what it replaces (the
 * installed version, from the kernel's list). A package the installer
 * would refuse is said so at once, with the reason, and can't be
 * installed from here.
 *
 * THE WINDOW is a kui app of its own (TK7): one column, the buttons at the
 * bottom right; Esc closes it except while installing.
 *
 * HOW IT INSTALLS: root (the window's own, or the kernel's job below)
 * runs `install` in the hidden shell (shell.c). Anyone else asks the
 * system's root dialog (TK5c, wm/protocol.h "ROOT WORK"): this window
 * sends the package's path to the desktop, which checks the person may
 * read it and shows portalk's dialog; root's password goes there - this
 * window never sees it - and the kernel runs `settings --install-app
 * PATH --no-window` as root: this file again, without a window. The
 * window hears only how it ended, then asks the kernel's list itself.
 * The package's PATH never goes into that line: it is written to a file
 * of ours in /tmp (made new, only we may write it, its name ours: digits
 * and letters), and the line says `install --path-file THAT_FILE` - so a
 * name with a quote, a semicolon, a newline or any control character
 * installs like any other, and nothing of it reaches the shell
 * (install_command in model.c refuses anything else). `--expect NAME`
 * makes the installer refuse a package that is no longer the app shown
 * (the file changed meanwhile); `--progress` makes it say how far it is,
 * which the window shows as a bar. The installer checks everything again
 * as root - this window only shows. When it is over, the kernel's list
 * is asked whether the app really is there now, in that version.
 *
 * WITHOUT A WINDOW (--no-window): the same steps, printing the window's
 * message, root only (nobody to ask a password of) - for the root
 * dialog's job and the kernel tests (src/proc/kapp_test.c).
 *
 * THE SAME BYTES (K487): the package is read once, whole, into memory
 * (apppackage.h, kapp_image_load) and what is shown comes from those
 * bytes; their SHA-256 goes to the installer (--sha256), which reads the
 * file again as root and refuses other bytes. The root dialog reads the
 * package itself, as the person, and shows its name and version; the
 * kernel then runs `settings --install-app PATH --no-window
 * --expect=NAME --sha256=HEX` with what the dialog showed, and this file
 * refuses a package that is not that one before the installer is even
 * started (which checks again on its own read).
 */
#include "settingsapp.h"
#include "security.h"
#include "apppackage.h"

#define WINDOW_W        540
#define WINDOW_H        480
#define IDLE_MS         (5 * 60 * 1000)     /* the installer said nothing */
#define POLL_MS         100                 /* the shell, while it works   */

enum { MSG_INSTALL = 1, MSG_CLOSE, MSG_SHELL, MSG_TICK, MSG_ROOT };

enum state {
    STATE_CANT,             /* the package can't be installed: Close     */
    STATE_READY,            /* Install / Cancel (again after a failure)   */
    STATE_WORKING,          /* the hidden shell or root's dialog is on it */
    STATE_OVER,             /* done (or nothing left to try): Close       */
};

static struct {
    bool       cli;
    bool       root;
    char       path[FILE_PATH_MAX];
    char       shown[FILE_PATH_MAX];        /* the path, printable          */
    bool       loaded;                      /* conf, bytes, files are known */
    struct appconf conf;
    uint64_t   bytes;
    size_t     files;
    char       old[APPCONF_VERSION_MAX + 1];
    char       sha256[KAPP_SHA256_HEX + 1];     /* of the bytes shown (K487) */
    const char *expect_name;                    /* --expect=: the dialog's  */
    const char *expect_sha256;                  /* --sha256=: ditto          */
    enum state state;
    uint32_t   root_request;                /* root's dialog asked, or 0    */
    char       message[400];
    bool       message_error;
    char       stage[24];                   /* the installer's progress     */
    int        percent;
    char       path_file[64];               /* "" when none is there        */
    enum install_result result;
    int        exit_code;
    /* The window (kui). */
    kui_app   *app;
    int        tick_timer;                  /* the shell's deadline         */
    bool       watching;                    /* the shell's terminal         */
} w;

/* ----------------------------------------------------------- the package -- */

/* `path` with control characters (and DEL) as '?': it is drawn and
 * printed, and a path may hold any byte but '/' and NUL. */
static void printable(const char *path, char *out, size_t size)
{
    size_t i = 0;
    for (; path[i] != '\0' && i + 1 < size; i++)
        out[i] = (unsigned char)path[i] < 0x20 || path[i] == 0x7f ? '?' : path[i];
    out[i] = '\0';
}

/* "/a/b/x.kapp" -> "x.kapp". */
static const char *last_part(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

static void say(bool error, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(w.message, sizeof w.message, format, args);
    va_end(args);
    w.message_error = error;
}

/* Read and judge the package; the state it leaves the window in. */
static void load(void)
{
    printable(w.path, w.shown, sizeof w.shown);
    struct security_app none;
    if (security_apps(&none, 0) == -ENODEV) {
        w.state = STATE_CANT;
        w.exit_code = 4;
        say(true, "%s", install_result_text(INSTALL_NO_PLACE));
        return;
    }
    kz_archive *archive;
    char why[KZ_MESSAGE_MAX];
    bool not_found;
    static struct kapp_image image;
    if (kapp_image_load(w.path, &image, why, sizeof why, &not_found) < 0) {
        w.state = STATE_CANT;
        w.exit_code = not_found ? 1 : 5;
        say(true, not_found ? "The package can't be read: %s." :
                              "This package can't be installed: %s.", why);
        return;
    }
    kapp_sha256_hex(image.sha256, w.sha256);
    int opened = kapp_image_open(&image, w.path, &archive, &w.conf, &w.bytes, &w.files, why,
                                 sizeof why);
    if (opened == 0)
        kz_close(archive);
    kapp_image_free(&image);
    if (opened < 0) {
        w.state = STATE_CANT;
        w.exit_code = 5;
        say(true, "This package can't be installed: %s.", why);
        return;
    }
    /* What the root dialog showed (K487): the very same package, or
     * nothing is done. */
    if ((w.expect_sha256 != NULL && strcmp(w.expect_sha256, w.sha256) != 0) ||
        (w.expect_name != NULL && strcmp(w.expect_name, w.conf.name) != 0)) {
        w.state = STATE_CANT;
        w.exit_code = 5;
        say(true, "The package is not the one that was shown (it changed since): nothing "
                  "was installed.");
        return;
    }
    w.loaded = true;
    kapp_installed_version(w.conf.name, w.old, sizeof w.old);
    w.state = STATE_READY;
    w.message[0] = '\0';
}

/* ------------------------------------------------------------- the job -- */

static void drop_path_file(void)
{
    if (w.path_file[0] != '\0')
        file_delete(w.path_file);
    w.path_file[0] = '\0';
}

/* Our own file in /tmp holding `package`'s path (see the top): made new
 * - never one someone else put there (FILE_EXCLUSIVE, FILE_NOFOLLOW) -
 * private from its first moment (FILE_PRIVATE: no chmod after, so no
 * moment another account could open it), and named by 8 random bytes, so
 * another program can't make the name first to stop the install (it
 * once was pid, uptime and a count; audit 17, L7). If the generator is
 * not seeded yet (-EAGAIN, just after boot) the old parts still give a
 * name that EXCLUSIVE keeps ours. Its name into out[size]; 0 or an
 * error (out ""). */
int install_path_file_write(const char *package, char *out, size_t size)
{
    for (int attempt = 0; attempt < 8; attempt++) {
        uint8_t r[8];
        if (socket_random(r, sizeof r) == 0)
            snprintf(out, size, "/tmp/settings-install-%02x%02x%02x%02x%02x%02x%02x%02x.path",
                     r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        else
            snprintf(out, size, "/tmp/settings-install-%ld-%lu-%d.path", (long)getpid(),
                     (unsigned long)uptime_ms(), attempt);
        int h = file_open(out, FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_NOFOLLOW |
                                   FILE_PRIVATE);
        if (h == -EEXIST)
            continue;
        if (h < 0) {
            out[0] = '\0';
            return h;
        }
        size_t n = strlen(package);
        long written = file_write(h, package, n);
        handle_close(h);
        if (written != (long)n) {
            file_delete(out);
            out[0] = '\0';
            return written < 0 ? (int)written : -EIO;
        }
        return 0;
    }
    out[0] = '\0';
    return -EEXIST;
}

static int write_path_file(void)
{
    return install_path_file_write(w.path, w.path_file, sizeof w.path_file);
}

static void job_done(bool finished, const char *answer)
{
    size_t length;
    const char *text = shell_output(&length);
    char detail[200];
    w.result = finished ? install_verdict(text, length, w.conf.name, detail, sizeof detail)
                        : INSTALL_FAILED;
    if (!finished)
        snprintf(detail, sizeof detail, "%s", answer);
    drop_path_file();
    if (w.result == INSTALL_DONE || w.result == INSTALL_UPDATED) {
        /* Believe the kernel's list, not a line of text. */
        char now[APPCONF_VERSION_MAX + 1];
        kapp_installed_version(w.conf.name, now, sizeof now);
        if (strcmp(now, w.conf.version) != 0) {
            w.result = INSTALL_FAILED;
            snprintf(detail, sizeof detail, "the list of installed apps doesn't show it");
        }
    }
    switch (w.result) {
    case INSTALL_DONE:
    case INSTALL_UPDATED:
        w.state = STATE_OVER;
        w.exit_code = 0;
        say(false, "%s %s was %s. Start it from the menu%s.", w.conf.title, w.conf.version,
            w.result == INSTALL_UPDATED ? "updated" : "installed",
            w.result == INSTALL_UPDATED ? "; people's data of it is kept" : "");
        break;
    case INSTALL_REFUSED:
        w.state = STATE_OVER;
        w.exit_code = 5;
        say(true, "The package was refused: %s. Nothing was installed.",
            detail[0] ? detail : "no reason given");
        break;
    case INSTALL_NO_PLACE:
        w.state = STATE_OVER;
        w.exit_code = 4;
        say(true, "%s", install_result_text(w.result));
        break;
    case INSTALL_NOT_ROOT:
        w.state = STATE_READY;
        w.exit_code = 3;
        say(true, "%s", install_result_text(w.result));
        break;
    case INSTALL_WRONG_PASSWORD:
    case INSTALL_TOO_MANY_TRIES:
        w.state = STATE_READY;
        w.exit_code = 1;
        say(true, "%s", install_result_text(w.result));
        break;
    case INSTALL_FAILED:
        w.state = STATE_READY;
        w.exit_code = 1;
        if (detail[0])
            say(true, "It was not installed: %s.", detail);
        else
            say(true, "%s", install_result_text(w.result));
        break;
    }
}

/* Root's dialog answered: 0 when `settings --install-app PATH
 * --no-window` ran as root and said it worked. Its own words were in the
 * dialog; the kernel's list says whether the app really is there. */
static void root_answer(uint32_t request, int status)
{
    if (w.root_request == 0 || request != w.root_request)
        return;                             /* not ours */
    w.root_request = 0;
    char now[APPCONF_VERSION_MAX + 1];
    kapp_installed_version(w.conf.name, now, sizeof now);
    if (status == 0 && strcmp(now, w.conf.version) == 0) {
        w.state = STATE_OVER;
        w.exit_code = 0;
        say(false, "%s %s was %s. Start it from the menu%s.", w.conf.title, w.conf.version,
            w.old[0] ? "updated" : "installed", w.old[0] ? "; people's data of it is kept" : "");
    } else if (status == 0) {
        w.state = STATE_READY;
        say(true, "It was not installed: the list of installed apps doesn't show it.");
    } else {
        w.state = STATE_READY;
        say(true, "%s", root_work_text(status));
    }
}

/* Not root: ask the system's root dialog (see the top). */
static void start_by_dialog(void)
{
    if (w.path[0] != '/') {
        say(true, "The package's whole path is needed (it starts with '/').");
        return;
    }
    int request = kui_ask_root(w.app, MSG_ROOT, WM_ROOT_INSTALL_APP, w.path, false);
    if (request <= 0) {
        say(true, "%s", root_work_text(request < 0 ? request : -EIO));
        return;
    }
    w.root_request = (uint32_t)request;
    w.state = STATE_WORKING;
    w.stage[0] = '\0';
    w.percent = -1;
    say(false, "Waiting for root's password in the system's dialog...");
}

/* Start installing: as root in the hidden shell, or by root's dialog. */
static void start(void)
{
    if (w.state != STATE_READY || shell_busy() || w.root_request != 0)
        return;
    /* A root task (run as administrator) may start no shell (the
     * kernel refuses it: the root dialog's rules): the dialog, as for
     * anyone else. */
    if (!w.root || app_root_task()) {
        start_by_dialog();
        return;
    }
    int err = write_path_file();
    if (err < 0) {
        say(true, "The package's path couldn't be handed over (/tmp: %s).", error_name(err));
        return;
    }
    char command[SHELL_COMMAND_MAX];
    if (!install_command(w.path_file, w.conf.name, w.sha256, command, sizeof command)) {
        drop_path_file();
        say(true, "\"%s\" is not an app's name.", w.conf.name);
        return;
    }
    err = shell_run(command, job_done);
    if (err < 0) {
        drop_path_file();
        say(true, "A shell could not be started: %s.", error_name(err));
        return;
    }
    shell_patience(IDLE_MS);
    w.state = STATE_WORKING;
    w.stage[0] = '\0';
    w.percent = -1;
    say(false, "Starting...");
}

/* The installer's last progress line, into the window. */
static void follow_progress(void)
{
    size_t length;
    const char *text = shell_text_so_far(&length);
    char stage[sizeof w.stage];
    int percent;
    if (!install_progress(text, length, stage, sizeof stage, &percent))
        return;
    if (strcmp(stage, w.stage) != 0 || percent != w.percent) {
        snprintf(w.stage, sizeof w.stage, "%s", stage);
        w.percent = percent;
        const char *what = strcmp(stage, "checking") == 0 ? "Checking the package"
                         : strcmp(stage, "unpacking") == 0 ? "Unpacking"
                         : strcmp(stage, "installing") == 0 ? "Installing (every file is "
                                                              "hashed)"
                         : "Working";
        if (percent >= 0)
            say(false, "%s... %d%%", what, percent);
        else
            say(false, "%s...", what);
    }
}

/* ------------------------------------------------------------- the view -- */

static void table_row(kui_ui *ui, const char *key, const char *label, const char *detail,
                      const char *value)
{
    kui_row(ui, .key = kui_key(key), .width = KUI_GROW, .gap = 12, .min_height = 44,
            .align_y = KUI_CENTER, .pad = { .left = 14, .right = 14, .top = 6, .bottom = 6 },
            .name = label) {
        kui_column(ui, .width = KUI_GROW, .gap = 2) {
            kui_text(ui, label);
            if (detail != NULL)
                kui_text(ui, detail, .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3), .flags = KUI_WRAP,
                         .width = KUI_GROW);
        }
        if (value != NULL)
            kui_text(ui, value, .color = KUI_TOKEN(KUI_C_TEXT_2));
    }
}

static void view(kui_ui *ui, const void *state, void *user)
{
    (void)state;
    (void)user;
    char text[FILE_PATH_MAX + 64];
    bool working = w.state == STATE_WORKING;
    kui_column(ui, .key = kui_key("page"), .width = KUI_GROW, .height = KUI_GROW, .gap = 12,
               .background = KUI_TOKEN(KUI_C_WINDOW),
               .pad = { .left = 22, .right = 22, .top = 22, .bottom = 22 }) {
        kui_row(ui, .key = kui_key("head"), .width = KUI_GROW, .gap = 16,
                .align_y = KUI_CENTER) {
            part_icon(ui, ICON_APPS, 48);
            kui_column(ui, .width = KUI_GROW, .gap = 4) {
                if (w.loaded) {
                    kui_text(ui, w.conf.title, .font = KUI_FONT(KUI_F_TITLE));
                    snprintf(text, sizeof text, "%s, version %s", w.conf.name,
                             w.conf.version);
                } else {
                    kui_text(ui, "Install App", .font = KUI_FONT(KUI_F_TITLE));
                    strlcpy(text, last_part(w.shown), sizeof text);
                }
                kui_text(ui, text, .color = KUI_TOKEN(KUI_C_TEXT_2));
            }
        }
        if (w.loaded && w.conf.description[0] != '\0')
            kui_text(ui, w.conf.description, .key = kui_key("description"), .flags = KUI_WRAP,
                     .width = KUI_GROW);
        if (w.loaded) {
            char size[24], replaces[160];
            size_words(w.bytes, size, sizeof size);
            snprintf(text, sizeof text, "%s in %lu file%s", size, (unsigned long)w.files,
                     w.files == 1 ? "" : "s");
            install_replaces_text(w.old, w.conf.version, replaces, sizeof replaces);
            kui_column(ui, .key = kui_key("facts"), .width = KUI_GROW,
                       .background = KUI_TOKEN(KUI_C_CARD),
                       .border = KUI_TOKEN(KUI_C_CARD_BORDER), .radius = 8) {
                table_row(ui, "size", "Size", NULL, text);
                kui_separator(ui);
                table_row(ui, "replaces", "Replaces", replaces, NULL);
                kui_separator(ui);
                table_row(ui, "package", "Package", w.shown, NULL);
            }
        } else {
            kui_text(ui, w.shown, .key = kui_key("path"), .flags = KUI_WRAP,
                     .width = KUI_GROW, .color = KUI_TOKEN(KUI_C_TEXT_3));
        }
        if (!w.root && w.state == STATE_READY)
            kui_text(ui, "Only the administrator may install apps: the system asks for root's "
                         "password in a window of its own.", .key = kui_key("root-note"),
                     .flags = KUI_WRAP, .width = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                     .color = KUI_TOKEN(KUI_C_TEXT_3));
        if (working && w.root_request == 0 && w.percent >= 0)
            /* The installer's percent; while the kernel hashes it says
             * none, and the spinner and the message say it works. */
            kui_progress(ui, .key = kui_key("bar"), .value = w.percent, .min = 0, .max = 100,
                         .width = KUI_GROW, .name = "Installed so far");
        if (w.message[0] != '\0')
            kui_text(ui, w.message, .key = kui_key("message"), .flags = KUI_WRAP,
                     .width = KUI_GROW,
                     .color = KUI_TOKEN(w.message_error ? KUI_C_DANGER
                                        : w.state == STATE_OVER ? KUI_C_GOOD : KUI_C_TEXT));
        kui_box(ui, .key = kui_key("space"), .height = KUI_GROW);
        kui_row(ui, .key = kui_key("buttons"), .width = KUI_GROW, .gap = 8,
                .align_x = KUI_END, .align_y = KUI_CENTER) {
            if (w.state == STATE_READY || working) {
                if (working)
                    kui_spinner(ui, .key = kui_key("busy"), .name = "Installing");
                kui_button(ui, "Cancel", .key = kui_key("cancel"), .msg = MSG_CLOSE,
                           .flags = working ? KUI_DISABLED : 0);
                kui_button(ui, working ? "Installing..." : w.old[0] ? "Update" : "Install",
                           .key = kui_key("ok"), .msg = MSG_INSTALL,
                           .variant = KUI_BUTTON_PRIMARY, .flags = working ? KUI_DISABLED : 0);
            } else {
                kui_button(ui, "Close", .key = kui_key("close"), .msg = MSG_CLOSE,
                           .variant = w.state == STATE_OVER && !w.message_error
                                      ? KUI_BUTTON_PRIMARY : KUI_BUTTON_NORMAL);
            }
        }
    }
    /* Esc closes (not while installing: the shell would be hung up
     * halfway - the kernel keeps the app whole either way, but the
     * window would not know how it ended); Enter is the default button. */
    kui_command(ui, .name = "Close", .shortcut = KUI_SHORTCUT(0, KUI_KEY_ESCAPE),
                .msg = MSG_CLOSE, .key = kui_key("cmd-close"));
}

/* The shell's deadline (and its terminal) looked after while it works. */
static void schedule(kui_app *a)
{
    bool busy = shell_busy();
    int handle = shell_handle();
    if (busy && handle >= 0 && !w.watching && kui_watch(a, handle, MSG_SHELL) == 0)
        w.watching = true;
    if (!busy)
        w.watching = false;
    if (busy && w.tick_timer <= 0)
        w.tick_timer = kui_timer_start(a, MSG_TICK, POLL_MS, true);
    else if (!busy && w.tick_timer > 0) {
        kui_timer_stop(a, w.tick_timer);
        w.tick_timer = 0;
    }
}

static void update(kui_app *a, void *state, const struct kui_msg *m, void *user)
{
    (void)state;
    (void)user;
    switch (m->msg) {
    case MSG_INSTALL:
        start();
        break;
    case MSG_CLOSE:
        if (w.state != STATE_WORKING)
            kui_quit(a, 0);
        break;
    case MSG_SHELL:
        w.watching = false;
        shell_poll();
        break;
    case MSG_TICK:
        if (shell_busy() && uptime_ms() >= shell_deadline())
            shell_poll();
        break;
    case MSG_ROOT:
        if (m->what == KUI_WHAT_CHOSEN)
            root_answer((uint32_t)m->last, (int)m->value);
        break;
    default:
        break;
    }
    if (shell_busy())
        follow_progress();
    schedule(a);
}

static int setup(kui_app *a, void *user)
{
    (void)user;
    w.app = a;
    return 0;
}

/* ------------------------------------------------------------------ main -- */

static int no_window(void)
{
    if (!w.root) {
        /* No window to ask root's password in, and it is never taken from
         * a command line or a file. */
        printf("settings: only root installs apps here; the install window asks the "
               "system's root dialog\n");
        return 3;
    }
    if (w.state != STATE_READY) {
        printf("%s\n", w.message);
        return w.exit_code;
    }
    printf("%s %s (%s), %lu file%s; replaces: %s\n", w.conf.title, w.conf.version, w.conf.name,
           (unsigned long)w.files, w.files == 1 ? "" : "s", w.old[0] ? w.old : "nothing");
    start();
    if (w.state != STATE_WORKING) {
        printf("%s\n", w.message);
        return 1;
    }
    while (shell_busy()) {
        shell_poll();
        if (shell_busy())
            sleep_ms(10);
    }
    printf("%s\n", w.message);
    return w.exit_code;
}

int install_app_main(int argc, char **argv)
{
    bool window = true;
    const char *file = NULL, *expect_name = NULL, *expect_sha256 = NULL;
    bool bad = false;
    uint8_t parsed[32];
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--no-window") == 0)
            window = false;
        else if (strncmp(argv[i], "--expect=", 9) == 0 && expect_name == NULL)
            expect_name = argv[i] + 9;
        else if (strncmp(argv[i], "--sha256=", 9) == 0 && expect_sha256 == NULL)
            expect_sha256 = argv[i] + 9;
        else if (file == NULL && argv[i][0] != '-')
            file = argv[i];
        else
            bad = true;
    }
    if (bad || file == NULL || file[0] == '\0' || strlen(file) >= sizeof w.path ||
        (expect_name != NULL && !appconf_name_ok(expect_name)) ||
        (expect_sha256 != NULL && !kapp_sha256_parse(expect_sha256, parsed))) {
        printf("usage: settings --install-app FILE.kapp [--no-window] [--expect=NAME "
               "--sha256=HEX]\n");
        return 2;
    }
    memset(&w, 0, sizeof w);
    w.expect_name = expect_name;
    w.expect_sha256 = expect_sha256;
    w.exit_code = 1;                    /* not installed (until it is) */
    w.cli = !window;
    struct account_entry me;
    w.root = identity(&me) == 0 && me.uid == 0;
    strlcpy(w.path, file, sizeof w.path);
    load();
    if (!window)
        return no_window();

    fonts_init();
    struct kui_app_def def = {
        .size = sizeof def, .title = "Install App", .icon = "settings",
        .width = WINDOW_W, .height = WINDOW_H, .resizable = true,
        .view = view, .update = update, .setup = setup, .close_msg = MSG_CLOSE,
    };
    int status = kui_run_app(&def);
    drop_path_file();
    parts_free();
    if (status < 0)
        printf("settings: can't open a window: %s\n", error_name(status));
    /* The window said how it went; whoever started it (Files) would
     * only say again that something didn't work. */
    return 0;
}
