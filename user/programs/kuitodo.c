/*
 * kuitodo - the toolkit's to-do list example: items typed in, ticked off, deleted and cleared, with undo (Ctrl+Z / Ctrl+Y) (user/programs/kui_examples.h; docs/TOOLKIT.md section 5).
 *
 *   kuitodo              the window
 *   kuitodo --selftest   the same app without a screen: clicks, undo; exit 0 when all is well
 *   kuitodo --window-test  in a window, driven by the kernel test's keys
 */
#include "kovalen.h"
#include "kui_examples.h"

/* --window-test (src/proc/kuitest_test.c): the app in a real window,
 * driven by the kernel test's key presses - Tab, "milk", Enter, Ctrl+Z.
 * It writes READY once it is on the screen; the view notes what it saw;
 * a timer (started by the first message) quits with 0 once the item was
 * added and then undone, or with 1 after 20 seconds. */
#define READY "/tmp/kuitodo.ready"
enum { WT_CHECK = 9000 };
static struct todo wt_state;
static bool wt_ready, wt_added, wt_undone;
static int wt_timer, wt_checks;

static void wt_view(kui_ui *ui, const void *state, void *user)
{
    todo_view(ui, state, user);
    const struct todo *s = state;
    if (s->count == 1 && strcmp(s->items[0].text, "milk") == 0)
        wt_added = true;
    if (wt_added && s->count == 0 && strcmp(s->draft, "milk") == 0)
        wt_undone = true;               /* Ctrl+Z took the Add back */
    if (!wt_ready) {
        int f = file_open(READY, FILE_WRITE | FILE_CREATE | FILE_TRUNCATE);
        if (f >= 0)
            handle_close(f);
        wt_ready = true;
    }
}

static void wt_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    if (m->msg == WT_CHECK) {
        if (wt_undone)
            kui_quit(app, 0);
        else if (++wt_checks > 200)
            kui_quit(app, 1);
        return;
    }
    todo_update(app, state, m, user);
    if (wt_timer == 0) {
        int id = kui_timer_start(app, WT_CHECK, 100, true);
        wt_timer = id > 0 ? id : -1;
    }
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--window-test") == 0) {
        todo_start(&wt_state);
        struct kui_app_def def = { .size = sizeof def, .title = "To do", .state = &wt_state,
                                   .state_size = sizeof wt_state, .view = wt_view,
                                   .update = wt_update, .width = 420, .height = 480 };
        int code = kui_run_app(&def);
        printf("kuitodo: window test %s (added %d, undone %d, code %d)\n",
               code == 0 ? "passed" : "failed", wt_added, wt_undone, code);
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
