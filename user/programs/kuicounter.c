/*
 * kuicounter - the toolkit's counter example: a number, Add one, Reset, Undo and Redo, and a switch that counts by itself (a timer) (user/programs/kui_examples.h; docs/TOOLKIT.md section 5).
 *
 *   kuicounter              the window
 *   kuicounter --selftest   the same app without a screen: clicks, undo, the timer; exit 0 when all is well
 */
#include "kovalen.h"
#include "kui_examples.h"

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--selftest") == 0) {
        int fail = counter_selftest();
        if (fail != 0) {
            printf("kuicounter: self-test check %d failed\n", fail);
            return 1;
        }
        printf("kuicounter: all checks passed\n");
        return 0;
    }
    if (argc != 1) {
        printf("usage: kuicounter [--selftest]\n");
        return 2;
    }
    static struct counter s;
    struct kui_app_def def = { .size = sizeof def, .title = "Counter", .state = &s,
                               .state_size = sizeof s, .view = counter_view,
                               .update = counter_update, .width = 360, .height = 300 };
    int code = kui_run_app(&def);
    if (code < 0) {
        printf("kuicounter: no window (error %d)\n", code);
        return 1;
    }
    return code;
}
