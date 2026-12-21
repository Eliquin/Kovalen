/*
 * calc - the Calculator: a "Standard" calculator in the style of the
 * Windows 11 one.
 *
 *   calc               open the calculator (a window on the desktop, the
 *                      whole screen from the console)
 *   calc --selftest    test the engine and the number code, no window;
 *                      exit code 0 = all passed (used by the kernel tests)
 *
 * THE PIECES
 *   number.c    exact decimal <-> double conversion, decimal arithmetic
 *   engine.c    the state machine: what each key does (calc.h has the rules)
 *   view.c      the window on the toolkit (kui): its view and its update
 *   main.c      this file: starts it
 *   selftest.c  `calc --selftest`
 * The engine knows nothing about windows, so it can be tested on its own.
 *
 * KEYBOARD (as in Windows)
 *   0-9 . (the numeric keypad with Num Lock on)   + - * /   Enter or =   %
 *   Backspace   Esc = C   Delete = CE   F9 = +/-   r = 1/x   q = x²
 *   @ = √x   Ctrl+M/R/P/Q/L = MS/MR/M+/M-/MC   Ctrl+Shift+D clears the
 *   history   Ctrl+C / Ctrl+V copy and paste   Tab reaches every key
 *
 * THE CLIPBOARD
 * Ctrl+C and Ctrl+V use the system clipboard (clipboard.h): copy a result
 * and paste it into Notepad, or copy a number anywhere and paste it here.
 * calc_paste() decides what text is a number ("1,234.5", " -42 "); other
 * text is refused without changing the display, as in Windows.
 *
 * ROBUSTNESS
 * Every key goes through calc_press(), which ignores keys that make no
 * sense in the current state; the toolkit (kui_run) owns the window, and
 * ends the program cleanly when the desktop goes away.
 */
#include "view.h"
#include "selftest.h"
#include "golden.h"
#include "wm/wm.h"

static int setup(kui_app *app, void *user)
{
    (void)user;
    return calc_templates(kui_app_ui(app));
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                printf("usage: calc [--selftest [--golden-out FOLDER]]\n");
                return 2;
            }
        return calc_selftest();
    }
    if (argc > 1) {
        printf("usage: calc [--selftest [--golden-out FOLDER]]\n");
        return 2;
    }
    static struct calc_app state;
    calc_app_init(&state, wm_standalone());
    struct kui_app_def def = {
        .size = sizeof def, .title = "Calculator", .icon = "calc", .width = 336, .height = 540,
        .resizable = true, .state = &state, .view = calc_view, .update = calc_update,
        .keys_msg = MSG_KEYS, .setup = setup,
    };
    int r = kui_run_app(&def);
    if (r < 0) {
        printf("calc: can't open a window: %s\n", error_name(r));
        return 1;
    }
    return 0;
}
