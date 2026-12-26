/*
 * vkeyboard - the Virtual Keyboard: a keyboard on the screen, clicked
 * (or rested on) with the pointer, that types into the window one is
 * working in - like Windows' On-Screen Keyboard, in Kovalen's look.
 *
 *   vkeyboard              open it as it was last (floating or docked)
 *   vkeyboard --dock       docked along the bottom of the screen
 *   vkeyboard --float      as a window
 *   vkeyboard --selftest [--golden-out FOLDER]
 *                          test it without a window; exit code 0 = passed
 *
 * Only the system's own /bin/vkeyboard, started by the desktop (the
 * Applications menu, Settings > Accessibility, or WM_KEYBOARD_START), can
 * type: the desktop checks who sends each key and that the person's own
 * pointer is on the keyboard (wm/protocol.h, THE ON-SCREEN KEYBOARD;
 * docs/VKEYBOARD.md). Started any other way it opens, says
 * "Keys off" and why, and types nothing.
 *
 * THE PIECES
 *   vk_board.c  the boards, their geometry, the labels, what clicks send
 *   view.c      the window on the toolkit (kui): view, update, settings
 *   paint.c     how keys and the status line are drawn
 *   selftest.c  `vkeyboard --selftest`
 */
#include "vkeyboard.h"
#include "golden.h"
#include "wm/wm.h"

static void usage(void)
{
    printf("usage: vkeyboard [--dock | --float | --selftest [--golden-out FOLDER]]\n");
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        for (int i = 2; i < argc; i++)
            if (!golden_option(argc, argv, &i)) {
                usage();
                return 2;
            }
        return vk_selftest();
    }
    int how = 0;                        /* 0 as saved, 1 docked, 2 floating */
    if (argc == 2 && strcmp(argv[1], "--dock") == 0)
        how = 1;
    else if (argc == 2 && strcmp(argv[1], "--float") == 0)
        how = 2;
    else if (argc > 1) {
        usage();
        return 2;
    }
    if (wm_standalone()) {
        printf("vkeyboard: the Virtual Keyboard needs the desktop.\n");
        return 1;
    }
    static struct vk_app state;
    vk_app_init(&state, settings_open("vkeyboard"), false);
    if (how != 0)
        state.docked = how == 1;
    /* the board for the person's layout, before the window's size */
    struct input_state st;
    vk_app_read_layout(&state, input_state(&st) == 0 ? (st.layout[sizeof st.layout - 1] = '\0',
                                                        st.layout)
                                                     : NULL);
    vk_app_rebuild(&state);
    int32_t w = state.float_w, h = state.float_h;
    if (w == 0 || h == 0)
        vk_float_size(&state, &w, &h);
    struct kui_app_def def = {
        .size = sizeof def, .title = "Virtual Keyboard", .icon = "vkeyboard", .width = w,
        .height = h, .resizable = true, .state = &state, .view = vk_view,
        .update = vk_update, .user = &state, .setup = vk_setup, .close_msg = MSG_CLOSE,
    };
    int r = kui_run_app(&def);
    if (r < 0) {
        printf("vkeyboard: can't open a window: %s\n", error_name(r));
        return 1;
    }
    return r;
}
