/*
 * inputtest - watch the keyboard and the mouse at work.
 *
 *   inputtest          take the input and print every event, until Esc
 *   inputtest state    print the input state once (devices, pointer, ...,
 *                      and who has the keyboard)
 *
 * While it runs, this program has GRABBED the input (SYS_INPUT_OPEN): the
 * shell sees no keys, so Ctrl+C does nothing - press Esc to stop. If a
 * program that grabbed the input ever hangs, Ctrl+Alt+Backspace takes the
 * input back (this program then says so and stops).
 *
 * It is also the example of how a program reads raw input; the window
 * manager of Stage 8 will work the same way.
 */
#include "kovalen.h"
#include "lib/key_names.h"

/* Print a Unicode character as UTF-8. */
static void print_codepoint(uint32_t c)
{
    char bytes[4];
    size_t n;
    if (c < 0x80) {
        bytes[0] = (char)c;
        n = 1;
    } else if (c < 0x800) {
        bytes[0] = (char)(0xC0 | (c >> 6));
        bytes[1] = (char)(0x80 | (c & 0x3F));
        n = 2;
    } else {
        bytes[0] = (char)(0xE0 | ((c >> 12) & 0x0F));
        bytes[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        bytes[2] = (char)(0x80 | (c & 0x3F));
        n = 3;
    }
    console_write(bytes, n);
}

static void print_modifiers(uint32_t m)
{
    if (m & MOD_CTRL)        printf(" Ctrl");
    if (m & MOD_SHIFT)       printf(" Shift");
    if (m & MOD_LEFT_ALT)    printf(" Alt");
    if (m & MOD_RIGHT_ALT)   printf(" AltGr");
    if (m & MOD_SUPER)       printf(" Win");
    if (m & MOD_CAPS_LOCK)   printf(" [Caps]");
    if (m & MOD_NUM_LOCK)    printf(" [Num]");
    if (m & MOD_SCROLL_LOCK) printf(" [Scroll]");
}

static void print_buttons(uint32_t b)
{
    printf("%s%s%s%s%s",
           (b & BUTTON_LEFT)    ? "L" : "-",
           (b & BUTTON_MIDDLE)  ? "M" : "-",
           (b & BUTTON_RIGHT)   ? "R" : "-",
           (b & BUTTON_BACK)    ? "B" : "-",
           (b & BUTTON_FORWARD) ? "F" : "-");
}

static int show_state(void)
{
    struct input_state s;
    int err = input_state(&s);
    if (err < 0) {
        printf("inputtest: %s\n", error_name(err));
        return 1;
    }
    printf("Devices:   %s%s%s%s%s\n",
           (s.devices & INPUT_DEVICE_KEYBOARD) ? "keyboard " : "",
           (s.devices & INPUT_DEVICE_MOUSE)    ? "mouse " : "",
           (s.devices & INPUT_DEVICE_WHEEL)    ? "+wheel " : "",
           (s.devices & INPUT_DEVICE_5BUTTONS) ? "+5-buttons " : "",
           (s.devices & INPUT_DEVICE_ABSOLUTE) ? "+VMware-absolute" : "");
    printf("Layout:    %s\n", s.layout);
    printf("Screen:    %u x %u\n", s.screen_width, s.screen_height);
    printf("Pointer:   %d, %d  buttons ", s.x, s.y);
    print_buttons(s.buttons);
    printf("\nModifiers:");
    print_modifiers(s.modifiers);
    printf("\nEvents:    %lu key, %lu pointer, %lu lost\n",
           s.key_events, s.pointer_events, s.dropped_events);
    printf("Grabbed:   %s\n", s.grabbed ? "yes" : "no");
    /* Who has it (INPUT_CONFIG_GET_OWNER): the record a program reads. */
    struct input_owner o;
    err = input_owner_get(&o);
    if (err < 0) {
        printf("Owner:     %s\n", error_name(err));
        return 1;
    }
    printf("Owner:     pid %ld%s%s%s agent %u%s%s%s\n", (long)o.pid,
           o.name[0] != '\0' ? " (" : "", o.name, o.name[0] != '\0' ? ")" : "", o.agent,
           (o.flags & INPUT_OWNER_GRAB) ? " grab" : "",
           (o.flags & INPUT_OWNER_SECURE) ? " secure-screen" : "",
           (o.flags & INPUT_OWNER_HOLD) ? " locked" : "");
    if (o.flags & INPUT_OWNER_BARRED)
        printf("Barred:    pid %ld (Ctrl+Alt+Backspace)\n", (long)o.barred_pid);
    printf("Console:   %lu key sequence(s) dropped\n", (unsigned long)o.console_dropped);
    return 0;
}

static void show_event(const struct input_event *e)
{
    switch (e->type) {
    case INPUT_EVENT_KEY: {
        static const char *const actions[] = { "up    ", "down  ", "repeat" };
        printf("key     %s %-12s", actions[e->action <= 2 ? e->action : 0],
               key_name(e->key));
        if (e->codepoint >= 0x20) {
            printf(" '");
            if (e->accent != 0)
                print_codepoint(e->accent);
            print_codepoint(e->codepoint);
            printf("'");
        }
        print_modifiers(e->modifiers);
        printf("\n");
        break;
    }
    case INPUT_EVENT_POINTER:
        printf("pointer %4d,%4d  move %4d,%4d  buttons ", e->x, e->y, e->dx, e->dy);
        print_buttons(e->buttons);
        if (e->wheel != 0)
            printf("  wheel %d", e->wheel);
        if (e->hwheel != 0)
            printf("  hwheel %d", e->hwheel);
        printf("\n");
        break;
    case INPUT_EVENT_OVERFLOW:
        printf("(events were lost: too many, too fast)\n");
        break;
    default:
        printf("(unknown event type %u)\n", e->type);
        break;
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "state") == 0)
        return show_state();
    if (argc > 1) {
        printf("usage: inputtest [state]\n");
        return 2;
    }

    int input = input_open();
    if (input < 0) {
        struct input_explain why;
        const char *text = input_refusal(INPUT_EXPLAIN_OPEN, input, &why);
        printf("inputtest: can't take the input: %s%s%s\n", error_name(input),
               text != NULL ? " - " : "", text != NULL ? text : "");
        return 1;
    }
    printf("Press keys, move the mouse, click, scroll. Esc stops.\n");

    struct input_event events[16];
    for (;;) {
        long count = input_read(input, events, 16, TIMEOUT_FOREVER);
        if (count == -EPIPE) {
            printf("The input was taken back (Ctrl+Alt+Backspace).\n");
            break;
        }
        if (count < 0) {
            printf("inputtest: %s\n", error_name((int)count));
            handle_close(input);
            return 1;
        }
        for (long i = 0; i < count; i++) {
            show_event(&events[i]);
            if (events[i].type == INPUT_EVENT_KEY && events[i].key == KEY_ESCAPE &&
                events[i].action == KEY_ACTION_PRESS) {
                handle_close(input);
                return 0;
            }
        }
    }
    handle_close(input);
    return 0;
}
