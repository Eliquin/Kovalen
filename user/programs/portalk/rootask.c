/*
 * rootask.c - the system's root dialog (TK5c; rootask.h says what and
 * why). Root's password is not typed here: the dialog hands the request
 * to the kernel's secure screen and follows its answer (K1400).
 */
#include "rootask.h"
#include "gfx/font.h"

static void wipe(char *p, size_t n)
{
    volatile char *v = p;               /* not optimised away */
    for (size_t i = 0; i < n; i++)
        v[i] = 0;
}

/* The line under the job: what went wrong or what happened. */
static void say(struct rootask *r, enum kui_color_token color, const char *text)
{
    r->info_color = color;
    strlcpy(r->info, text, sizeof r->info);
}

void rootask_wipe(struct rootask *r)
{
    wipe(r->fresh, sizeof r->fresh);
    wipe(r->again, sizeof r->again);
}

bool rootask_init(struct rootask *r, uint32_t action, uint32_t option, const char *who,
                  const char *argument)
{
    int (*start)(struct rootask *) = r->start;
    int (*poll)(struct rootask *, int *) = r->poll;
    void (*refused)(struct rootask *) = r->refused;
    void *job = r->job;
    memset(r, 0, sizeof *r);            /* refusal_told too: a new dialog */
    r->start = start;
    r->poll = poll;
    r->refused = refused;
    r->job = job;
    if (action < WM_ROOT_INSTALL_APP || action > WM_ROOT_RUN_PROGRAM ||
        option > WM_ROOT_OPTION_DELETE || argument == NULL || argument[0] == '\0' ||
        strlen(argument) >= sizeof r->argument)
        return false;
    r->action = (uint8_t)action;
    r->option = (uint8_t)option;
    strlcpy(r->who, who != NULL && who[0] != '\0' ? who : "A program", sizeof r->who);
    strlcpy(r->argument, argument, sizeof r->argument);
    bool deleting = option == WM_ROOT_OPTION_DELETE;
    switch (action) {
    case WM_ROOT_INSTALL_APP:
        snprintf(r->what, sizeof r->what, "Install the app in %s", argument);
        r->ok_label = "Install";
        break;
    case WM_ROOT_UNINSTALL_APP:
        snprintf(r->what, sizeof r->what, "Remove the app \"%s\"%s", argument,
                 deleting ? ", and delete its data" : " (its data is kept)");
        r->ok_label = "Remove";
        break;
    case WM_ROOT_CREATE_ACCOUNT:
        snprintf(r->what, sizeof r->what, "Create the account \"%s\"", argument);
        r->ok_label = "Create";
        break;
    case WM_ROOT_RUN_PROGRAM:
        if (option != 0)
            return false;
        r->ok_label = "Run";
        break;
    default:
        snprintf(r->what, sizeof r->what, "Delete the account \"%s\"%s", argument,
                 deleting ? ", and its home folder" : " (its home folder is kept)");
        r->ok_label = "Delete";
        break;
    }
    r->ask.version = LOGIN_ROOT_ASK_VERSION;
    r->ask.text_size = 100;
    r->phase = ROOTASK_ASKING;
    r->status = -ECANCELED;             /* closing it before the end */
    r->info_color = KUI_C_DANGER;
    if (action == WM_ROOT_RUN_PROGRAM)
        rootask_read_command(r);
    return true;
}

bool rootask_asker(struct rootask *r, const char *pid, const char *title)
{
    /* Digits only, no sign, at most 18 of them: a pid (0: not known - the
     * kernel refuses the request then, -ESRCH). */
    int64_t value = 0;
    size_t n = 0;
    for (; pid != NULL && pid[n] >= '0' && pid[n] <= '9' && n < 18; n++)
        value = value * 10 + (pid[n] - '0');
    if (pid == NULL || n == 0 || pid[n] != '\0' || title == NULL ||
        strlen(title) >= sizeof r->ask.title)
        return false;
    r->ask.asker = value;
    strlcpy(r->ask.title, title, sizeof r->ask.title);
    return true;
}

/* The program and its arguments exactly, one per line, each argument in
 * quotes so spaces at its edges (or an argument of spaces only) can't
 * pass for more lines or another argument: "Run as root: /bin/spin" then
 * `Argument 1: "sleep"`. False if it doesn't all fit (then refused). */
static bool describe_command(struct rootask *r)
{
    int n = snprintf(r->what, sizeof r->what, "Run as root: %s%s", r->run.program,
                     r->run.argument_count == 0 ? " (no arguments)" : "");
    if (n < 0 || (size_t)n >= sizeof r->what)
        return false;
    size_t used = (size_t)n;
    for (uint32_t a = 0; a < r->run.argument_count; a++) {
        n = snprintf(r->what + used, sizeof r->what - used, "\nArgument %u: \"%s\"",
                     (unsigned)a + 1, r->run.arguments[a]);
        if (n < 0 || (size_t)n >= sizeof r->what - used)
            return false;
        used += (size_t)n;
    }
    return true;
}

/* The lines `text` takes in the dialog's job box at the usual text size,
 * wrapped as kui draws it (the theme's body font, ROOTASK_WHAT_W wide). */
static int32_t what_lines(const char *text)
{
    const struct gfx_font *f = kui_theme_font(kui_theme_builtin(), KUI_F_BODY, 100);
    if (f == NULL || f->line_height <= 0)
        return INT32_MAX;               /* can't tell: refused, not guessed */
    return gfx_text_wrapped_height(f, text, ROOTASK_WHAT_W) / f->line_height;
}

/* Refused before anything is asked: said, Close only, -EPERM. */
static void refuse(struct rootask *r, const char *why)
{
    char text[sizeof r->info];
    snprintf(text, sizeof text, "This program can't run as root: %s. Nothing was started.",
             why);
    r->phase = ROOTASK_DONE;
    r->status = -EPERM;
    say(r, KUI_C_DANGER, text);
}

void rootask_read_command(struct rootask *r)
{
    char why[160];
    memset(&r->run, 0, sizeof r->run);
    if (startup_parse_command(r->argument, &r->run, why, sizeof why) < 0) {
        memset(&r->run, 0, sizeof r->run);  /* not read: the log gets the line */
        snprintf(r->what, sizeof r->what, "Run as root: %s", r->argument);
        refuse(r, why);
        return;
    }
    if (!describe_command(r)) {
        snprintf(r->what, sizeof r->what, "Run as root: (the command line is too long to "
                 "show)");
        refuse(r, "the command line is too long to show whole in the dialog (the root "
                  "dialog's rule)");
        return;
    }
    if (!login_root_program_ok(r->run.program)) {
        /* The kernel's own rule and words (abi/syscall.h). */
        const char *rule = strncmp(r->run.program, "/bin/", 5) == 0
                               ? login_root_program_rule(r->run.program + 5)
                               : NULL;
        char why[192];
        snprintf(why, sizeof why, "%s (the root dialog's rule)",
                 rule != NULL ? rule
                              : "only the system's own programs, /bin/NAME on the boot image, "
                                "may run as root");
        refuse(r, why);
        return;
    }
    /* The kernel's own check (abi/syscall.h), so the reason is the same. */
    for (uint32_t a = 0; a < r->run.argument_count; a++)
        if (!login_root_text_shown_ok(r->run.arguments[a])) {
            refuse(r, "an argument holds characters the dialog can't show as they are (the "
                      "root dialog's rule)");
            return;
        }
    const char *args[STARTUP_ARGS_MAX];
    uint32_t count = r->run.argument_count < STARTUP_ARGS_MAX ? r->run.argument_count
                                                              : STARTUP_ARGS_MAX;
    for (uint32_t a = 0; a < count; a++)
        args[a] = r->run.arguments[a];
    const char *arg_rule = login_root_arguments_rule(r->run.program + 5, args, count);
    if (arg_rule != NULL) {
        char why[160];
        snprintf(why, sizeof why, "%s (the root dialog's rule)", arg_rule);
        refuse(r, why);
        return;
    }
    int32_t lines = what_lines(r->what);
    if (lines > ROOTASK_WHAT_LINES) {
        refuse(r, "the command line is too long to show whole in the dialog (the root "
                  "dialog's rule: at most 12 lines)");
        /* What is shown is only the program: never part of the line. */
        snprintf(r->what, sizeof r->what, "Run as root: %s (%d lines: too long to show)",
                 r->run.program, (int)lines);
    }
}

int32_t rootask_what_height(const struct rootask *r)
{
    if (r->action == WM_ROOT_RUN_PROGRAM) {
        /* Measured as drawn (K539): every line of the command shows. */
        int32_t lines = what_lines(r->what);
        lines = lines < 1 ? 1 : lines > ROOTASK_WHAT_LINES ? ROOTASK_WHAT_LINES : lines;
        const struct gfx_font *f = kui_theme_font(kui_theme_builtin(), KUI_F_BODY, 100);
        return lines * (f != NULL && f->line_height > 0 ? f->line_height : 20);
    }
    /* About 56 characters a line in the box; a long one wraps whole, and
     * a program's arguments each start a line of their own (K539). */
    size_t n = strlen(r->what);
    if (n <= 56 && strchr(r->what, '\n') == NULL)
        return 22;
    size_t lines = 0, run = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || r->what[i] == '\n') {
            lines += run == 0 ? 1 : (run + 55) / 56;
            run = 0;
        } else {
            run++;
        }
    }
    if (strchr(r->what, '\n') != NULL)
        return (int32_t)(lines > 12 ? 12 : lines) * 20;
    return (int32_t)(lines < 3 ? 3 : lines > 7 ? 7 : lines) * 20;
}

void rootask_package(struct rootask *r, const struct appconf *conf, const char *sha256_hex)
{
    strlcpy(r->app_name, conf->name, sizeof r->app_name);
    strlcpy(r->sha256, sha256_hex, sizeof r->sha256);
    /* The name first: it is what the system knows the app by (the title
     * is the package's own words). */
    snprintf(r->what, sizeof r->what, "Install the app \"%s\" (%s), version %s, from %s",
             conf->name, conf->title, conf->version, r->argument);
}

void rootask_package_refused(struct rootask *r, const char *why)
{
    char text[sizeof r->info];
    snprintf(text, sizeof text, "This package can't be installed: %s.", why);
    r->phase = ROOTASK_DONE;
    r->status = -EIO;
    say(r, KUI_C_DANGER, text);
}

void rootask_output(struct rootask *r, const char *bytes, size_t length)
{
    if (length >= sizeof r->output) {   /* only its end fits */
        bytes += length - (sizeof r->output - 1);
        length = sizeof r->output - 1;
    }
    size_t room = sizeof r->output - 1 - r->output_length;
    if (length > room) {                /* drop the oldest */
        size_t drop = length - room;
        memmove(r->output, r->output + drop, r->output_length - drop);
        r->output_length -= drop;
    }
    memcpy(r->output + r->output_length, bytes, length);
    r->output_length += length;
    r->output[r->output_length] = '\0';
}

void rootask_last_line(const struct rootask *r, char *out, size_t size)
{
    size_t end = r->output_length;
    while (end > 0 && (r->output[end - 1] == '\n' || r->output[end - 1] == '\r' ||
                       r->output[end - 1] == ' '))
        end--;
    size_t begin = end;
    while (begin > 0 && r->output[begin - 1] != '\n')
        begin--;
    size_t n = end - begin < size - 1 ? end - begin : size - 1;
    /* Shown as it is, so no control characters (a colour code, a tab). */
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)r->output[begin + i];
        out[k++] = c < 0x20 || c == 0x7F ? ' ' : (char)c;
    }
    out[k] = '\0';
}

static kui_id id_of(const char *const *path, size_t count)
{
    kui_id id = kui_child_id(0, kui_key("kui-root"));
    for (size_t i = 0; i < count; i++)
        id = kui_child_id(id, kui_key(path[i]));
    return id;
}

int rootask_focus(kui_ui *ui, const struct rootask *r)
{
    static const char *const fresh[] = { "rootask", "body", "fresh" };
    if (r->action != WM_ROOT_CREATE_ACCOUNT)
        return -ENOENT;                 /* no field: root's password is not typed here */
    return kui_act(ui, id_of(fresh, 3), KUI_ACT_FOCUS, KUI_SOURCE_PROGRAM, 0);
}

static void take_text(char *field, size_t size, const struct kui_msg *m)
{
    wipe(field, size);
    size_t n = m->text_len < size - 1 ? m->text_len : size - 1;
    memcpy(field, m->text, n);
    field[n] = '\0';
}

static void stop_poll(kui_app *app, struct rootask *r)
{
    if (r->poll_timer > 0)
        (void)kui_timer_stop(app, r->poll_timer);
    r->poll_timer = 0;
}

/* The person's look as kui has it here, for the secure screen (K1400:
 * only looks; nothing the kernel decides depends on them). */
static void take_look(kui_app *app, struct rootask *r)
{
    const struct kui_choices *c = app != NULL ? kui_get_choices(kui_app_ui(app)) : NULL;
    r->ask.look = 0;
    r->ask.text_size = 100;
    if (c == NULL)
        return;
    if (!c->dark)
        r->ask.look |= LOGIN_ROOT_LOOK_LIGHT;
    if (c->high_contrast)
        r->ask.look |= LOGIN_ROOT_LOOK_HIGH_CONTRAST;
    if (c->text_size == 125 || c->text_size == 150)
        r->ask.text_size = c->text_size;
}

/* The kernel's answer to the request (rootask.h `start`): still asking,
 * started, or why not. Every answer but -EINPROGRESS ends this request
 * (the kernel forgot it); a refusal on the secure screen is Cancel. */
static void answered(kui_app *app, struct rootask *r, int err)
{
    if (err == -EINPROGRESS)
        return;                         /* the secure screen still asks */
    stop_poll(app, r);
    switch (err) {
    case 0:
        wipe(r->fresh, sizeof r->fresh);    /* written to the job already */
        wipe(r->again, sizeof r->again);
        if (r->action == WM_ROOT_RUN_PROGRAM) {
            /* Detached (K539): started is all there is to know here. */
            char text[sizeof r->info];
            if (login_root_program_is_tool(r->run.program + 5))
                snprintf(text, sizeof text, "Started %s as root (process %ld). %s",
                         r->run.program + 5, (long)r->started_pid, LOGIN_ROOT_TOOL_NOTE);
            else
                snprintf(text, sizeof text, "Started %s as root (process %ld). It runs on its "
                         "own; end it in Task Manager.", r->run.program, (long)r->started_pid);
            r->phase = ROOTASK_DONE;
            r->status = 0;
            say(r, KUI_C_GOOD, text);
            return;
        }
        r->phase = ROOTASK_WORKING;
        r->info[0] = '\0';
        r->poll_timer = app != NULL ? kui_timer_start(app, ROOT_MSG_POLL, ROOTASK_POLL_MS, true)
                                    : -ENOSYS;
        if (r->poll_timer < 0) {
            r->poll_timer = 0;
            /* Not followed: it still runs; the person is told. */
            r->phase = ROOTASK_DONE;
            r->status = -EIO;
            say(r, KUI_C_WARNING, "The job started, but its end can't be followed here. "
                "Look again in a moment.");
        }
        return;
    case -ECANCELED:
        /* Cancel or Esc on the secure screen (or it ended, the session
         * locked): the person said no - as Cancel here. */
        r->status = -ECANCELED;
        rootask_wipe(r);
        if (app != NULL)
            kui_quit(app, 0);
        r->phase = ROOTASK_DONE;
        say(r, KUI_C_DANGER, "Cancelled on the secure screen. Nothing was done.");
        return;
    case -EPERM:
        if (r->action == WM_ROOT_RUN_PROGRAM) {
            /* The kernel's rule held where ours passed: the file it opened
             * is not the boot image's own (K539). Close only. */
            refuse(r, "the kernel refused it - only a program file of the system's boot "
                      "image, directly in /bin, starts as root (the root dialog's rule)");
            return;
        }
        r->phase = ROOTASK_DONE;
        r->status = -EPERM;
        say(r, KUI_C_DANGER, "Kovalen does not allow this job from here. Nothing was done.");
        return;
    case -ESRCH:
    case -EPIPE:
        /* The program that asked, or the desktop, is gone: nobody to do
         * it for. */
        r->phase = ROOTASK_DONE;
        r->status = -ECANCELED;
        say(r, KUI_C_DANGER, err == -ESRCH ? "The program that asked has ended. Nothing was done."
                                           : "The desktop that asked has ended. Nothing was done.");
        return;
    default:
        break;
    }
    /* Not this time; the person may try again (OK). */
    r->phase = ROOTASK_ASKING;
    switch (err) {
    case -ETIMEDOUT:
        say(r, KUI_C_DANGER, "Root's password wasn't given on the secure screen in time. "
            "Nothing was done.");
        break;
    case -EBUSY:
        say(r, KUI_C_DANGER, "Another request for root's password is on the secure screen. "
            "Answer it, then try again.");
        break;
    case -ENOKEY:
        say(r, KUI_C_DANGER, "Root still has its built-in password, which opens nothing here. "
            "Log in as root once and choose a password of its own.");
        break;
    case -EHOSTDOWN:
        say(r, KUI_C_DANGER, "The accounts service isn't answering, so the password can't "
            "be checked now. Nothing was done.");
        break;
    default: {
        char text[160];
        snprintf(text, sizeof text, "Root's password can't be asked for: %s. Nothing was done.",
                 error_name(err));
        say(r, KUI_C_DANGER, text);
        break;
    }
    }
}

/* OK (or, armed, at once): check what can be checked here, then hand the
 * request to the kernel's secure screen (K1400). */
static void try_it(kui_app *app, struct rootask *r)
{
    if (r->phase != ROOTASK_ASKING || !r->armed)
        return;
    if (r->action == WM_ROOT_CREATE_ACCOUNT) {
        if (strlen(r->fresh) < LOGIN_NEW_PASSWORD_MIN) {
            say(r, KUI_C_DANGER, "Give the new account a password of at least 4 characters.");
            return;
        }
        if (strlen(r->fresh) > ROOTASK_FRESH_MAX) {
            say(r, KUI_C_DANGER, "The new password is too long: at most 71 characters.");
            return;
        }
        if (strcmp(r->fresh, r->again) != 0) {
            say(r, KUI_C_DANGER, "The two new passwords are not the same.");
            wipe(r->again, sizeof r->again);
            return;
        }
    }
    if (r->action == WM_ROOT_INSTALL_APP && (r->app_name[0] == '\0' || r->sha256[0] == '\0')) {
        say(r, KUI_C_DANGER, "The package wasn't read, so it can't be installed from here.");
        return;                         /* never an install of unseen bytes */
    }
    take_look(app, r);
    r->info[0] = '\0';
    r->phase = ROOTASK_SECURE;
    int err = r->start != NULL ? r->start(r) : -ENOSYS;
    if (err == -EINPROGRESS && app != NULL) {
        r->poll_timer = kui_timer_start(app, ROOT_MSG_POLL, ROOTASK_POLL_MS, true);
        if (r->poll_timer < 0) {
            /* Can't follow the answer: the dialog going ends the request
             * (the kernel sees it gone), so close - nothing was done. */
            r->poll_timer = 0;
            r->status = -EIO;
            kui_quit(app, 0);
        }
        return;
    }
    answered(app, r, err);
}

/* The timer while the secure screen asks: the same request again. */
static void ask_again(kui_app *app, struct rootask *r)
{
    int err = r->start != NULL ? r->start(r) : -ENOSYS;
    answered(app, r, err);
}

static void follow(kui_app *app, struct rootask *r)
{
    if (r->phase != ROOTASK_WORKING)
        return;
    int code = 0;
    int ended = r->poll != NULL ? r->poll(r, &code) : -ENOSYS;
    if (ended == 0)
        return;
    stop_poll(app, r);
    r->phase = ROOTASK_DONE;
    char line[200];
    rootask_last_line(r, line, sizeof line);
    if (ended == 1 && code == 0) {
        r->status = 0;
        say(r, KUI_C_GOOD, line[0] != '\0' ? line : "Done.");
    } else {
        r->status = -EIO;
        char text[sizeof r->info];
        if (ended < 0)
            snprintf(text, sizeof text, "The job can't be followed any more: %s.",
                     error_name(ended));
        else
            snprintf(text, sizeof text, "%s", line[0] != '\0' ? line : "It didn't work.");
        say(r, KUI_C_DANGER, text);
    }
}

void rootask_tell_refusal(struct rootask *r)
{
    if (r->refusal_told || r->refused == NULL || r->action != WM_ROOT_RUN_PROGRAM ||
        r->phase != ROOTASK_DONE || r->status != -EPERM)
        return;
    r->refusal_told = true;
    r->refused(r);
}

void rootask_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct rootask *r = state;
    /* Our own timers; everything else only from the person. */
    if (m->msg == ROOT_MSG_POLL) {
        if (m->source != KUI_SOURCE_PROGRAM)
            return;                     /* ours alone */
        if (r->phase == ROOTASK_SECURE)
            ask_again(app, r);
        else
            follow(app, r);
        return;
    }
    if (m->msg == ROOT_MSG_SHOWN || m->msg == ROOT_MSG_ARM) {
        if (m->source != KUI_SOURCE_PROGRAM)
            return;                     /* ours alone */
    }
    if (m->msg == ROOT_MSG_SHOWN)
        rootask_tell_refusal(r);        /* named by now (rootask.h) */
    if (m->msg == ROOT_MSG_SHOWN) {
        /* K486: the delay starts when the person can see the dialog. If
         * it leaves the front before it is armed, it starts over then. */
        if (m->value == 1 && !r->armed && r->arm_timer == 0) {
            int id = kui_timer_start(app, ROOT_MSG_ARM, ROOTASK_ARM_MS, false);
            r->arm_timer = id > 0 ? id : 0;     /* none: never armed - fails closed */
        } else if (m->value == 0 && !r->armed && r->arm_timer != 0) {
            (void)kui_timer_stop(app, r->arm_timer);
            r->arm_timer = 0;
        }
        return;
    }
    if (m->msg == ROOT_MSG_ARM) {
        /* Typing meant for another window when the dialog popped up never
         * reaches a field (they were disabled): only now may it be typed
         * into, and the keys go to the first field (TK5c review). Only
         * the timer started when it was shown counts (K486). */
        if (r->arm_timer == 0 || m->value != r->arm_timer)
            return;
        r->arm_timer = 0;
        if (!r->armed && r->phase == ROOTASK_ASKING) {
            r->armed = true;
            rootask_wipe(r);
            if (r->action == WM_ROOT_CREATE_ACCOUNT) {
                (void)kui_timer_start(app, ROOT_MSG_FOCUS, 1, false);
            } else if (!r->auto_started) {
                /* Nothing to type here: on to the secure screen at once
                 * (K1400). Once - after an answer the person presses OK. */
                r->auto_started = true;
                try_it(app, r);
            }
        }
        return;
    }
    if (m->msg == ROOT_MSG_FOCUS) {
        if (rootask_focus(kui_app_ui(app), r) == -ENOENT && ++r->focus_tries < 50)
            (void)kui_timer_start(app, ROOT_MSG_FOCUS, 20, false);
        return;
    }
    if (m->source != KUI_SOURCE_PERSON)
        return;
    switch (m->msg) {
    case ROOT_MSG_FRESH:
        if (r->phase == ROOTASK_ASKING)
            take_text(r->fresh, sizeof r->fresh, m);
        break;
    case ROOT_MSG_AGAIN:
        if (r->phase == ROOTASK_ASKING) {
            take_text(r->again, sizeof r->again, m);
            if (m->value == KUI_EDIT_SUBMIT)
                try_it(app, r);
        }
        break;
    case ROOT_MSG_OK:
        try_it(app, r);
        break;
    case ROOT_MSG_CANCEL:
        /* Working: the job runs on as root whatever we do; the window
         * stays until it has ended, so the person learns how. */
        if (r->phase == ROOTASK_ASKING) {
            r->status = -ECANCELED;
            rootask_wipe(r);
            kui_quit(app, 0);
        } else if (r->phase == ROOTASK_DONE) {
            kui_quit(app, 0);
        }
        break;
    case ROOT_MSG_KEYS:
        /* Esc: as Cancel (asking) or Close (done); while working nothing
         * stops a root job half way. */
        if (m->what != KUI_WHAT_KEY || m->value != KUI_KEY_ESCAPE)
            break;
        if (r->phase == ROOTASK_ASKING) {
            r->status = -ECANCELED;
            rootask_wipe(r);
            kui_quit(app, 0);
        } else if (r->phase == ROOTASK_DONE) {
            kui_quit(app, 0);
        }
        break;
    case ROOT_MSG_CLOSE:
        if (r->phase == ROOTASK_DONE)
            kui_quit(app, 0);
        else
            r->info[0] = '\0';          /* the info bar's own close */
        break;
    }
}

void rootask_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct rootask *r = state;
    int32_t w, h;
    kui_frame_points(ui, &w, &h);
    bool asking = r->phase == ROOTASK_ASKING;
    bool typing = asking && r->armed;   /* the fields and OK: not before armed */
    char who[sizeof r->who + 48];
    snprintf(who, sizeof who, "%s asks to do this as root:", r->who);
    const char *ok = r->action == WM_ROOT_CREATE_ACCOUNT ? "Continue" : r->ok_label;
    kui_column(ui, KUI_KEY("rootask"), .width = KUI_FIXED(w), .height = KUI_FIXED(h)) {
        kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW, .gap = 10,
                   .pad = { .left = 24, .right = 24, .top = 18, .bottom = 12 }) {
            kui_text(ui, "Root's password is needed", KUI_KEY("title"),
                     .width = KUI_GROW, .height = KUI_FIXED(24), .font = KUI_FONT(KUI_F_STRONG));
            kui_text(ui, who, KUI_KEY("who"), .width = KUI_GROW, .height = KUI_FIXED(20),
                     .color = KUI_TOKEN(KUI_C_TEXT_2), .name = who);
            kui_column(ui, KUI_KEY("what-box"), .width = KUI_GROW, .pad = KUI_EDGES_XY(12, 8),
                       .background = KUI_TOKEN(KUI_C_TRACK), .radius = 6)
                /* A long path wraps whole: nothing of the job may be cut off.
                 * A program's command (K539) is measured with the person's
                 * own text size and scrolls if a bigger text size makes it
                 * longer than the box the window was made with. */
                if (r->action == WM_ROOT_RUN_PROGRAM) {
                    const struct gfx_font *f =
                        kui_theme_font(kui_get_theme(ui), KUI_F_BODY, 100);
                    int32_t full = f != NULL ? gfx_text_wrapped_height(f, r->what,
                                                                       ROOTASK_WHAT_W)
                                             : rootask_what_height(r);
                    int32_t box = rootask_what_height(r);
                    kui_scroll(ui, KUI_KEY("what-scroll"), .width = KUI_GROW,
                               .height = KUI_FIXED(box)) {
                        kui_text(ui, r->what, KUI_KEY("what"), .width = KUI_GROW,
                                 .height = KUI_FIXED(full > box ? full : box),
                                 .flags = KUI_WRAP, .name = r->what);
                    }
                } else {
                    kui_text(ui, r->what, KUI_KEY("what"), .width = KUI_GROW,
                             .height = KUI_FIXED(rootask_what_height(r)), .flags = KUI_WRAP,
                             .name = r->what);
                }
            if (r->action == WM_ROOT_CREATE_ACCOUNT) {
                kui_text(ui, "The new account's password", KUI_KEY("fresh-label"),
                         .width = KUI_GROW, .height = KUI_FIXED(18),
                         .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_3));
                kui_password(ui, r->fresh, KUI_KEY("fresh"), .msg = ROOT_MSG_FRESH,
                             .max_length = ROOTASK_FRESH_MAX, .width = KUI_GROW,
                             .height = KUI_FIXED(32), .name = "The new account's password",
                             .flags = typing ? 0 : KUI_DISABLED);
                kui_password(ui, r->again, KUI_KEY("again"), .msg = ROOT_MSG_AGAIN,
                             .max_length = ROOTASK_FRESH_MAX, .width = KUI_GROW,
                             .height = KUI_FIXED(32), .name = "The same again",
                             .placeholder = "The same again",
                             .flags = typing ? 0 : KUI_DISABLED);
            }
            /* K1400: where root's password is typed - never here. */
            kui_text(ui, ROOTASK_SECURE_NOTE, KUI_KEY("secure-note"), .width = KUI_GROW,
                     .height = KUI_FIXED(36), .flags = KUI_WRAP,
                     .font = KUI_FONT(KUI_F_CAPTION), .color = KUI_TOKEN(KUI_C_TEXT_2),
                     .name = ROOTASK_SECURE_NOTE);
        }
        if (r->info[0] != '\0')
            kui_infobar(ui, kui_key("info"), r->info_color, r->info, ROOT_MSG_CLOSE);
        kui_separator(ui);
        kui_row(ui, KUI_KEY("buttons"), .width = KUI_GROW, .height = KUI_FIXED(56), .gap = 8,
                .pad = KUI_EDGES_XY(24, 12), .align_y = KUI_CENTER,
                .background = KUI_TOKEN(KUI_C_TOOLBAR)) {
            if (r->phase == ROOTASK_WORKING || r->phase == ROOTASK_SECURE) {
                const char *doing = r->phase == ROOTASK_WORKING
                                        ? "Working as root..."
                                        : "Waiting for root's password on the secure screen...";
                kui_spinner(ui, KUI_KEY("spinner"), .width = KUI_FIXED(20),
                            .height = KUI_FIXED(20));
                kui_text(ui, doing, KUI_KEY("working"), .width = KUI_GROW, .height = KUI_GROW,
                         .color = KUI_TOKEN(KUI_C_TEXT_2), .name = doing);
            } else {
                kui_text(ui, "Only your own keys count here.", KUI_KEY("note"),
                         .width = KUI_GROW, .height = KUI_GROW, .font = KUI_FONT(KUI_F_CAPTION),
                         .color = KUI_TOKEN(KUI_C_TEXT_3));
            }
            if (r->phase == ROOTASK_DONE) {
                kui_button(ui, "Close", KUI_KEY("close"), .msg = ROOT_MSG_CLOSE,
                           .variant = KUI_BUTTON_PRIMARY, .width = KUI_FIXED(110),
                           .height = KUI_FIXED(32));
            } else {
                kui_button(ui, "Cancel", KUI_KEY("cancel"), .msg = ROOT_MSG_CANCEL,
                           .width = KUI_FIXED(110), .height = KUI_FIXED(32),
                           .flags = asking ? 0 : KUI_DISABLED);
                kui_button(ui, ok, KUI_KEY("ok"), .msg = ROOT_MSG_OK,
                           .variant = KUI_BUTTON_PRIMARY, .width = KUI_FIXED(110),
                           .height = KUI_FIXED(32), .flags = typing ? 0 : KUI_DISABLED);
            }
        }
    }
}
