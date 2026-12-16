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
 *   ui.c        layout and drawing
 *   main.c      this file: the window, the event loop, keys and clicks
 *   selftest.c  `calc --selftest`
 * The engine knows nothing about windows, so it can be tested on its own.
 *
 * KEYBOARD (as in Windows)
 *   0-9 . (also the numeric keypad)   + - * /   Enter or =   %
 *   Backspace   Esc = C   Delete = CE   F9 = +/-   r = 1/x   q = x²
 *   @ = √x   Ctrl+M/R/P/Q/L = MS/MR/M+/M-/MC   Ctrl+Shift+D clears the
 *   history   Ctrl+C / Ctrl+V copy and paste   Alt+F4 closes
 *
 * THE CLIPBOARD
 * Ctrl+C and Ctrl+V use the system clipboard (clipboard.h): copy a result
 * and paste it into Notepad, or copy a number anywhere and paste it here.
 * calc_paste() decides what text is a number ("1,234.5", " -42 "); other
 * text is refused without changing the display, as in Windows.
 *
 * ROBUSTNESS
 * Every key goes through calc_press(), which ignores keys that make no
 * sense in the current state; nothing here allocates memory after the
 * window is open; a failed present (the desktop went away) or
 * WM_EVENT_GONE ends the program cleanly.
 */
#include "ui.h"
#include "selftest.h"
#include "golden.h"
#include "clipboard.h"

/* How long a key typed on the keyboard shows its button pressed. */
#define FLASH_MS 110

/* --------------------------------------------------------- presenting -- */

/* Set when the desktop is gone: stop drawing, leave the loop. */
static bool gone;

/* Repaint and present `count` rectangles (count 0: the whole window). */
static void show(const struct gfx_rect *rects, size_t count)
{
    if (gone || !app.visible)
        return;                     /* minimized: redrawn when shown again */
    struct gfx_surface *s = wm_window_surface(app.window);
    if (count == 0) {
        paint(gfx_surface_rect(s));
    } else {
        for (size_t i = 0; i < count; i++)
            paint(rects[i]);
    }
    if (wm_window_present(app.window, count == 0 ? NULL : rects, count) == -EPIPE)
        gone = true;
}

static void show_all(void)
{
    show(NULL, 0);
}

/* Repaint just these targets (hover or pressed look changed). */
static void show_targets(struct target a, struct target b)
{
    struct gfx_rect rects[2];
    size_t n = 0;
    struct gfx_rect ra = target_rect(a), rb = target_rect(b);
    if (!gfx_rect_empty(ra))
        rects[n++] = ra;
    if (!gfx_rect_empty(rb) && !same_target(a, b))
        rects[n++] = rb;
    if (n > 0)
        show(rects, n);
}

/* ----------------------------------------------------------- actions -- */

/* A calculator key, from the keyboard (flash its button) or a click. */
static void press(enum calc_key key, bool from_keyboard)
{
    calc_press(&app.calc, key);
    if (key == CALC_KEY_EQUALS)
        app.history_scroll = 0;     /* the newest entry is at the top: show it */
    if (from_keyboard) {
        app.flash_button = button_for_key(key);
        app.flash_until = uptime_ms() + FLASH_MS;
    }
    show_all();
}

static void copy(void)
{
    char text[CALC_PARSE_MAX + 1];
    calc_copy(&app.calc, text, sizeof text);
    clipboard_put_text(text, strlen(text));     /* (a short number: can't fail
                                                 * but for lack of memory) */
}

static void paste(void)
{
    size_t length;
    char *text = clipboard_get_text(&length, NULL);
    if (text == NULL)
        return;                                 /* no text there */
    /* Longer than any number: not one, and not worth parsing. */
    if (length <= CALC_PARSE_MAX && calc_paste(&app.calc, text, length))
        show_all();
    free(text);
}

/* ------------------------------------------------------------- input -- */

/* The calculator key a plain key press means, or CALC_KEY_COUNT. */
static enum calc_key key_for(const struct input_event *e)
{
    switch (e->key) {
    case KEY_ENTER: case KEY_KP_ENTER: return CALC_KEY_EQUALS;
    case KEY_ESCAPE:                   return CALC_KEY_CLEAR;
    case KEY_DELETE:                   return CALC_KEY_CLEAR_ENTRY;
    case KEY_BACKSPACE:                return CALC_KEY_BACKSPACE;
    case KEY_F9:                       return CALC_KEY_NEGATE;
    /* The keypad types digits whether Num Lock is on or not: in a
     * calculator there is nothing else it could mean. */
    case KEY_KP_0: return CALC_KEY_0;
    case KEY_KP_1: return CALC_KEY_1;
    case KEY_KP_2: return CALC_KEY_2;
    case KEY_KP_3: return CALC_KEY_3;
    case KEY_KP_4: return CALC_KEY_4;
    case KEY_KP_5: return CALC_KEY_5;
    case KEY_KP_6: return CALC_KEY_6;
    case KEY_KP_7: return CALC_KEY_7;
    case KEY_KP_8: return CALC_KEY_8;
    case KEY_KP_9: return CALC_KEY_9;
    case KEY_KP_PERIOD: return CALC_KEY_POINT;
    case KEY_KP_PLUS:   return CALC_KEY_ADD;
    case KEY_KP_MINUS:  return CALC_KEY_SUBTRACT;
    case KEY_KP_STAR:   return CALC_KEY_MULTIPLY;
    case KEY_KP_SLASH:  return CALC_KEY_DIVIDE;
    default:
        break;
    }
    /* The rest by the character typed, so they work in every keyboard
     * layout ('+' is Shift+= on a US keyboard, elsewhere on others). */
    uint32_t ch = e->codepoint;
    if (ch >= '0' && ch <= '9')
        return (enum calc_key)(CALC_KEY_0 + (ch - '0'));
    switch (ch) {
    case '.':           return CALC_KEY_POINT;
    case '+':           return CALC_KEY_ADD;
    case '-':           return CALC_KEY_SUBTRACT;
    case '*':           return CALC_KEY_MULTIPLY;
    case '/':           return CALC_KEY_DIVIDE;
    case '=':           return CALC_KEY_EQUALS;
    case '%':           return CALC_KEY_PERCENT;
    case 'r': case 'R': return CALC_KEY_RECIPROCAL;
    case 'q': case 'Q': return CALC_KEY_SQUARE;
    case '@':           return CALC_KEY_SQRT;
    default:            return CALC_KEY_COUNT;
    }
}

/* Handle a key; false means "quit". */
static bool on_key(const struct input_event *e)
{
    if (e->action == KEY_ACTION_RELEASE)
        return true;
    bool ctrl = (e->modifiers & MOD_CTRL) != 0, shift = (e->modifiers & MOD_SHIFT) != 0;
    if ((e->modifiers & MOD_ALT) && e->key == KEY_F4)
        return false;               /* the desktop does this itself; standalone we must */
    /* Left Alt combinations are not ours. Right Alt is AltGr on most
     * European keyboards, which types characters - '@' is AltGr+2 or
     * AltGr+Q there - so it must get through to key_for(). */
    if (e->modifiers & MOD_LEFT_ALT)
        return true;
    if (ctrl) {
        if (e->action != KEY_ACTION_PRESS)
            return true;            /* no auto-repeat for shortcuts */
        switch (e->key) {
        case KEY_C: case KEY_INSERT: copy(); break;
        case KEY_V:                  paste(); break;
        case KEY_M: press(CALC_KEY_MEMORY_STORE, true); break;
        case KEY_R: press(CALC_KEY_MEMORY_RECALL, true); break;
        case KEY_P: press(CALC_KEY_MEMORY_ADD, true); break;
        case KEY_Q: press(CALC_KEY_MEMORY_SUBTRACT, true); break;
        case KEY_L: press(CALC_KEY_MEMORY_CLEAR, true); break;
        case KEY_D:
            if (shift) {
                calc_clear_history(&app.calc);
                app.history_scroll = 0;
                show_all();
            }
            break;
        default: break;
        }
        return true;
    }
    if (shift && e->key == KEY_INSERT) {
        paste();
        return true;
    }
    enum calc_key key = key_for(e);
    if (key != CALC_KEY_COUNT)
        press(key, true);
    return true;
}

/* Activate what was clicked; false means "quit". */
static bool activate(struct target t)
{
    switch (t.kind) {
    case TARGET_BUTTON:
        if (t.index >= 0 && t.index < BUTTON_COUNT)
            press(app.buttons[t.index].key, false);
        return true;
    case TARGET_HISTORY:
        calc_recall_history(&app.calc, t.index);
        show_all();
        return true;
    case TARGET_HISTORY_CLEAR:
        calc_clear_history(&app.calc);
        app.history_scroll = 0;
        app.hover.kind = TARGET_NONE;
        show_all();
        return true;
    case TARGET_CLOSE:
        return false;
    case TARGET_NONE:
    default:
        return true;
    }
}

/* Handle the pointer; false means "quit". */
static bool on_pointer(const struct input_event *e)
{
    struct target old_hover = app.hover, old_pressed = app.pressed;
    struct target at = hit_test(e->x, e->y);
    /* A disabled button looks and acts like nothing is there. */
    if (at.kind == TARGET_BUTTON && !calc_key_enabled(&app.calc, app.buttons[at.index].key))
        at.kind = TARGET_NONE;
    app.hover = at;

    if (e->wheel != 0 && app.history_shown && gfx_rect_contains(app.history_panel, e->x, e->y)) {
        if (scroll_history(-e->wheel * app.history_item_height)) {
            app.hover = hit_test(e->x, e->y);   /* the list moved under the pointer */
            show_all();
            return true;
        }
    }

    if (e->changed & BUTTON_LEFT) {
        if (e->buttons & BUTTON_LEFT) {
            app.pressed = at;       /* down: remember where */
        } else {
            /* Up: a click if it is still over what it went down on (so
             * you can change your mind by sliding off, as everywhere). */
            struct target down = app.pressed;
            app.pressed.kind = TARGET_NONE;
            if (down.kind != TARGET_NONE && same_target(down, at))
                return activate(at);    /* repaints everything itself */
        }
    }
    if (!same_target(old_hover, app.hover) || !same_target(old_pressed, app.pressed)) {
        show_targets(old_hover, app.hover);
        if (!same_target(old_pressed, app.pressed))
            show_targets(old_pressed, app.pressed);
    }
    return true;
}

/* The keyboard flash ran out: show the button normal again. */
static void end_flash(void)
{
    int index = app.flash_button;
    app.flash_button = -1;
    if (index >= 0 && index < BUTTON_COUNT)
        show(&app.buttons[index].rect, 1);
}

/* --------------------------------------------------------------- main -- */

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

    calc_init(&app.calc);
    app.flash_button = -1;
    app.focused = true;
    app.visible = true;
    app.standalone = wm_standalone();

    int err = 0;
    app.window = wm_window_open("Calculator", 336, 540, WM_FLAG_RESIZABLE, "calc", &err);
    if (app.window == NULL) {
        printf("calc: can't open a window: %s\n", error_name(err));
        return 1;
    }
    layout();
    show_all();

    int status = 0;
    while (!gone) {
        /* Wait for an event - or, while a key flash shows, until it ends. */
        uint64_t timeout = TIMEOUT_FOREVER;
        if (app.flash_button >= 0) {
            uint64_t now = uptime_ms();
            if (now >= app.flash_until) {
                end_flash();
                continue;
            }
            timeout = app.flash_until - now;
        }
        struct wm_event e;
        int r = wm_wait_event(&e, timeout);
        if (r < 0) {
            status = r;
            break;
        }
        if (r == 0)
            continue;               /* timeout: the flash check above */

        bool keep_going = true;
        switch (e.type) {
        case WM_EVENT_GONE:
            gone = true;
            status = -EPIPE;
            break;
        case WM_EVENT_CLOSE:
            keep_going = false;
            break;
        case WM_EVENT_KEY:
            keep_going = on_key(&e.input);
            break;
        case WM_EVENT_POINTER:
            keep_going = on_pointer(&e.input);
            break;
        case WM_EVENT_RESIZE:
            layout();
            show_all();
            break;
        case WM_EVENT_FOCUS:
            /* Losing focus: no button stays hovered or half-clicked. */
            app.focused = e.on;
            if (!e.on) {
                app.hover.kind = TARGET_NONE;
                app.pressed.kind = TARGET_NONE;
                app.flash_button = -1;
                show_all();
            }
            break;
        case WM_EVENT_VISIBLE:
            app.visible = e.on;
            if (e.on)
                show_all();         /* changes made while minimized */
            break;
        default:
            break;
        }
        if (!keep_going)
            break;
    }
    wm_window_close(app.window);
    if (status == -EPIPE && wm_standalone())
        printf("calc: the screen was taken back (Ctrl+Alt+Backspace)\n");
    return 0;
}
