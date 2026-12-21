/*
 * kuicounter - the toolkit's counter example: a number, Add one, Reset, Undo and Redo, and a switch that counts by itself (a timer) (user/programs/kui_examples.h; docs/TOOLKIT.md section 5).
 *
 *   kuicounter              the window
 *   kuicounter --layout     the same window, from its layout file (counter_layout_xml)
 *   kuicounter --selftest   the same app without a screen, both ways: clicks, undo, the
 *                           timer; exit 0 when all is well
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
    bool from_layout = argc == 2 && strcmp(argv[1], "--layout") == 0;
    if (argc != 1 && !from_layout) {
        printf("usage: kuicounter [--layout | --selftest]\n");
        return 2;
    }
    kui_layout *layout = NULL;
    if (from_layout) {
        struct kui_layout_error e;
        int r = kui_layout_load(counter_layout_xml, sizeof counter_layout_xml - 1, &layout, &e);
        if (r < 0) {
            printf("kuicounter: the layout, line %u: %s\n", e.line, e.message);
            return 1;
        }
    }
    static struct counter s;
    struct kui_app_def def = { .size = sizeof def, .title = "Counter", .state = &s,
                               .state_size = sizeof s,
                               .view = from_layout ? counter_layout_view : counter_view,
                               .user = layout, .update = counter_update, .width = 360,
                               .height = 300 };
    int code = kui_run_app(&def);
    kui_layout_free(layout);
    if (code < 0) {
        printf("kuicounter: no window (error %d)\n", code);
        return 1;
    }
    return code;
}
