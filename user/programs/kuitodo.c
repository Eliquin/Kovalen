/*
 * kuitodo - the toolkit's to-do list example: items typed in, ticked off, deleted and cleared, with undo (Ctrl+Z / Ctrl+Y) (user/programs/kui_examples.h; docs/TOOLKIT.md section 5).
 *
 *   kuitodo              the window
 *   kuitodo --selftest   the same app without a screen: clicks, undo; exit 0 when all is well
 *   kuitodo --window-test  in a window, driven by the kernel test's keys
 *   kuitodo --exit-test    in a window, quits with a task still working
 *   kuitodo --stuck-test   in a window, quits with a task that never returns
 *   kuitodo --terminate-test  in a window, ended from outside (SIGTERM): kui 1.15
 */
#include "kovalen.h"
#include "kui_examples.h"
#include "wm/wm.h"

/* --window-test (src/proc/kuitest_test.c): the app in a real window,
 * driven by the kernel test's key presses - Tab, "milk", Enter, Ctrl+Z.
 * It writes READY once it is on the screen; the view notes what it saw;
 * a timer (started by the first message) quits with 0 once the item was
 * added and then undone, or with 1 after 20 seconds.
 *
 * kui 1.1's asks, carried out by kui_run against the real desktop: the
 * first message changes the title (the desktop's window list must show
 * it) and watches a pipe with a byte in it (exactly one READY must come;
 * a second byte, not watched again, must bring none). */
#define READY "/tmp/kuitodo.ready"
#define WT_TITLE "To do - window test"
/* Set in setup, before the window exists: the window must open with it
 * (kui_run once opened with def's title and counted this one as sent -
 * the Video Player kept "Video Player" for a film it was started with). */
#define WT_START_TITLE "To do - from setup"
enum { WT_CHECK = 9000, WT_PIPE };
static struct todo wt_state;
static bool wt_ready, wt_added, wt_undone, wt_titled, wt_start_titled;
static int wt_timer, wt_checks, wt_pipe[2] = { -1, -1 }, wt_readies;

/* Whether the desktop lists our window under `title`. */
static bool wt_title_shown(const char *title)
{
    static struct wm_window_entry list[32];
    long n = wm_list_windows(list, 32);
    for (long i = 0; i < n; i++)
        if (list[i].pid == getpid() && strcmp(list[i].title, title) == 0)
            return true;
    return false;
}

static int wt_setup(struct kui_app *app, void *user)
{
    (void)user;
    return kui_set_title(app, WT_START_TITLE);
}

static void wt_view(kui_ui *ui, const void *state, void *user)
{
    todo_view(ui, state, user);
    const struct todo *s = state;
    if (s->count == 1 && strcmp(s->items[0].text, "milk") == 0)
        wt_added = true;
    if (wt_added && s->count == 0 && strcmp(s->draft, "milk") == 0)
        wt_undone = true;               /* Ctrl+Z took the Add back */
    if (!wt_ready) {
        /* the first frame, before any message: the title set in setup */
        wt_start_titled = wt_title_shown(WT_START_TITLE);
        int f = file_open(READY, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        if (f >= 0)
            handle_close(f);
        wt_ready = true;
    }
}

static void wt_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    if (m->msg == WT_CHECK) {
        if (!wt_titled)
            wt_titled = wt_title_shown(WT_TITLE);
        if (wt_undone && wt_titled && wt_start_titled && wt_readies == 1 && wt_checks >= 5)
            kui_quit(app, 0);           /* half a second after the READY: no second */
        else if (++wt_checks > 200)
            kui_quit(app, 1);
        return;
    }
    if (m->msg == WT_PIPE) {
        char byte;
        if (m->what == KUI_WHAT_READY && m->value == wt_pipe[0] && (m->last & HANDLE_READABLE) &&
            file_read(wt_pipe[0], &byte, 1) == 1)
            wt_readies++;
        else
            wt_readies = 100;           /* not the message it should be */
        char again = 2;
        (void)file_write(wt_pipe[1], &again, 1);    /* not watched again: no message */
        return;
    }
    todo_update(app, state, m, user);
    if (wt_timer == 0) {
        int id = kui_timer_start(app, WT_CHECK, 100, true);
        wt_timer = id > 0 ? id : -1;
        char byte = 1;
        if (kui_set_title(app, WT_TITLE) != 0 || pipe_create(wt_pipe, PIPE_NONBLOCK) != 0 ||
            file_write(wt_pipe[1], &byte, 1) != 1 || kui_watch(app, wt_pipe[0], WT_PIPE) != 0)
            wt_readies = 100;
    }
}

/* --exit-test (src/proc/kuitest_test.c; audit 15, X14): the app quits
 * while a task is still at work (as one stuck in I/O would be). The task
 * sees it is asked to stop, waits half a second - kui_run is then waiting
 * for it - and asks the desktop whether our window is still listed. It
 * must be gone already: kui_run closes its windows before it waits for its
 * tasks, so a stuck task leaves no frozen window on the screen. EXITED
 * says "closed" or "shown". */
#define EXITED "/tmp/kuitodo.exited"
enum { ET_GO = 9100, ET_DONE };

static bool et_listed(void)
{
    static struct wm_window_entry list[32];
    long n = wm_list_windows(list, 32);
    for (long i = 0; i < n; i++)
        if (list[i].pid == getpid())
            return true;
    return false;
}

static int64_t et_work(void *data, const kui_task *task)
{
    (void)data;
    while (!kui_task_cancelled(task))
        sleep_ms(10);
    /* kui_run is past its loop now; give it time to close what it closes
     * before it waits for us (only this thread uses the desktop meanwhile) */
    sleep_ms(500);
    const char *seen = et_listed() ? "shown" : "closed";
    int f = file_open(EXITED, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
    if (f >= 0) {
        (void)file_write(f, seen, strlen(seen));
        handle_close(f);
    }
    return 0;
}

static int et_setup(struct kui_app *app, void *user)
{
    (void)user;
    int id = kui_timer_start(app, ET_GO, 500, false);   /* the window is up by then */
    return id > 0 ? 0 : id;
}

static void et_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    if (m->msg == ET_GO) {
        if (!et_listed() || kui_task_start(app, ET_DONE, et_work, NULL) <= 0)
            kui_quit(app, 1);           /* no window to test, or no task */
        else
            kui_quit(app, 0);           /* the task is still working */
        return;
    }
    if (m->msg != ET_DONE)
        todo_update(app, state, m, user);
}

/* --stuck-test (src/proc/kuitest_test.c; K1341): the app quits (code 7)
 * while a task never returns and never asks whether it should stop (as
 * one blocked in I/O). kui_run must end the process itself with code 7
 * within its limit (KUI__TASK_END_MS), not wait for ever and not return
 * here (main would then end with 3). */
static int64_t st_work(void *data, const kui_task *task)
{
    (void)data;
    (void)task;
    for (;;)
        sleep_ms(1000);
    return 0;
}

static void st_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    if (m->msg == ET_GO) {
        kui_quit(app, kui_task_start(app, ET_DONE, st_work, NULL) > 0 ? 7 : 1);
        return;
    }
    if (m->msg != ET_DONE)
        todo_update(app, state, m, user);
}

/* --terminate-test (src/proc/kuitest_test.c; kui 1.15, audit 18 H1): the
 * app asks for kui_on_terminate in setup, writes TT_READY once its first
 * frame is drawn, and waits with nothing to do (no timer: kui_run sleeps
 * for ever). The kernel test sends SIGTERM. The app's update must get
 * its message - KUI_WHAT_TERMINATE from the program, on this thread -
 * and kui_run must then return 0 here: exit code 0. Before 1.15 SIGTERM's
 * default ended the program at once (EXIT_KILLED). A second message, or
 * none, is exit code 1. */
#define TT_READY "/tmp/kuitodo.terminate-ready"
enum { TT_END = 9200 };
static int tt_seen;
static bool tt_ready;

static int tt_setup(struct kui_app *app, void *user)
{
    (void)user;
    return kui_on_terminate(app, TT_END);
}

static void tt_view(kui_ui *ui, const void *state, void *user)
{
    todo_view(ui, state, user);
    if (!tt_ready) {
        int f = file_open(TT_READY, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        if (f >= 0)
            handle_close(f);
        tt_ready = true;
    }
}

static void tt_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    if (m->msg == TT_END) {
        if (m->what == KUI_WHAT_TERMINATE && m->source == KUI_SOURCE_PROGRAM)
            tt_seen++;
        else
            tt_seen = 100;              /* not the message it should be */
        return;                         /* kui ends the app now */
    }
    todo_update(app, state, m, user);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--stuck-test") == 0) {
        todo_start(&wt_state);
        struct kui_app_def def = { .size = sizeof def, .title = "To do - stuck test",
                                   .state = &wt_state, .state_size = sizeof wt_state,
                                   .view = todo_view, .update = st_update, .setup = et_setup,
                                   .width = 320, .height = 240 };
        int code = kui_run_app(&def);
        printf("kuitodo: stuck test: kui_run returned %d\n", code);
        return 3;
    }
    if (argc == 2 && strcmp(argv[1], "--terminate-test") == 0) {
        todo_start(&wt_state);
        struct kui_app_def def = { .size = sizeof def, .title = "To do - terminate test",
                                   .state = &wt_state, .state_size = sizeof wt_state,
                                   .view = tt_view, .update = tt_update, .setup = tt_setup,
                                   .width = 320, .height = 240 };
        int code = kui_run_app(&def);
        printf("kuitodo: terminate test: message %d time(s), kui_run returned %d\n", tt_seen,
               code);
        return code == 0 && tt_seen == 1 ? 0 : 1;
    }
    if (argc == 2 && strcmp(argv[1], "--exit-test") == 0) {
        todo_start(&wt_state);
        struct kui_app_def def = { .size = sizeof def, .title = "To do - exit test",
                                   .state = &wt_state, .state_size = sizeof wt_state,
                                   .view = todo_view, .update = et_update, .setup = et_setup,
                                   .width = 320, .height = 240 };
        int code = kui_run_app(&def);
        printf("kuitodo: exit test code %d\n", code);
        return code == 0 ? 0 : 1;
    }
    if (argc == 2 && strcmp(argv[1], "--window-test") == 0) {
        todo_start(&wt_state);
        struct kui_app_def def = { .size = sizeof def, .title = "To do", .state = &wt_state,
                                   .state_size = sizeof wt_state, .view = wt_view,
                                   .update = wt_update, .setup = wt_setup,
                                   .width = 420, .height = 480 };
        int code = kui_run_app(&def);
        printf("kuitodo: window test %s (added %d, undone %d, titled %d, start title %d, "
               "readies %d, code %d)\n", code == 0 ? "passed" : "failed", wt_added, wt_undone,
               wt_titled, wt_start_titled, wt_readies, code);
        return code == 0 ? 0 : 1;
    }
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0) {
        int fail = todo_selftest();
        if (fail != 0) {
            printf("kuitodo: self-test check %d failed\n", fail);
            return 1;
        }
        printf("kuitodo: all checks passed\n");
        return 0;
    }
    if (argc != 1) {
        printf("usage: kuitodo [--selftest]\n");
        return 2;
    }
    static struct todo s;
    todo_start(&s);
    struct kui_app_def def = { .size = sizeof def, .title = "To do", .state = &s,
                               .state_size = sizeof s, .view = todo_view,
                               .update = todo_update, .width = 420, .height = 480,
                               .resizable = true };
    int code = kui_run_app(&def);
    if (code < 0) {
        printf("kuitodo: no window (error %d)\n", code);
        return 1;
    }
    return code;
}
