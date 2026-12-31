/*
 * portalk - the system file chooser's portal (TK5a; wm/protocol.h
 * "THE SYSTEM FILE CHOOSER", docs/TOOLKIT.md section 9).
 *
 *   portalk choose TICKET MODE WHO PROGRAM TYPES NAME START
 *                     started by the desktop for one request (never by a
 *                     person): show the chooser, answer, finish a save
 *   portalk agent QUESTION
 *                     started by the desktop when an agent of the person
 *                     asks for a right (TK5b; agentask.h): show the
 *                     question; the person allows or denies
 *   portalk mic QUESTION
 *                     started by the desktop when a program of the person
 *                     asks to record (micask.h): show the question; the
 *                     person allows, doesn't, or closes it (not now)
 *   portalk camera QUESTION
 *                     the same for a program asking for the camera
 *                     (abi/camera.h CAMERA_ASK; the same window)
 *   portalk root TICKET ACTION OPTION WHO PROGRAM ASKER TITLE ARGUMENT
 *                     started by the desktop when a program asks for root
 *                     work (TK5c; rootask.h): the job shown, root's
 *                     password asked for on the kernel's secure screen
 *                     (K1400; ASKER the asking program's pid, TITLE its
 *                     window's title or ""), then the kernel starts the
 *                     job as root (K539: or a boot-image program,
 *                     detached; ARGUMENT its command line)
 *   portalk --selftest [--golden-out FOLDER]
 *                     check the chooser without a window (exit code 0 =
 *                     all passed)
 *
 * WHY A PROGRAM OF ITS OWN. The person's choice must be made in a window
 * the asking program can't draw into or read, and the file must be
 * opened with the person's rights and handed over - so a program that
 * asks for "a file" never needs, or gets, the right to look around the
 * disk. The desktop starts this for each request, as the person, and
 * trusts its answers only because it started it from /bin (desktop/
 * portal.c); its windows carry the system mark.
 *
 * THE ANSWER
 *   Open    the file, opened for reading here
 *   Folder  the folder, opened for reading
 *   Save    the safe save's temporary file beside the chosen one
 *           (lib/safesave.c), and this program's own port: the program
 *           writes, then the desktop passes on "commit" or "drop", and
 *           only then is the file synced and put in its place. A program
 *           that goes away mid-save leaves the old file as it was.
 *
 * A Save's port goes to the desktop before the chooser's window (K485),
 * so the desktop never has to stop a Save's portal to end it: if the
 * program goes while the chooser is up, the desktop sends "drop" to the
 * port and closes the window. A temporary file the person's Save made
 * just then is removed here, by finish_save, like any dropped save.
 *
 * Where the person last chose, for each asking program, is kept in the
 * settings domain "portalk" ([last] PROGRAM = folder), so the next
 * chooser for that program opens there.
 */
#include "chooser.h"
#include "agentask.h"
#include "micask.h"
#include "rootask.h"
#include "apppackage.h"
#include "settings.h"
#include "golden.h"
#include "wm/wm.h"

int portalk_selftest(void);

/* Waiting for the program to finish a save: an hour is far beyond any
 * real write, and the desktop tells us at once if the program goes. */
#define FINISH_WAIT_MS  (60ull * 60 * 1000)

struct opened {
    int handle;                         /* what goes to the program         */
    bool saving;
    struct file_save save;
};

static int accept_path(struct chooser *c, const char *path)
{
    struct opened *o = c->user;
    if (o->handle >= 0) {               /* an earlier try that the person changed */
        if (o->saving)
            file_save_abort(&o->save);
        else
            handle_close(o->handle);
        o->handle = -1;
        o->saving = false;
    }
    if (c->mode == WM_CHOOSE_SAVE) {
        int r = file_save_begin(&o->save, path);
        if (r < 0)
            return r;
        o->handle = o->save.handle;
        o->saving = true;
        return 0;
    }
    struct file_info info;
    int r = file_stat(path, &info);
    if (r < 0)
        return r;
    bool folder = info.type == FILE_TYPE_DIR;
    if (folder != (c->mode == WM_CHOOSE_FOLDER))
        return folder ? -EISDIR : -ENOTDIR;
    int h = file_open(path, FILE_READ | (folder ? FILE_DIRECTORY : 0));
    if (h < 0)
        return h;
    o->handle = h;
    return 0;
}

/* The settings key for a program's name: letters, digits, '_', '-'. */
static void last_key(const char *program, char *out, size_t size)
{
    size_t n = 0;
    for (const char *p = program; *p != '\0' && n + 1 < size; p++) {
        char ch = *p;
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        out[n++] = ok ? ch : '_';
    }
    out[n] = '\0';
    if (n == 0)
        strlcpy(out, "unknown", size);
}

static void last_folder(const char *program, char *out, size_t size)
{
    out[0] = '\0';
    char key[64];
    last_key(program, key, sizeof key);
    struct settings *s = settings_open("portalk");
    const char *v = settings_get_string(s, "last", key, "");
    if (v != NULL && v[0] == '/')
        strlcpy(out, v, size);
    settings_close(s);
}

static void remember_folder(const char *program, const char *folder)
{
    char key[64];
    last_key(program, key, sizeof key);
    struct settings *s = settings_open("portalk");
    if (s == NULL)
        return;
    settings_set_string(s, "last", key, folder);
    int r = settings_save(s);
    if (r < 0)
        program_log(LOG_PROBLEM, "portalk: can't keep the last folder: %s", error_name(r));
    settings_close(s);
}

static int setup(kui_app *app, void *user)
{
    (void)user;
    /* The keys go to the name box or the list once the first frame is
     * there. A failure only leaves the keys where kui puts them. */
    (void)kui_timer_start(app, MSG_FOCUS, 1, false);
    return 0;
}

/* A dropped (or failed) save's temporary file must go, but it can't
 * while the program still holds it open: try again for a while, for a
 * program that closes it late. One that never does leaves it behind,
 * named as a safe save's leftover (lib/safesave.c). */
#define TEMP_RETRY_MS   5000
#define TEMP_RETRY_STEP 50

static void temp_gone(const char *temp)
{
    struct file_info info;
    uint64_t deadline = uptime_ms() + TEMP_RETRY_MS;
    while (temp[0] != '\0' && file_stat(temp, &info) == 0) {
        int r = file_delete(temp);
        if (r == 0 || r == -ENOENT)
            return;
        if (r != -EBUSY || uptime_ms() >= deadline) {
            program_log(LOG_PROBLEM, "portalk: can't remove %s: %s", temp, error_name(r));
            return;
        }
        sleep_ms(TEMP_RETRY_STEP);
    }
}

/* Save: wait for the program's "commit" or "drop" (through the desktop),
 * then do it and say how it went. */
static void finish_save(uint32_t ticket, struct opened *o, int port)
{
    int status = -EPIPE;
    uint64_t deadline = uptime_ms() + FINISH_WAIT_MS;
    for (;;) {
        uint64_t now = uptime_ms();
        if (now >= deadline)
            break;
        uint8_t data[PORT_MESSAGE_MAX];
        struct port_message_info info;
        long n = port_receive(port, data, sizeof data, &info, deadline - now);
        if (n == -EAGAIN || n == -ETIMEDOUT || n == -EINTR)
            continue;
        if (n < 0)
            break;
        if (info.handle >= 0)
            handle_close(info.handle);  /* nothing here carries one */
        const struct wm_portal_finish *m = (const void *)data;
        /* Only our desktop holds a SEND to this port; still, only a
         * whole finish for this ticket counts. */
        if ((size_t)n != sizeof *m || m->header.type != WM_EV_PORTAL_FINISH ||
            m->ticket != ticket || m->commit > 1)
            continue;
        char temp[FILE_PATH_MAX];
        strlcpy(temp, o->save.temp, sizeof temp);
        if (m->commit == 1) {
            status = file_save_commit(&o->save);
        } else {
            file_save_abort(&o->save);
            status = -ECANCELED;
        }
        if (status < 0)
            temp_gone(temp);
        o->saving = false;
        o->handle = -1;
        int err = wm_portal_saved(ticket, status);
        if (err < 0)
            program_log(LOG_PROBLEM, "portalk: can't tell the desktop: %s", error_name(err));
        return;
    }
    /* No word: the old file stays as it was. */
    char temp[FILE_PATH_MAX];
    strlcpy(temp, o->save.temp, sizeof temp);
    file_save_abort(&o->save);
    temp_gone(temp);
    o->saving = false;
    o->handle = -1;
    (void)wm_portal_saved(ticket, status);
}

static bool parse_number(const char *text, uint32_t *out)
{
    uint64_t v = 0;
    if (text == NULL || *text == '\0')
        return false;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9')
            return false;
        v = v * 10 + (uint64_t)(*p - '0');
        if (v > 0xFFFFFFFFu)
            return false;
    }
    *out = (uint32_t)v;
    return true;
}

static int choose(int argc, char **argv)
{
    uint32_t ticket, mode;
    if (argc != 9 || !parse_number(argv[2], &ticket) || ticket == 0 ||
        !parse_number(argv[3], &mode) || mode < WM_CHOOSE_OPEN || mode > WM_CHOOSE_FOLDER) {
        printf("portalk: started by the desktop only\n");
        return 2;
    }
    const char *who = argv[4], *program = argv[5], *types = argv[6], *name = argv[7];
    char start[FILE_PATH_MAX];
    strlcpy(start, argv[8], sizeof start);
    if (start[0] == '\0')
        last_folder(program, start, sizeof start);

    static struct chooser c;
    static struct opened o;
    o.handle = -1;
    chooser_init(&c, (uint8_t)mode, who, types, name, start);
    c.accept = accept_path;
    c.user = &o;

    char title[WM_TITLE_MAX];
    snprintf(title, sizeof title, "%s - %s", chooser_title((uint8_t)mode), who);
    struct kui_app_def def = {
        .size = sizeof def, .title = title, .icon = "folder", .width = 760, .height = 500,
        .resizable = true, .state = &c, .view = chooser_view, .update = chooser_update,
        .keys_msg = MSG_KEYS, .close_msg = MSG_CANCEL, .setup = setup,
    };
    /* A Save's port first, before the window can exist (K485): the
     * desktop then always has the port to say "drop" on, and never stops
     * this program while a temporary file may exist. */
    int port = -1;
    if (mode == WM_CHOOSE_SAVE) {
        port = port_create();
        int err = port < 0 ? port : wm_portal_port(ticket, port);
        if (err < 0) {
            program_log(LOG_PROBLEM, "portalk: can't set up the save: %s", error_name(err));
            if (port >= 0)
                handle_close(port);
            chooser_free(&c);
            (void)wm_portal_answer(ticket, -EPIPE, NULL, -1, 0);
            return 1;
        }
    }
    int r = kui_run_app(&def);
    if (r < 0)
        program_log(LOG_PROBLEM, "portalk: can't open the chooser: %s", error_name(r));
    bool chosen = r == 1 && o.handle >= 0 && c.result[0] == '/';
    if (chosen) {
        char folder[FILE_PATH_MAX];
        if (mode == WM_CHOOSE_FOLDER)
            strlcpy(folder, c.result, sizeof folder);
        else
            path_parent(c.result, folder);
        remember_folder(program, folder);
    }
    chooser_free(&c);

    if (!chosen) {
        if (o.handle >= 0) {
            if (o.saving)
                file_save_abort(&o.save);
            else
                handle_close(o.handle);
        }
        int err = wm_portal_answer(ticket, r < 0 ? -EPIPE : -ECANCELED, NULL, -1, 0);
        if (port >= 0)
            handle_close(port);
        return err < 0 ? 1 : 0;
    }
    /* TRANSFER so the desktop may pass it on; the program then gets
     * READ (or WRITE) alone, not TRANSFER (desktop/portal.c). */
    int err = wm_portal_answer(ticket, 0, c.result, o.handle,
                               (o.saving ? RIGHT_WRITE : RIGHT_READ) | RIGHT_TRANSFER);
    if (!o.saving) {
        handle_close(o.handle);         /* the program has its own copy */
        return err < 0 ? 1 : 0;
    }
    if (err < 0) {
        file_save_abort(&o.save);
        handle_close(port);
        return 1;
    }
    finish_save(ticket, &o, port);
    handle_close(port);
    return 0;
}

/* ------------------------------------------------- an agent's question -- */

static int64_t give_answer(uint32_t question, uint32_t how, uint32_t duration_s)
{
    return agent_answer(question, how, duration_s);
}

static int agent_question(int argc, char **argv)
{
    uint32_t id;
    if (argc != 3 || !parse_number(argv[2], &id) || id == 0) {
        printf("portalk: started by the desktop only\n");
        return 2;
    }
    /* The question as the kernel holds it (never from our argv): ours
     * to answer only if it is our own person's and still waiting. */
    static struct agent_question all[AGENTS_MAX];
    long n = agent_questions(all, AGENTS_MAX);
    const struct agent_question *q = NULL;
    for (long i = 0; i < n && i < AGENTS_MAX; i++)
        if (all[i].id == id)
            q = &all[i];
    struct account_entry me;
    if (n < 0 || q == NULL || q->state != AGENT_QUESTION_WAITING || identity(&me) < 0 ||
        q->owner_uid != me.uid) {
        printf("portalk: question #%u isn't waiting for this person\n", id);
        return 1;
    }
    static struct asking a;
    a.answer = give_answer;
    asking_init(&a, q);
    char title[WM_TITLE_MAX];
    snprintf(title, sizeof title, "Agent request - %s", a.q.agent_name);
    struct kui_app_def def = {
        .size = sizeof def, .title = title, .icon = "info", .width = ASKING_WIDTH,
        .height = ASKING_HEIGHT + (strlen(a.what) > ASKING_LONG_TEXT ? ASKING_LONG_EXTRA : 0),
        .state = &a, .view = asking_view, .update = asking_update,
        .close_msg = ASK_MSG_DENY,
        /* Allow goes live ASKING_ARM_MS after the window is in front
         * (agentask.h, K486): the runner tells us when. */
        .shown_msg = ASK_MSG_SHOWN,
    };
    int r = kui_run_app(&def);
    if (r < 0) {
        program_log(LOG_PROBLEM, "portalk: can't show agent %s's question: %s", a.q.agent_name,
                    error_name(r));
        return 1;
    }
    return 0;
}

/* ------------------------------------------- a microphone question -- */

static int give_mic_answer(uint32_t question, unsigned how)
{
    return audio_mic_answer(question, how);
}

static int mic_question(int argc, char **argv)
{
    uint32_t id;
    if (argc != 3 || !parse_number(argv[2], &id) || id == 0) {
        printf("portalk: started by the desktop only\n");
        return 2;
    }
    /* The question as the kernel holds it (never from our argv): the
     * kernel lists only our own account's. */
    static struct audio_mic_question all[AUDIO_MIC_QUESTIONS_MAX];
    long n = audio_mic_questions(all, AUDIO_MIC_QUESTIONS_MAX);
    const struct audio_mic_question *q = NULL;
    for (long i = 0; i < n && i < (long)AUDIO_MIC_QUESTIONS_MAX; i++)
        if (all[i].id == id)
            q = &all[i];
    struct account_entry me;
    if (n < 0 || q == NULL || identity(&me) < 0 || q->uid != me.uid) {
        printf("portalk: microphone question #%u isn't waiting for this person\n", id);
        return 1;
    }
    static struct micask m;
    static struct app_catalog catalog;
    app_catalog_init(&catalog);
    app_catalog_refresh(&catalog);          /* the titles (K670) */
    m.answer = give_mic_answer;
    m.catalog = &catalog;
    micask_init(&m, q);
    char title[WM_TITLE_MAX];
    micask_window_title(&m, title, sizeof title);
    struct kui_app_def def = {
        .size = sizeof def, .title = title, .icon = "info", .width = MICASK_WIDTH,
        .height = MICASK_HEIGHT, .state = &m, .view = micask_view, .update = micask_update,
        .close_msg = MIC_MSG_LATER,
        .shown_msg = MIC_MSG_SHOWN,     /* Allow goes live MICASK_ARM_MS after (K486) */
    };
    int r = kui_run_app(&def);
    if (r < 0) {
        program_log(LOG_PROBLEM, "portalk: can't show %s's microphone question: %s",
                    m.q.program, error_name(r));
        return 1;
    }
    return 0;
}

/* ------------------------------------------------ a camera question -- */

static int give_camera_answer(uint32_t question, unsigned how)
{
    return camera_answer(question, how);
}

static int camera_question(int argc, char **argv)
{
    uint32_t id;
    if (argc != 3 || !parse_number(argv[2], &id) || id == 0) {
        printf("portalk: started by the desktop only\n");
        return 2;
    }
    /* As for the microphone: the question as the kernel holds it, only
     * our own account's. */
    static struct camera_question all[CAMERA_QUESTIONS_MAX];
    long n = camera_questions(all, CAMERA_QUESTIONS_MAX);
    const struct camera_question *q = NULL;
    for (long i = 0; i < n && i < (long)CAMERA_QUESTIONS_MAX; i++)
        if (all[i].id == id)
            q = &all[i];
    struct account_entry me;
    if (n < 0 || q == NULL || identity(&me) < 0 || q->uid != me.uid) {
        printf("portalk: camera question #%u isn't waiting for this person\n", id);
        return 1;
    }
    struct audio_mic_question same;             /* the same layout (micask.h) */
    memcpy(&same, q, sizeof same);
    static struct micask m;
    static struct app_catalog catalog;
    app_catalog_init(&catalog);
    app_catalog_refresh(&catalog);          /* the titles (K670) */
    m.answer = give_camera_answer;
    m.catalog = &catalog;
    m.camera = true;
    micask_init(&m, &same);
    char title[WM_TITLE_MAX];
    micask_window_title(&m, title, sizeof title);
    struct kui_app_def def = {
        .size = sizeof def, .title = title, .icon = "info", .width = MICASK_WIDTH,
        .height = MICASK_HEIGHT, .state = &m, .view = micask_view, .update = micask_update,
        .close_msg = MIC_MSG_LATER,
        .shown_msg = MIC_MSG_SHOWN,
    };
    int r = kui_run_app(&def);
    if (r < 0) {
        program_log(LOG_PROBLEM, "portalk: can't show %s's camera question: %s",
                    m.q.program, error_name(r));
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------ the root dialog -- */

/* The job: the kernel starts it (LOGIN_ROOT_RUN); we read its output from
 * a pipe and wait for it as its parent.
 *
 * K1400: the request is asked about on the secure screen, and the kernel
 * is called again with the SAME bytes until it answers (it is bound to
 * their SHA-256): the request, and the pipes its std[] names, are made
 * once (`prepared`) and kept until an answer other than -EINPROGRESS. */
struct root_job {
    int64_t pid;
    int     output;                     /* the read end, or -1              */
    bool    prepared;                   /* the request below is being asked */
    int     out[2], in[2];              /* its pipes while prepared (-1)    */
    struct login_root_run run;          /* version 1 (a list job)           */
    struct login_root_run2 run2;        /* version 2 (a program as root)    */
};

static void close_handle(int *h)
{
    if (*h >= 0)
        handle_close(*h);
    *h = -1;
}

/* The request answered (or never asked): its pipes' ends we don't keep
 * are closed, and the next start makes a new one. */
static void root_unprepare(struct root_job *j, bool started)
{
    close_handle(&j->out[1]);           /* the job has its own copies */
    close_handle(&j->in[0]);
    if (!started) {
        close_handle(&j->out[0]);
        close_handle(&j->in[1]);
    }
    j->prepared = false;
}

/* K539: a program as root - version 2's LOGIN_ROOT_JOB_PROGRAM. The
 * kernel starts it detached (no parent, no handles): nothing to read,
 * nothing to wait for. */
static int root_start_program(struct rootask *r)
{
    struct root_job *j = r->job;
    struct login_root_run2 *run = &j->run2;
    if (!j->prepared) {
        memset(run, 0, sizeof *run);
        run->version = LOGIN_ROOT_RUN_VERSION2;
        run->job = LOGIN_ROOT_JOB_PROGRAM;
        for (int i = 0; i < 3; i++)
            run->std[i] = PIPE_SPAWN_INHERIT;
        if (strlen(r->run.program) >= sizeof run->program ||
            r->run.argument_count > LOGIN_ROOT2_ARGS_MAX)
            return -EINVAL;
        strlcpy(run->program, r->run.program, sizeof run->program);
        for (uint32_t a = 0; a < r->run.argument_count; a++)
            strlcpy(run->args[a], r->run.arguments[a], sizeof run->args[a]);
        run->argc = r->run.argument_count;
        j->prepared = true;
    }
    int64_t result = login_root_run2(&r->ask, run);
    if (result == -EINPROGRESS)
        return -EINPROGRESS;
    j->prepared = false;
    if (result < 0)
        return (int)result;
    r->started_pid = result;
    return 0;
}

/* K539: the dialog refused the command line before asking (rootask.c
 * refuse): the kernel is told too, so the refusal is in the security log
 * with the kernel's own rule. Only a text the kernel's rule refuses is
 * sent (login_root_program_ok); the answer (-EPERM) changes nothing here. */
static void root_report_refusal(struct rootask *r)
{
    /* K539 final review: every up-front refusal reaches the security log
     * whole - the kernel judges it again and logs it with its rule
     * (LOGIN_ROOT_JOB_REFUSED: never asked, never a start). The program
     * and its arguments as read; a line that couldn't be read (or whose
     * program is too long for the field) goes whole as args[0]. */
    static struct login_root_run2 run;
    memset(&run, 0, sizeof run);
    run.version = LOGIN_ROOT_RUN_VERSION2;
    run.job = LOGIN_ROOT_JOB_REFUSED;
    for (int i = 0; i < 3; i++)
        run.std[i] = PIPE_SPAWN_INHERIT;
    bool parsed = r->run.program[0] != '\0' && strlen(r->run.program) < sizeof run.program &&
                r->run.argument_count <= LOGIN_ROOT2_ARGS_MAX;
    if (parsed) {
        strlcpy(run.program, r->run.program, sizeof run.program);
        for (uint32_t a = 0; a < r->run.argument_count; a++)
            strlcpy(run.args[a], r->run.arguments[a], sizeof run.args[a]);
        run.argc = r->run.argument_count;
    } else {
        strlcpy(run.args[0], r->argument, sizeof run.args[0]);
        run.argc = 1;
    }
    (void)login_root_run2(NULL, &run);  /* -EPERM: logged; nothing else can come of it */
}

/* A list job's request and its pipes (root_start). */
static int root_prepare(struct rootask *r, struct root_job *j)
{
    j->out[0] = j->out[1] = j->in[0] = j->in[1] = -1;
    int err = pipe_create(j->out, 0);
    if (err < 0) {
        j->out[0] = j->out[1] = -1;
        return err;
    }
    bool create = r->action == WM_ROOT_CREATE_ACCOUNT;
    if (create && (err = pipe_create(j->in, 0)) < 0) {
        j->in[0] = j->in[1] = -1;
        root_unprepare(j, false);
        return err;
    }
    struct login_root_run *run = &j->run;
    memset(run, 0, sizeof *run);
    run->version = LOGIN_ROOT_RUN_VERSION;
    run->std[0] = create ? j->in[0] : PIPE_SPAWN_INHERIT;
    run->std[1] = j->out[1];
    run->std[2] = j->out[1];
    strlcpy(run->program, "settings", sizeof run->program);
    bool deleting = r->option == WM_ROOT_OPTION_DELETE;
    static const char *const actions[] = { NULL, "--install-app", "--uninstall-app",
                                           "--create-account", "--delete-account" };
    strlcpy(run->args[0], actions[r->action], sizeof run->args[0]);
    strlcpy(run->args[1], r->argument, sizeof run->args[1]);
    run->argc = 2;
    if (r->action == WM_ROOT_INSTALL_APP) {
        /* K487: the package we read and showed, by name and SHA-256. */
        snprintf(run->args[2], sizeof run->args[2], "--expect=%s", r->app_name);
        snprintf(run->args[3], sizeof run->args[3], "--sha256=%s", r->sha256);
        run->argc = 4;
    }
    if (deleting) {
        strlcpy(run->args[2], r->action == WM_ROOT_UNINSTALL_APP ? "--delete-data"
                                                                 : "--delete-home",
                sizeof run->args[2]);
        run->argc = 3;
    }
    j->prepared = true;
    return 0;
}

static int root_start(struct rootask *r)
{
    if (r->action == WM_ROOT_RUN_PROGRAM)
        return root_start_program(r);
    struct root_job *j = r->job;
    if (!j->prepared) {
        int err = root_prepare(r, j);
        if (err < 0)
            return err;
    }
    int64_t pid = login_root_run(&r->ask, &j->run);
    if (pid == -EINPROGRESS)
        return -EINPROGRESS;            /* the secure screen asks: the same next time */
    bool create = r->action == WM_ROOT_CREATE_ACCOUNT;
    int in = j->in[1];
    j->in[1] = -1;                      /* ours to write and close below */
    root_unprepare(j, pid >= 0);
    if (pid < 0) {
        if (in >= 0)
            handle_close(in);
        return (int)pid;
    }
    if (create) {
        /* The new password, once, as `users create` asks for it twice
         * (settings --create-account reads one line). Short enough to go
         * in whole (PIPE_ATOMIC_MAX); then the end is closed. */
        char line[ROOTASK_SECRET + 1];
        size_t n = strlcpy(line, r->fresh, sizeof line - 1);
        line[n++] = '\n';
        long w = file_write(in, line, n);
        volatile char *v = line;
        for (size_t i = 0; i < sizeof line; i++)
            v[i] = 0;
        handle_close(in);
        if (w != (long)n)
            program_log(LOG_PROBLEM, "portalk: can't give the new password to the job: %s",
                        error_name(w < 0 ? (int)w : -EIO));
    }
    j->pid = pid;
    j->output = j->out[0];
    j->out[0] = -1;
    return 0;
}

static int root_poll(struct rootask *r, int *exit_code)
{
    struct root_job *j = r->job;
    for (;;) {
        long waiting = j->output >= 0 ? pipe_available(j->output) : 0;
        if (waiting <= 0)
            break;
        char bytes[256];
        long n = file_read(j->output, bytes, waiting < (long)sizeof bytes ? (size_t)waiting
                                                                         : sizeof bytes);
        if (n <= 0)
            break;
        rootask_output(r, bytes, (size_t)n);
    }
    int64_t got = wait_child_no_hang(j->pid, exit_code);
    if (got == -EAGAIN)
        return 0;
    /* Ended: what it printed last is in the pipe already. */
    for (;;) {
        char bytes[256];
        long waiting = j->output >= 0 ? pipe_available(j->output) : 0;
        if (waiting <= 0)
            break;
        long n = file_read(j->output, bytes, waiting < (long)sizeof bytes ? (size_t)waiting
                                                                         : sizeof bytes);
        if (n <= 0)
            break;
        rootask_output(r, bytes, (size_t)n);
    }
    if (j->output >= 0)
        handle_close(j->output);
    j->output = -1;
    return got < 0 ? (int)got : 1;
}

static int root_work(int argc, char **argv)
{
    uint32_t ticket, action, option;
    if (argc != 10 || !parse_number(argv[2], &ticket) || ticket == 0 ||
        !parse_number(argv[3], &action) || !parse_number(argv[4], &option)) {
        printf("portalk: started by the desktop only\n");
        return 2;
    }
    static struct rootask r;
    static struct root_job job = { .pid = -1, .output = -1, .out = { -1, -1 },
                                   .in = { -1, -1 } };
    r.start = root_start;
    r.poll = root_poll;
    r.refused = root_report_refusal;
    r.job = &job;
    if (!rootask_init(&r, action, option, argv[5], argv[9]) ||
        !rootask_asker(&r, argv[7], argv[8])) {
        (void)wm_portal_root_answer(ticket, -EINVAL);
        return 2;
    }
    (void)argv[6];                      /* the program's name: in WHO already */
    /* An up-front refusal is told to the kernel when the window shows
     * (rootask.h `refused`), not here: the desktop may not have named us
     * yet (seen in the full test: the refusal was lost). */
    if (action == WM_ROOT_INSTALL_APP) {
        /* K487: read the package ourselves, as the person, and show what
         * is in it; the request names exactly these bytes. */
        static struct kapp_image image;
        char why[KZ_MESSAGE_MAX], sha[KAPP_SHA256_HEX + 1];
        bool not_found;
        if (kapp_image_load(r.argument, &image, why, sizeof why, &not_found) < 0) {
            rootask_package_refused(&r, why);
        } else {
            kz_archive *archive;
            struct appconf conf;
            uint64_t bytes;
            size_t files;
            kapp_sha256_hex(image.sha256, sha);
            if (kapp_image_open(&image, r.argument, &archive, &conf, &bytes, &files, why,
                                sizeof why) < 0) {
                rootask_package_refused(&r, why);
            } else {
                kz_close(archive);
                rootask_package(&r, &conf, sha);
            }
            kapp_image_free(&image);
        }
    }
    struct kui_app_def def = {
        .size = sizeof def, .title = "Administrator", .icon = "user",
        .width = ROOTASK_WIDTH,
        .height = ROOTASK_HEIGHT + (action == WM_ROOT_CREATE_ACCOUNT ? ROOTASK_NEW_EXTRA : 0) +
                  (rootask_what_height(&r) - 22),
        .state = &r, .view = rootask_view, .update = rootask_update,
        .keys_msg = ROOT_MSG_KEYS, .close_msg = ROOT_MSG_CANCEL,
        /* Typing is allowed ROOTASK_ARM_MS after the dialog is in front
         * (rootask.h, K486): the runner tells us when. */
        .shown_msg = ROOT_MSG_SHOWN,
    };
    int result = kui_run_app(&def);
    rootask_tell_refusal(&r);           /* the window never showed */
    rootask_wipe(&r);
    if (result < 0) {
        program_log(LOG_PROBLEM, "portalk: can't show the root dialog: %s", error_name(result));
        if (r.phase == ROOTASK_ASKING)
            r.status = -EPIPE;
    }
    /* A job still running (the window failed): it runs on as root; the
     * program is told it isn't known how it ended. */
    if (r.phase == ROOTASK_WORKING)
        r.status = -EIO;
    /* The window closed while the secure screen asked (it can't be
     * pressed then; the desktop ended it): nothing was done. Our exit
     * ends the request in the kernel too (the dialog is gone). */
    if (r.phase == ROOTASK_SECURE)
        r.status = -ECANCELED;
    if (job.prepared)
        root_unprepare(&job, false);
    if (job.output >= 0)
        handle_close(job.output);
    int err = wm_portal_root_answer(ticket, r.status);
    return err < 0 ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                printf("usage: portalk --selftest [--golden-out FOLDER]\n");
                return 2;
            }
        return portalk_selftest();
    }
    if (argc >= 2 && strcmp(argv[1], "choose") == 0)
        return choose(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "agent") == 0)
        return agent_question(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "mic") == 0)
        return mic_question(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "camera") == 0)
        return camera_question(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "root") == 0)
        return root_work(argc, argv);
    printf("portalk: the system file chooser; the desktop starts it when a program asks\n"
           "usage: portalk --selftest [--golden-out FOLDER]\n");
    return 2;
}
