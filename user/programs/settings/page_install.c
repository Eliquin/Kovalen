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
#define PAD             22
#define IDLE_MS         (5 * 60 * 1000)     /* the installer said nothing */
#define FRAME_MS        80                  /* the spinner's next frame   */

enum { ID_INSTALL = 1, ID_CANCEL, ID_CLOSE };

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
    /* The window. */
    struct wm_window *window;
    bool       dirty, quit, visible;
    uint64_t   next_frame;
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
    w.dirty = true;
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

/* Our own file holding the package's path (see the top): made new - never
 * one someone else put there - and only we may write it. */
static int write_path_file(void)
{
    for (int attempt = 0; attempt < 8; attempt++) {
        snprintf(w.path_file, sizeof w.path_file, "/tmp/settings-install-%ld-%lu-%d.path",
                 (long)getpid(), (unsigned long)uptime_ms(), attempt);
        int h = file_open(w.path_file,
                          FILE_WRITE | FILE_CREATE | FILE_EXCLUSIVE | FILE_NOFOLLOW);
        if (h == -EEXIST)
            continue;
        if (h < 0) {
            w.path_file[0] = '\0';
            return h;
        }
        int err = file_chmod(w.path_file, 0600);
        size_t n = strlen(w.path);
        long written = err < 0 ? err : file_write(h, w.path, n);
        handle_close(h);
        if (written != (long)n) {
            drop_path_file();
            return written < 0 ? (int)written : -EIO;
        }
        return 0;
    }
    w.path_file[0] = '\0';
    return -EEXIST;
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
static void root_answer(const struct wm_choose_info *c)
{
    if (c->mode != WM_CHOOSE_ROOT || w.root_request == 0 || c->request != w.root_request)
        return;                             /* not ours */
    w.root_request = 0;
    char now[APPCONF_VERSION_MAX + 1];
    kapp_installed_version(w.conf.name, now, sizeof now);
    if (c->status == 0 && strcmp(now, w.conf.version) == 0) {
        w.state = STATE_OVER;
        w.exit_code = 0;
        say(false, "%s %s was %s. Start it from the menu%s.", w.conf.title, w.conf.version,
            w.old[0] ? "updated" : "installed", w.old[0] ? "; people's data of it is kept" : "");
    } else if (c->status == 0) {
        w.state = STATE_READY;
        say(true, "It was not installed: the list of installed apps doesn't show it.");
    } else {
        w.state = STATE_READY;
        say(true, "%s", root_work_text(c->status));
    }
}

/* Not root: ask the system's root dialog (see the top). */
static void start_by_dialog(void)
{
    static uint32_t next = 1;
    if (w.path[0] != '/') {
        say(true, "The package's whole path is needed (it starts with '/').");
        return;
    }
    uint32_t request = next++;
    if (next == 0)
        next = 1;
    int err = wm_ask_root(w.window, request, WM_ROOT_INSTALL_APP, w.path, false);
    if (err < 0) {
        say(true, "%s", root_work_text(err));
        return;
    }
    w.root_request = request;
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
    if (!w.root) {
        start_by_dialog();
        return;
    }
    int err = write_path_file();
    if (err < 0) {
        say(true, "The package's path couldn't be handed over (/tmp: %s).", error_name(err));
        return;
    }
    char command[SHELL_COMMAND_MAX];
    if (!install_command(w.path_file, w.conf.name, w.sha256, w.root, command, sizeof command)) {
        drop_path_file();
        say(true, "\"%s\" is not an app's name.", w.conf.name);
        return;
    }
    err = shell_run(command, NULL, NULL, NULL, job_done);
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

/* ------------------------------------------------------------ drawing -- */

static void draw(void)
{
    struct gfx_surface *s = wm_window_surface(w.window);
    if (s == NULL)
        return;
    gfx_reset_clip(s);
    gfx_fill_rect(s, gfx_rect_make(0, 0, s->width, s->height), COLOR_CONTENT);
    controls.count = 0;
    controls.clip = gfx_rect_make(0, 0, s->width, s->height);
    int32_t x = PAD, width = s->width - 2 * PAD, y = PAD;
    char text[FILE_PATH_MAX + 64];

    draw_category_icon(s, x, y, 48, ICON_APPS);
    int32_t tx = x + 64, tw = width - 64;
    if (w.loaded) {
        gfx_draw_text_fit(s, fonts.title, tx, y, w.conf.title, tw, COLOR_TEXT);
        snprintf(text, sizeof text, "%s \xC2\xB7 version %s", w.conf.name, w.conf.version);
        gfx_draw_text_fit(s, fonts.normal, tx, y + 30, text, tw, COLOR_TEXT_2);
    } else {
        gfx_draw_text_fit(s, fonts.title, tx, y, "Install App", tw, COLOR_TEXT);
        gfx_draw_text_fit(s, fonts.normal, tx, y + 30, last_part(w.shown), tw,
                          COLOR_TEXT_2);
    }
    y += 64;
    if (w.loaded && w.conf.description[0] != '\0')
        y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, width, 60),
                                   w.conf.description, GFX_ALIGN_LEFT, COLOR_TEXT) + 12;

    if (w.loaded) {
        char size[24], replaces[160];
        format_size(w.bytes, size, sizeof size);
        snprintf(text, sizeof text, "%s in %lu file%s", size, (unsigned long)w.files,
                 w.files == 1 ? "" : "s");
        install_replaces_text(w.old, w.conf.version, replaces, sizeof replaces);
        struct gfx_rect card = gfx_rect_make(x, y, width, 3 * ROW_H);
        draw_card(s, card);
        draw_row(s, gfx_rect_make(x, y, width, ROW_H), "Size", NULL, text);
        draw_separator(s, x + CARD_PAD, y + ROW_H, width - 2 * CARD_PAD);
        draw_row(s, gfx_rect_make(x, y + ROW_H, width, ROW_H), "Replaces", replaces, NULL);
        draw_separator(s, x + CARD_PAD, y + 2 * ROW_H, width - 2 * CARD_PAD);
        draw_row(s, gfx_rect_make(x, y + 2 * ROW_H, width, ROW_H), "Package", w.shown, NULL);
        y += card.h + 14;
    } else {
        y = draw_note(s, x, y, width, w.shown) + 8;
    }

    if (!w.root && w.state == STATE_READY)
        y = draw_note(s, x, y, width, "Only the administrator may install apps: the system "
                      "asks for root's password in a window of its own.") + 8;

    if (w.state == STATE_WORKING && w.root_request == 0) {
        /* The bar: the installer's percent, or full and pale while the
         * kernel hashes (it says no percent then). */
        struct gfx_rect bar = gfx_rect_make(x, y, width, 8);
        gfx_fill_round_rect(s, bar, 4, COLOR_FIELD);
        int32_t done = w.percent >= 0 ? (int32_t)((int64_t)width * w.percent / 100) : width;
        if (done > 0)
            gfx_fill_round_rect(s, gfx_rect_make(x, y, done, 8), 4,
                                w.percent >= 0 ? COLOR_ACCENT : COLOR_TEXT_3);
        y += 16;
    }
    if (w.message[0] != '\0')
        y += gfx_draw_text_wrapped(s, fonts.normal, gfx_rect_make(x, y, width, 80), w.message,
                                   GFX_ALIGN_LEFT,
                                   w.message_error ? COLOR_DANGER
                                   : w.state == STATE_OVER ? COLOR_GOOD : COLOR_TEXT) + 8;

    /* The buttons, at the bottom right. */
    int32_t by = s->height - PAD - 32, right = s->width - PAD;
    if (w.state == STATE_READY || w.state == STATE_WORKING) {
        bool working = w.state == STATE_WORKING;
        const char *label = working ? "Installing..." : w.old[0] ? "Update" : "Install";
        int32_t ok_w = button_width(label) + 8, cancel_w = button_width("Cancel") + 8;
        ui_button(s, gfx_rect_make(right - ok_w, by, ok_w, 32), ID_INSTALL, 0, label,
                  BUTTON_PRIMARY, !working);
        ui_button(s, gfx_rect_make(right - ok_w - 10 - cancel_w, by, cancel_w, 32), ID_CANCEL,
                  0, "Cancel", BUTTON_NORMAL, !working);
        if (working)
            draw_spinner(s, (float)(right - ok_w - 10 - cancel_w - 22), (float)by + 16.0f, 9.0f);
    } else {
        int32_t close_w = button_width("Close") + 8;
        ui_button(s, gfx_rect_make(right - close_w, by, close_w, 32), ID_CLOSE, 0, "Close",
                  w.state == STATE_OVER && !w.message_error ? BUTTON_PRIMARY : BUTTON_NORMAL,
                  true);
    }
    if (wm_window_present(w.window, NULL, 0) == -EPIPE)
        w.quit = true;
    w.dirty = false;
}

/* ------------------------------------------------------------ the input -- */

static void activate(int id)
{
    switch (id) {
    case ID_INSTALL:
        start();
        break;
    case ID_CANCEL:
    case ID_CLOSE:
        if (w.state != STATE_WORKING)
            w.quit = true;
        break;
    default:
        break;
    }
    w.dirty = true;
}

static const struct control *control_under(int32_t x, int32_t y)
{
    for (int i = controls.count - 1; i >= 0; i--)
        if (gfx_rect_contains(controls.list[i].rect, x, y))
            return &controls.list[i];
    return NULL;
}

static void on_pointer(const struct input_event *e)
{
    bool pressed = (e->changed & BUTTON_LEFT) && (e->buttons & BUTTON_LEFT);
    bool released = (e->changed & BUTTON_LEFT) && !(e->buttons & BUTTON_LEFT);
    const struct control *c = control_under(e->x, e->y);
    int id = c != NULL && c->enabled ? c->id : -1;
    if (id != controls.hover_id) {
        controls.hover_id = id;
        controls.hover_value = 0;
        w.dirty = true;
    }
    if (pressed && id >= 0) {
        controls.press_id = id;
        controls.press_value = 0;
        control_focus(id, 0);
        w.dirty = true;
    }
    if (released && controls.press_id >= 0) {
        int held = controls.press_id;
        controls.press_id = -1;
        if (id == held)
            activate(held);
        w.dirty = true;
    }
}

static void on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0, alt = (e->modifiers & MOD_ALT) != 0;
    if (e->key == KEY_ESCAPE || (ctrl && e->key == KEY_Q) || (alt && e->key == KEY_F4)) {
        if (w.state != STATE_WORKING)
            w.quit = true;
        return;
    }
    if (e->key == KEY_ENTER || e->key == KEY_KP_ENTER) {
        activate(w.state == STATE_READY ? ID_INSTALL : w.state == STATE_WORKING ? -1
                                                                               : ID_CLOSE);
        return;
    }
}

/* ------------------------------------------------------------- the loop -- */

static int window_loop(void)
{
    w.dirty = true;
    w.visible = true;
    while (!w.quit) {
        uint64_t now = uptime_ms();
        if (shell_busy() && now >= shell_deadline())
            shell_poll();
        if (w.state == STATE_WORKING && now >= w.next_frame) {
            w.next_frame = now + FRAME_MS;      /* the spinner turns */
            w.dirty = true;
        }
        if (w.dirty && w.visible)
            draw();
        if (w.quit)
            break;
        now = uptime_ms();
        uint64_t wake = UINT64_MAX;
        if (w.state == STATE_WORKING)
            wake = w.next_frame;
        if (shell_busy() && shell_deadline() < wake)
            wake = shell_deadline();
        uint64_t timeout = wake == UINT64_MAX ? TIMEOUT_FOREVER : wake > now ? wake - now : 0;
        struct wm_event e;
        int r;
        int shell = shell_handle();
        if (shell >= 0 && !wm_standalone()) {
            uint32_t ready = 0;
            r = wm_wait_event_or(&e, timeout, shell, &ready);
        } else {
            r = wm_wait_event(&e, shell >= 0 && timeout > 100 ? 100 : timeout);
            if (shell >= 0)
                shell_poll();
        }
        if (r < 0)
            return r;
        if (r == 2) {
            shell_poll();
            if (shell_busy())
                follow_progress();
            continue;
        }
        if (shell_busy())
            follow_progress();
        if (r == 0)
            continue;
        switch (e.type) {
        case WM_EVENT_KEY:
            on_key(&e.input);
            break;
        case WM_EVENT_POINTER:
            on_pointer(&e.input);
            break;
        case WM_EVENT_RESIZE:
            w.dirty = true;
            break;
        case WM_EVENT_VISIBLE:
            w.visible = e.on;
            w.dirty = w.dirty || e.on;
            break;
        case WM_EVENT_CHOSEN:
            root_answer(&e.choose);
            w.dirty = true;
            break;
        case WM_EVENT_CLOSE:
            /* Not while installing: the shell would be hung up halfway
             * (the kernel keeps the app whole either way, but the window
             * would not know how it ended). */
            if (w.state != STATE_WORKING)
                w.quit = true;
            break;
        case WM_EVENT_GONE:
            return -EPIPE;
        default:
            break;
        }
    }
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
    int err = 0;
    w.window = wm_window_open("Install App", WINDOW_W, WINDOW_H, 0, "settings", &err);
    if (w.window == NULL) {
        printf("settings: can't open a window: %s\n", error_name(err));
        return 1;
    }
    controls.hover_id = controls.press_id = controls.focus_id = -1;
    int status = window_loop();
    drop_path_file();
    wm_window_close(w.window);
    if (status == -EPIPE && wm_standalone())
        printf("settings: the screen was taken back (Ctrl+Alt+Backspace)\n");
    /* The window said how it went; whoever started it (Files) would
     * only say again that something didn't work. */
    return 0;
}
